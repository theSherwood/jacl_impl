/* pipe_unir.c — pipelines of vats (docs/UNIR_PIPELINES.md, theSherwood/unir#19). Included by
 * chan.c after chan_unir.c when the runtime is built with JACL_UNIR.
 *
 * A **stage** is a JACL program spawned as a detached child vat. Its endowment names its
 * stdio edges `unir.stdin`, `unir.stdout` and `unir.stderr`, and its spawn payload is the
 * value `[argv env]`, encoded as value.c does (theSherwood/unir#43). A vat endowed with
 * `unir.stdout` is a stage: `[stdin]`, `[stdout]` and `[stderr]` are those edges as channel
 * ends, `print` writes to stdout, `emit` writes a value to it, and at exit the runtime sends
 * the program's value back on its stderr edge and ends the edges (see jacl_stage_finish). Its
 * join status is 0, or 1 if the program returned an error value.
 *
 * A stage's stdout carries bytes or values, decided by its first write: `emit` offers the value
 * schema (unir spec §3, typed edges) and every later message is a value; `print` and `write`
 * make it bytes. Its reader learns which from the first frame (chan_unir_next).
 *
 * The **shell** side: `!a x | !b` spawns the program capabilities `bin.a` and `bin.b` from
 * this vat's endowment, joined by edges. The fiber that evaluates it wires the last output
 * (decision 50): jacl_pipeline_stream gives it to a JACL stage as a channel read end, and
 * jacl_pipeline copies it to the enclosing output and returns the last program's value. A
 * stage that failed fails the pipeline (pipefail): the value is that stage's own error value,
 * or, if it returned none (it trapped), an error naming it. */

#define JACL_STAGE_FRAMES 16u
#define JACL_STAGES_MAX 16
/* Each stage's fuel, sub-allocated from this vat's (unir spec §12.4): about 10^12 steps, which a
 * root vat's unbounded budget can pay millions of times over. */
#define JACL_STAGE_FUEL (1ull << 40)
/* How much of a failed stage's stderr its error value carries: the end of it. */
#define JACL_STAGE_ERR_TAIL 512u
/* Adaptive wait bounds when a pipeline's output ring has no frame ready yet (#270, #304):
 * fast-path reads non-blockingly (0 ns), then parks on the ring futex (waking immediately on
 * any frame) with bounded slices so cancel/suspend and stderr draining stay responsive without
 * a fixed 1 ms polling loop. */
#define JACL_STAGE_WAIT_MIN_NS 250000L
#define JACL_STAGE_WAIT_MAX_NS 16000000L
/* A stage's spawn payload, its arguments and environment as one value (docs/CTX_ENV.md): at most
 * the args area (unir.h, unir_spawn). */
#define JACL_STAGE_ARGS 16208u
/* The largest program value a stage sends back (its stderr, substream 2); a larger one comes back
 * as an error saying so. */
#define JACL_STAGE_VALUE (16u << 10)
/* The substreams of a stage's stderr edge: its text, and its value at exit. */
#define JACL_STDERR_TEXT 1
#define JACL_STDERR_VALUE 2

extern int __vm_cap_resolve(const char *name, long len);
extern long __vm_signal(int post);
int __vm_cap_count(void);
int __vm_cap_at(int index, int *type_id);

static int jacl_stage_known;          /* 0 unknown, 1 a stage, 2 not */
/* This stage's stdin, stdout and stderr as channel ends (nil until opened, or if absent);
 * GC roots. `print` shares the stdout end with `[stdout]`. */
JaclVal jacl_stage_ends[3] = {JACL_NIL, JACL_NIL, JACL_NIL};
static int32_t jacl_stage_opened;

static int jacl_stage(void) {
  if (!jacl_stage_known)
    jacl_stage_known = __vm_cap_resolve("unir.stdout", 11) >= 0 ? 1 : 2;
  return jacl_stage_known == 1;
}

/* Opens this stage's endowed stdio edges, once: stdin as a read end, stdout and stderr as
 * write ends. `jacl_stage_opened` is 0, 1 while one fiber opens them (the others wait), 2. */
static void stage_open(void) {
  if (__vm_atomic_load32(&jacl_stage_opened) == 2 || !jacl_stage()) return;
  if (__vm_atomic_cas32(&jacl_stage_opened, 0, 1) != 0) {
    while (__vm_atomic_load32(&jacl_stage_opened) != 2)
      jacl_sched_wait_word(&jacl_stage_opened, 1, 0);
    return;
  }
  static const char *const names[3] = {"unir.stdin", "unir.stdout", "unir.stderr"};
  static const char *const posts[3] = {"unir.stdin.post", "unir.stdout.post", "unir.stderr.post"};
  static const uint32_t post_lens[3] = {15, 16, 16};
  uint32_t max = (uint32_t)unir_edge_max_payload(JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
  void *h[3] = {0, 0, 0};
  unir_vat *vat = vat_take();
  for (int i = 0; vat && i < 3; i++) {
    int64_t cap = unir_endowed(vat, names[i], i ? 11 : 10);
    if (cap < 0) continue;
    int64_t post = unir_endowed(vat, posts[i], post_lens[i]);
    if (i) {
      unir_producer *pr = unir_producer_open(vat, cap, JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
      if (pr && post >= 0) (void)unir_producer_wake_via(pr, post);
      h[i] = pr;
    } else {
      unir_consumer *co = unir_consumer_open(vat, cap, JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
      if (co && post >= 0) {
        (void)unir_consumer_wake_via(co, post);
        /* unir_consumer_open published initial credit before wake_via was wired; signal once
         * so a parent producer already armed on this edge wakes immediately (#270 slice 2). */
        (void)__vm_signal((int)post);
      }
      h[i] = co;
    }
  }
  vat_give();
  /* Wrapped outside the lock: chan_end allocates, which may collect. stdin and stdout carry
   * bytes or values (their first frame decides); stderr is this runtime's own convention. */
  for (int i = 0; i < 3; i++) {
    if (!h[i]) continue;
    jacl_stage_ends[i] = chan_end(i ? CHAN_W : CHAN_R, h[i], max);
    if (i < 2) chan_of(jacl_stage_ends[i])->typed = CHAN_UNKNOWN;
  }
  __vm_atomic_store32(&jacl_stage_opened, 2);
  jacl_sched_wake_word(&jacl_stage_opened, 1);
}

static JaclVal stage_end(int i) {
  stage_open();
  return jacl_stage_ends[i];
}

/* [stdin] / [stdout] / [stderr]: this stage's stdio channel ends; nil outside a stage. */
JaclVal jacl_stdin(void) { return stage_end(0); }
JaclVal jacl_stdout(void) { return stage_end(1); }
JaclVal jacl_stderr(void) { return stage_end(2); }

/* Claims a stage's end, waiting while another fiber's operation holds it, until chan_release
 * wakes it: the wait parks cooperatively on the scheduler (#270 slice 2). */
static JaclChan *stage_claim(JaclVal end) {
  JaclChan *c = chan_of(end);
  while (__vm_atomic_cas32(&c->busy, 0, 1) != 0)
    jacl_sched_wait_word(&c->busy, 1, 0);
  return c;
}

/* Writes bytes to a stage's write end, which then carries bytes. */
static int stage_write(JaclVal end, const uint8_t *b, uint32_t n) {
  JaclChan *c = stage_claim(end);
  if (c->typed == CHAN_UNKNOWN) c->typed = CHAN_BYTES;
  int ok = !c->closed && c->typed == CHAN_BYTES && jaclrt_is_nil(chan_write_all(c, b, n));
  chan_release(c);
  return ok;
}

/* Whether this stage's stdout has ended: its reader cancelled it, or the shell severed it. Polls
 * the edge, since a stage that is not writing has not observed it; the busy flag keeps the poll
 * off a write in flight. */
static int stage_stdout_ended(void) {
  JaclChan *c = jaclrt_is_nil(jacl_stage_ends[1]) ? 0 : chan_of(jacl_stage_ends[1]);
  if (!c || __vm_atomic_cas32(&c->busy, 0, 1) != 0) return 0;
  int ended = !c->closed && unir_producer_poll((unir_producer *)c->handle) != 0;
  chan_release(c);
  return ended;
}

/* A stage learns that its pipeline was cancelled, or its reader went away, only through its
 * edges (unir spec §10: kill is Severed(cancelled)). A read of its stdin fails once its stdout
 * has ended, so a stage that only reads ends too. */
static int stage_stdin_orphaned(JaclChan *c) {
  return !jaclrt_is_nil(jacl_stage_ends[0]) && c == chan_of(jacl_stage_ends[0]) && stage_stdout_ended();
}

/* stdout for `print`: the task's job in the transcript, when `$ctx.out` names one
 * (transcript_unir.c); else the stage's stdout edge, else the host stream. `print` has no error to
 * return, so a task that prints to an ended stdout ends there, as SIGPIPE ends a Unix program
 * (jacl_task_end). It ends cleanly: its reader went away, which is not its failure, so pipefail
 * still names the stage that did fail. The program's own task ending ends the stage. */
void jacl_out(const char *b, long n) {
  JaclVal job;
  if (job_named(&job)) {
    job_write(job, (const uint8_t *)b, (uint64_t)n);
    return;
  }
  JaclVal out = jacl_stage() ? stage_end(1) : JACL_NIL;
  if (jaclrt_is_nil(out)) { write(1, b, n); return; }
  if (chan_of(out)->typed == CHAN_VALUES) {
    /* A stdout that carries values: the printed line is one text value. */
    if (n > 0 && b[n - 1] == '\n') n--;
    if (jaclrt_is_error(jacl_emit(jacl_str_new(b, (uint32_t)n))) && stage_stdout_ended()) jacl_task_end(JACL_NIL);
    return;
  }
  if (!stage_write(out, (const uint8_t *)b, (uint32_t)n) && stage_stdout_ended()) jacl_task_end(JACL_NIL);
}

/* [emit V]: V as the next message of the enclosing output. For a task whose `$ctx.out` names a
 * job, that is the job's place in the transcript, where V joins a block of values. In a stage it
 * is its stdout, which the first `emit` makes a typed edge: it offers the value schema and waits
 * for the reader to accept (unir spec §3). Elsewhere it is the host stream, where V is printed.
 * nil, or an error value: V cannot cross (value.c) or needs more than one frame, the output
 * already carries bytes, or its reader refused the offer or went away. */
JaclVal jacl_emit(JaclVal v) {
  JaclVal job;
  if (job_named(&job)) return job_emit(job, v, -1);
  JaclVal out = jacl_stage() ? stage_end(1) : JACL_NIL;
  if (jaclrt_is_nil(out)) { jacl_print(v); return JACL_NIL; }
  JaclChan *c = stage_claim(out);
  const char *why = c->closed ? "emit: stdout closed"
                  : c->typed == CHAN_BYTES ? "emit: stdout already carries bytes" : 0;
  if (why) { chan_release(c); return chan_err(why); }
  uint8_t buf[JACL_UNIR_SLOT];
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into(v, buf, c->max, &err);
  if (!n) { chan_release(c); return err; }
  unir_producer *p = (unir_producer *)c->handle;
  if (c->typed == CHAN_UNKNOWN) {
    unir_schema *s = jv_schema();
    int64_t st = s ? unir_producer_offer(p, s, -1) : UNIR_EINVALID;
    if (st < 0) {
      chan_release(c);
      return chan_err(st == UNIR_EREFUSED ? "emit: the reader does not take values"
                                          : "emit: the reader closed the channel");
    }
    c->typed = CHAN_VALUES;
  }
  int64_t st = unir_producer_write(p, 1, buf, n, -1);
  chan_release(c);
  if (st == UNIR_EENDED) return chan_err("emit: the reader closed the channel");
  return st < 0 ? chan_err("emit: channel failed") : JACL_NIL;
}

/* Sends `v`, the program's value, on stderr's value substream in frames of at most a slot, and
 * returns whether it went: a value that cannot cross goes as the error saying so. */
static void stage_send_value(JaclVal v) {
  JACL_KEEP(keep, 2);
  keep[0] = v;
  uint64_t n = jv_size(keep[0], &keep[1]);
  if (!n) {
    keep[0] = keep[1];
    n = jv_size(keep[0], &keep[1]);
    if (!n) { JACL_KEEP_END(keep); return; }
  }
  int32_t dims = (int32_t)n;
  keep[1] = fb_alloc_nd(1, 1, &dims);
  uint8_t *b = (uint8_t *)fb_data(keep[1]);
  jv_write(keep[0], b);
  JaclChan *c = stage_claim(jacl_stage_ends[2]);
  for (uint64_t off = 0; !c->closed && off < n;) {
    uint64_t k = n - off < c->max ? n - off : c->max;
    if (unir_producer_write((unir_producer *)c->handle, JACL_STDERR_VALUE, b + off, k, -1) < 0) break;
    off += k;
  }
  chan_release(c);
  JACL_KEEP_END(keep);
}

/* At exit: report an error value on stderr, end the stdio edges the program left open, and
 * turn the program's value into the join status. stdout completes, or severs with io-error if
 * the program failed, so the next stage fails too (unir spec §10); stderr completes either way,
 * since a sever would drop the message; stdin cancels, so its producer stops. Not a stage: the
 * value, unchanged. */
JaclVal jacl_stage_finish(JaclVal result) {
  jacl_transcripts_close();
  jacl_services_close();
  jacl_muxes_close();
  jacl_stream_fs_close_all();
  jacl_conns_close_all();
  jacl_rpcs_close_all();
  jacl_tui_close_all();
  jacl_job_ends_close();
  jacl_handlers_join();
  if (!jacl_stage()) return result;
  stage_open();
  int failed = jaclrt_is_error(result);
  if (!jaclrt_is_nil(jacl_stage_ends[2])) stage_send_value(result);
  if (failed && !jaclrt_is_nil(jacl_stage_ends[2])) {
    JaclVal s = jacl_to_string(jacl_error_val(result));
    char sb[1024];
    uint32_t len = jaclrt_is_string(s) ? jacl_str_len(s) : 0;
    if (len > sizeof sb - 1) len = sizeof sb - 1;
    if (len) jacl_str_bytes(s, sb, sizeof sb);
    stage_write(jacl_stage_ends[2], (const uint8_t *)sb, len);
  }
  for (int i = 0; i < 3; i++) {
    JaclChan *c = jaclrt_is_nil(jacl_stage_ends[i]) ? 0 : chan_of(jacl_stage_ends[i]);
    if (!c || c->closed) continue;
    c->closed = 1;
    if (i == 1 && failed) unir_producer_sever((unir_producer *)c->handle, 2 /* io-error */);
    else chan_be_close(c->handle, c->end);
  }
  return (JaclVal)(failed ? 1 : 0);
}

/* This stage's spawn payload, the value `[argv env]` its spawner encoded (jacl_pipeline_stream),
 * copied out of the argument area, verified and decoded: its argv and $env. A payload that is
 * not one gives an error value for each. */
static void stage_args(JaclVal *argv, JaclVal *env) {
  int32_t cap = (int32_t)JACL_STAGE_ARGS;
  JACL_KEEP(keep, 2);
  keep[0] = fb_alloc_nd(1, 1, &cap);
  unir_vat *vat = vat_take();
  int64_t n = vat ? unir_vat_args(vat, (uint8_t *)fb_data(keep[0]), JACL_STAGE_ARGS) : -1;
  vat_give();
  keep[1] = n > 0 ? jv_decode((const uint8_t *)fb_data(keep[0]), (uint64_t)n) : JACL_NIL;
  int ok = !jaclrt_is_error(keep[1]) && jaclrt_type_index(keep[1]) == 0x06 && jacl_vec_count(keep[1]) == 2;
  JaclVal a = ok ? jacl_vec_get(keep[1], 0) : JACL_NIL, e = ok ? jacl_vec_get(keep[1], 1) : JACL_NIL;
  ok = ok && jaclrt_type_index(a) == 0x06 && (jaclrt_type_index(e) == 0x07 || jaclrt_is_nil(e));
  JaclVal bad = ok ? JACL_NIL : chan_err("args: this stage's payload is not [argv env]");
  if (argv) *argv = ok ? a : bad;
  if (env) *env = ok ? e : bad;
  JACL_KEEP_END(keep);
}

/* The arguments a vat that is no stage was started with, as a System's vat or a full-screen job
 * is: the bytes as given, as one string, in a vector (#303); empty if none, or if no vat runs this. */
static JaclVal vat_args(void) {
  int32_t cap = (int32_t)JACL_STAGE_ARGS;
  JACL_KEEP(keep, 1);
  keep[0] = fb_alloc_nd(1, 1, &cap);
  unir_vat *vat = vat_take();
  int64_t n = vat ? unir_vat_args(vat, (uint8_t *)fb_data(keep[0]), JACL_STAGE_ARGS) : -1;
  vat_give();
  if (n <= 0) JACL_KEEP_RETURN(keep, jacl_vec_empty());
  keep[0] = jacl_str_new((const char *)fb_data(keep[0]), (uint32_t)n);
  JACL_KEEP_RETURN(keep, jacl_vec_push(jacl_vec_empty(), keep[0]));
}

/* [args]: the argv this stage was spawned with, as a vector of values; in a vat that is no stage,
 * the arguments it was started with (vat_args). */
JaclVal jacl_args(void) {
  if (!jacl_stage()) return vat_args();
  JACL_KEEP(keep, 1);
  stage_args(&keep[0], 0);
  JACL_KEEP_RETURN(keep, keep[0]);
}

/* $env: this vat's environment, read once. A stage's is what its spawner passed (empty unless it
 * passed one); the root's is the host's environment block. A GC root. */
JaclVal jacl_env_cur = JACL_NIL;
JaclVal jacl_env(void) {
  if (jaclrt_is_nil(jacl_env_cur)) {
    JACL_KEEP(keep, 1);
    if (jacl_stage()) stage_args(0, &keep[0]);
    else keep[0] = jacl_root_env();
    jacl_env_cur = keep[0];
    JACL_KEEP_END(keep);
  }
  return jacl_env_cur;
}

/* This vat's host stdout stream, re-granted to stages so their `write` import binds (TEMEN's
 * stdio convention names it "stdout"); -1 if it holds none. */
static int jacl_host_stdout(void) {
  int h = __vm_cap_resolve("stdout", 6);
  for (int i = 0, n = __vm_cap_count(); h < 0 && i < n; i++) {
    int ty = -1;
    int c = __vm_cap_at(i, &ty);
    if (ty == 0 /* Stream */) h = c;
  }
  return h;
}

static JaclVal pipe_err(const char *what, JaclVal name, JaclVal detail) {
  JACL_ROOTS_2(name, detail);
  uint32_t wl = 0;
  while (what[wl]) wl++;
  JaclVal m = jacl_str_concat(jacl_str_new("pipeline: ", 10), jacl_str_new(what, wl));
  if (!jaclrt_is_nil(name)) m = jacl_str_concat(m, name);
  if (!jaclrt_is_nil(detail)) m = jacl_str_concat(jacl_str_concat(m, jacl_str_new(": ", 2)), detail);
  JaclVal err = jacl_error_new(m);
  JACL_ROOTS_END();
  return err;
}

/* The environment for the programs this task starts: `$ctx`'s `env` field, which `with-env` sets
 * (docs/CTX_ENV.md), with its keys and values made strings (an environment is data, str → str).
 * No field, no environment: a child inherits nothing implicitly. An error value if the field is
 * not a map. */
static JaclVal pipe_env(void) {
  JACL_KEEP(keep, 4);
  keep[0] = jacl_map_get(jacl_ctx_get(), jacl_str_new("env", 3));
  keep[1] = jacl_map_empty();
  if (jaclrt_is_nil(keep[0])) JACL_KEEP_RETURN(keep, keep[1]);
  if (jaclrt_type_index(keep[0]) != 0x07 || jaclrt_is_error(keep[0]))
    JACL_KEEP_RETURN(keep, pipe_err("with-env: the environment must be a map", JACL_NIL, JACL_NIL));
  if (!jaclrt_as_ptr(keep[0])) JACL_KEEP_RETURN(keep, keep[1]);
  jmap_iter it = jmap_iter_init((jmap_node *)jaclrt_as_ptr(keep[0]));
  for (;;) {
    jmap_iter_result r = jmap_next_leaf(&it);
    if (r.done) break;
    keep[2] = jacl_to_string(r.item->slots[0]);
    keep[3] = jacl_to_string(*(JaclVal *)((char *)r.item->slots + sizeof(JaclVal) * r.item->key_stride));
    keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}

/* Stage `argv`'s spawn payload: the value `[argv env]`, encoded, as a [Buf n u8]; or an error
 * value if it cannot cross or is larger than the argument area. */
static JaclVal stage_payload(JaclVal argv, JaclVal env) {
  JACL_KEEP(keep, 4);
  keep[3] = argv;
  keep[0] = jacl_vec_push(jacl_vec_push(jacl_vec_empty(), argv), env);
  uint64_t n = jv_size(keep[0], &keep[1]);
  if (!n) JACL_KEEP_RETURN(keep, keep[1]);
  if (n > JACL_STAGE_ARGS)
    JACL_KEEP_RETURN(keep, pipe_err("arguments too large for a stage: ", jacl_vec_get_at(keep[3], jaclrt_i32(0)), JACL_NIL));
  int32_t dims = (int32_t)n;
  keep[2] = fb_alloc_nd(1, 1, &dims);
  jv_write(keep[0], (uint8_t *)fb_data(keep[2]));
  JACL_KEEP_RETURN(keep, keep[2]);
}

/* GC-rooted table for active JACL-value -> !prog stdin sources and any feeder encode errors
 * (#336). Indexed by `JaclPipe.in_slot` so `JaclPipe` itself stays inside the untraced `JOBJ_BLOB`. */
#define JACL_PIPE_IN_SLOTS 64
static JaclVal pipe_in_roots[JACL_PIPE_IN_SLOTS];
static JaclVal pipe_in_errs[JACL_PIPE_IN_SLOTS];
static uint8_t pipe_in_used[JACL_PIPE_IN_SLOTS];
static int32_t pipe_in_lock;

void jacl_pipe_mark_roots(void) {
  for (int i = 0; i < JACL_PIPE_IN_SLOTS; i++) {
    if (!pipe_in_used[i]) continue;
    jacl_gc_mark(pipe_in_roots[i]);
    jacl_gc_mark(pipe_in_errs[i]);
  }
}

static int32_t pipe_in_slot_alloc(JaclVal input) {
  while (__vm_atomic_cas32(&pipe_in_lock, 0, 1) != 0) {}
  int32_t slot = -1;
  for (int32_t i = 0; i < JACL_PIPE_IN_SLOTS; i++) {
    if (!pipe_in_used[i]) {
      pipe_in_used[i] = 1;
      pipe_in_roots[i] = input;
      pipe_in_errs[i] = JACL_NIL;
      slot = i;
      break;
    }
  }
  __vm_atomic_store32(&pipe_in_lock, 0);
  return slot;
}

static void pipe_in_slot_free(int32_t slot) {
  if (slot < 0 || slot >= JACL_PIPE_IN_SLOTS) return;
  while (__vm_atomic_cas32(&pipe_in_lock, 0, 1) != 0) {}
  pipe_in_roots[slot] = JACL_NIL;
  pipe_in_errs[slot] = JACL_NIL;
  pipe_in_used[slot] = 0;
  __vm_atomic_store32(&pipe_in_lock, 0);
}

enum {
  PIPE_IN_NONE = 0,
  PIPE_IN_STR = 1,
  PIPE_IN_FBUF = 2,
  PIPE_IN_VEC = 3,
  PIPE_IN_STREAM = 4,
  PIPE_IN_CHAN = 5,
};

/* A running pipeline: the state its read end carries after its tail (JaclChan.pipe). Bytes
 * only, since a channel's blob holds no traced pointers: the stages' names, the ends of their
 * stderr, and their values as sent (encoded, JACL_STAGE_VALUE each, after the struct) are
 * copied in. */
#define JACL_STAGE_NAME 128u
typedef struct {
  int32_t n, spawned;
  int32_t done;                 /* the stages were joined and the ends freed */
  int32_t cause;                /* the output's sever cause (unir spec §10), or -1 */
  unir_consumer *outc;          /* the last stage's stdout; also the channel's handle */
  unir_producer *inp;           /* parent -> stage 0 stdin producer, when feeding a JACL value (#336) */
  uint32_t in_max;              /* max payload bytes per frame on inp */
  int32_t in_slot;              /* slot in pipe_in_roots[], or -1 */
  uint8_t in_kind;              /* PIPE_IN_* */
  uint8_t in_offered;           /* 1 once jv_schema() offer succeeded for value inputs */
  uint8_t in_has_pending;       /* 1 if in_pending holds an unsent frame */
  uint32_t in_pos;              /* byte offset (str/fbuf) or element index (vec) */
  uint32_t in_pending_len;
  uint8_t in_pending[JACL_UNIR_SLOT];
  unir_consumer *errc[JACL_STAGES_MAX];
  int64_t child[JACL_STAGES_MAX];
  int64_t status[JACL_STAGES_MAX];
  uint32_t tail_len[JACL_STAGES_MAX];
  uint32_t val_len[JACL_STAGES_MAX];
  uint8_t val_over[JACL_STAGES_MAX];   /* the stage sent more than JACL_STAGE_VALUE */
  char name[JACL_STAGES_MAX][JACL_STAGE_NAME];
  uint8_t tail[JACL_STAGES_MAX][JACL_STAGE_ERR_TAIL];
} JaclPipe;

static JaclPipe *pipe_of(JaclChan *c) { return (JaclPipe *)((uint8_t *)c + c->pipe); }
static uint8_t *pipe_val(JaclPipe *p, int32_t i) {
  return (uint8_t *)p + ((sizeof(JaclPipe) + 7u) & ~(size_t)7u) + (size_t)i * JACL_STAGE_VALUE;
}

static void pipe_pump(JaclPipe *p, int64_t timeout_ns);
static void pipe_finish(JaclPipe *p);

static void pipe_in_close(JaclPipe *p, int complete, uint32_t sever_cause) {
  if (p->inp) {
    if (complete) (void)unir_producer_complete(p->inp);
    else if (sever_cause) (void)unir_producer_sever(p->inp, sever_cause);
    unir_producer_free(p->inp);
    p->inp = 0;
  }
  if (p->in_slot >= 0) pipe_in_roots[p->in_slot] = JACL_NIL;
  p->in_has_pending = 0;
}

/* Non-blocking pump of the JACL-value -> stage 0 stdin edge (#336). Returns 1 if any progress
 * was made (wrote a frame, completed, or closed), 0 if stalled or already done. */
static int pipe_in_pump(JaclPipe *p) {
  if (!p->inp || p->in_slot < 0) return 0;
  int progress = 0;
  JaclVal v = pipe_in_roots[p->in_slot];
  if (p->in_kind == PIPE_IN_STR || p->in_kind == PIPE_IN_FBUF) {
    char inl[8];
    const uint8_t *bytes;
    uint32_t len;
    if (p->in_kind == PIPE_IN_STR) {
      len = jacl_str_len(v);
      bytes = (const uint8_t *)str_bytes_at(v, inl);
    } else {
      len = (uint32_t)fb_outer(v);
      bytes = (const uint8_t *)fb_data(v);
    }
    while (p->in_pos < len) {
      uint32_t chunk = len - p->in_pos;
      if (chunk > p->in_max) chunk = p->in_max;
      int64_t st = unir_producer_write(p->inp, 1, bytes + p->in_pos, chunk, 0);
      if (st == UNIR_ESTALLED) return progress;
      if (st < 0) { pipe_in_close(p, 0, 0); return 1; }
      p->in_pos += chunk;
      progress = 1;
    }
    pipe_in_close(p, 1, 0);
    return 1;
  }
  if (p->in_kind == PIPE_IN_VEC || p->in_kind == PIPE_IN_STREAM) {
    if (!p->in_offered) {
      unir_schema *s = jv_schema();
      int64_t st = s ? unir_producer_offer(p->inp, s, -1) : UNIR_EINVALID;
      if (st < 0) {
        if (st == UNIR_EREFUSED)
          pipe_in_errs[p->in_slot] = pipe_err("stage does not accept typed values on stdin", JACL_NIL, JACL_NIL);
        pipe_in_close(p, 0, 0);
        return 1;
      }
      p->in_offered = 1;
      progress = 1;
    }
    for (;;) {
      if (!p->in_has_pending) {
        JaclVal elem = JACL_NIL;
        if (p->in_kind == PIPE_IN_VEC) {
          if (p->in_pos >= jacl_vec_count(v)) { pipe_in_close(p, 1, 0); return 1; }
          elem = jacl_vec_get(v, p->in_pos++);
        } else {
          if (!jacl_stream_next(v, &elem)) { pipe_in_close(p, 1, 0); return 1; }
        }
        JaclVal enc_err = JACL_NIL;
        uint64_t n = jv_encode_into(elem, p->in_pending, p->in_max, &enc_err);
        if (!n) {
          pipe_in_errs[p->in_slot] = enc_err;
          pipe_in_close(p, 0, 2 /* io-error */);
          return 1;
        }
        p->in_pending_len = (uint32_t)n;
        p->in_has_pending = 1;
      }
      int64_t st = unir_producer_write(p->inp, 1, p->in_pending, p->in_pending_len, 0);
      if (st == UNIR_ESTALLED) return progress;
      if (st < 0) { pipe_in_close(p, 0, 0); return 1; }
      p->in_has_pending = 0;
      progress = 1;
    }
  }
  if (p->in_kind == PIPE_IN_CHAN) {
    JaclChan *src = chan_of(v);
    if (!src || src->closed) { pipe_in_close(p, 1, 0); return 1; }
    for (;;) {
      if (!p->in_has_pending) {
        if (src->tail_len > 0) {
          uint32_t take = src->tail_len <= p->in_max ? src->tail_len : p->in_max;
          memcpy(p->in_pending, src->tail + src->tail_off, take);
          src->tail_off += take;
          src->tail_len -= take;
          p->in_pending_len = take;
          p->in_has_pending = 1;
        } else {
          unir_consumer *sc = src->pipe ? pipe_of(src)->outc : (unir_consumer *)src->handle;
          if (!sc) { pipe_in_close(p, 1, 0); return 1; }
          int64_t s = chan_unir_next(src, sc, 0);
          if (src->pipe && !pipe_of(src)->done) pipe_pump(pipe_of(src), 0);
          if (s == UNIR_ESTALLED) return progress;
          if (s < 0) {
            if (src->pipe && !pipe_of(src)->done) pipe_finish(pipe_of(src));
            pipe_in_close(p, 1, 0);
            return 1;
          }
          if (src->typed == CHAN_VALUES && !p->in_offered) {
            unir_schema *sch = jv_schema();
            int64_t ost = sch ? unir_producer_offer(p->inp, sch, -1) : UNIR_EINVALID;
            if (ost < 0) { pipe_in_close(p, 0, 0); return 1; }
            p->in_offered = 1;
          }
          uint32_t len = (uint32_t)s <= p->in_max ? (uint32_t)s : p->in_max;
          memcpy(p->in_pending, src->tail, len);
          p->in_pending_len = len;
          p->in_has_pending = 1;
        }
      }
      int64_t st = unir_producer_write(p->inp, 1, p->in_pending, p->in_pending_len, 0);
      if (st == UNIR_ESTALLED) return progress;
      if (st < 0) { pipe_in_close(p, 0, 0); return 1; }
      p->in_has_pending = 0;
      progress = 1;
    }
  }
  return progress;
}

/* Appends a frame of stage i's value, as its stderr sends it. */
static void pipe_value_part(JaclPipe *p, int32_t i, const uint8_t *b, int64_t n) {
  if (p->val_over[i] || p->val_len[i] + (uint64_t)n > JACL_STAGE_VALUE) { p->val_over[i] = 1; return; }
  memcpy(pipe_val(p, i) + p->val_len[i], b, (size_t)n);
  p->val_len[i] += (uint32_t)n;
}

/* Stage i's value, verified (it was copied here, out of its peer's reach) and decoded; nil if it
 * sent none (it trapped, or was killed). */
static JaclVal pipe_value(JaclPipe *p, int32_t i) {
  if (p->val_over[i]) {
    uint32_t nl = 0;
    while (p->name[i][nl]) nl++;
    return pipe_err("a value larger than 16 KiB from ", jacl_str_new(p->name[i], nl), JACL_NIL);
  }
  if (!p->val_len[i]) return JACL_NIL;
  return jv_decode(pipe_val(p, i), p->val_len[i]);
}

/* Keeps the last JACL_STAGE_ERR_TAIL bytes of stage i's stderr. */
static void pipe_tail(JaclPipe *p, int32_t i, const uint8_t *b, int64_t n) {
  uint32_t keep = JACL_STAGE_ERR_TAIL, have = p->tail_len[i];
  if ((uint64_t)n >= keep) { memcpy(p->tail[i], b + n - keep, keep); p->tail_len[i] = keep; return; }
  uint32_t k = (uint32_t)n, drop = have + k > keep ? have + k - keep : 0;
  memmove(p->tail[i], p->tail[i] + drop, have - drop);
  memcpy(p->tail[i] + have - drop, b, k);
  p->tail_len[i] = have - drop + k;
}

/* Drains every stage's stderr, waiting up to `timeout_ns` per frame (-1: to its end), so no
 * stage blocks on a full stderr ring: its text, and its value. */
static void pipe_pump(JaclPipe *p, int64_t timeout_ns) {
  uint8_t buf[1016];
  for (int32_t i = 0; i < p->spawned; i++) {
    uint16_t sub = 0;
    for (int64_t e; (e = unir_consumer_read(p->errc[i], buf, sizeof buf, timeout_ns, &sub)) >= 0;) {
      if (sub == JACL_STDERR_VALUE) pipe_value_part(p, i, buf, e);
      else pipe_tail(p, i, buf, e);
    }
  }
}

/* Drains every stage's stderr to completion via the scheduler's notification when available
 * (#270 slice 2: avoids blocking __vm_wait32 on P_BELL inside a fiber). Falls back to
 * pipe_pump(p, -1) off a job fiber, without a notification, or when job control is pending. */
static void pipe_drain_err(JaclPipe *p) {
  if (!jacl_unir_note || jacl_unir_edge_post < 0 || !ctl_job()) {
    pipe_pump(p, -1);
    return;
  }
  for (;;) {
    if (jacl_ctl_pending()) { pipe_pump(p, -1); return; }
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    pipe_pump(p, 0);
    int live = 0, all = 1;
    uint8_t armed[JACL_STAGES_MAX] = {0};
    for (int32_t i = 0; i < p->spawned; i++) {
      if (!p->errc[i] || unir_consumer_ended(p->errc[i])) continue;
      live = 1;
      int64_t a = unir_consumer_arm(p->errc[i]);
      if (a == 1) armed[i] = 1; else all = 0;
    }
    if (!live) break;
    if (all) (void)vat_await(seen, -1);
    for (int32_t i = 0; i < p->spawned; i++)
      if (armed[i] && p->errc[i]) (void)unir_consumer_disarm(p->errc[i]);
  }
}

/* Waits for the stages to end and reaps them: their stderr to its end, then their statuses. */
static void pipe_finish(JaclPipe *p) {
  if (p->done) return;
  /* Finish or close any remaining parent -> stage 0 stdin feed before blocking on stage joins. */
  if (p->inp) pipe_in_close(p, 0, 7 /* cancelled */);
  pipe_drain_err(p);
  for (int32_t i = 0; i < p->spawned; i++) {
    unir_vat *vat = vat_take();
    p->status[i] = unir_join(vat, p->child[i]);
    vat_give();
    unir_consumer_free(p->errc[i]);
  }
  if (p->outc) unir_consumer_free(p->outc);
  p->outc = 0;
  p->done = 1;
  /* Wake any fiber parked on the vat's single Post notification (#270). */
  vat_stir();
}

/* A finished pipeline's failure (pipefail: feeder encode error if any, else the first stage that
 * failed, as its own error value, or, if it sent none, an error naming it with the end of its
 * stderr; else a stage that could not spawn; else a sever of the output), or nil. */
static JaclVal pipe_failure(JaclPipe *p) {
  JaclVal in_err = (p->in_slot >= 0) ? pipe_in_errs[p->in_slot] : JACL_NIL;
  if (p->in_slot >= 0) { pipe_in_slot_free(p->in_slot); p->in_slot = -1; }
  if (jaclrt_is_error(in_err)) return in_err;
  for (int32_t i = 0; i < p->n; i++) {
    uint32_t nl = 0;
    while (p->name[i][nl]) nl++;
    JaclVal name = jacl_str_new(p->name[i], nl);
    if (i >= p->spawned) return pipe_err("could not spawn ", name, JACL_NIL);
    if (p->status[i] == 0) continue;
    JaclVal own = pipe_value(p, i);
    if (jaclrt_is_error(own)) return own;
    JaclVal tail = p->tail_len[i] ? jacl_str_new((const char *)p->tail[i], p->tail_len[i]) : JACL_NIL;
    return pipe_err("stage failed: ", name, tail);
  }
  return p->cause >= 0 ? chan_cause_err(p->cause) : JACL_NIL;
}

/* Cancels a running pipeline: severs every edge end this vat holds with `cancelled`, so each stage's
 * peers see Severed(cancelled) (unir §10), then kills the stages, which reaches one that never
 * touches its edges (a loop, a sleep, a read of an idle upstream; unir decision 73), and reaps
 * them. */
static void pipe_cancel(JaclPipe *p) {
  pipe_in_close(p, 0, 7 /* cancelled */);
  unir_consumer_sever(p->outc, 7 /* cancelled */);
  for (int32_t i = 0; i < p->spawned; i++) unir_consumer_sever(p->errc[i], 7);
  unir_vat *vat = vat_take();
  for (int32_t i = 0; i < p->spawned; i++) unir_kill(vat, p->child[i]);
  vat_give();
  p->cause = 7;
  pipe_finish(p);
}

static int64_t pipe_read(JaclChan *c, JaclVal *err) {
  JaclPipe *p = pipe_of(c);
  long wait_ns = 0;
  for (;;) {
    /* Job control for the task reading this pipeline acts on its edges (decision 50). Suspend
     * withholds credit, so the stages stall by backpressure, and holds the task; resume grants
     * credit again. Cancel severs and reaps, then ends the task. */
    int ctl = p->done ? 0 : jacl_ctl_pending();
    if (ctl & JACL_CTL_CANCEL) {
      pipe_cancel(p);
      jacl_ctl_point();
    } else if (ctl & JACL_CTL_SUSPEND) {
      unir_consumer_suspend(p->outc);
      jacl_ctl_point();
      unir_consumer_resume(p->outc);
      wait_ns = 0;
      continue;
    }
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (!p->done && p->inp && pipe_in_pump(p)) wait_ns = 0;
    int can_arm = !p->done && c->armable && jacl_unir_note && ctl_job();
    int64_t s = p->done ? UNIR_EENDED : chan_unir_next(c, p->outc, can_arm ? 0 : wait_ns);
    if (!p->done) {
      pipe_pump(p, 0);
      if (p->inp && pipe_in_pump(p)) wait_ns = 0;
    }
    if (s >= 0) return s;
    if (s == UNIR_ESTALLED) {
      if (can_arm) {
        /* Arm every active edge of this pipeline (stdout, all stages' stderr, stdin feeder) and
         * sleep unboundedly on the scheduler's notification (#270 slice 2): zero polling. */
        int all = 1;
        uint8_t out_armed = 0, inp_armed = 0, src_armed = 0;
        uint8_t err_armed[JACL_STAGES_MAX] = {0};
        unir_consumer *src_c = 0;
        int64_t a = unir_consumer_arm(p->outc);
        if (a == 1) out_armed = 1; else all = 0;
        for (int32_t i = 0; i < p->spawned; i++) {
          if (!p->errc[i] || unir_consumer_ended(p->errc[i])) continue;
          a = unir_consumer_arm(p->errc[i]);
          if (a == 1) err_armed[i] = 1; else all = 0;
        }
        if (p->inp) {
          if (p->in_has_pending || p->in_kind == PIPE_IN_STR || p->in_kind == PIPE_IN_FBUF) {
            a = unir_producer_arm(p->inp);
            if (a == 1) inp_armed = 1; else all = 0;
          } else if (p->in_kind == PIPE_IN_CHAN && p->in_slot >= 0) {
            JaclChan *src = chan_of(pipe_in_roots[p->in_slot]);
            if (src && !src->closed) {
              src_c = src->pipe ? pipe_of(src)->outc : (unir_consumer *)src->handle;
              if (src_c && (src->armable || src->pipe)) {
                a = unir_consumer_arm(src_c);
                if (a == 1) src_armed = 1; else all = 0;
              } else {
                all = 0;
              }
            } else {
              all = 0;
            }
          }
        }
        if (all) (void)vat_await(seen, -1);
        if (src_armed && src_c) (void)unir_consumer_disarm(src_c);
        if (inp_armed && p->inp) (void)unir_producer_disarm(p->inp);
        for (int32_t i = 0; i < p->spawned; i++)
          if (err_armed[i] && p->errc[i]) (void)unir_consumer_disarm(p->errc[i]);
        if (out_armed && p->outc) (void)unir_consumer_disarm(p->outc);
        continue;
      }
      wait_ns = wait_ns == 0 ? JACL_STAGE_WAIT_MIN_NS
              : wait_ns < JACL_STAGE_WAIT_MAX_NS ? wait_ns * 2 : JACL_STAGE_WAIT_MAX_NS;
      continue;
    }
    if (!p->done) {
      uint32_t e = s == UNIR_EENDED ? unir_consumer_ended(p->outc) : 3 | (9u << 2);
      if ((e & 3) == 3) p->cause = (int32_t)((e >> 2) & 0xF);
      pipe_finish(p);
    }
    chan_unir_forget(c);
    *err = pipe_failure(p);
    return jaclrt_is_nil(*err) ? CHAN_BE_END : CHAN_BE_FAILED;
  }
}

/* Closing a pipeline's read end cancels the last stage's stdout, which ends the stages in turn
 * (each one's cancelled stdout, then its stdin), and reaps them. */
static void pipe_close(JaclChan *c) {
  JaclPipe *p = pipe_of(c);
  if (p->outc) unir_consumer_cancel(p->outc);
  pipe_finish(p);
  if (p->in_slot >= 0) { pipe_in_slot_free(p->in_slot); p->in_slot = -1; }
  chan_unir_forget(c);
}

/* Classify a JACL value piped into `!prog` stdin (`$val | !prog`, #336). */
static uint8_t pipe_in_classify(JaclVal input, JaclVal *err_out) {
  if (jaclrt_is_error(input)) { *err_out = input; return PIPE_IN_NONE; }
  if (jaclrt_is_string(input)) return PIPE_IN_STR;
  if (jaclrt_type_index(input) == 0x1E && fb_ndims(input) == 1 && fb_code(input) <= 1)
    return PIPE_IN_FBUF;
  if (jaclrt_type_index(input) == 0x06) return PIPE_IN_VEC;
  JaclChan *ch = chan_of(input);
  if (ch) {
    if (ch->end != CHAN_R) {
      *err_out = pipe_err("cannot pipe a write channel end into program stdin", JACL_NIL, JACL_NIL);
      return PIPE_IN_NONE;
    }
    return PIPE_IN_CHAN;
  }
  if (jaclrt_type_index(input) == 0x15) return PIPE_IN_STREAM;
  *err_out = pipe_err("cannot pipe into program stdin: ", jacl_typeof(input), JACL_NIL);
  return PIPE_IN_NONE;
}

static JaclVal jacl_pipeline_stream_ex(JaclVal stages, int has_input, JaclVal input) {
  JACL_KEEP(pay, 4 + JACL_STAGES_MAX);
  pay[0] = stages;
  pay[3 + JACL_STAGES_MAX] = has_input ? input : JACL_NIL;
  uint8_t in_kind = PIPE_IN_NONE;
  if (has_input) {
    JaclVal in_err = JACL_NIL;
    in_kind = pipe_in_classify(pay[3 + JACL_STAGES_MAX], &in_err);
    if (in_kind == PIPE_IN_NONE) JACL_KEEP_RETURN(pay, in_err);
  }
  int32_t n = jaclrt_as_i32(jacl_len(pay[0]));
  if (n < 1 || n > JACL_STAGES_MAX)
    JACL_KEEP_RETURN(pay, pipe_err("1..16 stages", JACL_NIL, JACL_NIL));
  unir_vat *vat = vat_take();
  vat_give();
  if (n == 1 && !has_input) {
    JaclVal argv0 = jacl_vec_get_at(pay[0], jaclrt_i32(0));
    JaclVal name0 = jacl_vec_get_at(argv0, jaclrt_i32(0));
    if (jaclrt_is_string(name0)) {
      uint32_t nl = jacl_str_len(name0);
      if (nl < JACL_STAGE_NAME) {
        char tb[4 + JACL_STAGE_NAME] = "tui.";
        jacl_str_bytes(name0, tb + 4, JACL_STAGE_NAME);
        int64_t tmod = UNIR_ENOCAP;
        if (vat) {
          vat_take();
          tb[3] = '.';
          tmod = unir_endowed(vat, tb, 4 + nl);
          if (tmod < 0) {
            tb[3] = '/';
            tmod = unir_endowed(vat, tb, 4 + nl);
          }
          vat_give();
        }
        if (tmod >= 0) {
          /* Full-screen job granted under `tui.<name>` (#363, theSherwood/nisaba#54). */
          argv0 = jacl_vec_get_at(pay[0], jaclrt_i32(0));
          int32_t argc = jaclrt_as_i32(jacl_len(argv0));
          char ab[1024];
          uint32_t al = 0;
          for (int32_t k = 1; k < argc; k++) {
            JaclVal a = jacl_vec_get_at(argv0, jaclrt_i32(k));
            if (k > 1 && al < sizeof(ab) - 1) ab[al++] = ' ';
            if (jaclrt_is_string(a)) {
              uint32_t sl = jacl_str_len(a);
              if (al + sl >= sizeof(ab)) sl = (uint32_t)(sizeof(ab) - 1 - al);
              jacl_str_bytes(a, ab + al, sl + 1);
              al += sl;
            }
          }
          ab[al] = '\0';
          JACL_KEEP(tk, 4);
          tk[0] = jacl_str_new(tb, 4 + nl);
          tk[1] = jacl_str_new(ab, al);
          tk[2] = jacl_int_result(100000000000LL);
          tk[3] = jacl_int_result(1073741824LL);
          JaclVal res = full_screen_job("full-screen", tk[0], tk[1], tk[2], tk[3], 0);
          JACL_KEEP_END(tk);
          JACL_KEEP_RETURN(pay, res);
        }
      }
    }
  }
  int64_t module[JACL_STAGES_MAX], out[JACL_STAGES_MAX], err[JACL_STAGES_MAX];
  int64_t in_edge = -1;
  char nb[4 + JACL_STAGE_NAME] = "bin.";
  for (int32_t i = 0; i < n; i++) {
    JaclVal argv = jacl_vec_get_at(pay[0], jaclrt_i32(i));
    JaclVal name = jacl_vec_get_at(argv, jaclrt_i32(0));
    if (!jaclrt_is_string(name))
      JACL_KEEP_RETURN(pay, pipe_err("a program name must be a string", JACL_NIL, JACL_NIL));
    uint32_t nl = jacl_str_len(name);
    if (nl >= JACL_STAGE_NAME)
      JACL_KEEP_RETURN(pay, pipe_err("program name too long: ", name, JACL_NIL));
    jacl_str_bytes(name, nb + 4, JACL_STAGE_NAME);
    if (vat) vat_take();
    nb[3] = '.';
    module[i] = vat ? unir_endowed(vat, nb, 4 + nl) : UNIR_ENOCAP;
    if (vat && module[i] < 0) {
      nb[3] = '/';
      module[i] = unir_endowed(vat, nb, 4 + nl);
      nb[3] = '.';
    }
    if (vat) vat_give();
    if (module[i] < 0) {
      argv = jacl_vec_get_at(pay[0], jaclrt_i32(i));
      name = jacl_vec_get_at(argv, jaclrt_i32(0));
      if (n == 1 && !has_input) JACL_KEEP_RETURN(pay, jacl_exec_capture(argv));
      JACL_KEEP_RETURN(pay, pipe_err("no program ", name, JACL_NIL));
    }
  }
  /* Each stage's payload, `[argv env]` encoded (docs/CTX_ENV.md), before anything starts; kept
   * in `pay` (shadow-rooted across spawns). `pay[3 + JACL_STAGES_MAX]` roots `input`. */
  pay[1] = pipe_env();
  if (jaclrt_is_error(pay[1])) JACL_KEEP_RETURN(pay, pay[1]);
  for (int32_t i = 0; i < n; i++) {
    pay[2 + i] = stage_payload(jacl_vec_get_at(pay[0], jaclrt_i32(i)), pay[1]);
    if (jaclrt_is_error(pay[2 + i])) JACL_KEEP_RETURN(pay, pay[2 + i]);
  }
  int64_t len = unir_edge_len(JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
  vat_take();
  if (has_input) in_edge = unir_region_create(vat, (uint64_t)len);
  for (int32_t i = 0; i < n; i++) {
    out[i] = unir_region_create(vat, (uint64_t)len);
    err[i] = unir_region_create(vat, (uint64_t)len);
    if (out[i] < 0 || err[i] < 0) break;
  }
  vat_give();
  if (has_input && in_edge < 0)
    JACL_KEEP_RETURN(pay, pipe_err("out of edge memory", JACL_NIL, JACL_NIL));
  for (int32_t i = 0; i < n; i++)
    if (out[i] < 0 || err[i] < 0) JACL_KEEP_RETURN(pay, pipe_err("out of edge memory", JACL_NIL, JACL_NIL));
  /* The read end, and with it the pipeline's state; it lives across the stages' spawns in
   * `pay[2 + JACL_STAGES_MAX]`, as do the argvs and payloads. */
  uint32_t max = (uint32_t)unir_edge_max_payload(JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
  uint32_t state = (uint32_t)(((sizeof(JaclPipe) + 7u) & ~(size_t)7u) + (size_t)n * JACL_STAGE_VALUE);
  pay[2 + JACL_STAGES_MAX] = chan_end_ex(CHAN_R, 0, max, state);
  JaclChan *c = chan_of(pay[2 + JACL_STAGES_MAX]);
  c->typed = CHAN_UNKNOWN;
  JaclPipe *p = pipe_of(c);
  p->n = n;
  p->cause = -1;
  p->in_slot = -1;
  p->in_max = max;
  p->in_kind = in_kind;
  if (has_input) {
    p->in_slot = pipe_in_slot_alloc(pay[3 + JACL_STAGES_MAX]);
    if (p->in_slot < 0)
      JACL_KEEP_RETURN(pay, pipe_err("too many active piped inputs", JACL_NIL, JACL_NIL));
  }
  int host = jacl_host_stdout();
  for (int32_t i = 0; i < n; i++) {
    JaclVal argv = jacl_vec_get_at(pay[0], jaclrt_i32(i));
    jacl_str_bytes(jacl_vec_get_at(argv, jaclrt_i32(0)), p->name[i], JACL_STAGE_NAME);
  }
  /* The spawns and opens under the vat's lock; nothing here allocates on the heap. Wire each
   * stage's parent-facing edges + exit notification to this vat's scheduler notification (#270). */
  vat_take();
  int64_t edge_post = vat_edge_post(vat);
  int64_t end_post = vat_end_post(vat);
  if (has_input) p->inp = unir_producer_open(vat, in_edge, JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
  for (int32_t i = 0; i < n; i++) {
    unir_grant g[8];
    uint32_t ng = 0;
    if (i > 0) g[ng++] = (unir_grant){"unir.stdin", 10, out[i - 1]};
    else if (has_input) {
      g[ng++] = (unir_grant){"unir.stdin", 10, in_edge};
      if (edge_post >= 0) g[ng++] = (unir_grant){"unir.stdin.post", 15, edge_post};
    }
    g[ng++] = (unir_grant){"unir.stdout", 11, out[i]};
    if (i == n - 1 && edge_post >= 0) g[ng++] = (unir_grant){"unir.stdout.post", 16, edge_post};
    g[ng++] = (unir_grant){"unir.stderr", 11, err[i]};
    if (edge_post >= 0) g[ng++] = (unir_grant){"unir.stderr.post", 16, edge_post};
    if (host >= 0) g[ng++] = (unir_grant){"stdout", 6, host};
    p->child[i] = end_post >= 0
        ? unir_spawn_watched(vat, module[i], (const uint8_t *)fb_data(pay[2 + i]),
                             (uint64_t)fb_outer(pay[2 + i]), g, ng, JACL_STAGE_FUEL, end_post)
        : unir_spawn(vat, module[i], (const uint8_t *)fb_data(pay[2 + i]),
                     (uint64_t)fb_outer(pay[2 + i]), g, ng, JACL_STAGE_FUEL);
    p->errc[i] = p->child[i] >= 0 ? unir_consumer_open(vat, err[i], JACL_STAGE_FRAMES, JACL_UNIR_SLOT) : 0;
    if (p->child[i] < 0 || !p->errc[i]) break;
    p->spawned++;
  }
  if (p->spawned == n && (!has_input || p->inp)) {
    p->outc = unir_consumer_open(vat, out[n - 1], JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
    c->handle = p->outc;
    if (p->outc && edge_post >= 0) c->armable = 1;
  }
  if (!p->outc) {
    /* The last stage that did start has no reader: cancel its stdout so it can finish. */
    if (p->spawned) {
      unir_consumer *oc = unir_consumer_open(vat, out[p->spawned - 1], JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
      if (oc) { unir_consumer_cancel(oc); unir_consumer_free(oc); }
    }
    vat_give();
    pipe_finish(p);
    JaclVal e = pipe_failure(p);
    JACL_KEEP_RETURN(pay, jaclrt_is_nil(e) ? pipe_err("could not open the output", JACL_NIL, JACL_NIL) : e);
  }
  vat_give();
  /* Pump an initial burst non-blockingly so small byte inputs finish before returning. */
  if (p->inp && (p->in_kind == PIPE_IN_STR || p->in_kind == PIPE_IN_FBUF)) (void)pipe_in_pump(p);
  JACL_KEEP_RETURN(pay, pay[2 + JACL_STAGES_MAX]);
}

JaclVal jacl_pipeline_stream(JaclVal stages) {
  return jacl_pipeline_stream_ex(stages, 0, JACL_NIL);
}

JaclVal jacl_pipeline_stream_in(JaclVal stages, JaclVal input) {
  return jacl_pipeline_stream_ex(stages, 1, input);
}

static JaclVal jacl_pipeline_run(JaclVal stream_end) {
  JACL_KEEP(keep, 3);
  keep[0] = stream_end;
  JaclChan *c = chan_of(keep[0]);
  if (!c || !c->pipe) JACL_KEEP_RETURN(keep, keep[0]);      /* an error value, or `exec`'s output */
  JaclVal job;
  int named = job_named(&job);
  if (named) c->typed = CHAN_ADOPT;        /* before its first frame says what it carries */
  int64_t s;
  while ((s = pipe_read(c, &keep[1])) >= 0) {
    if (named) {
      if (c->typed == CHAN_ADOPTED) job_forward(job, c->agree, c->entry, c->tail, (uint64_t)s);
      else job_write(job, c->tail, (uint64_t)s);
      continue;
    }
    if (c->typed != CHAN_VALUES) { jacl_out((const char *)c->tail, (long)s); continue; }
    keep[2] = chan_value(c);
    jacl_emit(keep[2]);
  }
  if (named) job_pipeline_done(job);
  c->closed = 1;
  if (s != CHAN_BE_END) JACL_KEEP_RETURN(keep, keep[1]);
  JaclPipe *p = pipe_of(c);
  JACL_KEEP_RETURN(keep, pipe_value(p, p->n - 1));
}

/* [pipeline STAGES]: runs the pipeline as jacl_pipeline_stream does, copying its output to the
 * enclosing output, and returns the last program's value, or the failure. */
JaclVal jacl_pipeline(JaclVal stages) {
  return jacl_pipeline_run(jacl_pipeline_stream_ex(stages, 0, JACL_NIL));
}

JaclVal jacl_pipeline_in(JaclVal stages, JaclVal input) {
  return jacl_pipeline_run(jacl_pipeline_stream_ex(stages, 1, input));
}

/* [isolated {expr} [fuel [mem]]] (#375): evaluates SRC inside a one-shot budgeted detached child
 * vat spawned from this shell's own image (`store-client` / `repl-worker`) with `jit` + stdio
 * edges only (zero `pane`, zero `store`, zero `vault`). Any hard trap inside the child vat
 * (div-by-zero, OOB ptr, stack overflow, OOM, fuel exhaustion) terminates ONLY the child vat;
 * `unir_join` catches it and returns a catchable `JACL_FLAG_ERROR` without touching the parent
 * session. Returns 1 if handled via child vat (writing `*out`), 0 if self-spawn caps are absent. */
static int jacl_unir_isolated_eval(JaclVal src, int64_t fuel, int64_t mem, JaclVal *out) {
  unir_vat *vat = vat_take();
  int64_t mod = vat ? unir_endowed(vat, "store-client", 12) : UNIR_ENOCAP;
  if (vat && mod < 0) mod = unir_endowed(vat, "repl-worker", 11);
  int64_t jit = vat ? unir_endowed(vat, "jit", 3) : UNIR_ENOCAP;
  if (vat) vat_give();
  if (mod < 0 || jit < 0) return 0;

  JACL_KEEP(keep, 4);
  keep[0] = src;
  keep[1] = jacl_vec_empty();
  keep[1] = jacl_vec_push(keep[1], jacl_str_new("__isolated", 10));
  keep[1] = jacl_vec_push(keep[1], keep[0]);
  keep[1] = jacl_vec_push(keep[1], jacl_int_result(fuel));
  keep[1] = jacl_vec_push(keep[1], jacl_int_result(mem));
  keep[2] = jacl_map_empty();
  keep[3] = stage_payload(keep[1], keep[2]);
  if (jaclrt_is_error(keep[3])) {
    *out = keep[3];
    JACL_KEEP_END(keep);
    return 1;
  }

  int64_t rlen = unir_edge_len(JACL_STAGE_FRAMES, JACL_UNIR_SLOT);
  int host = jacl_host_stdout();
  vat_take();
  int64_t out_r = unir_region_create(vat, (uint64_t)rlen);
  int64_t err_r = unir_region_create(vat, (uint64_t)rlen);
  if (out_r < 0 || err_r < 0) {
    vat_give();
    *out = pipe_err("isolated: out of edge memory", JACL_NIL, JACL_NIL);
    JACL_KEEP_END(keep);
    return 1;
  }
  int64_t edge_post = vat_edge_post(vat);
  int64_t end_post = vat_end_post(vat);
  unir_grant g[8];
  uint32_t ng = 0;
  g[ng++] = (unir_grant){"unir.stdout", 11, out_r};
  g[ng++] = (unir_grant){"unir.stderr", 11, err_r};
  if (edge_post >= 0) {
    g[ng++] = (unir_grant){"unir.stdout.post", 16, edge_post};
    g[ng++] = (unir_grant){"unir.stderr.post", 16, edge_post};
  }
  g[ng++] = (unir_grant){"jit", 3, jit};
  if (host >= 0) g[ng++] = (unir_grant){"stdout", 6, host};
  /* Sub-allocate fuel cleanly; keep a floor so child runtime startup & JIT compilation succeed,
   * while `repl-eval` inside the child enforces the exact per-line `fuel` and `mem` budgets. */
  uint64_t vat_fuel = JACL_STAGE_FUEL;
  int64_t child = end_post >= 0
      ? unir_spawn_watched(vat, mod, (const uint8_t *)fb_data(keep[3]),
                           (uint64_t)fb_outer(keep[3]), g, ng, vat_fuel, end_post)
      : unir_spawn(vat, mod, (const uint8_t *)fb_data(keep[3]),
                   (uint64_t)fb_outer(keep[3]), g, ng, vat_fuel);
  unir_consumer *outc = child >= 0 ? unir_consumer_open(vat, out_r, JACL_STAGE_FRAMES, JACL_UNIR_SLOT) : 0;
  unir_consumer *errc = child >= 0 ? unir_consumer_open(vat, err_r, JACL_STAGE_FRAMES, JACL_UNIR_SLOT) : 0;
  vat_give();
  if (child < 0 || !outc || !errc) {
    if (outc) unir_consumer_free(outc);
    if (errc) unir_consumer_free(errc);
    if (child >= 0) {
      vat_take();
      (void)unir_kill(vat, child);
      (void)unir_join(vat, child);
      vat_give();
    }
    *out = pipe_err("isolated: failed to spawn child vat", JACL_NIL, JACL_NIL);
    JACL_KEEP_END(keep);
    return 1;
  }

  /* Drain stdout (discard or forward) and stderr (substream 2 = canonical value.usc return). */
  int32_t vcap = (int32_t)JACL_STAGE_VALUE;
  keep[2] = fb_alloc_nd(1, 1, &vcap);
  uint8_t *vbuf = (uint8_t *)fb_data(keep[2]);
  uint32_t vlen = 0;
  int vover = 0;
  uint8_t fbuf[1016];
  int out_live = 1, err_live = 1;
  while (out_live || err_live) {
    int progressed = 0;
    if (out_live) {
      uint16_t sub = 0;
      for (;;) {
        int64_t n = unir_consumer_read(outc, fbuf, sizeof fbuf, 0, &sub);
        if (n >= 0) { progressed = 1; continue; }
        if (n == UNIR_ESTALLED) break;
        out_live = 0;
        break;
      }
    }
    if (err_live) {
      uint16_t sub = 0;
      for (;;) {
        int64_t n = unir_consumer_read(errc, fbuf, sizeof fbuf, 0, &sub);
        if (n >= 0) {
          progressed = 1;
          if (sub == JACL_STDERR_VALUE) {
            if (vover || vlen + (uint32_t)n > JACL_STAGE_VALUE) vover = 1;
            else { memcpy(vbuf + vlen, fbuf, (size_t)n); vlen += (uint32_t)n; }
          }
          continue;
        }
        if (n == UNIR_ESTALLED) break;
        err_live = 0;
        break;
      }
    }
    if (!out_live && !err_live) break;
    if (!progressed) {
      int32_t seen = __vm_atomic_load32(&jacl_unir_events);
      int a1 = out_live && jacl_unir_note && jacl_unir_edge_post >= 0 ? (unir_consumer_arm(outc) == 1) : 0;
      int a2 = err_live && jacl_unir_note && jacl_unir_edge_post >= 0 ? (unir_consumer_arm(errc) == 1) : 0;
      (void)vat_await(seen, (a1 || a2) ? 2000000L : 500000L);
      if (a1) (void)unir_consumer_disarm(outc);
      if (a2) (void)unir_consumer_disarm(errc);
    }
  }
  vat_take();
  int64_t st = unir_join(vat, child);
  vat_give();
  unir_consumer_free(outc);
  unir_consumer_free(errc);
  vat_stir();

  if (vover) {
    *out = pipe_err("isolated: return value exceeded 16 KiB", JACL_NIL, JACL_NIL);
  } else if (st != 0) {
    if (vlen > 0) {
      JaclVal decoded = jv_decode(vbuf, vlen);
      *out = jaclrt_is_error(decoded)
                 ? decoded
                 : pipe_err("isolated: child vat trapped", JACL_NIL, JACL_NIL);
    } else {
      *out = pipe_err("isolated: child vat trapped", JACL_NIL, JACL_NIL);
    }
  } else {
    *out = vlen > 0 ? jv_decode(vbuf, vlen) : JACL_NIL;
  }
  JACL_KEEP_END(keep);
  return 1;
}
