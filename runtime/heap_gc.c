/* heap_gc.c — Thin JACL GC adapter over TEMEN's standard `libtemen_gc` (jacl_impl#339).
 *
 * All heap allocation, segment mapping (`__vm_map`/`__vm_unmap`), object-start bitmaps,
 * size-class free lists, mark-stack draining/overflow rescan, and secret volatile-zeroing
 * live in TEMEN's `libtemen_gc` (`vendor/temen/crates/temen-llvm/gc/`).
 *
 * This file owns ONLY the JACL-specific glue:
 *   - Language hooks (`TemenGcHooks`): JACL tagged-value pointer decoding (`JACL_PAYLOAD_MASK`
 *     + `JACL_FLAG_SECRET` propagation), `JaclObj` tracing (plus `#215` `JOBJ_FUNC` slot noting),
 *     finalization (`JOBJ_SECRET` zeroization counter + provenance drop), and runtime root scan.
 *   - Multi-vCPU fiber-aware stop-the-world quiesce (suspending task fibers to bare OS threads
 *     before calling `temen_gc_collect()`, `#142`). Compiled out completely under
 *     `-DJACL_SINGLE_THREADED` (`#96`) so browser / wasm-tier builds have zero atomics/futexes.
 *   - Lazy non-GC dynamic VA helpers (`jacl_dyn_va_for` / `jacl_dyn_map_slot`) for task/generator/
 *     vCPU stacks and Unir pools, placed cleanly below `libtemen_gc`'s arena base.
 */
#include "jaclrt.h"
#include <stdint.h>
#include <string.h>

#ifdef JACL_NATIVE_SHIM
#include <stdlib.h>
/* Native off-TEMEN test shim (e.g. codegen/selfhost/macro_staging/rt_roundtrip.c):
 * runs in CI jobs that do not check out vendor/temen. Provide a simple calloc-backed
 * allocator and no-op GC/root hooks so codec round-trip tests need zero submodules. */
#define JACL_MAX_WORKERS        64
#define JACL_DYN_TASK_OFF       (0ul << 20)
#define JACL_DYN_GEN_OFF        (4ul << 20)
#define JACL_DYN_VCPU_OFF       (6ul << 20)
#define JACL_DYN_UNIR_POOL_OFF  (8ul << 20)
#define JACL_DYN_UNIR_MAP_OFF   (24ul << 20)
static int32_t jacl_dyn_enabled;
static int32_t jacl_gc_in_task[JACL_MAX_WORKERS];
static uint64_t jacl_dyn_va_for(uint64_t off) { (void)off; return 0; }
static void *jacl_dyn_map_slot(uint64_t off, uint32_t len) { (void)off; (void)len; return 0; }
void jacl_root_enter(JaclRootFrame *f) { (void)f; }
void jacl_root_leave(JaclRootFrame *f) { (void)f; }
JaclRootFrame *jacl_root_swap(JaclRootFrame *n) { (void)n; return 0; }
uint32_t jacl_pin_scope_enter(void) { return 0; }
void jacl_pin_scope_leave(uint32_t s) { (void)s; }
void jacl_gc_reset_pins(void) {}
void jacl_gc_mark_root_chain(JaclRootFrame *h) { (void)h; }
long jacl_gc_zeroized_count(void) { return 0; }
void jacl_gc_mark_secret(JaclVal v) { (void)v; }
void jacl_gc_mark(JaclVal v) { (void)v; }
void jacl_gc_mark_raw(void *p) { (void)p; }
void jacl_gc_mark_word(long w) { (void)w; }
void jacl_gc_note_code_slot(uint32_t s) { (void)s; }
void jacl_gc_worker_register(void) {}
void jacl_gc_worker_unregister(void) {}
void jacl_gc_worker_park_if_requested(void) {}
void jacl_gc_task_begin(void) {}
void jacl_gc_task_end(void) {}
void jacl_gc_task_enter(void) {}
void jacl_gc_task_leave(void) {}
int  jacl_gc_take_handoff(void) { return 0; }
void jacl_gc_finish_handoff(void) {}
void jacl_gc_safepoint(void) {}
long jacl_gc_violation_count(void) { return 0; }
long jacl_gc_collect_with_seen(uint8_t *s, uint32_t l) { (void)s; (void)l; return 0; }
long jacl_gc_collect(void) { return 0; }
void jacl_heap_init(void) { jacl_prov_reset(); }
long jacl_heap_lo(void) { return 0; }
long jacl_heap_hi(void) { return 0; }
long jacl_live_count(void) { return 0; }
void *jacl_alloc(uint32_t obj_type, uint32_t payload) {
  uint32_t cell = ((uint32_t)sizeof(JaclObj) + payload + 15u) & ~15u;
  JaclObj *o = (JaclObj *)calloc(1, cell);
  if (!o) abort();
  o->size = cell;
  o->obj_type = (uint8_t)obj_type;
  return o;
}
#else /* !JACL_NATIVE_SHIM */

#ifdef JACL_SINGLE_THREADED
#define TEMEN_GC_SINGLE_THREADED 1
#endif

#ifdef JACL_LINK_LIBTEMEN_GC
#include "../vendor/temen/crates/temen-llvm/gc/temen_gc.h"
extern long __vm_map(long off, long len, int prot);
#ifndef JACL_SINGLE_THREADED
extern int  __vm_wait32(void *p, int expected, long timeout_ns);
extern int  __vm_notify(void *p, int count);
extern long __vm_vcpu_tls_get(void);
#endif
#else
#define TEMEN_GC_NO_HEAP_BASE_SYM 1
#include "../vendor/temen/crates/temen-llvm/gc/libtemen_gc.c"
#endif

#ifndef JACL_SINGLE_THREADED
long __vm_atomic_add(void *p, long v);
int  __vm_atomic_add32(void *p, int v);
int  __vm_atomic_load32(void *p);
void __vm_atomic_store32(void *p, int v);
int  __vm_atomic_cas32(void *p, int expected, int desired);
long __vm_fiber_suspend(long value);
void __vm_vcpu_tls_set(long v);
#endif

#define JACL_GRANULE      16u
#define JACL_MAX_WORKERS  64

/* Dynamic VA layout for non-GC stacks & Unir pools above `window_end + 16 MiB` (leaving 16 MiB
 * of sbrk/C/Nim heap headroom for co-linked apps like examples/app). `libtemen_gc`'s AddressSpace
 * arena starts at `JACL_DYN_GC_ARENA_OFF` (48 MiB above `jacl_dyn_base`) and skips `-EEXIST`
 * collisions with any `SharedRegion` or co-linked allocator. */
#define JACL_DYN_SBRK_HEADROOM  (16ul << 20)
#define JACL_DYN_TASK_OFF       (0ul << 20)    /* 64 * 64 KiB = 4 MiB VA (mapped lazily per slot) */
#define JACL_DYN_GEN_OFF        (4ul << 20)    /* 32 * 64 KiB = 2 MiB VA (mapped lazily per slot) */
#define JACL_DYN_VCPU_OFF       (6ul << 20)    /* 32 * 64 KiB = 2 MiB VA (pool + batch stacks) */
#define JACL_DYN_UNIR_POOL_OFF  (8ul << 20)    /* 16 MiB VA for unir_host_alloc (lazy 1 MiB slabs) */
#define JACL_DYN_UNIR_MAP_OFF   (24ul << 20)   /* 16 MiB VA for unir SharedRegion mappings */
#define JACL_DYN_GC_ARENA_OFF   (48ul << 20)   /* libtemen_gc AddressSpace arena base */

static uint64_t jacl_dyn_base;
static int32_t  jacl_dyn_enabled;
static uint64_t jacl_gc_arena_lo;
static int32_t  jacl_heap_inited;

static uint64_t jacl_dyn_choose_base(void) {
#ifdef JACL_NATIVE_SHIM
  return 0;
#else
  /* POWERBOX_HEAP_BRK (16384 + 32) is seeded to `1 << size_log2` by synth_manifest_start(..., true). */
  long brk = *(volatile long *)(uintptr_t)(16384u + 32u);
  if (brk > 0) {
    uint64_t b = ((uint64_t)brk + 0xFFFFul) & ~0xFFFFul;
    return b + JACL_DYN_SBRK_HEADROOM;
  }
  /* Bare driver (run_test without _start): start at 32 MiB, well above static BSS. */
  return 32ul << 20;
#endif
}

/* Shared helpers for sched.c, fiber.c, and unir/chan_unir.c (unity-included). */
static uint64_t jacl_dyn_va_for(uint64_t off) {
  uint64_t base = jacl_dyn_base ? jacl_dyn_base : jacl_dyn_choose_base();
  return base ? base + off : 0;
}

static void *jacl_dyn_map_slot(uint64_t off, uint32_t len) {
  if (!jacl_dyn_enabled || !jacl_dyn_base) return 0;
  uint64_t addr = jacl_dyn_base + off;
  if (__vm_map((long)addr, (long)len, 3) != 0) return 0;
  return (void *)(uintptr_t)addr;
}

/* ---- Shadow root stack & C allocation pin stack (delegated to libtemen_gc) ---- */
__attribute__((noinline))
void jacl_root_enter(JaclRootFrame *frame) {
  temen_gc_root_enter((TemenGcRootFrame *)frame);
}

__attribute__((noinline))
void jacl_root_leave(JaclRootFrame *frame) {
  temen_gc_root_leave((TemenGcRootFrame *)frame);
}

__attribute__((noinline))
JaclRootFrame *jacl_root_swap(JaclRootFrame *next) {
  return (JaclRootFrame *)temen_gc_root_swap((TemenGcRootFrame *)next);
}

__attribute__((noinline))
uint32_t jacl_pin_scope_enter(void) {
  return temen_gc_pin_enter();
}

__attribute__((noinline))
void jacl_pin_scope_leave(uint32_t saved_sp) {
  temen_gc_pin_leave(saved_sp);
}

void jacl_gc_reset_pins(void) {
  temen_gc_pin_reset();
}

void jacl_gc_mark_root_chain(JaclRootFrame *head) {
  temen_gc_mark_root_chain((TemenGcRootFrame *)head);
}

/* ---- Secret zeroization & REPL JIT slot noting (#326, #215) ---- */
static long     jacl_gc_zeroized_cells;
static uint8_t *jacl_gc_seen;
static uint32_t jacl_gc_seen_len;
static int32_t  jacl_gc_seen_by = -1;

long jacl_gc_zeroized_count(void) { return jacl_gc_zeroized_cells; }

static void jacl_zeroize_obj(JaclObj *o) {
  volatile uint8_t *p = (volatile uint8_t *)jacl_obj_payload(o);
  uint32_t n = o->size > (uint32_t)sizeof(JaclObj) ? o->size - (uint32_t)sizeof(JaclObj) : 0;
  for (uint32_t i = 0; i < n; i++) p[i] = 0;
  o->mark &= (uint8_t)~JOBJ_SECRET;
  jacl_gc_zeroized_cells++;
}

void jacl_gc_mark_secret(JaclVal v) {
  if (!jaclrt_is_heap(v)) return;
  void *p = (void *)(uintptr_t)(v & JACL_PAYLOAD_MASK);
  if (!p || temen_gc_obj_tag(p) == 0) return;
  uint32_t ti = jaclrt_type_index(v);
  /* Vectors and maps store an interior pointer to jacl_obj_payload(o) (o + 8). */
  JaclObj *o = (ti == 0x06 || ti == 0x07 || ti == 0x1B)
    ? (JaclObj *)((uint8_t *)p - sizeof(JaclObj))
    : (JaclObj *)p;
  o->mark |= JOBJ_SECRET;
  temen_gc_mark_secret(o);
  if (ti == 0x1E) {
    /* Flat scalar buffer: also mark its backing JOBJ_BLOB data cell secret (#326). */
    JaclVal *h = (JaclVal *)jacl_obj_payload(o);
    void *bp = (void *)(uintptr_t)(h[2] & JACL_PAYLOAD_MASK);
    if (bp && temen_gc_obj_tag(bp) != 0) {
      ((JaclObj *)bp)->mark |= JOBJ_SECRET;
      temen_gc_mark_secret(bp);
    }
  }
}

void jacl_gc_mark(JaclVal v) {
  if (jaclrt_is_heap(v)) {
    if (jaclrt_is_secret(v)) jacl_gc_mark_secret(v);
    void *p = (void *)(uintptr_t)(v & JACL_PAYLOAD_MASK);
    if (p) temen_gc_mark_ptr(p);
  }
}

void jacl_gc_mark_word(long w) {
  temen_gc_mark_word((uint64_t)w);
}

/* ---- JACL language hooks installed into libtemen_gc ---- */
static void *jacl_gc_val_to_ptr(uint64_t w) {
  if ((w & JACL_FLAG_SECRET) && jaclrt_is_heap((JaclVal)w)) {
    jacl_gc_mark_secret((JaclVal)w);
  }
  uint64_t masked = w & JACL_PAYLOAD_MASK;
  return masked ? (void *)(uintptr_t)masked : 0;
}

static int jacl_gc_self(void);

static void jacl_gc_trace(void *payload, uint16_t tag, uint32_t payload_bytes) {
  if (tag != JOBJ_NODE && tag != JOBJ_FUNC) return;
  JaclObj *o = (JaclObj *)payload;
  if (tag == JOBJ_FUNC && jacl_gc_seen && jacl_gc_seen_by == jacl_gc_self()) {
    uint64_t slot = *(uint64_t *)jacl_obj_payload(o);
    if (slot < jacl_gc_seen_len) jacl_gc_seen[slot] = 1;
  }
  uint32_t lim = o->size <= payload_bytes ? o->size : payload_bytes;
  uint8_t *p = (uint8_t *)jacl_obj_payload(o);
  uint8_t *end = (uint8_t *)payload + lim;
  for (; p + 8 <= end; p += 8) {
    temen_gc_mark_word(*(uint64_t *)p);
  }
}

static void jacl_gc_finalize(void *payload, uint16_t tag, uint32_t payload_bytes) {
  (void)tag; (void)payload_bytes;
  JaclObj *o = (JaclObj *)payload;
  if (o->mark & JOBJ_SECRET) jacl_zeroize_obj(o);
  jacl_prov_drop_obj(o);
}

static void jacl_gc_root_scan(void) {
  jacl_mark_runtime_roots();
  jacl_sched_mark_roots();
  jacl_fiber_mark_roots();
}

/* ---- Multi-vCPU fiber-aware STW quiesce (or zero-atomic single-threaded stubs) ---- */
#ifdef JACL_SINGLE_THREADED

static int jacl_gc_self(void) { return 0; }
void jacl_gc_worker_register(void) {}
void jacl_gc_worker_unregister(void) {}
void jacl_gc_task_begin(void) {}
void jacl_gc_task_end(void) {}
void jacl_gc_safepoint(void) {}
void jacl_gc_worker_park_if_requested(void) {}
long jacl_gc_violation_count(void) { return 0; }

long jacl_gc_collect(void) {
  return temen_gc_collect();
}

long jacl_gc_collect_noting(uint8_t *seen, uint32_t n) {
  jacl_gc_seen = seen;
  jacl_gc_seen_len = n;
  jacl_gc_seen_by = 0;
  long r = temen_gc_collect();
  jacl_gc_seen_by = -1;
  jacl_gc_seen = 0;
  return r;
}

#else /* Multi-vCPU fiber-aware STW quiesce (jacl #142) */

static int32_t jacl_gc_active[JACL_MAX_WORKERS];
static int32_t jacl_gc_parked[JACL_MAX_WORKERS];
static int32_t jacl_gc_in_task[JACL_MAX_WORKERS];
static int32_t jacl_gc_epoch;
static int32_t jacl_gc_done;
static int32_t jacl_gc_lock;
static int32_t jacl_gc_collector = -1;
static int32_t jacl_gc_stopped;
static int32_t jacl_gc_violations;
static int32_t jacl_gc_handoff[JACL_MAX_WORKERS];
static long    jacl_gc_swept[JACL_MAX_WORKERS];
static void    pool_wake(void);

static int jacl_gc_self(void) {
  int w = (int)__vm_vcpu_tls_get();
  return (w < 0 || w >= JACL_MAX_WORKERS) ? 0 : w;
}

void jacl_gc_worker_register(void) {
  int w = jacl_gc_self();
  __vm_atomic_store32(&jacl_gc_in_task[w], 0);
  __vm_atomic_store32(&jacl_gc_active[w], 1);
}

void jacl_gc_worker_unregister(void) {
  int w = jacl_gc_self();
  __vm_atomic_store32(&jacl_gc_active[w], 0);
  __vm_atomic_store32(&jacl_gc_parked[w], __vm_atomic_load32(&jacl_gc_epoch));
  __vm_notify(&jacl_gc_parked[w], 1);
}

void jacl_gc_task_begin(void) { __vm_atomic_store32(&jacl_gc_in_task[jacl_gc_self()], 1); }
void jacl_gc_task_end(void)   { __vm_atomic_store32(&jacl_gc_in_task[jacl_gc_self()], 0); }

static long jacl_gc_quiesce_and_sweep(int w);

void jacl_gc_safepoint(void) {
  int w = jacl_gc_self();
  if (__vm_atomic_load32(&jacl_gc_epoch) == __vm_atomic_load32(&jacl_gc_done)) return;
  if (!__vm_atomic_load32(&jacl_gc_in_task[w])) return;
  if (w == __vm_atomic_load32(&jacl_gc_collector)) return;
  __vm_fiber_suspend(0);
}

void jacl_gc_worker_park_if_requested(void) {
  int w = jacl_gc_self();
  if (__vm_atomic_load32(&jacl_gc_in_task[w])) return;
  if (__vm_atomic_load32(&jacl_gc_handoff[w])) {
    __vm_atomic_store32(&jacl_gc_handoff[w], 0);
    jacl_gc_swept[w] = jacl_gc_quiesce_and_sweep(w);
    return;
  }
  if (w == __vm_atomic_load32(&jacl_gc_collector)) return;
  int e = __vm_atomic_load32(&jacl_gc_epoch);
  if (e == __vm_atomic_load32(&jacl_gc_done)) return;
  __vm_atomic_store32(&jacl_gc_parked[w], e);
  __vm_notify(&jacl_gc_parked[w], 1);
  for (;;) {
    int d = __vm_atomic_load32(&jacl_gc_done);
    if (d == e) break;
    __vm_wait32(&jacl_gc_done, d, -1);
  }
}

long jacl_gc_violation_count(void) { return __vm_atomic_load32(&jacl_gc_violations); }

long jacl_gc_collect_noting(uint8_t *seen, uint32_t n) {
  jacl_gc_seen = seen;
  jacl_gc_seen_len = n;
  __vm_atomic_store32(&jacl_gc_seen_by, jacl_gc_self());
  long r;
  while ((r = jacl_gc_collect()) < 0) {}
  __vm_atomic_store32(&jacl_gc_seen_by, -1);
  jacl_gc_seen = 0;
  return r;
}

long jacl_gc_collect(void) {
  int w = jacl_gc_self();
  if (__vm_atomic_cas32(&jacl_gc_lock, 0, 1) != 0) {
    /* Wait until the winning collector finishes and releases jacl_gc_lock (suspending our fiber
     * once epoch advances so STW quiesce completes promptly without burning the caller's retry
     * budget in the window before epoch++ or after done=e). */
    while (__vm_atomic_load32(&jacl_gc_lock) != 0) {
      jacl_gc_safepoint();
      jacl_gc_worker_park_if_requested();
    }
    return -1;
  }
  __vm_atomic_store32(&jacl_gc_collector, w);
  __vm_atomic_add32(&jacl_gc_epoch, 1);
  pool_wake();
  if (__vm_atomic_load32(&jacl_gc_in_task[w])) {
    jacl_gc_swept[w] = 0;
    __vm_atomic_store32(&jacl_gc_handoff[w], 1);
    __vm_fiber_suspend(0);
    return jacl_gc_swept[w];
  }
  return jacl_gc_quiesce_and_sweep(w);
}

static long jacl_gc_quiesce_and_sweep(int w) {
  int e = __vm_atomic_load32(&jacl_gc_epoch);
  for (int i = 0; i < JACL_MAX_WORKERS; i++) {
    if (i == w) continue;
    for (;;) {
      if (!__vm_atomic_load32(&jacl_gc_active[i])) break;
      int pe = __vm_atomic_load32(&jacl_gc_parked[i]);
      if (pe >= e) break;
      __vm_wait32(&jacl_gc_parked[i], pe, -1);
    }
  }
  __vm_atomic_store32(&jacl_gc_stopped, 1);
  long swept = temen_gc_collect();
  __vm_atomic_store32(&jacl_gc_stopped, 0);
  __vm_atomic_store32(&jacl_gc_collector, -1);
  __vm_atomic_store32(&jacl_gc_done, e);
  __vm_atomic_store32(&jacl_gc_lock, 0);
  __vm_notify(&jacl_gc_done, JACL_MAX_WORKERS);
  return swept;
}

#endif /* JACL_SINGLE_THREADED */

/* ---- Heap init, bounds, allocation & telemetry ---- */
void jacl_heap_init(void) {
  jacl_gc_zeroized_cells = 0;
  jacl_prov_reset();
#ifndef JACL_SINGLE_THREADED
  __vm_vcpu_tls_set(0);
  for (int w = 0; w < JACL_MAX_WORKERS; w++) {
    jacl_gc_active[w] = 0;
    jacl_gc_parked[w] = 0;
    jacl_gc_in_task[w] = 0;
    jacl_gc_handoff[w] = 0;
    jacl_gc_swept[w] = 0;
  }
  jacl_gc_epoch = 0;
  jacl_gc_done = 0;
  jacl_gc_lock = 0;
  jacl_gc_collector = -1;
  jacl_gc_stopped = 0;
  jacl_gc_violations = 0;
  jacl_gc_active[0] = 1;
#endif

  uint64_t base = jacl_dyn_choose_base();
  if (base) {
    jacl_dyn_base = base;
#ifdef JACL_HEAP_BYTES
    jacl_dyn_enabled = 0;
    uint64_t arena = base + JACL_DYN_GC_ARENA_OFF;
    jacl_gc_arena_lo = arena;
    (void)temen_gc_init((size_t)arena, (size_t)(arena + (uint64_t)JACL_HEAP_BYTES));
#else
    jacl_dyn_enabled = 1;
    uint64_t arena = base + JACL_DYN_GC_ARENA_OFF;
    jacl_gc_arena_lo = arena;
    (void)temen_gc_init((size_t)arena, 0);
#endif
  }

  TemenGcHooks hooks;
  hooks.val_to_ptr = jacl_gc_val_to_ptr;
  hooks.trace = jacl_gc_trace;
  hooks.finalize = jacl_gc_finalize;
  hooks.root_scan = jacl_gc_root_scan;
  hooks.budget_charge = 0;
  temen_gc_set_hooks(&hooks);
  temen_gc_pin_reset();
  jacl_heap_inited = 1;
}

long jacl_heap_lo(void) {
  if (!jacl_heap_inited) jacl_heap_init();
  return (long)jacl_gc_arena_lo;
}

long jacl_heap_hi(void) {
  if (!jacl_heap_inited) jacl_heap_init();
  return (long)(jacl_gc_arena_lo + (uint64_t)temen_gc_mapped_bytes());
}

__attribute__((noinline, noreturn)) static void jacl_heap_exhausted(void) {
  jacl_sched_try_oom_abort();
  __builtin_trap();
}

__attribute__((noinline))
void *jacl_alloc(uint32_t obj_type, uint32_t payload) {
  if (!jacl_heap_inited) jacl_heap_init();
  uint32_t req = (uint32_t)sizeof(JaclObj) + payload;
  uint32_t cell = (req + (JACL_GRANULE - 1u)) & ~(JACL_GRANULE - 1u);
  if (!jacl_task_charge_mem(cell)) jacl_heap_exhausted();

  uint32_t gc_flags = (obj_type == JOBJ_BLOB || obj_type == JOBJ_STR) ? TEMEN_GC_FLAG_LEAF : 0u;
  JaclObj *o = 0;

#ifdef JACL_SINGLE_THREADED
  o = (JaclObj *)temen_gc_alloc(req, (uint16_t)obj_type, gc_flags);
#else
  jacl_gc_safepoint();
  int w = jacl_gc_self();
  if (__vm_atomic_load32(&jacl_gc_stopped) && w != __vm_atomic_load32(&jacl_gc_collector)) {
    __vm_atomic_add32(&jacl_gc_violations, 1);
  }
  o = (JaclObj *)temen_gc_alloc(req, (uint16_t)obj_type, gc_flags | TEMEN_GC_FLAG_NO_GC);
  int empty_gcs = 0;
  while (!o) {
    size_t prev_mapped = temen_gc_mapped_bytes();
    long r = jacl_gc_collect();
    o = (JaclObj *)temen_gc_alloc(req, (uint16_t)obj_type, gc_flags | TEMEN_GC_FLAG_NO_GC);
    if (o) break;
    if (r < 0) continue; /* another worker collected; retry without charging OOM budget */
    if (r == 0 && temen_gc_mapped_bytes() == prev_mapped) {
      if (++empty_gcs >= 2) break;
    } else {
      empty_gcs = 0;
    }
  }
#endif

  if (!o) jacl_heap_exhausted();
  o->size = cell;
  o->obj_type = (uint8_t)obj_type;
  o->mark = 0;
  o->_rsv = 0;
  return o;
}

long jacl_live_count(void) {
  return temen_gc_live_count();
}
#endif /* JACL_NATIVE_SHIM */
