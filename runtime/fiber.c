/* fiber.c — P3.1 generators on temen stackful fibers (cont.*).
 *
 * A JACL generator (a proc whose body contains `yield`) lowers to a codegen function
 * `(i64 sp, i64 arg) -> i64`; `yield V` is the `suspend` op. This runtime side wraps
 * such a function into a generator object and drives it:
 *   jacl_gen_new(fnref, arg) — create a fiber over the function + a fresh data stack;
 *   jacl_gen_next(gen)       — resume it (priming the first resume with `arg`);
 *   jacl_gen_done(gen)       — true once the function returned (vs. suspended).
 * No state-machine transform: a `yield` deep in nested calls just suspends the fiber
 * (Spike-3). Multi-fiber GC of a parked generator's data stack is Phase 3 P3.6; until
 * then a generator must not hold heap roots across a `yield` (i32 generators are safe).
 */
#include "jaclrt.h"

/* temen fiber intrinsics (temen-llvm lowers these to cont.new / cont.resume). The guest
 * fiber handle is an i64 (16-bit slot + 48-bit generation); the resume status stays i32. */
long __vm_fiber_new(long (*f)(long), void *stack);
long __vm_fiber_resume(long k, long arg, int *done);

#define JACL_GEN_STACKS        32
#define JACL_GEN_STATIC_STACKS 2
#define JACL_GEN_STACK_BYTES   (1u << 16)
static char           jacl_gen_stacks_static[JACL_GEN_STATIC_STACKS][JACL_GEN_STACK_BYTES] __attribute__((aligned(16)));
static void          *jacl_gen_stack_ptr[JACL_GEN_STACKS];
static JaclRootFrame *jacl_gen_roots[JACL_GEN_STACKS];
static int            jacl_gen_stack_next;

/* Grab the next fiber data stack from the pool (-1 when exhausted). In dynamic mode each 64 KiB
 * slot is committed on first use via __vm_map; otherwise falls back to the small static pool. */
static int jacl_grab_fiber_stack(void) {
  if (jacl_gen_stack_next >= JACL_GEN_STACKS) return -1;
  int slot = jacl_gen_stack_next;
  if (!jacl_gen_stack_ptr[slot]) {
    void *p = jacl_dyn_map_slot(JACL_DYN_GEN_OFF + (uint64_t)slot * JACL_GEN_STACK_BYTES, JACL_GEN_STACK_BYTES);
    if (!p) {
      if (slot >= JACL_GEN_STATIC_STACKS) return -1;
      p = jacl_gen_stacks_static[slot];
    }
    jacl_gen_stack_ptr[slot] = p;
  }
  jacl_gen_stack_next++;
  jacl_gen_roots[slot] = 0;
  return slot;
}

void jacl_fiber_mark_roots(void) {
  for (int i = 0; i < jacl_gen_stack_next; i++) {
    if (jacl_gen_roots[i]) jacl_gc_mark_root_chain(jacl_gen_roots[i]);
  }
}

/* generator payload (40 bytes, a JOBJ_FUNC: its function's slot first, so a collection can note
 * which unit's code it may still run, #215; and traced, so the prime arg lives until it is passed):
 * i64 [0..1] the function's slot, [2..3] fiber handle, int32 [4] done, [5] started, i64 [6..7] the
 * prime arg passed on the first resume, int32 [8] stack slot. */
JaclVal jacl_gen_new(JaclVal fnref, JaclVal arg) {
  int slot = jacl_grab_fiber_stack();
  if (slot < 0) return jaclrt_error();
  long h = __vm_fiber_new((long (*)(long))(uintptr_t)(uint64_t)fnref, jacl_gen_stack_ptr[slot]);
  JACL_ROOTS_1(arg);
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_FUNC, 40);
  int32_t *p = (int32_t *)jacl_obj_payload(o);
  *(int64_t *)(p + 0) = (int64_t)fnref;
  *(int64_t *)(p + 2) = h; p[4] = 0; p[5] = 0;
  *(int64_t *)(p + 6) = (int64_t)arg;
  p[8] = slot; p[9] = 0;
  JaclVal res = jaclrt_from_ptr(JACL_TAG_STREAM, o);
  JACL_ROOTS_END();
  return res;
}

JaclVal jacl_gen_next(JaclVal gen) {
  int32_t *p = (int32_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(gen));
  long resume_arg = p[5] ? 0 : (long)*(int64_t *)(p + 6); /* prime once */
  p[5] = 1;
  int slot = p[8];
  int done = 0;
  JaclRootFrame *saved = jacl_root_swap(jacl_gen_roots[slot]);
  long v = __vm_fiber_resume(*(int64_t *)(p + 2), resume_arg, &done);
  JaclRootFrame *cur = jacl_root_swap(saved);
  jacl_gen_roots[slot] = done ? 0 : cur;
  p[4] = done;
  if (jacl_task_is_ending()) {
    p[4] = 1;
    jacl_gen_roots[slot] = 0;
    jacl_ctl_point();
  }
  return (JaclVal)v;
}

JaclVal jacl_gen_done(JaclVal gen) {
  int32_t *p = (int32_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(gen));
  return jaclrt_bool(p[4] != 0);
}

/* spawn / await live in sched.c (P3.4d): they run their tasks on the real worker pool
 * rather than cooperatively on this thread. */
