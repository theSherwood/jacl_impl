/* sched.c — P3.4d persistent M:N scheduler (continuation style).
 *
 * One persistent pool of vCPU workers (real OS threads via thread.spawn) runs the whole
 * program. The program body itself is the root "job" (program-as-a-job); `spawn` creates more
 * jobs; `parallel`/`race` create a batch of jobs. Every job is a stackful fiber that runs to
 * completion across the workers. When a job must wait (`await` an unresolved job), it
 * **suspends back to the bare worker loop** — it does not busy-cycle and it is not nested on
 * another fiber — and is re-enqueued (and resumed by whatever worker grabs it — temen fiber
 * migration) once its target completes. So at any instant a job is either RUNNING on exactly
 * one worker or RUNNABLE-suspended (parked on a target / waiting in the ready queue); it is
 * **never a RUNNING fiber while it is logically blocked**.
 *
 * This is the keystone the earlier transient pool couldn't reach. Root-causing the transient
 * attempt (`spikes/temen_pool_gc/`) showed its corruption came from keeping the program on the
 * main thread as a *busy-cycling* fiber in the multi-worker quiesce set, with its roots on
 * main's bare stack. The continuation model dissolves all of that:
 *  - GC roots: all scheduler state lives in globals scanned by `jacl_sched_mark_roots` (the
 *    ready queue + each worker's current job); every program/task local lives on a job fiber
 *    that is always either RUNNING-and-will-suspend-at-its-next-safepoint or RUNNABLE-suspended
 *    (and temen `gc.roots` scans suspended fibers). No root ever lives only on a bare OS stack.
 *  - GC quiesce (P3.4c): a worker resuming a job brackets it with task_begin/end; a GC
 *    safepoint suspends the running fiber (value 0) and the worker re-resumes it after the
 *    collection. An `await` suspends with the target job pointer (non-zero), which the worker
 *    distinguishes from a GC suspend.
 *  - Result handoff: a job's completion (store result, mark DONE, wake waiters) runs under the
 *    one scheduler lock, so a waiter that observes DONE also observes the result.
 *
 * Relies only on temen primitives that already exist and are tested, including cross-vCPU fiber
 * migration (`temen/tests/fiber_migrate.rs`, `gc_roots.rs`).
 */
#include "jaclrt.h"
#include <string.h>

extern JaclVal jacl_ctx_cur;

#define JACL_ARGS_BLOB     ((const unsigned char *)(uintptr_t)(16384 + 128))
#define JACL_ARGS_BLOB_END ((const unsigned char *)(uintptr_t)(16384 + 16384))

/* Parses an arguments blob of the §3e shape — `{argc: u32, envc: u32}`, then argc strings and envc
 * `KEY=VALUE` strings, each NUL-terminated — within `len` bytes: `*argv` gets the strings as a
 * vector and `*env` the entries as a map, for each that is not NULL. */
void jacl_args_blob(const unsigned char *b, uint64_t len, JaclVal *argv, JaclVal *env) {
  if (argv) *argv = jacl_vec_empty();
  if (env) *env = jacl_map_empty();
  if (len < 8) return;
  uint32_t argc = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
  uint32_t envc = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
  const unsigned char *s = b + 8, *end = b + len;
  for (uint64_t i = 0; i < (uint64_t)argc + envc && s < end; i++) {
    const unsigned char *str = s;
    while (s < end && *s) s++;
    if (s >= end) break;              /* unterminated */
    uint32_t n = (uint32_t)(s - str);
    s++;
    if (i < argc) {
      if (argv) *argv = jacl_vec_push(*argv, jacl_str_new((const char *)str, n));
      continue;
    }
    uint32_t k = 0;
    while (k < n && str[k] != '=') k++;
    if (!env || k == n) continue;     /* not KEY=VALUE */
    *env = jacl_map_set(*env, jacl_str_new((const char *)str, k),
                        jacl_str_new((const char *)str + k + 1, n - k - 1));
  }
}

JaclVal jacl_root_env(void) {
  JACL_KEEP(keep, 1);
  jacl_args_blob(JACL_ARGS_BLOB, (uint64_t)(JACL_ARGS_BLOB_END - JACL_ARGS_BLOB), 0, &keep[0]);
  JACL_KEEP_RETURN(keep, keep[0]);
}

/* Inline program prologue/epilogue for non-concurrent programs (zero root fiber / cont.suspend,
 * jacl_impl#96). Mirrors jacl_sched_run_main's pipeline stage finish and uncaught error reporting.
 * Note: do NOT seed jacl_env_cur here — jacl_env() lazily checks jacl_stage() so pipeline stages
 * receive their spawner's with-env map rather than the root host environment. */
void jacl_main_begin(void) {
}

JaclVal jacl_main_finish(JaclVal result) {
  { extern JaclVal jacl_stage_finish(JaclVal); result = jacl_stage_finish(result); }
  if (jaclrt_is_error(result)) { extern JaclVal jacl_print(JaclVal); (void)jacl_print(result); }
  return result;
}

#ifdef JACL_SINGLE_THREADED
/* Single-threaded / browser wasm-tier scheduler (jacl_impl#96): zero atomics, zero futexes,
 * zero fibers, zero worker threads. Runs the program body directly on the main stack so
 * `temen_wasm_jit::analyze` admits the whole module (`mixed_ok == true`). */

static int32_t jacl_st_cancel_word;
#define JACL_BATCH_MAX 64
long jacl_batch_arg[JACL_BATCH_MAX];
long jacl_batch_result[JACL_BATCH_MAX];
long jacl_batch_n;

void jacl_sched_mark_roots(void) {
  { extern JaclVal jacl_ctx_cur; jacl_gc_mark(jacl_ctx_cur); }
  { extern JaclVal jacl_stage_ends[3]; for (int i = 0; i < 3; i++) jacl_gc_mark(jacl_stage_ends[i]); }
  jacl_pipe_mark_roots();
  { extern JaclVal jacl_env_cur; jacl_gc_mark(jacl_env_cur); }
  { extern JaclVal jacl_module_globals; jacl_gc_mark(jacl_module_globals); }
  { extern JaclVal jacl_vfs; jacl_gc_mark(jacl_vfs); }
  { extern JaclVal jacl_proc_sigs; jacl_gc_mark(jacl_proc_sigs); }
  jacl_trace_mark_roots();
}

JaclVal jacl_sched_run_main(JaclVal fnref) {
  long (*entry)(long) = (long (*)(long))(uintptr_t)(uint64_t)fnref;
  JaclVal result = (JaclVal)entry(0);
  { extern JaclVal jacl_stage_finish(JaclVal); result = jacl_stage_finish(result); }
  if (jaclrt_is_error(result)) { extern JaclVal jacl_print(JaclVal); (void)jacl_print(result); }
  return result;
}

JaclVal jacl_spawn(JaclVal closure) {
  JACL_KEEP(keep, 2);
  keep[0] = closure;
  long (*fn)(long) = (long (*)(long))(uintptr_t)(uint64_t)jacl_closure_fn(closure);
  JaclVal res = (JaclVal)fn((long)closure);
  keep[1] = res;
  JaclObj *j = (JaclObj *)jacl_alloc(JOBJ_NODE, (uint32_t)(2 * sizeof(int64_t)));
  int64_t *p = (int64_t *)jacl_obj_payload(j);
  p[0] = 1;
  p[1] = (int64_t)res;
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_STREAM, j));
}

JaclVal jacl_await(JaclVal future) {
  JaclObj *j = (JaclObj *)jaclrt_as_ptr(future);
  int64_t *p = (int64_t *)jacl_obj_payload(j);
  return (JaclVal)p[1];
}

int32_t *jacl_cancel_word(void) { return &jacl_st_cancel_word; }
int  jacl_ctl_pending(void) { return 0; }
void jacl_ctl_point(void) {}
int  jacl_task_is_ending(void) { return 0; }
void jacl_loop_point(void) {}
void jacl_repl_call_enter(void) {}
void jacl_repl_call_leave(void) {}
void jacl_task_set_budgets(int64_t fuel, int64_t mem, int64_t *prev_fuel, int64_t *prev_mem) {
  (void)fuel; (void)mem;
  if (prev_fuel) *prev_fuel = -1;
  if (prev_mem) *prev_mem = -1;
}
void jacl_task_set_repl_unit(int32_t unit, void (*on_cancel)(int32_t)) { (void)unit; (void)on_cancel; }
int  jacl_task_charge_mem(uint32_t bytes) { (void)bytes; return 1; }
void jacl_sched_try_oom_abort(void) {}
void jacl_task_end(JaclVal v) { (void)v; }
JaclVal jacl_cancel(JaclVal fut)  { (void)fut; return JACL_FALSE; }
JaclVal jacl_suspend(JaclVal fut) { (void)fut; return JACL_FALSE; }
JaclVal jacl_resume(JaclVal fut)  { (void)fut; return JACL_FALSE; }
JaclVal jacl_done(JaclVal fut)    { (void)fut; return JACL_TRUE; }

JaclVal jacl_parallel(JaclVal closures) {
  JACL_KEEP(keep, 3);
  keep[0] = closures;
  keep[1] = jacl_vec_empty();
  uint32_t n = jacl_vec_count(closures);
  for (uint32_t i = 0; i < n; i++) {
    JaclVal c = jacl_vec_get(keep[0], i);
    keep[2] = c;
    long (*fn)(long) = (long (*)(long))(uintptr_t)(uint64_t)jacl_closure_fn(c);
    JaclVal r = (JaclVal)fn((long)c);
    keep[1] = jacl_vec_push(keep[1], r);
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}

JaclVal jacl_race(JaclVal closures) {
  uint32_t n = jacl_vec_count(closures);
  if (n == 0) return JACL_NIL;
  JaclVal c = jacl_vec_get(closures, 0);
  long (*fn)(long) = (long (*)(long))(uintptr_t)(uint64_t)jacl_closure_fn(c);
  return (JaclVal)fn((long)c);
}

void jacl_sched_run_batch(JaclTaskFn *fn, long *arg, long *result, long n, int nworkers) {
  (void)nworkers;
  for (long i = 0; i < n; i++) result[i] = fn[i](arg[i]);
}

#else /* Multi-worker / fiber scheduler */

int  __vm_thread_spawn(long (*fn)(long), void *stack, long arg);
/* temen#2667: *status 0, or -EBADF for a spent handle. The status is stored unconditionally. */
long __vm_thread_join(int h, long *status);
long __vm_fiber_new(long (*f)(long), void *stack);
long __vm_fiber_resume(long k, long arg, int *done);   /* *done = cont.resume status (see JACL_FIBER_*) */
long __vm_fiber_suspend(long value);

/* temen `cont.resume` status delivered through `__vm_fiber_resume`'s `*done` (temen-interp FIBER_*).
 * A fiber that blocks on a `memory.wait` (jacl's `sleep`) parks the FIBER, not the vCPU: the
 * resume reports JACL_FIBER_PARKED and the resumer must re-poll (temen >= vm#442, §3.6 5a). Older
 * temen only ever wrote 0/1, so the historical `if (done)` test conflated a park with a return. */
#define JACL_FIBER_SUSPENDED 0   /* voluntary suspend (GC safepoint = value 0, await = target ptr) */
#define JACL_FIBER_RETURNED  1   /* the fiber ran to completion; the value is its result */
#define JACL_FIBER_PARKED    3   /* blocked on a VM wait (timeout/notify) — re-poll to make progress */
long __vm_atomic_add(void *p, long v);
int  __vm_atomic_add32(void *p, int v);
int  __vm_atomic_load32(void *p);
void __vm_atomic_store32(void *p, int v);
int  __vm_atomic_cas32(void *p, int expected, int desired);
int  __vm_wait32(void *p, int expected, long timeout_ns);
int  __vm_notify(void *p, int count);
long __vm_vcpu_tls_get(void);
void __vm_vcpu_tls_set(long v);

#define JACL_SCHED_MAX_WORKERS 16
#define JACL_SCHED_STACK       (1u << 16)
/* Pool size. The DEFAULT is 1 — a single cooperative worker (main) — because that is the
 * only configuration correct on BOTH temen backends, and the reference interpreter (the
 * parity oracle) is one of them:
 *
 *   - The temen interpreter multiplexes every `thread.spawn`ed vCPU cooperatively onto one
 *     OS thread (it is `#![forbid(unsafe_code)]`, no native stack switching). With >1
 *     worker, jobs are pinned round-robin to per-worker queues that only their owner drains
 *     (next_owner / rq_pop), and the cross-vCPU park/wake handshake livelocks under that
 *     cooperative driver — every spawn/await/parallel/race program hangs.
 *   - With a single worker, all jobs land on worker 0's queue and main's worker_loop drains
 *     them inline: `await` suspends the fiber back to the loop (jacl_await), the loop runs
 *     the awaited job to completion, then re-enqueues and resumes the waiter with the
 *     result. No cross-vCPU wakeup is ever needed, so it makes progress under the
 *     interpreter AND produces identical output under the JIT — exactly what the
 *     interp==jit differential oracle requires.
 *
 * The multi-worker real-parallelism pool below is opt-in, and chosen **per run** by the host
 * (jacl #152): the `JACL_WORKERS=N` entry of the §3e environment (see jacl_env_workers). A
 * host that runs each vCPU on its own OS thread or Web Worker (temen's JIT, the browser's
 * parallel Worker driver) passes N; a cooperative one passes nothing and gets 1. So one card
 * serves both, and the livelocking combination is reached only by a host asking for it.
 * -DJACL_POOL_WORKERS=N changes the default for a run whose environment names no count.
 * Cooperative mode gives up parallelism (a performance property), not correctness. */
#ifndef JACL_POOL_WORKERS
#define JACL_POOL_WORKERS      1            /* main = worker 0; cooperative single-thread default */
#endif
static int jacl_pool_workers = JACL_POOL_WORKERS;   /* this run's pool size, set by sched_init */
/* Fallback tick ONLY when foreign/C-ABI blocking code transiently returns JACL_FIBER_PARKED
 * into jacl_blocked_head; scheduler-owned waits (jacl_wait_head, #270 slice 2) never tick. */
#define JACL_WAIT_NS           1000000L
#define JACL_SCHED_PRIME       ((long)-1)   /* fiber-entry prime suspend value (see worker_loop) */
#define JACL_SCHED_CTL         ((long)-2)   /* job-control point suspend value (jacl_ctl_point) */
#define JACL_SCHED_WAIT        ((long)-3)   /* scheduler-owned wait suspend value (#270 slice 2) */
#define JACL_LOOP_SLICE        (1 << 14)    /* loop headers a shell line runs between yields (jacl_loop_point) */

/* Wait flags in jp(j)[25] while job j is registered on jacl_wait_head (#270 slice 2). */
enum {
  JACL_WAIT_TIMER  = 1,   /* wake when wait_deadline_ns expires (returns 2) */
  JACL_WAIT_EVENT  = 2,   /* wake when jacl_unir_events != wait_seen, or cancel/suspend (returns 0) */
  JACL_WAIT_CANCEL = 4,   /* wake on cancel (returns 0) */
  JACL_WAIT_WORD   = 8,   /* wake when *(int32_t *)wait_word != wait_seen (returns 0) */
  JACL_WAIT_ABS    = 16,  /* wait_deadline_ns is absolute jacl_clock_now_ns(), else relative rem ns */
};

/* clockcap.c: monotonic host time in ns when "clock" cap is granted, else -1 (#270 Option A). */
static int64_t jacl_clock_now_ns(void);

static int jacl_sched_self(void) {
  int w = (int)__vm_vcpu_tls_get();
  return (w < 0 || w >= JACL_SCHED_MAX_WORKERS) ? 0 : w;
}

/* legacy transient-batch globals (defined at the bottom; forward-declared for the root scan). */
#define JACL_BATCH_MAX 64
extern long jacl_batch_arg[JACL_BATCH_MAX];
extern long jacl_batch_result[JACL_BATCH_MAX];
extern long jacl_batch_n;

/* ---- fiber data-stack pool (jacl_impl#347: lazy guarded __vm_map_any slots + static fallback) ----
 * Dynamic task stacks are 256 KiB + 64 KiB PROT_NONE top guard (Rust C-ABI calls such as
 * unir_sync_step + unir-fs exceed 64 KiB on the upward-growing data stack); the static fallback
 * stays 64 KiB to keep .bss small when dynamic mapping is disabled. */
#define JACL_TASK_STACKS             64
#define JACL_TASK_STATIC_STACKS      4
#define JACL_TASK_STATIC_STACK_BYTES (1u << 16)
#define JACL_TASK_DYN_STACK_BYTES    (256u << 10)
static char  jacl_task_stack_static[JACL_TASK_STATIC_STACKS][JACL_TASK_STATIC_STACK_BYTES] __attribute__((aligned(16)));
static void *jacl_task_stack_ptr[JACL_TASK_STACKS];
static int   jacl_task_stack_free[JACL_TASK_STACKS];
static int   jacl_task_stack_nfree = -1;   /* -1 = uninitialized */

/* ---- the one scheduler lock (futex mutex) ----
 * Guards the ready queue, every job state transition, and the stack-pool free list. Held only
 * for short non-allocating critical sections — never across a fiber resume or a GC safepoint —
 * so it cannot deadlock a collection. Acquisition is GC-cooperative, respecting the quiesce
 * contract for each context: a FIBER caller suspends (jacl_gc_safepoint — the fiber switch
 * spills its registers and parks it in the scanned table), a BARE worker parks its vCPU.
 * Parking a vCPU while its fiber is RUNNING would make the collector's gc.roots refuse
 * (FiberFault: running fiber on another vCPU), so park_if_requested no-ops in-task. A waiter
 * waits until sunlock wakes it: the holder never waits or parks for a collection meanwhile. */
static int32_t jacl_sched_lock;
/* A test's spin inside every hold of the lock, that many turns (`JACL_SCHED_HOLD`), so that the
 * waits behind a holder a race needs come at once
 * (codegen.rs::a_fiber_waiting_on_the_scheduler_lock_strands_no_worker). 0 in every other build. */
#ifndef JACL_SCHED_HOLD
#define JACL_SCHED_HOLD 0
#endif
static void slock(void) {
  while (__vm_atomic_cas32(&jacl_sched_lock, 0, 1) != 0) {
    jacl_gc_safepoint();                 /* fiber context: suspend for the collection */
    jacl_gc_worker_park_if_requested();  /* bare context: park the vCPU (no-op in-task) */
    __vm_wait32(&jacl_sched_lock, 1, -1);
  }
#if JACL_SCHED_HOLD
  for (volatile long i = 0; i < JACL_SCHED_HOLD; i++) {}
#endif
}
/* Wakes every waiter, not one. A fiber that waits for the lock parks in temen and runs only when
 * its own worker re-polls it (repoll_blocked), and that worker may itself be waiting here, to file
 * the fiber as blocked: one wake that went to the fiber left the lock free and the rest asleep
 * (jacl_impl#299). The waiters are the workers and their blocked fibers, a handful, and each holds
 * the lock briefly, so waking them all costs little. */
static void sunlock(void) { __vm_atomic_store32(&jacl_sched_lock, 0); __vm_notify(&jacl_sched_lock, 1 << 30); }

static JaclRootFrame *jacl_task_roots[JACL_TASK_STACKS];
static JaclRootFrame *jacl_batch_roots[JACL_SCHED_MAX_WORKERS];

static long find_task_stack_idx(void *stk) {
  if (!stk) return -1;
  for (int i = 0; i < JACL_TASK_STACKS; i++) {
    if (jacl_task_stack_ptr[i] == stk) return i;
  }
  return -1;
}

/* stack pool (called under slock) */
static void *grab_task_stack(void) {
  if (jacl_task_stack_nfree < 0) {
    int cap = jacl_dyn_enabled ? JACL_TASK_STACKS : JACL_TASK_STATIC_STACKS;
    /* Push in reverse so low indices (0, 1, ...) are popped first. */
    for (int i = 0; i < cap; i++) jacl_task_stack_free[i] = cap - 1 - i;
    jacl_task_stack_nfree = cap;
  }
  if (jacl_task_stack_nfree == 0) return 0;
  int idx = jacl_task_stack_free[--jacl_task_stack_nfree];
  if (!jacl_task_stack_ptr[idx]) {
    void *p = jacl_dyn_alloc_stack(JACL_TASK_DYN_STACK_BYTES);
    if (!p) {
      if (idx >= JACL_TASK_STATIC_STACKS) {
        jacl_task_stack_free[jacl_task_stack_nfree++] = idx;
        return 0;
      }
      p = jacl_task_stack_static[idx];
    }
    jacl_task_stack_ptr[idx] = p;
  }
  jacl_task_roots[idx] = 0;
  return jacl_task_stack_ptr[idx];
}
static void release_task_stack(void *stk) {
  long idx = find_task_stack_idx(stk);
  if (idx >= 0 && idx < JACL_TASK_STACKS) {
    jacl_task_roots[idx] = 0;
    jacl_task_stack_free[jacl_task_stack_nfree++] = (int)idx;
  }
}

/* Walk every active/suspended task fiber's in-window shadow-root chain (replaces conservative
 * 64 KiB task-stack scanning, jacl_impl#304). Runs under STW. */
static void mark_task_stacks(void) {
  for (int s = 0; s < JACL_TASK_STACKS; s++) {
    if (jacl_task_roots[s]) jacl_gc_mark_root_chain(jacl_task_roots[s]);
  }
  for (int w = 0; w < JACL_SCHED_MAX_WORKERS; w++) {
    if (jacl_batch_roots[w]) jacl_gc_mark_root_chain(jacl_batch_roots[w]);
  }
}

/* ---- jobs ----
 * A job is a JOBJ_NODE (traced). Payload (int32_t *p):
 *   p[0]  state (NEW/DONE)            p[1]  is_root
 *   i64@(p+2)  fn (fiber funcref)     i64@(p+4)  prime (closure for blocks; 0 for root)
 *   i64@(p+6)  fiber handle (0=unstarted)   i64@(p+8)  result
 *   i64@(p+10) resume_arg (await result, set when woken)
 *   i64@(p+12) next_waiter (job link) i64@(p+14) waiters_head (jobs parked on this)
 *   i64@(p+16) stack ptr
 *   p[21] 1 once the job is cancelled: what a wait that a cancel ends waits on (jacl_cancel_word)
 *   p[24] job control (JACL_CTL_CANCEL / JACL_CTL_SUSPEND requested; JOB_HELD while on the suspended list)
 *   p[25] wait_flags (JACL_WAIT_* bitmask while on jacl_wait_head; 0 otherwise, #270 slice 2)
 *   i64@(p+26) the job this one is parked on in an await (0 otherwise)
 *   i64@(p+28) with JOB_ENDS set, the value a cancelled job ends with (jacl_task_end)
 *   i64@(p+30) fuel_left: per-task REPL loop/call budget (-1 = unlimited; #216)
 *   p[32]      call_depth: REPL proc/closure call nesting depth (#217)
 *   p[33]      repl_unit: active 1-based repl_units slot for cancel cleanup
 *   i64@(p+34) mem_left: per-task allocation byte budget (-1 = unlimited; #217)
 *   p[36]      wait_seen: observed jacl_unir_events or *wait_word value (#270 slice 2)
 *   p[37]      reserved
 *   i64@(p+38) wait_deadline_ns: absolute host ns (JACL_WAIT_ABS) or relative rem ns (-1 = none)
 *   i64@(p+40) wait_word: int32_t * for JACL_WAIT_WORD (0 otherwise)
 *   i64@(p+42) reserved
 * Conservative tracing keeps prime/closure, result, resume_arg, and the waiter chain alive;
 * fn/fiber/stack/wait_word/deadlines are out-of-heap small/addresses and are ignored. */
enum { JACL_JOB_NEW = 0, JACL_JOB_DONE = 2 };
#define JOB_PAYLOAD 176    /* p[18]=in_rq, p[19]=resuming, p[20]=owner worker; i64@22=ctx snapshot */
#define JACL_REPL_MAX_DEPTH 256
enum { JOB_HELD = 4, JOB_ENDS = 8, JOB_CLEANUP = 16 };   /* p[24] also holds JACL_CTL_CANCEL / JACL_CTL_SUSPEND (jaclrt.h) */
static inline int32_t *jp(JaclObj *j)              { return (int32_t *)jacl_obj_payload(j); }
static inline long  job_get(JaclObj *j, int i)     { return *(int64_t *)(jp(j) + i); }
static inline void  job_set(JaclObj *j, int i, long v) { *(int64_t *)(jp(j) + i) = v; }

static JaclObj *make_job(long fn, long prime, int is_root, int owner) {
  JACL_ROOTS_1(prime);
  JaclObj *j = (JaclObj *)jacl_alloc(JOBJ_NODE, JOB_PAYLOAD);
  int32_t *p = jp(j);
  p[0] = JACL_JOB_NEW; p[1] = is_root;
  job_set(j, 2, fn); job_set(j, 4, prime);
  job_set(j, 6, 0); job_set(j, 8, 0); job_set(j, 10, 0);
  job_set(j, 12, 0); job_set(j, 14, 0); job_set(j, 16, 0);
  p[18] = 0; p[19] = 0; p[20] = owner; p[21] = 0;
  job_set(j, 22, (long)jacl_ctx_cur);   /* snapshot the spawner's $ctx (nil for the root) */
  p[24] = 0; p[25] = 0; job_set(j, 26, 0); job_set(j, 28, 0);
  job_set(j, 30, -1); p[32] = 0; p[33] = 0; job_set(j, 34, -1);
  p[36] = 0; p[37] = 0; job_set(j, 38, -1); job_set(j, 40, 0); job_set(j, 42, 0);
  JACL_ROOTS_END();
  return j;
}

/* ---- per-worker ready queues + pool state (all under slock unless noted) ----
 * Each job is PINNED to an owner worker (round-robin at creation) and runs only on that worker
 * — no fiber ever migrates between vCPUs, so temen's cross-vCPU claim is never contended. */
#define JACL_RQ_CAP 1024
static JaclObj *jacl_rq[JACL_SCHED_MAX_WORKERS][JACL_RQ_CAP];
static int32_t  jacl_rq_head[JACL_SCHED_MAX_WORKERS], jacl_rq_count[JACL_SCHED_MAX_WORKERS];
static JaclObj *jacl_running_job[JACL_SCHED_MAX_WORKERS];  /* each worker's in-flight job (rooted) */
static uint32_t jacl_loop_count[JACL_SCHED_MAX_WORKERS];   /* loop headers since its last yield (#218) */
static int32_t  jacl_pool_event;     /* bumped+notified on enqueue/shutdown (wakeups) */
static int32_t  jacl_pool_shutdown;
static int32_t  jacl_pool_started;
static int32_t  jacl_owner_rr;       /* round-robin owner assignment */
static int      jacl_pool_handles[JACL_SCHED_MAX_WORKERS];
/* Lazy per-worker vCPU / batch data stacks (jacl_impl#347): slots 0..15 serve pool & batch vCPUs,
 * slots 16..31 serve batch worker fibers. Each 64 KiB slot is mapped on first use via __vm_map_any;
 * falls back to a tiny 2-slot static array when dynamic mapping is unavailable. */
#define JACL_VCPU_SLOTS        (2 * JACL_SCHED_MAX_WORKERS)
#define JACL_VCPU_STATIC_SLOTS 2
static char  jacl_vcpu_stack_static[JACL_VCPU_STATIC_SLOTS][JACL_SCHED_STACK] __attribute__((aligned(16)));
static void *jacl_vcpu_stack_ptr[JACL_VCPU_SLOTS];
static void *get_vcpu_stack(int slot) {
  if (slot < 0 || slot >= JACL_VCPU_SLOTS) return 0;
  if (!jacl_vcpu_stack_ptr[slot]) {
    void *p = jacl_dyn_alloc_stack(JACL_SCHED_STACK);
    if (!p && slot < JACL_VCPU_STATIC_SLOTS) p = jacl_vcpu_stack_static[slot];
    jacl_vcpu_stack_ptr[slot] = p;
  }
  return jacl_vcpu_stack_ptr[slot];
}
static int      jacl_pool_nthreads;
static JaclObj *jacl_root_job;
/* Per-worker list of VM-wait-parked fibers (fallback ONLY if foreign/C-ABI blocking code
 * returns JACL_FIBER_PARKED); scheduler-owned waits live on jacl_wait_head below (#270 slice 2). */
static JaclObj *jacl_blocked_head[JACL_SCHED_MAX_WORKERS];
/* Scheduler-owned wait list (protected by slock, linked through p[12]): fibers suspended via
 * JACL_SCHED_WAIT waiting on a deadline, the vat's notification / events, cancel, or a lock word. */
static JaclObj *jacl_wait_head;
/* Suspended jobs (JOB_HELD), linked through p[12] like the blocked list; `resume` re-queues one.
 * Pre-allocated terminal error values (rooted so OOM/fuel/depth aborts never allocate). */
static JaclObj *jacl_suspended_head;
static JaclVal  jacl_cancelled_err = JACL_NIL;
static JaclVal  jacl_fuel_err      = JACL_NIL;
static JaclVal  jacl_depth_err     = JACL_NIL;
static JaclVal  jacl_oom_err       = JACL_NIL;
static void   (*jacl_repl_unit_release_cb)(int32_t) = 0;

/* Jobs are ordinary GC objects — no global registry, no cap, no leak. Root coverage, per the
 * Ask 3 contract (docs/TEMEN_PHASE3_ASKS.md; temen >= vm#217):
 *   - WINDOW (jacl_sched_mark_roots): ready queues + jacl_running_job + the root job. A job
 *     parked on a target is reachable from the target's traced waiter chain.
 *   - NATIVE side (temen gc.roots): parked fibers' control stacks (the fiber switch spills all
 *     callee-saved registers) and, via #217's flush trampoline, the collector's own
 *     call-surviving register roots — so scalar locals (a `def`d future handle) are covered.
 *   - GUEST-MEMORY side (ours to report): address-taken locals (parallel's futs[]) live on the
 *     fiber DATA stacks (jacl_task_stack) — plain guest memory gc.roots never sees — so
 *     mark_task_stacks conservatively scans the in-use stacks each collection.
 * A completed, unreferenced job is simply collected (mt::job_gc proves the reclamation bound
 * and held-future re-await). The vCPU-top contract: a bare worker top holds no root that isn't
 * mirrored in the window before it can park (worker_loop mirrors its `job` into
 * jacl_running_job before any park point). */

static void rq_push(JaclObj *j) {            /* under slock — to the job's OWNER queue */
  int o = jp(j)[20];
  if (jp(j)[18]) return;                      /* already queued — never enqueue a job twice */
  if (jacl_rq_count[o] < JACL_RQ_CAP) {
    jacl_rq[o][(jacl_rq_head[o] + jacl_rq_count[o]) % JACL_RQ_CAP] = j;
    jacl_rq_count[o]++; jp(j)[18] = 1;
  }
}
static JaclObj *rq_pop(int self) {           /* under slock — from THIS worker's queue */
  if (jacl_rq_count[self] == 0) return 0;
  JaclObj *j = jacl_rq[self][jacl_rq_head[self]];
  jacl_rq_head[self] = (jacl_rq_head[self] + 1) % JACL_RQ_CAP; jacl_rq_count[self]--;
  jp(j)[18] = 0;
  return j;
}
/* io.c: rings the host's stdin bell, so a `read-line` waiting on it looks again. */
static void stdin_bell_ring(void);
#ifdef JACL_UNIR
/* chan_unir.c: the vat's notification, which the scheduler owns as sole waiter (#219, #270). */
static int32_t jacl_unir_events;
static void vat_wake(void);
static void vat_events(void);
static void vat_stir_locked(void);
static int  vat_wait_idle_ex(long ns);
static int  vat_has_note(void);
#endif
/* Wakes the workers idle on jacl_pool_event. A worker reads the event before it looks for work
 * (worker_loop), so a wake that comes after it looked ends its wait. */
static void pool_nudge(void) {
  __vm_atomic_add32(&jacl_pool_event, 1);
  __vm_notify(&jacl_pool_event, jacl_pool_workers);
}
/* Wakes every idle worker: new work, shutdown, a collection, or a fiber to re-poll. */
static void pool_wake(void) {
  pool_nudge();
#ifdef JACL_UNIR
  vat_wake();   /* a worker may be waiting on the vat's notification instead */
#endif
}

/* Move every job waiting on JACL_WAIT_EVENT onto its owner's ready queue (under slock). */
static int sched_wake_events_locked(void) {
  int woke = 0;
  JaclObj **at = &jacl_wait_head;
  while (*at) {
    JaclObj *j = *at;
    if (jp(j)[25] & JACL_WAIT_EVENT) {
      *at = (JaclObj *)job_get(j, 12);
      job_set(j, 12, 0);
      jp(j)[25] = 0;
      job_set(j, 10, 0);
      __vm_atomic_store32(&jp(j)[24], __vm_atomic_load32(&jp(j)[24]) | JOB_CLEANUP);
      rq_push(j);
      woke = 1;
    } else {
      at = (JaclObj **)(jp(j) + 12);
    }
  }
  return woke;
}

static void jacl_sched_wake_events(void) {
  slock();
  (void)sched_wake_events_locked();
  sunlock();
}

/* Wakes 1 (all == 0) or all (all != 0) fibers waiting on `*word`, plus any bare __vm_wait32. */
static void jacl_sched_wake_word(int32_t *word, int all) {
  int woke = 0;
  slock();
  JaclObj **at = &jacl_wait_head;
  while (*at) {
    JaclObj *j = *at;
    if ((jp(j)[25] & JACL_WAIT_WORD) && job_get(j, 40) == (long)(uintptr_t)word) {
      *at = (JaclObj *)job_get(j, 12);
      job_set(j, 12, 0);
      jp(j)[25] = 0;
      job_set(j, 40, 0);
      job_set(j, 10, 0);
      rq_push(j);
      woke = 1;
      if (!all) break;
    } else {
      at = (JaclObj **)(jp(j) + 12);
    }
  }
  sunlock();
  if (woke) pool_wake();
  (void)__vm_notify(word, all ? (1 << 30) : 1);
}

/* Advances timers on jacl_wait_head (under slock):
 *  - JACL_WAIT_ABS timers (clock cap granted) compare against exact jacl_clock_now_ns().
 *  - Relative timers (!JACL_WAIT_ABS, Option A fallback when clock is ungranted) belong to
 *    their owner worker `self` and deduct `elapsed_ns` when `self`'s timed idle_wait expired.
 * Expired jobs are unlinked and pushed to their ready queue with resume_arg = 2 (timed out).
 * Writes the earliest remaining ns for `self` into `*out_min_ns` (-1 if none), and returns 1
 * if any job was woken. */
static int sched_poll_timers_locked(int self, long elapsed_ns, long *out_min_ns) {
  int woke = 0;
  long min_ns = -1;
  int64_t now = -2;   /* lazily probed only if an absolute timer is present */
  JaclObj **at = &jacl_wait_head;
  while (*at) {
    JaclObj *j = *at;
    int wf = jp(j)[25];
    if (!(wf & JACL_WAIT_TIMER)) {
      at = (JaclObj **)(jp(j) + 12);
      continue;
    }
    int64_t rem = -1;
    if (wf & JACL_WAIT_ABS) {
      if (now == -2) now = jacl_clock_now_ns();
      rem = now >= 0 ? job_get(j, 38) - now : 0;
    } else if (jp(j)[20] == self) {
      rem = job_get(j, 38);
      if (elapsed_ns > 0) {
        rem = rem > elapsed_ns ? rem - elapsed_ns : 0;
        job_set(j, 38, rem);
      }
    } else {
      /* Relative timer owned by another worker: leave for its owner to advance. */
      at = (JaclObj **)(jp(j) + 12);
      continue;
    }
    if (rem <= 0) {
      *at = (JaclObj *)job_get(j, 12);
      job_set(j, 12, 0);
      jp(j)[25] = 0;
      job_set(j, 38, -1);
      job_set(j, 10, 2);   /* timed out */
      if (wf & JACL_WAIT_EVENT)
        __vm_atomic_store32(&jp(j)[24], __vm_atomic_load32(&jp(j)[24]) | JOB_CLEANUP);
      rq_push(j);
      woke = 1;
    } else {
      if (min_ns < 0 || rem < min_ns) min_ns = (long)rem;
      at = (JaclObj **)(jp(j) + 12);
    }
  }
  if (out_min_ns) *out_min_ns = min_ns;
  return woke;
}

/* Complete a job (under slock): publish result, mark DONE, move its waiters to the ready
 * queue (each gets the result as its resume arg). The lock orders the result write before any
 * waiter observes DONE. The root job's completion triggers shutdown. */
static void complete_job(JaclObj *j, long v) {
  job_set(j, 8, v);
  __vm_atomic_store32(&jp(j)[0], JACL_JOB_DONE);
  JaclObj *w = (JaclObj *)job_get(j, 14);
  job_set(j, 14, 0);
  while (w) {
    JaclObj *next = (JaclObj *)job_get(w, 12);
    job_set(w, 12, 0);
    job_set(w, 26, 0);          /* no longer parked on `j` */
    job_set(w, 10, v);          /* resume_arg = result */
    rq_push(w);
    w = next;
  }
  if (jp(j)[1]) __vm_atomic_store32(&jacl_pool_shutdown, 1);   /* root done → shut the pool */
#ifdef JACL_UNIR
  vat_stir_locked();  /* wake event-waiters under slock; caller calls pool_wake() after sunlock */
#endif
}

/* ---- job control (docs/UNIR_PIPELINES.md, "Background and job control") ----
 * `cancel`, `suspend` and `resume` act on a Future's job cooperatively. A request sets a flag
 * (p[24]); the scheduler acts on it wherever the job is not running — queued, parked on an
 * await, or suspended — and a running job acts on it at its next job-control point
 * (jacl_ctl_point: await, sleep, a pipeline's reads; jacl_loop_point: in a shell line's code, a
 * loop's header once a slice, #218), where its fiber holds nothing another job needs. A cancelled
 * job's fiber is never resumed again: the job completes with the `cancelled` error. A suspended
 * job waits on the suspended list for `resume`. */

static void list_unlink(JaclObj **head, JaclObj *j) {   /* under slock; links through p[12] */
  for (JaclObj **at = head; *at; at = (JaclObj **)(jp(*at) + 12))
    if (*at == j) { *at = (JaclObj *)job_get(j, 12); job_set(j, 12, 0); return; }
}

/* Ends a job that is not running, at a point where its fiber holds nothing. Under slock. */
static void job_cancel_now(JaclObj *j) {
  int32_t ru = jp(j)[33];
  if (ru > 0) {
    jp(j)[33] = 0;
    if (jacl_repl_unit_release_cb) jacl_repl_unit_release_cb(ru);
  }
  if (job_get(j, 16)) release_task_stack((void *)job_get(j, 16));
  job_set(j, 16, 0);
  int ends = __vm_atomic_load32(&jp(j)[24]) & JOB_ENDS;
  complete_job(j, ends ? job_get(j, 28) : (long)jacl_cancelled_err);
}

/* Acts on a pending request for a job that is not running and is about to (it was popped, or
 * it stopped at a job-control point): 1 if it was cancelled or put on the suspended list, 0 if
 * it should run. Its resume arg is kept, so a job suspended as its await ended still gets the
 * awaited result on resume. Under slock. */
static int job_ctl_take(JaclObj *j) {
  int f = __vm_atomic_load32(&jp(j)[24]);
  if (f & JOB_CLEANUP) {
    /* Woken from JACL_WAIT_EVENT: resume once so the fiber disarms any armed Unir ends and
     * releases channel busy flags before acting on cancel/suspend at jacl_ctl_point(). */
    __vm_atomic_store32(&jp(j)[24], f & ~JOB_CLEANUP);
    return 0;
  }
  if (f & JACL_CTL_CANCEL) { job_cancel_now(j); return 1; }
  if (!(f & JACL_CTL_SUSPEND)) return 0;
  __vm_atomic_store32(&jp(j)[24], f | JOB_HELD);
  job_set(j, 12, (long)jacl_suspended_head);
  jacl_suspended_head = j;
  return 1;
}

/* ---- the GC-cooperative resume ----
 * Resume job `j` once (continuing past GC safepoints). Returns 0 (RETURNED; *out=result),
 * 1 (AWAIT; *out=target-job-ptr), or 2 (SKIP — a concurrent claim is already running this
 * job's fiber; temen would FiberFault a second claimant, so we bail and let the owner finish).
 * p[19] is the single-claim guard: exactly one worker may resume a given job at a time. */
static int resume_job(JaclObj *j, long *out) {
  int self = jacl_sched_self();
  if (__vm_atomic_cas32(&jp(j)[19], 0, 1) != 0) return 2;   /* already being resumed elsewhere */
  long arg;
  if (job_get(j, 6) == 0) {                    /* not started: create fiber + stack */
    slock();
    void *stk = grab_task_stack();
    sunlock();
    job_set(j, 16, (long)stk);
    job_set(j, 6, __vm_fiber_new((long (*)(long))(uintptr_t)job_get(j, 2), stk));
    arg = job_get(j, 4);                        /* prime */
  } else {
    arg = job_get(j, 10);                       /* resume_arg (await result), or 0 */
  }
  /* Install this job's $ctx snapshot for the slice; capture any mutations back into the job
   * and restore the worker-ambient ctx on the way out, so ctx stays task-isolated. */
  JaclVal saved_ctx = jacl_ctx_cur;
  jacl_ctx_cur = (JaclVal)job_get(j, 22);
  long sidx = find_task_stack_idx((void *)(uintptr_t)job_get(j, 16));
  int d = 0; long v = 0;
  for (;;) {
    jacl_gc_worker_park_if_requested();         /* never resume into an in-progress collection */
    jacl_running_job[self] = j;
    jacl_gc_task_begin();
    JaclRootFrame *saved_roots = (sidx >= 0 && sidx < JACL_TASK_STACKS)
      ? jacl_root_swap(jacl_task_roots[sidx]) : 0;
    v = __vm_fiber_resume(job_get(j, 6), arg, &d);
    if (sidx >= 0 && sidx < JACL_TASK_STACKS)
      jacl_task_roots[sidx] = jacl_root_swap(saved_roots);
    jacl_gc_task_end();
    arg = 0;
    if (d == JACL_FIBER_RETURNED || d == JACL_FIBER_PARKED) {
      job_set(j, 22, (long)jacl_ctx_cur); jacl_ctx_cur = saved_ctx;   /* park $ctx, restore worker's */
      __vm_atomic_store32(&jp(j)[19], 0);                             /* release the resume claim */
      if (d == JACL_FIBER_PARKED) { *out = 0; return 3; }             /* blocked on a VM wait → re-poll */
      *out = v; return 0;                                             /* fiber completed */
    }
    if (v == 0) continue;                        /* GC safepoint suspend → re-resume after park */
    job_set(j, 22, (long)jacl_ctx_cur); jacl_ctx_cur = saved_ctx;   /* await: park ctx, restore */
    __vm_atomic_store32(&jp(j)[19], 0);          /* await: v = target job ptr */
    *out = v;
    return 1;
  }
}

/* ---- worker loop ---- */

/* Apply a NON-parked `resume_job` outcome (oc != 3) under slock: complete, re-queue a primed
 * fiber, park on an awaited job, or register a scheduler-owned wait (#270 slice 2). Wakes the
 * pool only when it produced newly-ready work or shutdown (never on a clean park). */
static void finish_job_outcome(JaclObj *job, int oc, long out) {
  JACL_ROOTS_1(out);
  int need_wake = 0;
  slock();
  if (oc == 2) {
    /* a concurrent claim already owns this job's fiber — nothing to do here */
  } else if (oc == 0) {
    release_task_stack((void *)job_get(job, 16));
    complete_job(job, out);
    need_wake = 1;
  } else if (out == JACL_SCHED_PRIME) {
    /* Fiber-entry prime: the codegen emits one `suspend(-1)` at a fiber entry so the fiber
     * completes a full suspend->loop->resume round-trip before its body runs. Without it, a
     * job fiber whose FIRST real suspend (an await) lands in a non-entry block replays from
     * the top when the bare scheduler loop re-resumes it. Re-queue immediately with nil. */
    job_set(job, 10, (long)JACL_NIL);
    rq_push(job);
    need_wake = 1;
  } else if (out == JACL_SCHED_CTL) {
    /* A job-control point: end or hold the job, or, if the request was withdrawn, run on. */
    job_set(job, 10, (long)JACL_NIL);
    if (!job_ctl_take(job)) { rq_push(job); need_wake = 1; }
    else if (__vm_atomic_load32(&jp(job)[0]) == JACL_JOB_DONE) need_wake = 1;
  } else if (out == JACL_SCHED_WAIT) {
    /* Scheduler-owned wait (#270 slice 2): re-check every wake condition under slock before
     * linking onto jacl_wait_head so no wakeup can be lost between the fiber's check and park. */
    int wf = jp(job)[25];
    int ctl = __vm_atomic_load32(&jp(job)[24]);
    int wake_now = 0;
    long wake_arg = 0;
    if ((wf & (JACL_WAIT_EVENT | JACL_WAIT_CANCEL)) && (ctl & JACL_CTL_CANCEL)) {
      wake_now = 1;
    } else if ((wf & JACL_WAIT_EVENT) && (ctl & JACL_CTL_SUSPEND)) {
      wake_now = 1;
#ifdef JACL_UNIR
    } else if ((wf & JACL_WAIT_EVENT) && __vm_atomic_load32(&jacl_unir_events) != jp(job)[36]) {
      wake_now = 1;
#endif
    } else if ((wf & JACL_WAIT_WORD) &&
               __vm_atomic_load32((int32_t *)(uintptr_t)job_get(job, 40)) != jp(job)[36]) {
      wake_now = 1;
    } else if (wf & JACL_WAIT_TIMER) {
      if (wf & JACL_WAIT_ABS) {
        int64_t now = jacl_clock_now_ns();
        if (now < 0 || job_get(job, 38) <= now) { wake_now = 1; wake_arg = 2; }
      } else if (job_get(job, 38) <= 0) {
        wake_now = 1; wake_arg = 2;
      }
    }
    if (wake_now) {
      jp(job)[25] = 0;
      job_set(job, 38, -1);
      job_set(job, 40, 0);
      job_set(job, 10, wake_arg);
      if (wf & JACL_WAIT_EVENT)
        __vm_atomic_store32(&jp(job)[24], __vm_atomic_load32(&jp(job)[24]) | JOB_CLEANUP);
      rq_push(job);
      need_wake = 1;
    } else {
      job_set(job, 12, (long)jacl_wait_head);
      jacl_wait_head = job;
      /* If a worker on another vCPU owns a timer or another worker is idle with a longer
       * timeout, wake it only when multiple workers exist and this job has a timer. */
      if (jacl_pool_nthreads && (wf & JACL_WAIT_TIMER)) need_wake = 1;
    }
  } else {
    JaclObj *target = (JaclObj *)out;
    if (__vm_atomic_load32(&jp(job)[24]) & JACL_CTL_CANCEL) {
      job_cancel_now(job);                       /* an await is a job-control point */
      need_wake = 1;
    } else if (target == job || __vm_atomic_load32(&jp(target)[0]) == JACL_JOB_DONE) {
      /* self-cycle, or target already finished: re-run us with the result (nil for a cycle) */
      job_set(job, 10, (target == job) ? (long)JACL_NIL : job_get(target, 8));
      rq_push(job);
      need_wake = 1;
    } else {
      job_set(job, 12, job_get(target, 14));    /* park job on target's waiter list */
      job_set(target, 14, (long)job);
      job_set(job, 26, (long)target);
    }
  }
  sunlock();
  JACL_ROOTS_END();
  if (need_wake) pool_wake();                    /* newly-ready jobs / shutdown */
}

/* Re-poll this worker's VM-wait-parked fibers once each (fallback only for foreign/C-ABI blocking
 * calls that return JACL_FIBER_PARKED; scheduler-owned waits never land on jacl_blocked_head). */
static int repoll_blocked(int self) {
#ifdef JACL_UNIR
  (void)vat_wait_idle_ex(0);
#endif
  int progressed = 0;
  JaclObj *prev = 0, *job = jacl_blocked_head[self];
  while (job) {
    JaclObj *next = (JaclObj *)job_get(job, 12);
    jacl_running_job[self] = job;                 /* root it across the resume */
    long out;
    int oc = resume_job(job, &out);
    if (oc == 3) {                                /* still parked → keep it on the list */
      prev = job;
    } else {                                      /* progressed → unlink, then handle */
      slock();
      if (prev) job_set(prev, 12, (long)next); else jacl_blocked_head[self] = next;
      sunlock();
      job_set(job, 12, 0);
      finish_job_outcome(job, oc, out);
      progressed = 1;
    }
    job = next;
  }
  return progressed;
}

/* An idle worker's wait, up to `ns` (negative: as long as it takes): on the vat's notification
 * when it can, which an event or this runtime's own signal ends at once (#219, #270); else for
 * a pool wake past `ev`, the event the worker read before it looked for work. Returns 1 iff
 * the wait expired by timeout (`ns >= 0` elapsed with no event), else 0. */
static int idle_wait(long ns, int ev) {
  if (__vm_atomic_load32(&jacl_pool_event) != ev) return 0;
#ifdef JACL_UNIR
  int vr = vat_wait_idle_ex(ns);
  if (vr) return vr == 2;
#endif
  return __vm_wait32(&jacl_pool_event, ev, ns) == 2;
}

static void worker_loop(int is_main) {
  int self = jacl_sched_self();
  for (;;) {
    int ev = __vm_atomic_load32(&jacl_pool_event);   /* before it looks: see pool_nudge */
    jacl_gc_worker_park_if_requested();
    slock();
    JaclObj *job = rq_pop(self);
    int taken = 0;
    while (job && job_ctl_take(job)) { taken = 1; job = rq_pop(self); }
    jacl_running_job[self] = job;                 /* root before unlock (closes pop→resume window) */
    sunlock();
    if (taken) pool_wake();                       /* a cancelled job's waiters are ready */
    if (!job) {
      long min_ns = -1;
      if (jacl_wait_head) {
        slock();
        int woke = sched_poll_timers_locked(self, 0, &min_ns);
        sunlock();
        if (woke) { pool_wake(); continue; }
      }
      if (jacl_blocked_head[self]) {
        int progressed = repoll_blocked(self);
        if (is_main && __vm_atomic_load32(&jp(jacl_root_job)[0]) == JACL_JOB_DONE) break;
        if (__vm_atomic_load32(&jacl_pool_shutdown)) break;
        if (!progressed && jacl_blocked_head[self]) {
          long ns = (min_ns >= 0 && min_ns < JACL_WAIT_NS) ? min_ns : JACL_WAIT_NS;
          jacl_running_job[self] = 0;             /* idle: hold no root */
          int timed_out = idle_wait(ns, ev);
          if (timed_out && ns > 0 && jacl_wait_head) {
            slock();
            int woke = sched_poll_timers_locked(self, ns, 0);
            sunlock();
            if (woke) pool_wake();
          }
        }
        continue;
      }
      if (__vm_atomic_load32(&jacl_pool_shutdown)) break;
      jacl_running_job[self] = 0;                 /* idle: hold no root */
      int timed_out = idle_wait(min_ns, ev);
      if (timed_out && min_ns > 0 && jacl_wait_head) {
        slock();
        int woke = sched_poll_timers_locked(self, min_ns, 0);
        sunlock();
        if (woke) pool_wake();
      }
      continue;
    }
    long out;
    int oc = resume_job(job, &out);               /* 0=returned, 1=await/wait/ctl, 2=skip, 3=VM-park */
    if (oc == 3) {                                /* foreign/C-ABI VM wait: fallback list */
      slock();
      job_set(job, 12, (long)jacl_blocked_head[self]);
      jacl_blocked_head[self] = job;
      sunlock();
    } else {
      finish_job_outcome(job, oc, out);
      /* A job-control point may only have yielded the job's slice (jacl_loop_point): drain the
       * notification and check timers/parked fibers so a compute loop never starves them (#218). */
      if (oc == 1 && out == JACL_SCHED_CTL) {
#ifdef JACL_UNIR
        if (jacl_wait_head) (void)vat_wait_idle_ex(0);
#endif
        if (jacl_wait_head) {
          slock();
          int woke = sched_poll_timers_locked(self, 0, 0);
          sunlock();
          if (woke) pool_wake();
        }
        if (jacl_blocked_head[self]) repoll_blocked(self);
      }
    }
    if (is_main && __vm_atomic_load32(&jp(jacl_root_job)[0]) == JACL_JOB_DONE) break;
  }
}

/* `arg` is the worker's index (1..): its TLS word is set from it rather than trusting the
 * engine's seed, which is not 0-based in every engine for a §14 child domain. */
static long worker_thread(long arg) { __vm_vcpu_tls_set(arg); jacl_gc_worker_register(); worker_loop(0); jacl_gc_worker_unregister(); return 0; }

/* The §3e args blob (temen DESIGN §3e / D44): `{argc:u32, envc:u32}` then argc + envc packed
 * NUL-terminated strings, argv first, at a fixed window offset — `temen_ir::module_args_base()`,
 * the null guard (16 KiB) plus `POWERBOX_ARGS_BASE` (128), bounded by the null guard plus
 * `POWERBOX_ARGS_END` (16 KiB). Every temen module keeps that region free of globals (temen#1777;
 * before it, this runtime's own worker table sat on it). temen-llvm's `getenv` reads the same
 * bytes, but it is only synthesized for a unit with a `main`, and the runtime is a library. A host
 * that seeds nothing leaves the region zero (argc = envc = 0): no entry. Only reached from
 * jacl_sched_run_main, so the off-TEMEN unit tests (rt_native_shim.c), which never run the
 * scheduler, never touch the address. (Defined above #ifdef JACL_SINGLE_THREADED.) */

/* `JACL_WORKERS=N` from the environment, or `dflt` when the entry is absent or not a number. */
static long jacl_env_workers(long dflt) {
  static const char key[] = "JACL_WORKERS=";
  const unsigned char *b = JACL_ARGS_BLOB, *end = JACL_ARGS_BLOB_END;
  uint32_t argc = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
  uint32_t envc = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
  const unsigned char *s = b + 8;
  for (uint64_t i = 0; i < (uint64_t)argc + envc && s < end; i++) {
    const unsigned char *str = s;
    while (s < end && *s) s++;        /* to this string's NUL */
    if (s >= end) break;              /* unterminated: a malformed blob names nothing */
    s++;
    if (i < argc) continue;           /* an argv string, not an env entry */
    int k = 0;
    while (key[k] && str[k] == (unsigned char)key[k]) k++;
    if (key[k]) continue;             /* some other variable */
    const unsigned char *v = str + k;
    long n = 0;
    if (!*v) return dflt;
    for (; *v; v++) {
      if (*v < '0' || *v > '9') return dflt;   /* not a count */
      if (n <= JACL_SCHED_MAX_WORKERS) n = n * 10 + (*v - '0');   /* saturates past the clamp */
    }
    return n;
  }
  return dflt;
}

/* Initialize the scheduler state (queue, lock, flags). No worker threads yet — a purely
 * sequential program (no spawn/parallel/race) runs its root job on main alone and never spawns
 * a thread. The pool size is read here, once per run. */
static void sched_init(void) {
  long nw = jacl_env_workers(JACL_POOL_WORKERS);
  jacl_pool_workers = nw < 1 ? 1 : nw > JACL_SCHED_MAX_WORKERS ? JACL_SCHED_MAX_WORKERS : (int)nw;
  jacl_sched_lock = 0; jacl_pool_event = 0; jacl_pool_shutdown = 0;
  jacl_pool_started = 0; jacl_pool_nthreads = 0; jacl_owner_rr = 0;
  jacl_wait_head = 0; jacl_suspended_head = 0;
  for (int w = 0; w < JACL_SCHED_MAX_WORKERS; w++) { jacl_rq_head[w] = 0; jacl_rq_count[w] = 0; jacl_running_job[w] = 0; jacl_blocked_head[w] = 0; }
}

/* Round-robin owner for a newly spawned job (pinning). pool_ensure has set nthreads. */
static int next_owner(void) {
  int nw = jacl_pool_nthreads + 1;
  return (int)((unsigned)__vm_atomic_add32(&jacl_owner_rr, 1) % (unsigned)nw);
}

/* Lazily spawn the worker threads on the first concurrent construct. Idempotent. Does NOT touch
 * the queue (the root job is already enqueued by the time this runs). */
static void pool_ensure(void) {
  if (__vm_atomic_cas32(&jacl_pool_started, 0, 1) != 0) return;
  jacl_pool_nthreads = jacl_pool_workers - 1;
  for (int k = 0; k < jacl_pool_nthreads; k++)
    jacl_pool_handles[k] = __vm_thread_spawn(worker_thread, get_vcpu_stack(k), k + 1);
}

/* Root the scheduler's WINDOW state during a collection: the per-worker ready queues, each
 * worker's in-flight job, and the root job. Every other live job is reachable from these — a
 * parked job via its target's traced waiter chain, a held future via the holding fiber's
 * scanned stack (see the root-coverage note above). Jobs trace their own closures, results,
 * resume args, and waiter links (JOBJ_NODE, conservative). Runs under STW. */
void jacl_sched_mark_roots(void) {
  for (int w = 0; w < JACL_SCHED_MAX_WORKERS; w++) {
    for (int i = 0; i < jacl_rq_count[w]; i++)
      jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, jacl_rq[w][(jacl_rq_head[w] + i) % JACL_RQ_CAP]));
    if (jacl_running_job[w]) jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, jacl_running_job[w]));
    for (JaclObj *b = jacl_blocked_head[w]; b; b = (JaclObj *)job_get(b, 12))
      jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, b));   /* VM-wait-parked fibers awaiting re-poll */
  }
  if (jacl_root_job) jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, jacl_root_job));
  for (JaclObj *b = jacl_wait_head; b; b = (JaclObj *)job_get(b, 12))
    jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, b));     /* scheduler-owned waits (#270 slice 2) */
  for (JaclObj *b = jacl_suspended_head; b; b = (JaclObj *)job_get(b, 12))
    jacl_gc_mark(jaclrt_from_ptr(JACL_TAG_STREAM, b));
  jacl_gc_mark(jacl_cancelled_err);
  jacl_gc_mark(jacl_fuel_err);
  jacl_gc_mark(jacl_depth_err);
  jacl_gc_mark(jacl_oom_err);
  { extern JaclVal jacl_ctx_cur; jacl_gc_mark(jacl_ctx_cur); }   /* the ambient $ctx map */
  { extern JaclVal jacl_stage_ends[3]; for (int i = 0; i < 3; i++) jacl_gc_mark(jacl_stage_ends[i]); }   /* a stage's stdio */
  jacl_pipe_mark_roots();   /* active JACL -> !prog stdin sources */
  { extern JaclVal jacl_env_cur; jacl_gc_mark(jacl_env_cur); }   /* this vat's $env */
  { extern JaclVal jacl_module_globals; jacl_gc_mark(jacl_module_globals); }  /* top-level globals */
  { extern JaclVal jacl_vfs; jacl_gc_mark(jacl_vfs); }   /* in-memory virtual filesystem */
  { extern JaclVal jacl_proc_sigs; jacl_gc_mark(jacl_proc_sigs); }   /* fnref -> proc signature */
  jacl_trace_mark_roots();   /* call-stack shadow frames + last snapshot */
  mark_task_stacks();   /* guest-memory roots on fiber data stacks (futs[] etc.) */
  for (long i = 0; i < jacl_batch_n; i++) { jacl_gc_mark_word(jacl_batch_arg[i]); jacl_gc_mark_word(jacl_batch_result[i]); }
}

static void ensure_task_errs(void) {
  if (jaclrt_is_nil(jacl_fuel_err))
    jacl_fuel_err  = jacl_error_new(jacl_str_new("fuel exhausted", 14));
  if (jaclrt_is_nil(jacl_depth_err))
    jacl_depth_err = jacl_error_new(jacl_str_new("call depth exceeded", 19));
  if (jaclrt_is_nil(jacl_oom_err))
    jacl_oom_err   = jacl_error_new(jacl_str_new("out of memory", 13));
}

/* Run the program body as the root job on the persistent pool; main is worker 0 and returns
 * the root job's result once it (and thus the program) completes. */
JaclVal jacl_sched_run_main(JaclVal fnref) {
  sched_init();
  ensure_task_errs();
  JaclObj *root = make_job((long)(uintptr_t)(uint64_t)fnref, 0, /*is_root=*/1, /*owner=*/0);
  jacl_root_job = root;
  slock(); rq_push(root); sunlock(); pool_wake();
  worker_loop(/*is_main=*/1);
  jacl_gc_worker_unregister();                     /* leave the set while joining */
  long status;
  for (int k = 0; k < jacl_pool_nthreads; k++) __vm_thread_join(jacl_pool_handles[k], &status);
  jacl_gc_worker_register();
  JaclVal result = (JaclVal)job_get(root, 8);
  /* A pipeline stage ends its edges and returns a join status instead (pipe_unir.c). */
  { extern JaclVal jacl_stage_finish(JaclVal); result = jacl_stage_finish(result); }
  /* Surface an uncaught runtime error: if the program value escaped error-flagged (never
   * caught by a try), print it (`<error: MESSAGE>`) so the failure — and its message — is
   * observable, rather than exiting silently with a discarded error value. */
  if (jaclrt_is_error(result)) { extern JaclVal jacl_print(JaclVal); (void)jacl_print(result); }
  return result;
}

/* ---- spawn / await (multi-threaded, on the pool) ---- */
JaclVal jacl_spawn(JaclVal closure) {
  JACL_KEEP(keep, 2);
  keep[0] = closure;
  pool_ensure();                                   /* first concurrent construct starts the pool */
  JaclObj *j = make_job((long)(uintptr_t)(uint64_t)jacl_closure_fn(closure), (long)closure, 0, next_owner());
  JaclVal fut = jaclrt_from_ptr(JACL_TAG_STREAM, j);
  keep[1] = fut;
  slock(); rq_push(j); sunlock(); pool_wake();
  JACL_KEEP_RETURN(keep, fut);
}

JaclVal jacl_await(JaclVal future) {
  JaclObj *j = (JaclObj *)jaclrt_as_ptr(future);
  /* Always suspend back to the worker loop, asking to be parked on `j`. The worker re-checks
   * `j` under the scheduler lock and either parks us (re-resumed with j's result when it
   * completes) or, if `j` is already done, re-runs us immediately with the result. Routing the
   * result through the lock-ordered resume_arg keeps every result read synchronized — no
   * lockless DONE/result fast path (that pairing reorders under temen-llvm + the JIT). */
  return (JaclVal)__vm_fiber_suspend((long)j);
}

/* The job a Future names, or 0. Channel ends (JOBJ_BLOB) and lazy streams (a JOBJ_NODE, but a
 * smaller one) share the tag, so the cell must be a node with a job's payload. */
static JaclObj *job_of(JaclVal v) {
  if (jaclrt_type_index(v) != 0x15) return 0;
  JaclObj *j = (JaclObj *)jaclrt_as_ptr(v);
  return j->obj_type == JOBJ_NODE && j->size >= sizeof(JaclObj) + JOB_PAYLOAD ? j : 0;
}

/* The running job, if this code runs on the job's own fiber; else 0. A job-control point suspends
 * the innermost fiber, so it acts only there: on a fiber the job resumed, a generator's (fiber.c),
 * the suspend would hand the generator's consumer the scheduler's value as an element. A fiber's
 * frames lie on the data stack it was made with (`cont.new`'s base, resume_job), so this frame is
 * on the job's own fiber when it is on the job's stack. */
static JaclObj *ctl_job(void) {
  int self = jacl_sched_self();
  JaclObj *j = jacl_running_job[self];
  if (!__vm_atomic_load32(&jacl_gc_in_task[self]) || !j) return 0;
  uintptr_t here = (uintptr_t)&j;
  uintptr_t base = (uintptr_t)job_get(j, 16);
  uintptr_t s_lo = (uintptr_t)jacl_task_stack_static;
  uint32_t sz = (base - s_lo < sizeof(jacl_task_stack_static))
                    ? JACL_TASK_STATIC_STACK_BYTES
                    : JACL_TASK_DYN_STACK_BYTES;
  return here - base < sz ? j : 0;
}

/* Scheduler-owned wait primitives (#270 slice 2): fibers register a deadline, event sequence, or
 * lock word on their job and suspend via JACL_SCHED_WAIT instead of parking on __vm_wait32. The
 * worker loop sleeps once on the vat's notification (or pool event) until an event or the earliest
 * deadline, with zero repoll_blocked / 1 ms ticks. */
static int64_t sched_add_ns(int64_t now, long delta) {
  return delta > (int64_t)(INT64_MAX - now) ? INT64_MAX : now + (int64_t)delta;
}

static int jacl_sched_wait_timer(long timeout_ns) {
  JaclObj *j = ctl_job();
  if (!j) return 0;
  if (timeout_ns <= 0 || (__vm_atomic_load32(&jp(j)[24]) & JACL_CTL_CANCEL)) return 1;
  int64_t now = jacl_clock_now_ns();
#ifdef JACL_UNIR
  /* Option A: when "clock" is not granted and a Unir notification is active, continuous external
   * badges (e.g. a streaming pipeline) can wake idle_wait before a relative timeout expires.
   * Fall back to TEMEN's kernel-timed wait on the cancel word in that unendowed case; with
   * "clock" granted, JACL_WAIT_ABS handles every timer on the scheduler with zero ticks. */
  if (now < 0 && vat_has_note()) return 0;
#endif
  int wf = JACL_WAIT_TIMER | JACL_WAIT_CANCEL;
  int64_t dl = (int64_t)timeout_ns;
  if (now >= 0) { wf |= JACL_WAIT_ABS; dl = sched_add_ns(now, timeout_ns); }
  jp(j)[25] = wf;
  jp(j)[36] = 0;
  job_set(j, 38, dl);
  job_set(j, 40, 0);
  (void)__vm_fiber_suspend(JACL_SCHED_WAIT);
  return 1;
}

static void jacl_sched_wait_word(int32_t *word, int32_t expected, int cancellable) {
  JaclObj *j = ctl_job();
  if (!j) { (void)__vm_wait32(word, expected, -1); return; }
  jp(j)[25] = JACL_WAIT_WORD | (cancellable ? JACL_WAIT_CANCEL : 0);
  jp(j)[36] = expected;
  job_set(j, 38, -1);
  job_set(j, 40, (long)(uintptr_t)word);
  (void)__vm_fiber_suspend(JACL_SCHED_WAIT);
}

#ifdef JACL_UNIR
/* Waits on the scheduler until jacl_unir_events moves from `seen`, a job-control request arrives,
 * or `timeout_ns` passes (<0: unbounded). Returns 0 if woken, 2 if timed out, or -1 off a job
 * fiber (caller falls back to __vm_wait32). */
static int jacl_sched_wait_event(int32_t seen, long timeout_ns) {
  JaclObj *j = ctl_job();
  if (!j) return -1;
  if (timeout_ns == 0) return __vm_atomic_load32(&jacl_unir_events) != seen ? 0 : 2;
  int wf = JACL_WAIT_EVENT;
  int64_t dl = -1;
  if (timeout_ns > 0) {
    int64_t now = jacl_clock_now_ns();
    wf |= JACL_WAIT_TIMER;
    if (now >= 0) { wf |= JACL_WAIT_ABS; dl = sched_add_ns(now, timeout_ns); }
    else dl = (int64_t)timeout_ns;
  }
  jp(j)[25] = wf;
  jp(j)[36] = seen;
  job_set(j, 38, dl);
  job_set(j, 40, 0);
  return (int)__vm_fiber_suspend(JACL_SCHED_WAIT);
}
#endif

/* The word a cancel of the running job moves from 0 to 1 and wakes (p[21]), for a wait a cancel
 * must end, such as `sleep`'s: a suspend does not move it, so a wait it holds keeps its deadline.
 * Off a job's own fiber, a word nothing moves. */
static int32_t jacl_no_cancel;
int32_t *jacl_cancel_word(void) {
  JaclObj *j = ctl_job();
  return j ? &jp(j)[21] : &jacl_no_cancel;
}

/* The running job's pending cancel or suspend, or 0; 0 off a job's own fiber. */
int jacl_ctl_pending(void) {
  JaclObj *j = ctl_job();
  return j ? __vm_atomic_load32(&jp(j)[24]) & (JACL_CTL_CANCEL | JACL_CTL_SUSPEND) : 0;
}

/* A job-control point: with a request pending, hand this job's fiber to the scheduler, which
 * ends it (cancel: this call does not return) or holds it until `resume`. */
void jacl_ctl_point(void) {
  if (jacl_ctl_pending()) (void)__vm_fiber_suspend(JACL_SCHED_CTL);
}

static JaclObj *current_task_job(void) {
  int self = jacl_sched_self();
  if (!__vm_atomic_load32(&jacl_gc_in_task[self])) return 0;
  return jacl_running_job[self];
}

int jacl_task_is_ending(void) {
  JaclObj *j = current_task_job();
  return j ? ((__vm_atomic_load32(&jp(j)[24]) & (JACL_CTL_CANCEL | JOB_ENDS)) ==
              (JACL_CTL_CANCEL | JOB_ENDS))
           : 0;
}

/* Aborts job `j` with pre-allocated error `err` without allocating (safe under OOM).
 * Suspends the running fiber with JACL_SCHED_CTL so worker_loop (or an enclosing
 * jacl_gen_next / repl_compile driver) ends only this job and keeps the shell alive. */
static void jacl_task_abort_err(JaclObj *j, JaclVal err) {
  jacl_gc_reset_pins();
  slock();
  job_set(j, 28, (long)err);
  __vm_atomic_store32(&jp(j)[24], __vm_atomic_load32(&jp(j)[24]) | JACL_CTL_CANCEL | JOB_ENDS);
  sunlock();
  (void)__vm_fiber_suspend(JACL_SCHED_CTL);
}

/* #216 / #218 — a loop's header, in code the shell compiles from a line. Charges per-job fuel
 * when budgeted, and once a slice of JACL_LOOP_SLICE headers has run, yields so Ctrl-C and
 * sibling jobs stay responsive. */
void jacl_loop_point(void) {
  int self = jacl_sched_self();
  JaclObj *j = current_task_job();
  if (j) {
    int64_t f = job_get(j, 30);
    if (f >= 0) {
      if (f == 0) { jacl_task_abort_err(j, jacl_fuel_err); return; }
      job_set(j, 30, f - 1);
    }
  }
  if (jacl_loop_count[self]++ < JACL_LOOP_SLICE || !ctl_job()) return;
  jacl_loop_count[self] = 0;
  (void)__vm_fiber_suspend(JACL_SCHED_CTL);
}

/* #216 / #217 — REPL proc/closure entry and exit: charges per-job fuel and caps non-tail call
 * depth so accidental infinite recursion or tail loops end only that line, never the shell. */
void jacl_repl_call_enter(void) {
  JaclObj *j = current_task_job();
  if (!j) return;
  int64_t f = job_get(j, 30);
  if (f >= 0) {
    if (f == 0) { jacl_task_abort_err(j, jacl_fuel_err); return; }
    job_set(j, 30, f - 1);
  }
  int32_t d = jp(j)[32] + 1;
  jp(j)[32] = d;
  if (d > JACL_REPL_MAX_DEPTH) {
    jp(j)[32] = 0;
    jacl_task_abort_err(j, jacl_depth_err);
  }
}

void jacl_repl_call_leave(void) {
  JaclObj *j = current_task_job();
  if (j && jp(j)[32] > 0) jp(j)[32]--;
}

void jacl_task_set_budgets(int64_t fuel, int64_t mem, int64_t *prev_fuel, int64_t *prev_mem) {
  JaclObj *j = current_task_job();
  if (!j) {
    if (prev_fuel) *prev_fuel = -1;
    if (prev_mem) *prev_mem = -1;
    return;
  }
  if (prev_fuel) *prev_fuel = job_get(j, 30);
  if (prev_mem)  *prev_mem  = job_get(j, 34);
  job_set(j, 30, fuel);
  job_set(j, 34, mem);
}

void jacl_task_set_repl_unit(int32_t unit, void (*on_cancel)(int32_t)) {
  if (on_cancel) jacl_repl_unit_release_cb = on_cancel;
  JaclObj *j = current_task_job();
  if (j) jp(j)[33] = unit;
}

int jacl_task_charge_mem(uint32_t bytes) {
  JaclObj *j = current_task_job();
  if (!j) return 1;
  int64_t m = job_get(j, 34);
  if (m < 0) return 1;
  if ((int64_t)bytes > m) {
    job_set(j, 34, 0);
    return 0;
  }
  job_set(j, 34, m - (int64_t)bytes);
  return 1;
}

void jacl_sched_try_oom_abort(void) {
  JaclObj *j = current_task_job();
  if (!j || jaclrt_is_nil(jacl_oom_err)) return;
  if (!jp(j)[1] || job_get(j, 34) == 0) {
    jacl_task_abort_err(j, jacl_oom_err);
  }
}

/* Ends the running task where it stands, as a cancel would, but with the value `v`: its fiber is
 * not resumed again. The program's own task may end this way too, which ends the program. For a
 * point where the task holds nothing, such as a stage's `print` to an ended stdout (pipe_unir.c).
 * `v` is kept in the job, which the collector traces. */
void jacl_task_end(JaclVal v) {
  int self = jacl_sched_self();
  if (!__vm_atomic_load32(&jacl_gc_in_task[self]) || !jacl_running_job[self]) return;
  JaclObj *j = jacl_running_job[self];
  JACL_ROOTS_1(v);
  slock();
  job_set(j, 28, (long)v);
  __vm_atomic_store32(&jp(j)[24], __vm_atomic_load32(&jp(j)[24]) | JACL_CTL_CANCEL | JOB_ENDS);
  sunlock();
  JACL_ROOTS_END();
  (void)__vm_fiber_suspend(JACL_SCHED_CTL);
}

/* Sets request `bit` on a live job, and acts at once where the job is not running. Returns
 * whether it was delivered: false for a finished job, the program's own, or a non-Future. */
static JaclVal job_request(JaclVal fut, int bit) {
  JACL_ROOTS_1(fut);
  JaclObj *j = job_of(fut);
  if (!j) {
    JACL_ROOTS_END();
    return jaclrt_set_error(jacl_str_new("not a future", 12));
  }
  if (bit == JACL_CTL_CANCEL && jaclrt_is_nil(jacl_cancelled_err))
    jacl_cancelled_err = jacl_error_new(jacl_str_new("cancelled", 9));   /* before the lock: allocates */
  slock();
  int live = __vm_atomic_load32(&jp(j)[0]) != JACL_JOB_DONE && !jp(j)[1];
  if (live) {
    int f = __vm_atomic_load32(&jp(j)[24]);
    if (bit == JACL_CTL_SUSPEND) {
      int nf = f | JACL_CTL_SUSPEND;
      if (jp(j)[25] & JACL_WAIT_EVENT) {         /* event waiter: wake to disarm and suspend */
        list_unlink(&jacl_wait_head, j);
        jp(j)[25] = 0;
        job_set(j, 38, -1);
        job_set(j, 40, 0);
        job_set(j, 10, 0);
        nf |= JOB_CLEANUP;
        __vm_atomic_store32(&jp(j)[24], nf);
        rq_push(j);
      } else {
        __vm_atomic_store32(&jp(j)[24], nf);
      }
    } else if (bit == JACL_CTL_CANCEL) {
      int nf = f | JACL_CTL_CANCEL;
      __vm_atomic_store32(&jp(j)[24], nf);
      JaclObj *target = (JaclObj *)job_get(j, 26);
      if (f & JOB_HELD) {                        /* suspended: end it where it waits */
        list_unlink(&jacl_suspended_head, j);
        job_cancel_now(j);
      } else if (target) {                       /* parked on an await: leave the waiter list */
        list_unlink((JaclObj **)(jp(target) + 14), j);
        job_set(j, 26, 0);
        job_cancel_now(j);
      } else if (jp(j)[25] & (JACL_WAIT_EVENT | JACL_WAIT_CANCEL)) {
        /* scheduler waiter: wake (with JOB_CLEANUP if event-armed) so it disarms and exits */
        int wf = jp(j)[25];
        list_unlink(&jacl_wait_head, j);
        jp(j)[25] = 0;
        job_set(j, 38, -1);
        job_set(j, 40, 0);
        job_set(j, 10, 0);
        if (wf & JACL_WAIT_EVENT)
          __vm_atomic_store32(&jp(j)[24], nf | JOB_CLEANUP);
        rq_push(j);
      }
    } else {                                     /* resume */
      __vm_atomic_store32(&jp(j)[24], f & ~(JACL_CTL_SUSPEND | JOB_HELD));
      if (f & JOB_HELD) { list_unlink(&jacl_suspended_head, j); rq_push(j); }
    }
  }
  sunlock();
  /* A job parked in a wait looks again, and acts on the request at its job-control point: a wait
   * for a service's event (vat_events) and a read of stdin (its bell) on either request, and a
   * wait on the job's cancel word (`sleep`'s) on a cancel. */
  if (live && bit == JACL_CTL_CANCEL) {
    __vm_atomic_store32(&jp(j)[21], 1);
    __vm_notify(&jp(j)[21], 1 << 30);
  }
  if (live && bit) {
#ifdef JACL_UNIR
    vat_events();
#endif
    stdin_bell_ring();
  }
  JACL_ROOTS_END();
  pool_wake();
  return jaclrt_bool(live);
}

/* [cancel F] / [suspend F] / [resume F]: true if the request reached a live task. */
JaclVal jacl_cancel(JaclVal fut)  { return job_request(fut, JACL_CTL_CANCEL); }
JaclVal jacl_suspend(JaclVal fut) { return job_request(fut, JACL_CTL_SUSPEND); }
JaclVal jacl_resume(JaclVal fut)  { return job_request(fut, 0); }

/* [done? F]: whether F's task has finished, however it ended; it never waits. A shell polls its
 * foreground job with it while it reads keys (jacl_impl#204). */
JaclVal jacl_done(JaclVal fut) {
  JaclObj *j = job_of(fut);
  if (!j) return jaclrt_set_error(jacl_str_new("not a future", 12));
  return jaclrt_bool(__vm_atomic_load32(&jp(j)[0]) == JACL_JOB_DONE);
}

/* ---- parallel / race ----
 * Run on the calling job's fiber: create the block jobs, enqueue them, await each. The locals
 * (futs[], out) live on the calling fiber, which is always scannable (RUNNING-and-will-suspend
 * or suspended), so they need no global rooting. */
#define JACL_PAR_MAX 32

JaclVal jacl_parallel(JaclVal closures) {
  long n = (long)jacl_vec_count(closures);
  if (n > JACL_PAR_MAX) n = JACL_PAR_MAX;
  struct { JaclRootFrame hdr; volatile int64_t slots[JACL_PAR_MAX + 3]; } rf;
  for (int i = 0; i < JACL_PAR_MAX + 3; i++) rf.slots[i] = 0;
  rf.slots[0] = (int64_t)closures;
  jacl_root_enter(&rf.hdr);
  rf.hdr.count = (uint64_t)(n + 3);
  for (long i = 0; i < n; i++) rf.slots[3 + i] = (int64_t)jacl_spawn(jacl_vec_get(closures, (uint32_t)i));
  /* Await every block (so all finish), collecting results. First-error-wins: if any block
   * errored, the whole `parallel` result IS that first error, not the vector of results. */
  JaclVal out = jacl_vec_empty();
  rf.slots[1] = (int64_t)out;
  JaclVal firsterr = JACL_NIL; int have_err = 0;
  for (long i = 0; i < n; i++) {
    JaclVal r = jacl_await((JaclVal)rf.slots[3 + i]);
    if (!have_err && jaclrt_is_error(r)) { firsterr = r; rf.slots[2] = (int64_t)r; have_err = 1; }
    out = jacl_vec_push(out, r);
    rf.slots[1] = (int64_t)out;
  }
  jacl_root_leave(&rf.hdr);
  return have_err ? firsterr : out;
}

JaclVal jacl_race(JaclVal closures) {
  long n = (long)jacl_vec_count(closures);
  if (n <= 0) return JACL_NIL;
  if (n > JACL_PAR_MAX) n = JACL_PAR_MAX;
  struct { JaclRootFrame hdr; volatile int64_t slots[JACL_PAR_MAX + 2]; } rf;
  for (int i = 0; i < JACL_PAR_MAX + 2; i++) rf.slots[i] = 0;
  rf.slots[0] = (int64_t)closures;
  jacl_root_enter(&rf.hdr);
  rf.hdr.count = (uint64_t)(n + 2);
  for (long i = 0; i < n; i++) rf.slots[2 + i] = (int64_t)jacl_spawn(jacl_vec_get(closures, (uint32_t)i));
  JaclVal first = jacl_await((JaclVal)rf.slots[2]);  /* await all so they finish before we return */
  rf.slots[1] = (int64_t)first;
  for (long i = 1; i < n; i++) (void)jacl_await((JaclVal)rf.slots[2 + i]);
  jacl_root_leave(&rf.hdr);
  return first;
}

/* ---- legacy transient batch scheduler (test-only) ----
 * The original P3.4d substrate (spawn fresh vCPU threads, run a fixed batch, join). Retained
 * because the multi-vCPU GC tests (test_sched_mt / test_batch_heap / test_gc_sched) drive it
 * directly; not used by the language surface. */
JaclTaskFn jacl_batch_fn[JACL_BATCH_MAX];
long       jacl_batch_arg[JACL_BATCH_MAX];
long       jacl_batch_result[JACL_BATCH_MAX];
long       jacl_batch_n;
static long jacl_batch_next;

static long jacl_batch_worker(long arg) {
  (void)arg;
  int w = jacl_sched_self();
  if (w < 0 || w >= JACL_SCHED_MAX_WORKERS) return -1;
  jacl_gc_worker_register();
  for (;;) {
    jacl_gc_worker_park_if_requested();
    long i = __vm_atomic_add(&jacl_batch_next, 1);
    if (i >= jacl_batch_n) break;
    long task = __vm_fiber_new(jacl_batch_fn[i], get_vcpu_stack(JACL_SCHED_MAX_WORKERS + w));
    long prime = jacl_batch_arg[i];
    int done = 0;
    long v = 0;
    jacl_batch_roots[w] = 0;
    do {
      jacl_gc_worker_park_if_requested();
      jacl_gc_task_begin();
      JaclRootFrame *saved_roots = jacl_root_swap(jacl_batch_roots[w]);
      v = __vm_fiber_resume(task, prime, &done);
      jacl_batch_roots[w] = jacl_root_swap(saved_roots);
      jacl_gc_task_end();
      prime = 0;
    } while (done != JACL_FIBER_RETURNED);   /* re-poll on GC-safepoint (0) or VM-wait park (3) */
    jacl_batch_roots[w] = 0;
    jacl_batch_result[i] = v;
  }
  jacl_gc_worker_unregister();
  return 0;
}

void jacl_sched_run_batch(JaclTaskFn *fn, long *arg, long *result, long n, int nworkers) {
  if (nworkers < 1) nworkers = 1;
  if (nworkers > JACL_SCHED_MAX_WORKERS) nworkers = JACL_SCHED_MAX_WORKERS;
  if (n > JACL_BATCH_MAX) n = JACL_BATCH_MAX;
  for (long i = 0; i < n; i++) { jacl_batch_fn[i] = fn[i]; jacl_batch_arg[i] = arg[i]; jacl_batch_result[i] = 0; }
  jacl_batch_next = 0;
  jacl_batch_n = n;
  /* Pre-map all worker vCPU & fiber stacks before spawning threads so workers never race on get_vcpu_stack. */
  for (int k = 0; k <= nworkers && k < JACL_SCHED_MAX_WORKERS; k++) {
    (void)get_vcpu_stack(k);
    (void)get_vcpu_stack(JACL_SCHED_MAX_WORKERS + k);
  }
  jacl_gc_worker_unregister();
  int h[JACL_SCHED_MAX_WORKERS];
  for (int k = 0; k < nworkers; k++)
    h[k] = __vm_thread_spawn(jacl_batch_worker, get_vcpu_stack(k), 0);
  long status;
  for (int k = 0; k < nworkers; k++) __vm_thread_join(h[k], &status);
  jacl_gc_worker_register();
  for (long i = 0; i < n; i++) result[i] = jacl_batch_result[i];
  jacl_batch_n = 0;
}

#endif /* JACL_SINGLE_THREADED */
