/* chan.c — byte channels (docs/UNIR_CHANNELS.md): `[channel CAP]`, `read`, `write`, `close`.
 *
 * Platform-neutral. A channel is two ends over one backend connection, and the backend is
 * reached only through the chan_be_* functions below: chan_unir.c implements them over Unir
 * edges when the runtime is built with JACL_UNIR (and linked with the unir unit); without it,
 * `channel` returns an error value. A backend write or read may park the calling FIBER (a
 * TEMEN wait inside a fiber parks it; worker_loop's repoll_blocked resumes it), so nothing
 * here holds a runtime lock across one (jacl #142). Included in the unity build after
 * flatbuf.c (it builds `[Buf n u8]` results with fb_alloc_nd / fb_data).
 *
 * An end is a JACL_TAG_STREAM value over a JOBJ_BLOB (jobs and streams are JOBJ_NODE), so it
 * holds no traced pointers: its backend handle lives in the backend's own heap. */

enum { CHAN_W = 1, CHAN_R = 2 };
/* What an end carries (theSherwood/unir#43). A channel from `[channel]` carries bytes. A stage's
 * stdio edge and a pipeline's output are decided by their first frame: a program's first `emit`
 * offers the value schema (unir spec §3, typed edges), and its first byte write means bytes. On a
 * CHAN_VALUES read end each frame is one verified message, read as one JACL value. A pipeline
 * whose output goes to a job in the transcript (transcript_unir.c) reads it as CHAN_ADOPT: an
 * offer of any schema is adopted (CHAN_ADOPTED), and each frame is a verified message of it,
 * forwarded as it is rather than read as a value. */
enum { CHAN_UNKNOWN = 0, CHAN_BYTES = 1, CHAN_VALUES = 2, CHAN_ADOPT = 3, CHAN_ADOPTED = 4 };

/* Backend results: >= 0 is success (a read's frame length); these are the failures. */
#define CHAN_BE_END     (-1)   /* the stream ended cleanly (read: EOF; write: reader cancelled) */
#define CHAN_BE_SEVERED (-2)   /* the stream was severed; chan_be_cause says why */
#define CHAN_BE_FAILED  (-3)   /* anything else */

typedef struct {
  uint32_t end;        /* CHAN_W / CHAN_R */
  int32_t  busy;       /* 1 while an operation is in flight (cas32): one at a time per end */
  uint32_t closed;     /* this end was closed with `close` */
  uint32_t max;        /* the largest frame the backend carries */
  void    *handle;     /* the backend's end */
  uint32_t tail_off;   /* read end: the unread bytes of the current frame */
  uint32_t tail_len;
  uint32_t pipe;       /* a pipeline's read end: its state's offset in this blob (pipe_unir.c), else 0 */
  uint32_t typed;      /* CHAN_UNKNOWN until a stage edge's first frame says; CHAN_BYTES; CHAN_VALUES */
  void    *agree;      /* a CHAN_VALUES or CHAN_ADOPTED read end's agreement (unir spec §3), in the
                        * backend's heap */
  uint32_t entry;      /* a CHAN_ADOPTED read end: the catalog entry of the message in `tail` */
  uint32_t armable;    /* 1 when peer is wired to signal our vat notification (#270 slice 2) */
  uint8_t  tail[];     /* read end: `max` bytes */
} JaclChan;

static int     chan_be_open(uint32_t cap, void **w, void **r, uint32_t *max, uint32_t *armable);
static int64_t chan_be_write(JaclChan *c, const uint8_t *p, uint32_t n);
/* A read end's next frame into its `tail`: its length, or a CHAN_BE_* failure. On a stage edge
 * the first read learns whether it carries bytes or values (`typed`). */
static int64_t chan_be_read(JaclChan *c);
static void    chan_be_close(void *h, uint32_t end);
static int     chan_be_cause(void *h, uint32_t end);
/* A pipeline's read end: its next frame into `tail`, as chan_be_read, but a failure's error value
 * in `*err` (a failed stage fails the read); and its close. */
static int64_t pipe_read(JaclChan *c, JaclVal *err);
static void    pipe_close(JaclChan *c);
/* A pipeline stage's stdin read end once the stage's stdout has ended (pipe_unir.c). */
static int     stage_stdin_orphaned(JaclChan *c);
/* The value in a CHAN_VALUES read end's tail (a verified message; value.c). */
static JaclVal chan_value(JaclChan *c);

static JaclChan *chan_of(JaclVal v) {
  if (jaclrt_type_index(v) != 0x15) return 0;
  JaclObj *o = (JaclObj *)jaclrt_as_ptr(v);
  return o->obj_type == JOBJ_BLOB ? (JaclChan *)jacl_obj_payload(o) : 0;
}

static JaclVal chan_err(const char *msg) {
  uint32_t n = 0;
  while (msg[n]) n++;
  return jacl_error_new(jacl_str_new(msg, n));
}

/* unir-wire's Cause, in order (unir spec §10); -1 or out of range is `unknown`. */
static JaclVal chan_cause_err(int c) {
  static const char *const names[] = {
    "channel severed: peer-reset", "channel severed: transport-timeout",
    "channel severed: io-error", "channel severed: malformed-frame",
    "channel severed: mark-regression", "channel severed: credit-overrun",
    "channel severed: revoked", "channel severed: cancelled",
    "channel severed: budget-exhausted", "channel severed: unknown",
  };
  return chan_err(c >= 0 && c < 10 ? names[c] : names[9]);
}
static JaclVal chan_severed(void *h, uint32_t end) { return chan_cause_err(chan_be_cause(h, end)); }

/* An end, with `extra` zeroed bytes after a read end's tail for a pipeline's state. */
static JaclVal chan_end_ex(uint32_t end, void *h, uint32_t max, uint32_t extra) {
  uint32_t tail = end == CHAN_R ? max : 0;
  uint32_t at = ((uint32_t)sizeof(JaclChan) + tail + 7u) & ~7u;
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_BLOB, at + extra);
  JaclChan *c = (JaclChan *)jacl_obj_payload(o);
  c->end = end; c->busy = 0; c->closed = 0; c->max = max; c->handle = h;
  c->tail_off = 0; c->tail_len = 0; c->pipe = extra ? at : 0;
  c->typed = CHAN_BYTES; c->agree = 0; c->entry = 0; c->armable = 0;
  if (extra) memset((uint8_t *)c + at, 0, extra);
  return jaclrt_from_ptr(JACL_TAG_STREAM, o);
}
static JaclVal chan_end(uint32_t end, void *h, uint32_t max) { return chan_end_ex(end, h, max, 0); }

/* Claims `v` as an open end of kind `end` for one operation; 0 and `*err` set if it can't. */
static JaclChan *chan_claim(JaclVal v, uint32_t end, const char *op, JaclVal *err) {
  JaclChan *c = chan_of(v);
  if (!c || c->end != end) {
    *err = chan_err(end == CHAN_W ? "write: not a channel's write end"
                                  : "read: not a channel's read end");
    return 0;
  }
#ifdef JACL_SINGLE_THREADED
  if (c->busy != 0) { *err = chan_err("channel busy"); return 0; }
  c->busy = 1;
  if (c->closed) {
    c->busy = 0;
    *err = chan_err(op);
    return 0;
  }
#else
  if (__vm_atomic_cas32(&c->busy, 0, 1) != 0) { *err = chan_err("channel busy"); return 0; }
  if (c->closed) {
    __vm_atomic_store32(&c->busy, 0);
    *err = chan_err(op);
    return 0;
  }
#endif
  return c;
}

/* Ends a claim, waking a fiber waiting to claim the end (pipe_unir.c's stage_claim). */
static void chan_release(JaclChan *c) {
#ifdef JACL_SINGLE_THREADED
  c->busy = 0;
#else
  __vm_atomic_store32(&c->busy, 0);
  jacl_sched_wake_word(&c->busy, 0);
#endif
}

/* Writes every byte on a claimed write end, in frames of at most `max`. */
static JaclVal chan_write_all(JaclChan *c, const uint8_t *p, uint32_t n) {
  for (uint32_t off = 0; off < n;) {
    uint32_t k = n - off < c->max ? n - off : c->max;
    int64_t s = chan_be_write(c, p + off, k);
    if (s == CHAN_BE_END) return chan_err("write: the reader closed the channel");
    if (s == CHAN_BE_SEVERED) return chan_severed(c->handle, CHAN_W);
    if (s < 0) return chan_err("write: channel failed");
    off += k;
  }
  return JACL_NIL;
}

/* [channel] / [channel CAP] -> [w r]: a bounded byte channel of CAP frames (default 16). */
JaclVal jacl_channel_n(JaclVal cap) {
  int32_t n = jaclrt_is_nil(cap) ? 16 : jaclrt_is_i32(cap) ? jaclrt_as_i32(cap) : -1;
  if (n < 1 || n > 1024) return chan_err("channel: capacity must be 1..1024 frames");
  void *w, *r;
  uint32_t max, armable = 0;
  if (!chan_be_open((uint32_t)n, &w, &r, &max, &armable)) return chan_err("channel: unavailable");
  JACL_ROOTS_0();
  JaclVal wv = chan_end(CHAN_W, w, max);
  JaclVal rv = chan_end(CHAN_R, r, max);
  chan_of(wv)->armable = armable;
  chan_of(rv)->armable = armable;
  JaclVal res = jacl_vec_push(jacl_vec_push(jacl_vec_empty(), wv), rv);
  JACL_ROOTS_0_END();
  return res;
}
JaclVal jacl_channel(void) { return jacl_channel_n(JACL_NIL); }

/* [write W BYTES]: every byte of a str or a u8/i8 buffer, in frames of at most `max`. */
JaclVal jacl_chan_write(JaclVal w, JaclVal bytes) {
  const uint8_t *p;
  uint32_t n;
  char inl[8];
  if (jaclrt_is_inline_string(bytes)) {
    jaclrt_inline_get(bytes, inl, sizeof inl);
    p = (const uint8_t *)inl;
    n = jaclrt_inline_len(bytes);
  } else if (jaclrt_type_index(bytes) == 0x05) {
    p = (const uint8_t *)str_data(bytes);
    n = str_obj(bytes)->len;
  } else if (jaclrt_type_index(bytes) == 0x1E && fb_ndims(bytes) == 1 && fb_code(bytes) <= 1) {
    p = (const uint8_t *)fb_data(bytes);
    n = (uint32_t)fb_outer(bytes);
  } else {
    return chan_err("write: bytes must be a str or a [Buf n u8]");
  }
  JaclVal err;
  JaclChan *c = chan_claim(w, CHAN_W, "write: channel closed", &err);
  if (!c) return err;
  if (c->typed == CHAN_VALUES) {
    chan_release(c);
    return chan_err("write: this output carries values; use emit");
  }
  c->typed = CHAN_BYTES;
  JaclVal out = chan_write_all(c, p, n);
  chan_release(c);
  return out;
}

/* Fills a claimed read end's tail with its next frame, skipping empty ones (a byte stream has
 * none): 1, 0 at the end of the stream, or -1 with `*err` set. */
static int chan_fill(JaclChan *c, JaclVal *err) {
  while (c->tail_len == 0) {
    if (stage_stdin_orphaned(c)) { *err = chan_err("read: stdout ended"); return -1; }
    int64_t s = c->pipe ? pipe_read(c, err) : chan_be_read(c);
    if (s == CHAN_BE_END) return 0;
    if (s < 0) {
      if (!c->pipe) *err = s == CHAN_BE_SEVERED ? chan_severed(c->handle, CHAN_R) : chan_err("read: channel failed");
      return -1;
    }
    c->tail_off = 0;
    c->tail_len = (uint32_t)s;
  }
  return 1;
}

/* [read R N]: up to N bytes as a [Buf n u8]; nil at end of stream. On an end that carries
 * values, the next value (N is not used): nil at the end, or a nil message. */
JaclVal jacl_chan_read(JaclVal r, JaclVal n) {
  if (!jaclrt_is_i32(n) || jaclrt_as_i32(n) < 1) return chan_err("read: N must be a positive i32");
  JACL_ROOTS_1(r);
  JaclVal err = JACL_NIL;
  JaclChan *c = chan_claim(r, CHAN_R, "read: channel closed", &err);
  if (!c) { JACL_ROOTS_END(); return err; }
  int got = chan_fill(c, &err);
  if (got <= 0) { chan_release(c); JACL_ROOTS_END(); return err; }
  if (c->typed == CHAN_VALUES) {
    JaclVal v = chan_value(c);   /* may collect; `c` is non-moving and `r` holds it */
    c->tail_len = 0;
    chan_release(c);
    JACL_ROOTS_END();
    return v;
  }
  uint32_t k = (uint32_t)jaclrt_as_i32(n);
  if (k > c->tail_len) k = c->tail_len;
  int32_t dims = (int32_t)k;
  JaclVal out = fb_alloc_nd(1, 1, &dims);  /* may reach a GC safepoint; `c` is non-moving */
  memcpy(fb_data(out), c->tail + c->tail_off, k);
  c->tail_off += k;
  c->tail_len -= k;
  chan_release(c);
  JACL_ROOTS_END();
  return out;
}

/* [collect R]: a read end's remaining bytes as a string, or its values as a vector (an end that
 * carries values), or its error (a pipeline's: the failed stage's); anything else is returned as
 * it is (collect of a vector is itself). */
JaclVal jacl_collect(JaclVal src) {
  JaclChan *c = chan_of(src);
  if (!c || c->end != CHAN_R) return src;
  JACL_KEEP(keep, 3);
  keep[2] = src;
  keep[0] = jacl_str_new("", 0);
  c = chan_claim(src, CHAN_R, "collect: channel closed", &keep[1]);
  if (!c) JACL_KEEP_RETURN(keep, keep[1]);
  int got;
  while ((got = chan_fill(c, &keep[1])) > 0) {
    if (c->typed == CHAN_VALUES) {
      if (jaclrt_is_string(keep[0])) keep[0] = jacl_vec_empty();
      keep[1] = chan_value(c);
      keep[0] = jacl_vec_push(keep[0], keep[1]);
      keep[1] = JACL_NIL;
    } else {
      keep[0] = jacl_str_concat(keep[0], jacl_str_new((const char *)c->tail + c->tail_off, c->tail_len));
    }
    c->tail_len = 0;
  }
  chan_release(c);
  JACL_KEEP_RETURN(keep, got < 0 ? keep[1] : keep[0]);
}

/* [close CH]: a write end completes (the reader sees the buffered bytes, then nil); a read
 * end cancels (the writer's next write is an error). Closing twice is a no-op. */
JaclVal jacl_chan_close(JaclVal ch) {
  JaclChan *c = chan_of(ch);
  if (!c) return chan_err("close: not a channel end");
#ifdef JACL_SINGLE_THREADED
  if (c->busy != 0) return chan_err("channel busy");
  c->busy = 1;
#else
  if (__vm_atomic_cas32(&c->busy, 0, 1) != 0) return chan_err("channel busy");
#endif
  if (!c->closed) {
    c->closed = 1;
    if (c->pipe) pipe_close(c);
    else chan_be_close(c->handle, c->end);
  }
  chan_release(c);
  return JACL_NIL;
}

#ifdef JACL_UNIR
#include "unir/chan_unir.c"
#include "value.c"
#include "unir/service_unir.c"
#include "unir/job_unir.c"
#include "unir/tui_unir.c"
#include "unir/transcript_unir.c"
#include "unir/dd_unir.c"
#include "unir/pipe_unir.c"
#else
static int     chan_be_open(uint32_t cap, void **w, void **r, uint32_t *max, uint32_t *armable) { (void)cap; (void)w; (void)r; (void)max; (void)armable; return 0; }
static int64_t chan_be_write(JaclChan *c, const uint8_t *p, uint32_t n) { (void)c; (void)p; (void)n; return CHAN_BE_FAILED; }
static int64_t chan_be_read(JaclChan *c) { (void)c; return CHAN_BE_FAILED; }
static JaclVal chan_value(JaclChan *c) { (void)c; return chan_err("values: unavailable"); }
static void    chan_be_close(void *h, uint32_t end) { (void)h; (void)end; }
static int     chan_be_cause(void *h, uint32_t end) { (void)h; (void)end; return -1; }
/* Without vats there are no stages: output is the host's, `[stdin]` etc. are nil, `[args]` empty,
 * and `!cmd` runs through the `exec` capability (pipe_unir.c). */
JaclVal jacl_stage_ends[3] = {JACL_NIL, JACL_NIL, JACL_NIL};
void jacl_out(const char *b, long n) { write(1, b, n); }
JaclVal jacl_stage_finish(JaclVal result) { return result; }
JaclVal jacl_stdin(void) { return JACL_NIL; }
JaclVal jacl_stdout(void) { return JACL_NIL; }
JaclVal jacl_stderr(void) { return JACL_NIL; }
JaclVal jacl_args(void) { return jacl_vec_empty(); }
JaclVal jacl_emit(JaclVal v) { jacl_print(v); return JACL_NIL; }
JaclVal jacl_emit_as(JaclVal v, JaclVal s) { (void)v; (void)s; return chan_err("emit: a value of a schema goes only to a job's output"); }
#ifndef JACL_STAGING_GUEST
JaclVal jacl_service(JaclVal name) { (void)name; return chan_err("service: unavailable without vats"); }
JaclVal jacl_service_n(JaclVal name, JaclVal n) { (void)name; (void)n; return chan_err("service: unavailable without vats"); }
JaclVal jacl_service_call(JaclVal s, JaclVal r) {
  if (jaclrt_type_index(s) == 0x08) return jacl_closure_invoke(s, 1, &r);
  return chan_err("service-call: unavailable without vats");
}
JaclVal jacl_service_event(JaclVal s, JaclVal w) { (void)s; (void)w; return chan_err("service-event: unavailable without vats"); }
JaclVal jacl_service_send(JaclVal s, JaclVal m) {
  if (jaclrt_type_index(s) == 0x08) return jacl_closure_invoke(s, 1, &m);
  return chan_err("service-send: unavailable without vats");
}
JaclVal jacl_mux(JaclVal name) { (void)name; return chan_err("mux: unavailable without vats"); }
JaclVal jacl_mux_n(JaclVal name, JaclVal n) { (void)name; (void)n; return chan_err("mux: unavailable without vats"); }
JaclVal jacl_mux_opts(JaclVal name, JaclVal n, JaclVal o) { (void)name; (void)n; (void)o; return chan_err("mux: unavailable without vats"); }
JaclVal jacl_mux_stream(JaclVal m) { (void)m; return chan_err("mux-stream: unavailable without vats"); }
JaclVal jacl_mux_stream_p(JaclVal m, JaclVal p) { (void)m; (void)p; return chan_err("mux-stream: unavailable without vats"); }
JaclVal jacl_mux_accept(JaclVal m, JaclVal w) { (void)m; (void)w; return chan_err("mux-accept: unavailable without vats"); }
JaclVal jacl_mux_send(JaclVal m, JaclVal s, JaclVal v) { (void)m; (void)s; (void)v; return chan_err("mux-send: unavailable without vats"); }
JaclVal jacl_mux_send_entry(JaclVal m, JaclVal s, JaclVal e, JaclVal v) { (void)m; (void)s; (void)e; (void)v; return chan_err("mux-send: unavailable without vats"); }
JaclVal jacl_mux_recv(JaclVal m, JaclVal s, JaclVal w) { (void)m; (void)s; (void)w; return chan_err("mux-recv: unavailable without vats"); }
JaclVal jacl_mux_finish(JaclVal m, JaclVal s) { (void)m; (void)s; return chan_err("mux-finish: unavailable without vats"); }
JaclVal jacl_mux_reset(JaclVal m, JaclVal s) { (void)m; (void)s; return chan_err("mux-reset: unavailable without vats"); }
JaclVal jacl_mux_reset_c(JaclVal m, JaclVal s, JaclVal c) { (void)m; (void)s; (void)c; return chan_err("mux-reset: unavailable without vats"); }
JaclVal jacl_mux_close(JaclVal m) { (void)m; return chan_err("mux-close: unavailable without vats"); }
JaclVal jacl_stream_fs(JaclVal name) { (void)name; return chan_err("stream-fs: unavailable without vats"); }
JaclVal jacl_stream_fs_n(JaclVal name, JaclVal n) { (void)name; (void)n; return chan_err("stream-fs: unavailable without vats"); }
JaclVal jacl_stream_fs_opts(JaclVal name, JaclVal n, JaclVal o) { (void)name; (void)n; (void)o; return chan_err("stream-fs: unavailable without vats"); }
JaclVal jacl_stream_fs_call(JaclVal s, JaclVal op) { (void)s; (void)op; return chan_err("stream-fs-call: unavailable without vats"); }
JaclVal jacl_stream_fs_call_arg(JaclVal s, JaclVal op, JaclVal arg) { (void)s; (void)op; (void)arg; return chan_err("stream-fs-call: unavailable without vats"); }
JaclVal jacl_mount_stat_def(JaclVal p) { (void)p; return chan_err("mount-stat: unavailable without vats"); }
JaclVal jacl_mount_stat(JaclVal c, JaclVal p) { (void)c; (void)p; return chan_err("mount-stat: unavailable without vats"); }
JaclVal jacl_mount_list_root(void) { return chan_err("mount-list: unavailable without vats"); }
JaclVal jacl_mount_list_def(JaclVal p) { (void)p; return chan_err("mount-list: unavailable without vats"); }
JaclVal jacl_mount_list(JaclVal c, JaclVal p) { (void)c; (void)p; return chan_err("mount-list: unavailable without vats"); }
JaclVal jacl_mount_read_def(JaclVal p) { (void)p; return chan_err("mount-read: unavailable without vats"); }
JaclVal jacl_mount_read(JaclVal c, JaclVal p) { (void)c; (void)p; return chan_err("mount-read: unavailable without vats"); }
JaclVal jacl_conn_connect(JaclVal n, JaclVal s) { (void)n; (void)s; return chan_err("conn-connect: unavailable without vats"); }
JaclVal jacl_conn_connect_n(JaclVal n, JaclVal s, JaclVal nt) { (void)n; (void)s; (void)nt; return chan_err("conn-connect: unavailable without vats"); }
JaclVal jacl_conn_serve(JaclVal n, JaclVal s) { (void)n; (void)s; return chan_err("conn-serve: unavailable without vats"); }
JaclVal jacl_conn_serve_n(JaclVal n, JaclVal s, JaclVal nt) { (void)n; (void)s; (void)nt; return chan_err("conn-serve: unavailable without vats"); }
JaclVal jacl_conn_send(JaclVal c, JaclVal e, JaclVal f) { (void)c; (void)e; (void)f; return chan_err("conn-send: unavailable without vats"); }
JaclVal jacl_conn_recv(JaclVal c) { (void)c; return chan_err("conn-recv: unavailable without vats"); }
JaclVal jacl_conn_recv_w(JaclVal c, JaclVal w) { (void)c; (void)w; return chan_err("conn-recv: unavailable without vats"); }
JaclVal jacl_conn_close(JaclVal c) { (void)c; return chan_err("conn-close: unavailable without vats"); }
JaclVal jacl_rpc_connect(JaclVal n, JaclVal s) { (void)n; (void)s; return chan_err("rpc-connect: unavailable without vats"); }
JaclVal jacl_rpc_connect_n(JaclVal n, JaclVal s, JaclVal nt) { (void)n; (void)s; (void)nt; return chan_err("rpc-connect: unavailable without vats"); }
JaclVal jacl_rpc_serve(JaclVal n, JaclVal s) { (void)n; (void)s; return chan_err("rpc-serve: unavailable without vats"); }
JaclVal jacl_rpc_serve_n(JaclVal n, JaclVal s, JaclVal nt) { (void)n; (void)s; (void)nt; return chan_err("rpc-serve: unavailable without vats"); }
JaclVal jacl_rpc_send(JaclVal r, JaclVal e, JaclVal f) { (void)r; (void)e; (void)f; return chan_err("rpc-send: unavailable without vats"); }
JaclVal jacl_rpc_recv(JaclVal r) { (void)r; return chan_err("rpc-recv: unavailable without vats"); }
JaclVal jacl_rpc_recv_w(JaclVal r, JaclVal w) { (void)r; (void)w; return chan_err("rpc-recv: unavailable without vats"); }
JaclVal jacl_rpc_call(JaclVal r, JaclVal re, JaclVal rf, JaclVal pe) { (void)r; (void)re; (void)rf; (void)pe; return chan_err("rpc-call: unavailable without vats"); }
JaclVal jacl_rpc_call_w(JaclVal r, JaclVal re, JaclVal rf, JaclVal pe, JaclVal w) { (void)r; (void)re; (void)rf; (void)pe; (void)w; return chan_err("rpc-call: unavailable without vats"); }
JaclVal jacl_rpc_queued(JaclVal r) { (void)r; return chan_err("rpc-queued: unavailable without vats"); }
JaclVal jacl_rpc_close(JaclVal r) { (void)r; return chan_err("rpc-close: unavailable without vats"); }
JaclVal jacl_schema(JaclVal d) { (void)d; return chan_err("schema: unavailable without vats"); }
JaclVal jacl_home(JaclVal n, JaclVal x) { (void)n; (void)x; return chan_err("home: unavailable without vats"); }
JaclVal jacl_home_limits(JaclVal h) { (void)h; return chan_err("home-limits: unavailable without vats"); }
JaclVal jacl_home_put(JaclVal h, JaclVal b, JaclVal n) { (void)h; (void)b; (void)n; return chan_err("home-put: unavailable without vats"); }
JaclVal jacl_home_next(JaclVal h, JaclVal b) { (void)h; (void)b; return chan_err("home-next: unavailable without vats"); }
JaclVal jacl_home_ended(JaclVal h) { (void)h; return chan_err("home-ended: unavailable without vats"); }
JaclVal jacl_job_wait(JaclVal ns) { (void)ns; return chan_err("job-wait: unavailable without vats"); }
JaclVal jacl_region(JaclVal n, JaclVal x) { (void)n; (void)x; return chan_err("region: unavailable without vats"); }
JaclVal jacl_region_present(JaclVal r, JaclVal c, JaclVal h, JaclVal w, JaclVal y, JaclVal x) { (void)r; (void)c; (void)h; (void)w; (void)y; (void)x; return chan_err("region-present: unavailable without vats"); }
JaclVal jacl_region_next(JaclVal r, JaclVal b) { (void)r; (void)b; return chan_err("region-next: unavailable without vats"); }
JaclVal jacl_region_close(JaclVal r) { (void)r; return chan_err("region-close: unavailable without vats"); }
JaclVal jacl_service_schema(JaclVal s, JaclVal n) { (void)s; (void)n; return chan_err("service-schema: unavailable without vats"); }
JaclVal jacl_schema_info(JaclVal h) { (void)h; return chan_err("schema-info: unavailable without vats"); }
JaclVal jacl_transcript(JaclVal n, JaclVal t, JaclVal l) { (void)n; (void)t; (void)l; return chan_err("transcript: unavailable without vats"); }
JaclVal jacl_transcript_line(JaclVal t, JaclVal x) { (void)t; (void)x; return chan_err("transcript-line: unavailable without vats"); }
JaclVal jacl_transcript_line_full(JaclVal t, JaclVal x, JaclVal c, JaclVal st, JaclVal h) { (void)t; (void)x; (void)c; (void)st; (void)h; return chan_err("transcript-line-full: unavailable without vats"); }
JaclVal jacl_transcript_line_full_overlay(JaclVal t, JaclVal x, JaclVal c, JaclVal st, JaclVal h, JaclVal ov) { (void)t; (void)x; (void)c; (void)st; (void)h; (void)ov; return chan_err("transcript-line-full: unavailable without vats"); }
JaclVal jacl_transcript_overlay(JaclVal t, JaclVal b, JaclVal x, JaclVal fg, JaclVal bg, JaclVal st) { (void)t; (void)b; (void)x; (void)fg; (void)bg; (void)st; return chan_err("transcript-overlay: unavailable without vats"); }
JaclVal jacl_transcript_block(JaclVal t, JaclVal c, JaclVal j, JaclVal s) { (void)t; (void)c; (void)j; (void)s; return chan_err("transcript-block: unavailable without vats"); }
JaclVal jacl_transcript_output(JaclVal t, JaclVal c, JaclVal j) { (void)t; (void)c; (void)j; return chan_err("transcript-output: unavailable without vats"); }
JaclVal jacl_transcript_push(JaclVal t, JaclVal b, JaclVal v) { (void)t; (void)b; (void)v; return chan_err("transcript-push: unavailable without vats"); }
JaclVal jacl_transcript_write(JaclVal t, JaclVal b, JaclVal x) { (void)t; (void)b; (void)x; return chan_err("transcript-write: unavailable without vats"); }
JaclVal jacl_transcript_end(JaclVal t, JaclVal b) { (void)t; (void)b; return chan_err("transcript-end: unavailable without vats"); }
JaclVal jacl_transcript_flush(JaclVal t) { (void)t; return chan_err("transcript-flush: unavailable without vats"); }
JaclVal jacl_transcript_job(JaclVal t, JaclVal c, JaclVal j) { (void)t; (void)c; (void)j; return chan_err("transcript-job: unavailable without vats"); }
JaclVal jacl_transcript_job_end(JaclVal s, JaclVal c) { (void)s; (void)c; return chan_err("transcript-job-end: unavailable without vats"); }
JaclVal jacl_transcript_job_block(JaclVal s) { (void)s; return chan_err("transcript-job-block: unavailable without vats"); }
JaclVal jacl_transcript_pick(JaclVal t, JaclVal b, JaclVal v) { (void)t; (void)b; (void)v; return chan_err("transcript-pick: unavailable without vats"); }
JaclVal jacl_handler_open(JaclVal i, JaclVal a, JaclVal t, JaclVal f, JaclVal m) { (void)i; (void)a; (void)t; (void)f; (void)m; return chan_err("handler-open: unavailable without vats"); }
JaclVal jacl_legacy_job(JaclVal i, JaclVal a, JaclVal f, JaclVal m) { (void)i; (void)a; (void)f; (void)m; return chan_err("legacy-job: unavailable without vats"); }
JaclVal jacl_full_screen(JaclVal i, JaclVal a, JaclVal f, JaclVal m) { (void)i; (void)a; (void)f; (void)m; return chan_err("full-screen: unavailable without vats"); }
JaclVal jacl_dd_scope(void) { return chan_err("dd-scope: unavailable without unir"); }
JaclVal jacl_dd_close(JaclVal s) { (void)s; return chan_err("dd-close: unavailable without unir"); }
JaclVal jacl_dd_input(JaclVal s) { (void)s; return chan_err("dd-input: unavailable without unir"); }
JaclVal jacl_dd_input_schema(JaclVal s, JaclVal sc) { (void)s; (void)sc; return chan_err("dd-input: unavailable without unir"); }
JaclVal jacl_dd_input_summary(JaclVal s, JaclVal x) { (void)s; (void)x; return chan_err("dd-input-summary: unavailable without unir"); }
JaclVal jacl_dd_input_summary_ref(JaclVal s, JaclVal fs, JaclVal r) { (void)s; (void)fs; (void)r; return chan_err("dd-input-summary: unavailable without unir"); }
JaclVal jacl_dd_input_summary_pin(JaclVal s, JaclVal fs, JaclVal r, JaclVal p) { (void)s; (void)fs; (void)r; (void)p; return chan_err("dd-input-summary: unavailable without unir"); }
JaclVal jacl_dd_push(JaclVal s, JaclVal st, JaclVal r, JaclVal d) { (void)s; (void)st; (void)r; (void)d; return chan_err("dd-push: unavailable without unir"); }
JaclVal jacl_dd_arrange(JaclVal s, JaclVal st, JaclVal ko, JaclVal kl) { (void)s; (void)st; (void)ko; (void)kl; return chan_err("dd-arrange: unavailable without unir"); }
JaclVal jacl_dd_project(JaclVal s, JaclVal st, JaclVal sl) { (void)s; (void)st; (void)sl; return chan_err("dd-project: unavailable without unir"); }
JaclVal jacl_dd_project_schema(JaclVal s, JaclVal st, JaclVal sl, JaclVal sc) { (void)s; (void)st; (void)sl; (void)sc; return chan_err("dd-project: unavailable without unir"); }
JaclVal jacl_dd_distinct(JaclVal s, JaclVal st) { (void)s; (void)st; return chan_err("dd-distinct: unavailable without unir"); }
JaclVal jacl_dd_concat(JaclVal s, JaclVal a, JaclVal b) { (void)s; (void)a; (void)b; return chan_err("dd-concat: unavailable without unir"); }
JaclVal jacl_dd_join(JaclVal s, JaclVal a, JaclVal b, JaclVal sp) { (void)s; (void)a; (void)b; (void)sp; return chan_err("dd-join: unavailable without unir"); }
JaclVal jacl_dd_join_schema(JaclVal s, JaclVal a, JaclVal b, JaclVal sp, JaclVal sc) { (void)s; (void)a; (void)b; (void)sp; (void)sc; return chan_err("dd-join: unavailable without unir"); }
JaclVal jacl_dd_antijoin(JaclVal s, JaclVal l, JaclVal ko, JaclVal kl, JaclVal e) { (void)s; (void)l; (void)ko; (void)kl; (void)e; return chan_err("dd-antijoin: unavailable without unir"); }
JaclVal jacl_dd_iterate(JaclVal s, JaclVal sd, JaclVal e, JaclVal sp) { (void)s; (void)sd; (void)e; (void)sp; return chan_err("dd-iterate: unavailable without unir"); }
JaclVal jacl_dd_iterate_schema(JaclVal s, JaclVal sd, JaclVal e, JaclVal sp, JaclVal sc) { (void)s; (void)sd; (void)e; (void)sp; (void)sc; return chan_err("dd-iterate: unavailable without unir"); }
JaclVal jacl_dd_reduce(JaclVal s, JaclVal a, JaclVal m, JaclVal vo) { (void)s; (void)a; (void)m; (void)vo; return chan_err("dd-reduce: unavailable without unir"); }
JaclVal jacl_dd_reduce_schema(JaclVal s, JaclVal a, JaclVal m, JaclVal vo, JaclVal sc) { (void)s; (void)a; (void)m; (void)vo; (void)sc; return chan_err("dd-reduce: unavailable without unir"); }
JaclVal jacl_dd_sink_map(JaclVal s, JaclVal st) { (void)s; (void)st; return chan_err("dd-sink-map: unavailable without unir"); }
JaclVal jacl_dd_sink_pinmap(JaclVal s, JaclVal st) { (void)s; (void)st; return chan_err("dd-sink-pinmap: unavailable without unir"); }
JaclVal jacl_dd_sink_pinmap_opts(JaclVal s, JaclVal st, JaclVal o) { (void)s; (void)st; (void)o; return chan_err("dd-sink-pinmap: unavailable without unir"); }
JaclVal jacl_dd_sink_annotations(JaclVal s, JaclVal st) { (void)s; (void)st; return chan_err("dd-sink-annotations: unavailable without unir"); }
JaclVal jacl_dd_sink_forbid(JaclVal s, JaclVal st, JaclVal n) { (void)s; (void)st; (void)n; return chan_err("dd-sink-forbid: unavailable without unir"); }
JaclVal jacl_dd_step(JaclVal s, JaclVal e, JaclVal q) { (void)s; (void)e; (void)q; return chan_err("dd-step: unavailable without unir"); }
JaclVal jacl_dd_poll(JaclVal s, JaclVal st) { (void)s; (void)st; return chan_err("dd-poll: unavailable without unir"); }
JaclVal jacl_dd_cursor(JaclVal s, JaclVal a) { (void)s; (void)a; return chan_err("dd-cursor: unavailable without unir"); }
JaclVal jacl_dd_pinmap_row(JaclVal n, JaclVal src, JaclVal ctr) { (void)n; (void)src; (void)ctr; return chan_err("dd-pinmap-row: unavailable without unir"); }
JaclVal jacl_dd_row_view(JaclVal b, JaclVal sc) { (void)b; (void)sc; return chan_err("dd-row-view: unavailable without unir"); }
JaclVal jacl_dd_schema_fields(JaclVal sc) { (void)sc; return chan_err("dd-schema-fields: unavailable without unir"); }
JaclVal jacl_dd_composition(JaclVal n, JaclVal sp) { (void)n; (void)sp; return chan_err("composition: unavailable without unir"); }
JaclVal jacl_dd_logic(JaclVal n, JaclVal sp) { (void)n; (void)sp; return chan_err("logic: unavailable without unir"); }
JaclVal jacl_dd_query_at(JaclVal sn, JaclVal sp) { (void)sn; (void)sp; return chan_err("query-at: unavailable without unir"); }
JaclVal jacl_dd_why(JaclVal p, JaclVal r, JaclVal t) { (void)p; (void)r; (void)t; return chan_err("why: unavailable without unir"); }
JaclVal jacl_dd_what_if(JaclVal p, JaclVal d) { (void)p; (void)d; return chan_err("what-if: unavailable without unir"); }
JaclVal jacl_dd_what_if_rel(JaclVal p, JaclVal d, JaclVal r) { (void)p; (void)d; (void)r; return chan_err("what-if: unavailable without unir"); }
JaclVal jacl_dd_solve(JaclVal p) { (void)p; return chan_err("solve: unavailable without unir"); }
JaclVal jacl_dd_compile_node(JaclVal n, JaclVal sp) { (void)n; (void)sp; return chan_err("compile-dd-node: unavailable without unir"); }
#endif
JaclVal jacl_env_cur = JACL_NIL;
JaclVal jacl_env(void) {
  if (jaclrt_is_nil(jacl_env_cur)) jacl_env_cur = jacl_root_env();
  return jacl_env_cur;
}
static int64_t pipe_read(JaclChan *c, JaclVal *err) { (void)c; (void)err; return CHAN_BE_FAILED; }
static void    pipe_close(JaclChan *c) { (void)c; }
static int     stage_stdin_orphaned(JaclChan *c) { (void)c; return 0; }
void jacl_pipe_mark_roots(void) {}
JaclVal jacl_pipeline_stream(JaclVal stages) {
  if (jaclrt_as_i32(jacl_len(stages)) == 1) return jacl_exec_capture(jacl_vec_get_at(stages, jaclrt_i32(0)));
  return chan_err("pipeline: needs vats (a TEMEN runtime built with JACL_UNIR)");
}
JaclVal jacl_pipeline(JaclVal stages) { return jacl_pipeline_stream(stages); }
JaclVal jacl_pipeline_stream_in(JaclVal stages, JaclVal input) {
  (void)stages;
  if (jaclrt_is_error(input)) return input;
  return chan_err("pipeline: stdin piping needs vats (a TEMEN runtime built with JACL_UNIR)");
}
JaclVal jacl_pipeline_in(JaclVal stages, JaclVal input) { return jacl_pipeline_stream_in(stages, input); }
#endif
