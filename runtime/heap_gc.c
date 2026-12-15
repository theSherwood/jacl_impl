/* heap_gc.c — JACL runtime heap allocator + conservative non-moving GC.
 *
 * Allocator (P3.4a — per-vCPU heaps): the backing region is carved into fixed-size
 * **regions**; each worker (vCPU) owns a current region and bump-allocates within it
 * with **no lock** (only the owner touches its bump pointer and its size-class free
 * lists). The sole cross-worker synchronization on the allocation path is claiming a
 * fresh region from a shared pool — one `__vm_atomic_add`, amortized once per region.
 * The current worker is the per-vCPU TLS word (`__vm_vcpu_tls_get`, seeded by temen to
 * a dense vCPU id), so a fiber that migrated under work-stealing allocates into the
 * vCPU it is *currently* on. The main thread is vCPU 0, so the single-thread path is
 * unchanged. (This replaces P1's single global bump + free lists.)
 *
 * GC: conservative, non-moving mark-sweep. Roots come from the temen `gc.roots` op
 * (__vm_gc_roots) — the words on the control stack/registers that point into the
 * heap. Heap edges are traced conservatively (each live cell's payload words are
 * scanned for candidate object-starts). Non-moving ⇒ found pointers stay valid; the
 * sweep returns each unmarked cell to its owning worker's size-class free list, and a
 * region left with no live cell at all to the shared pool, so any size can reuse it.
 * Multi-vCPU stop-the-world quiescing is P3.4c; until then the only safe point is the
 * single thread's allocation call, exactly as in P2.
 *
 * Heap iteration (live_count, mark-clear, sweep) walks the per-granule **object-start
 * bitmap** rather than `off += size`: with per-worker regions the live cells are no
 * longer one contiguous run (region tails and unclaimed regions are gaps), but every
 * allocated cell still has exactly one start bit, so the bitmap is the authoritative
 * iterator. A free cell keeps its start bit (its header says JOBJ_FREE), which is what lets
 * each sweep rebuild the free lists from the bitmap; a reclaimed region clears all of its.
 *
 * Backing store: a large static region (no window growth yet). Swapping the chunk
 * source to __vm_map-grown window pages is a localized follow-up that needs the
 * powerbox harness (the Memory capability); the algorithm is unchanged.
 */
#include "jaclrt.h"
#include <stdint.h>
#include <string.h>

/* temen §12 atomics + futex, the per-vCPU TLS register, and fiber suspend (temen-llvm
 * lowers these). The TLS word is seeded to a dense vCPU id (root 0, children
 * sequential) and read at the execution point, so it is the current worker's index
 * even across fiber migration. */
long __vm_atomic_add(void *p, long v);                    /* returns the previous value */
int  __vm_atomic_add32(void *p, int v);
int  __vm_atomic_load32(void *p);
void __vm_atomic_store32(void *p, int v);
int  __vm_atomic_cas32(void *p, int expected, int desired);   /* returns the previous value */
int  __vm_wait32(void *p, int expected, long timeout_ns);     /* 0 woken / 1 mismatch / 2 timeout */
int  __vm_notify(void *p, int count);                         /* number woken */
long __vm_vcpu_tls_get(void);
long __vm_fiber_suspend(long value);                          /* suspend the running task fiber */
long __vm_map(long off, long len, int prot);                  /* AddressSpace op 0 (map anon pages) */

#define JACL_GRANULE      16u
#define JACL_MAX_CLASS    1024u         /* cells <= this get an exact-size free list */
#define JACL_NCLASS       (JACL_MAX_CLASS / JACL_GRANULE)   /* 64 classes */

#define JACL_REGION_BYTES (1u << 16)    /* 64 KiB per-worker allocation region */
#define JACL_MAX_WORKERS  64            /* vCPU ids 0 .. JACL_MAX_WORKERS-1 */
#define JACL_REGION_NONE  0xFFFFFFFFu   /* "shared pool exhausted" sentinel base */

#ifdef JACL_HEAP_BYTES
/* Explicit fixed-size build (e.g. translate_runtime_heap GC-pressure tests): keep the exact
 * static array size and disable dynamic growth so pressure triggers deterministically. */
#define JACL_HEAP_FIXED        1
#define JACL_HEAP_STATIC_BYTES JACL_HEAP_BYTES
#define JACL_HEAP_MAX_BYTES    JACL_HEAP_BYTES
#else
/* Default build (jacl_impl#161): a tiny 1 MiB static fallback slab + a vm_map-grown contiguous
 * heap (2 MiB initial, growing geometrically on demand up to 256 MiB or host Budget.mem). */
#define JACL_HEAP_FIXED        0
#define JACL_HEAP_STATIC_BYTES (1u << 20)
#define JACL_HEAP_INIT_BYTES   (2u << 20)
#define JACL_HEAP_MAX_BYTES    (256u << 20)
#endif
#define JACL_NREGIONS     (JACL_HEAP_MAX_BYTES / JACL_REGION_BYTES)

/* Dynamic VA layout above `window_end + 16 MiB` (leaving 16 MiB of sbrk/C/Nim heap headroom so
 * co-linked apps like examples/app never collide with JACL's dynamic memory). Ordered compactly
 * so wasm32's growable BytecodeMem stays small; unir_map sits above the heap (native/Unir only). */
#define JACL_DYN_SBRK_HEADROOM  (16ul << 20)
#define JACL_DYN_TASK_OFF       (0ul << 20)    /* 64 * 64 KiB = 4 MiB VA (mapped lazily per slot) */
#define JACL_DYN_GEN_OFF        (4ul << 20)    /* 32 * 64 KiB = 2 MiB VA (mapped lazily per slot) */
#define JACL_DYN_VCPU_OFF       (6ul << 20)    /* 32 * 64 KiB = 2 MiB VA (pool + batch stacks) */
#define JACL_DYN_STARTMAP_OFF   (8ul << 20)    /* 2 MiB VA (covers 256 MiB heap, mapped lazily) */
#define JACL_DYN_HEAP_OFF       (10ul << 20)   /* 256 MiB VA (2 MiB initial, grows geometrically) */
#define JACL_DYN_UNIR_POOL_OFF  (266ul << 20)  /* 16 MiB VA for unir_host_alloc (lazy 1 MiB slabs) */
#define JACL_DYN_UNIR_MAP_OFF   (284ul << 20)  /* 16 MiB VA for unir SharedRegion mappings */

static uint8_t  jacl_heap_static[JACL_HEAP_STATIC_BYTES] __attribute__((aligned(16)));
/* object-start bitmap: 1 bit per granule. A region spans a whole number of bitmap
 * bytes (64 KiB / 16 / 8 = 512), so distinct workers never share a bitmap byte. */
static uint8_t  jacl_startmap_static[JACL_HEAP_STATIC_BYTES / JACL_GRANULE / 8];
static uint8_t *jacl_heap_base;
static uint8_t *jacl_startmap_base;
static int32_t  jacl_heap_cap;          /* currently committed heap capacity in bytes */
static uint32_t jacl_startmap_mapped;   /* currently committed startmap bytes */
static uint64_t jacl_dyn_base;          /* chosen dynamic VA base (0 if unavailable) */
static int32_t  jacl_dyn_enabled;       /* 1 iff vm_map succeeded for dynamic heap & stacks */
static int32_t  jacl_heap_grow_lock;

/* shared region pool: a monotonic byte cursor bumped via CAS (never overshoots jacl_heap_cap),
 * plus the owning worker of each handed-out region (so the sweep returns a cell to its owner).
 *
 * `jacl_region_free[r]` is 1 for a region below the cursor that a sweep found with no live
 * cell and handed back (jacl #159). Region 0 is never handed back (offset 0 is the null sentinel). */
static int32_t  jacl_region_bump;
static uint8_t  jacl_region_owner[JACL_NREGIONS];
static int32_t  jacl_region_free[JACL_NREGIONS];

static uint32_t jacl_region_hwm(void) {
  uint32_t b = (uint32_t)__vm_atomic_load32(&jacl_region_bump);
  uint32_t cap = (uint32_t)__vm_atomic_load32(&jacl_heap_cap);
  return b > cap ? cap : b;
}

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

/* Shared helpers for sched.c, fiber.c, and chan_unir.c (unity-included). */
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

/* per-worker (per-vCPU) heap: a current bump region + exact-size free lists. Only the
 * owning worker reads/writes its own entry on the allocation fast path (lock-free);
 * the sweep (STW, all workers quiesced) is the only other writer. */
typedef struct {
  uint32_t bump;                        /* next fresh byte offset in the current region */
  uint32_t limit;                       /* end offset of the current region */
  uint32_t freelist[JACL_NCLASS + 1];   /* per-class swept-cell stacks (0 = empty) */
} JaclWorker;
static JaclWorker jacl_worker[JACL_MAX_WORKERS];

/* ---- multi-vCPU stop-the-world quiesce (P3.4c) ----
 * A pure-guest futex barrier (temen GC.md §2.1) over the fiber scheduler. Roots live on
 * task **fibers**, and the GC safepoint **suspends** the running task back to its worker's
 * scheduler loop (suspend flushes live roots onto the fiber's control stack, so gc.roots
 * scans them — temen scans every *suspended* fiber + the collector, GC.md §3.1; a worker
 * merely blocked in a futex on its bare stack is NOT scanned, which is why the safepoint
 * must suspend, not just park). The scheduler loop then parks the (root-free) vCPU.
 *
 * A collection is "in progress" iff epoch != done. Each per-worker slot has a single
 * writer (the worker), so no RMW is needed there. `lock` (CAS) elects one collector;
 * `stopped` is 1 only inside the stopped window (the mutual-exclusion probe). */
static int32_t jacl_gc_active[JACL_MAX_WORKERS];   /* worker is in the quiesce set */
static int32_t jacl_gc_parked[JACL_MAX_WORKERS];   /* highest epoch this worker has parked FOR (monotonic) */
static int32_t jacl_gc_in_task[JACL_MAX_WORKERS];  /* worker is currently running a task fiber */
static int32_t jacl_gc_epoch;
static int32_t jacl_gc_done;
static int32_t jacl_gc_lock;
static int32_t jacl_gc_collector = -1;
static int32_t jacl_gc_stopped;
static int32_t jacl_gc_violations;
/* #142 handoff: set by a task fiber that won the collector election, consumed by that
 * worker's own scheduler loop (which then runs the collection on the OS thread). */
static int32_t jacl_gc_handoff[JACL_MAX_WORKERS];
static long    jacl_gc_swept[JACL_MAX_WORKERS];   /* the collection's result, across the suspend */
/* sched.c: wakes every idle worker, so each answers a collection at its loop's top. */
static void pool_wake(void);

/* The current worker (vCPU) index: the per-vCPU TLS word temen seeds to a dense id. */
static int jacl_gc_self(void) {
  int w = (int)__vm_vcpu_tls_get();
  return (w < 0 || w >= JACL_MAX_WORKERS) ? 0 : w;
}

/* a free cell stores the next free offset in the word right after its header */
static inline uint32_t* free_next_slot(JaclObj* o) { return (uint32_t*)((uint8_t*)o + sizeof(JaclObj)); }

static inline uint32_t round_granule(uint32_t n) { return (n + (JACL_GRANULE - 1)) & ~(JACL_GRANULE - 1); }

static inline void startbit_set(uint32_t off)   { uint32_t g = off / JACL_GRANULE; jacl_startmap_base[g >> 3] |=  (uint8_t)(1u << (g & 7)); }
static inline int  startbit_test(uint32_t off)  { uint32_t g = off / JACL_GRANULE; return (jacl_startmap_base[g >> 3] >> (g & 7)) & 1; }

/* ---- in-window shadow root stack & C allocation pin stack (jacl_impl#304) ----
 * Replaces retired temen `gc.roots`: each worker holds the head of its currently-running
 * `JaclRootFrame` chain (swapped per fiber in sched.c/fiber.c), plus a short per-worker pin
 * stack that keeps intermediate cells allocated inside multi-alloc C runtime calls (rrb_vec,
 * hamt, flatbuf, …) alive until the C call returns. */
#define JACL_PIN_CAP 256u
static JaclRootFrame *jacl_root_head[JACL_MAX_WORKERS];
static long           jacl_pins[JACL_MAX_WORKERS][JACL_PIN_CAP];
static uint32_t       jacl_pin_sp[JACL_MAX_WORKERS];
static uint32_t       jacl_pin_depth[JACL_MAX_WORKERS];

__attribute__((noinline))
void jacl_root_enter(JaclRootFrame *frame) {
  int w = jacl_gc_self();
  frame->prev = jacl_root_head[w];
  frame->count = 0;
  jacl_root_head[w] = frame;
}

__attribute__((noinline))
void jacl_root_leave(JaclRootFrame *frame) {
  int w = jacl_gc_self();
  jacl_root_head[w] = frame->prev;
}

__attribute__((noinline))
JaclRootFrame *jacl_root_swap(JaclRootFrame *next) {
  int w = jacl_gc_self();
  JaclRootFrame *old = jacl_root_head[w];
  jacl_root_head[w] = next;
  return old;
}

__attribute__((noinline))
uint32_t jacl_pin_scope_enter(void) {
  int w = jacl_gc_self();
  jacl_pin_depth[w]++;
  return jacl_pin_sp[w];
}

__attribute__((noinline))
void jacl_pin_scope_leave(uint32_t saved_sp) {
  int w = jacl_gc_self();
  jacl_pin_sp[w] = saved_sp;
  if (jacl_pin_depth[w] > 0) jacl_pin_depth[w]--;
}

void jacl_gc_mark_root_chain(JaclRootFrame *head) {
  for (JaclRootFrame *f = head; f; f = f->prev) {
    uint64_t n = f->count;
    const int64_t *slots = (const int64_t *)(f + 1);
    for (uint64_t i = 0; i < n; i++) jacl_gc_mark_word((long)slots[i]);
  }
}

static long jacl_gc_zeroized_cells;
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
  long lo = jacl_heap_lo(), hi = jacl_heap_hi();
  long p = (long)(v & JACL_PAYLOAD_MASK);
  if (p < lo || p >= hi) return;
  JaclObj *o = (JaclObj *)(uintptr_t)p;
  if (o->obj_type == JOBJ_FREE) return;
  o->mark |= JOBJ_SECRET;
  if (jaclrt_type_index(v) == 0x1E) {
    /* Flat scalar buffer: also mark its backing JOBJ_BLOB data cell secret (#326). */
    JaclVal *h = (JaclVal *)jacl_obj_payload(o);
    long bp = (long)(h[2] & JACL_PAYLOAD_MASK);
    if (bp >= lo && bp < hi) {
      JaclObj *bo = (JaclObj *)(uintptr_t)bp;
      if (bo->obj_type != JOBJ_FREE) bo->mark |= JOBJ_SECRET;
    }
  }
}

void __vm_vcpu_tls_set(long v);
void jacl_heap_init(void) {
  jacl_gc_zeroized_cells = 0;
  jacl_prov_reset();
  /* The main vCPU is worker 0. The TLS word is the worker index everywhere (jacl_gc_self,
   * jacl_sched_self), so set it rather than trust the engine's seed: a §14 child domain's root
   * vCPU is not seeded 0 by every engine (the tree-walker numbers vCPUs across domains). */
  __vm_vcpu_tls_set(0);
#if !JACL_HEAP_FIXED
  if (jacl_dyn_enabled && jacl_heap_base) {
    memset(jacl_startmap_base, 0, jacl_startmap_mapped);
  } else {
    uint64_t base = jacl_dyn_choose_base();
    uint32_t sm_init = 65536u;
    if (base &&
        __vm_map((long)(base + JACL_DYN_STARTMAP_OFF), (long)sm_init, 3) == 0 &&
        __vm_map((long)(base + JACL_DYN_HEAP_OFF), (long)JACL_HEAP_INIT_BYTES, 3) == 0) {
      jacl_dyn_base = base;
      jacl_dyn_enabled = 1;
      jacl_startmap_base = (uint8_t *)(uintptr_t)(base + JACL_DYN_STARTMAP_OFF);
      jacl_startmap_mapped = sm_init;
      jacl_heap_base = (uint8_t *)(uintptr_t)(base + JACL_DYN_HEAP_OFF);
      __vm_atomic_store32(&jacl_heap_cap, (int32_t)JACL_HEAP_INIT_BYTES);
    } else {
      jacl_dyn_enabled = 0;
      jacl_heap_base = jacl_heap_static;
      jacl_startmap_base = jacl_startmap_static;
      jacl_startmap_mapped = (uint32_t)sizeof(jacl_startmap_static);
      __vm_atomic_store32(&jacl_heap_cap, (int32_t)JACL_HEAP_STATIC_BYTES);
      memset(jacl_startmap_static, 0, sizeof(jacl_startmap_static));
    }
  }
#else
  jacl_dyn_enabled = 0;
  jacl_heap_base = jacl_heap_static;
  jacl_startmap_base = jacl_startmap_static;
  jacl_startmap_mapped = (uint32_t)sizeof(jacl_startmap_static);
  __vm_atomic_store32(&jacl_heap_cap, (int32_t)JACL_HEAP_STATIC_BYTES);
  memset(jacl_startmap_static, 0, sizeof(jacl_startmap_static));
#endif
  __vm_atomic_store32(&jacl_region_bump, 0);
  __vm_atomic_store32(&jacl_heap_grow_lock, 0);
  for (int w = 0; w < JACL_MAX_WORKERS; w++) {
    jacl_worker[w].bump = 0;
    jacl_worker[w].limit = 0;
    for (uint32_t i = 0; i <= JACL_NCLASS; i++) jacl_worker[w].freelist[i] = 0;
    if (w != 0) jacl_root_head[w] = 0;
    jacl_pin_sp[w] = 0;
    jacl_pin_depth[w] = 0;
  }
  memset(jacl_region_owner, 0, sizeof(jacl_region_owner));
  memset(jacl_region_free, 0, sizeof(jacl_region_free));
  /* quiesce state: the main thread is worker 0 and joins the quiesce set */
  for (int w = 0; w < JACL_MAX_WORKERS; w++) { jacl_gc_active[w] = 0; jacl_gc_parked[w] = 0; jacl_gc_in_task[w] = 0;
                                             jacl_gc_handoff[w] = 0; jacl_gc_swept[w] = 0; }
  jacl_gc_epoch = 0; jacl_gc_done = 0; jacl_gc_lock = 0; jacl_gc_collector = -1;
  jacl_gc_stopped = 0; jacl_gc_violations = 0;
  jacl_gc_active[jacl_gc_self()] = 1;
}

/* temen-llvm rejects a *constant* ptrtoint of a global address; route the cast
   through a noinline helper so it is a runtime instruction (Phase-0 finding). */
__attribute__((noinline)) static long jacl_pti(void *p) { return (long)p; }
long jacl_heap_lo(void) {
  if (!jacl_heap_base) jacl_heap_init();
  return jacl_pti(jacl_heap_base);
}
long jacl_heap_hi(void) {
  if (!jacl_heap_base) jacl_heap_init();
  return jacl_pti(jacl_heap_base + (uint32_t)__vm_atomic_load32(&jacl_heap_cap));
}

/* Grow the dynamic vm_map heap by at least `min_bytes` (geometrically up to 16 MiB chunks,
 * shrinking the step if host Budget.mem rejects a large chunk). Returns 1 if capacity grew. */
static int jacl_heap_grow(uint32_t min_bytes, uint32_t seen_cap) {
#if JACL_HEAP_FIXED
  (void)min_bytes; (void)seen_cap;
  return 0;
#else
  if (!jacl_dyn_enabled) return 0;
  while (__vm_atomic_cas32(&jacl_heap_grow_lock, 0, 1) != 0) {}
  uint32_t cur = (uint32_t)__vm_atomic_load32(&jacl_heap_cap);
  if (cur > seen_cap) {
    __vm_atomic_store32(&jacl_heap_grow_lock, 0);
    return 1;
  }
  uint32_t need = (min_bytes + (JACL_REGION_BYTES - 1)) & ~(JACL_REGION_BYTES - 1);
  if (need < JACL_REGION_BYTES) need = JACL_REGION_BYTES;
  if (cur >= JACL_HEAP_MAX_BYTES || need > JACL_HEAP_MAX_BYTES - cur) {
    __vm_atomic_store32(&jacl_heap_grow_lock, 0);
    return 0;
  }
  uint32_t avail = JACL_HEAP_MAX_BYTES - cur;
  uint32_t delta = cur < (16u << 20) ? cur : (16u << 20);
  if (delta < need) delta = need;
  if (delta > avail) delta = avail;
  int ok = 0;
  while (delta >= need) {
    uint32_t next_cap = cur + delta;
    uint32_t sm_need = ((next_cap / JACL_GRANULE / 8u) + 0xFFFFu) & ~0xFFFFu;
    int sm_ok = 1;
    if (sm_need > jacl_startmap_mapped) {
      uint32_t sm_add = sm_need - jacl_startmap_mapped;
      if (__vm_map((long)(jacl_dyn_base + JACL_DYN_STARTMAP_OFF + jacl_startmap_mapped),
                   (long)sm_add, 3) == 0) {
        jacl_startmap_mapped = sm_need;
      } else {
        sm_ok = 0;
      }
    }
    if (sm_ok && __vm_map((long)(jacl_dyn_base + JACL_DYN_HEAP_OFF + cur), (long)delta, 3) == 0) {
      __vm_atomic_store32(&jacl_heap_cap, (int32_t)next_cap);
      ok = 1;
      break;
    }
    if (delta == need) break;
    uint32_t half = (delta / 2u) & ~(JACL_REGION_BYTES - 1);
    delta = half >= need ? half : need;
  }
  __vm_atomic_store32(&jacl_heap_grow_lock, 0);
  return ok;
#endif
}

/* Claim `bytes` (rounded up to whole regions) from the shared pool: a run of regions a
 * sweep handed back, else fresh ones from a single CAS bump (never overshoots jacl_heap_cap).
 * Marks each claimed region as owned by `w` and returns the base offset, or JACL_REGION_NONE
 * when the currently committed pool is exhausted. */
static uint32_t jacl_grab_regions(int w, uint32_t bytes) {
  uint32_t need = round_granule(bytes);
  need = (need + (JACL_REGION_BYTES - 1)) & ~(JACL_REGION_BYTES - 1);
  uint32_t k = need / JACL_REGION_BYTES;
  /* 1. a run of k handed-back regions. Each is taken by CAS (other workers claim too), and a
   *    partly-taken run is given back. Region 0 is never free, so the scan starts at 1. */
  uint32_t top = jacl_region_hwm() / JACL_REGION_BYTES;
  for (uint32_t r = 1; r + k <= top; r++) {
    if (!__vm_atomic_load32(&jacl_region_free[r])) continue;
    uint32_t got = 0;
    while (got < k && __vm_atomic_cas32(&jacl_region_free[r + got], 1, 0) == 1) got++;
    if (got == k) {
      for (uint32_t i = 0; i < k; i++) jacl_region_owner[r + i] = (uint8_t)w;
      return r * JACL_REGION_BYTES;
    }
    for (uint32_t i = 0; i < got; i++) __vm_atomic_store32(&jacl_region_free[r + i], 1);
    r += got;
  }
  /* 2. fresh regions past the cursor (CAS so a failed claim never skips regions before growth) */
  for (;;) {
    uint32_t cap = (uint32_t)__vm_atomic_load32(&jacl_heap_cap);
    uint32_t cur = (uint32_t)__vm_atomic_load32(&jacl_region_bump);
    if (cur > cap || need > cap - cur) return JACL_REGION_NONE;
    if (__vm_atomic_cas32(&jacl_region_bump, (int32_t)cur, (int32_t)(cur + need)) == (int32_t)cur) {
      for (uint32_t off = cur; off < cur + need; off += JACL_REGION_BYTES)
        jacl_region_owner[off / JACL_REGION_BYTES] = (uint8_t)w;
      return cur;
    }
  }
}

/* noinline is load-bearing for conservative GC: if the allocator is inlined into
 * the program, the optimizer can constant-fold object addresses (a deterministic
 * bump sequence over a static heap), so "roots" become rematerialized constants
 * that are never live pointers on the stack — invisible to gc.roots. A separately
 * compiled runtime (the real backend) is opaque by construction; noinline
 * reproduces that opacity here. */
/* Try to obtain a cell offset of `cell` bytes for the current worker — from its
 * exact-size free list, its current region's bump, or a freshly claimed region.
 * Returns 0 (the null sentinel offset) when the shared pool is exhausted. */
static uint32_t jacl_alloc_off(uint32_t cell) {
  int w = jacl_gc_self();
  /* Mutual-exclusion probe: we are about to mutate the heap (bump / free list / region
   * grab / start bitmap). The safepoint at jacl_alloc entry suspends any mutator while a
   * collection runs, so reaching here means the world is NOT stopped — unless it is the
   * collector itself (which never reaches here: collect_stw does not allocate). A non-zero
   * count is a real STW violation (concurrent mutation during a collection). */
  if (__vm_atomic_load32(&jacl_gc_stopped) && w != __vm_atomic_load32(&jacl_gc_collector))
    __vm_atomic_add32(&jacl_gc_violations, 1);
  JaclWorker* wh = &jacl_worker[w];
  uint32_t cls = cell / JACL_GRANULE;

  /* 1. exact-size free list — reuse a swept cell (single-owner, no lock) */
  if (cls <= JACL_NCLASS && wh->freelist[cls]) {
    uint32_t off = wh->freelist[cls];
    JaclObj* fo = (JaclObj*)&jacl_heap_base[off];
    wh->freelist[cls] = *free_next_slot(fo);
    return off;
  }
  /* 2. bump within the worker's current region (lock-free fast path) */
  if (wh->bump + cell <= wh->limit) {
    uint32_t off = wh->bump;
    wh->bump += cell;
    return off;
  }
  /* 3. a large cell gets its own dedicated run of regions (never a TLAB) */
  if (cell > JACL_REGION_BYTES) {
    uint32_t base = jacl_grab_regions(w, cell);
    if (base == JACL_REGION_NONE) return 0;
    if (base == 0) {
      /* Region 0 reserves offset 0 as the null sentinel; never place a large cell at offset 0. */
      base = jacl_grab_regions(w, cell);
      if (base == JACL_REGION_NONE) return 0;
    }
    return base;
  }
  /* 4. refill: claim a fresh region from the shared pool, then bump */
  uint32_t base = jacl_grab_regions(w, JACL_REGION_BYTES);
  if (base == JACL_REGION_NONE) return 0;
  if (base == 0 && JACL_GRANULE + cell > JACL_REGION_BYTES) {
    /* Region 0 only has (JACL_REGION_BYTES - JACL_GRANULE) usable bytes; take a full region. */
    base = jacl_grab_regions(w, JACL_REGION_BYTES);
    if (base == JACL_REGION_NONE) return 0;
  }
  wh->limit = base + JACL_REGION_BYTES;
  wh->bump  = (base == 0) ? JACL_GRANULE : base;   /* reserve offset 0 as the null sentinel */
  uint32_t off = wh->bump;
  wh->bump += cell;
  return off;
}

/* ---- worker lifecycle + safepoints (the quiesce protocol) ---- */

/* A worker (vCPU) joins the quiesce set before it allocates; it leaves before it
 * blocks on anything that is not a GC safepoint (thread_join, a long host call) or
 * exits, so the collector never waits on a worker that cannot answer a stop. */
void jacl_gc_worker_register(void) {
  int w = jacl_gc_self();
  __vm_atomic_store32(&jacl_gc_in_task[w], 0);
  __vm_atomic_store32(&jacl_gc_active[w], 1);   /* parked-epoch is monotonic; never reset (ids are not reused) */
}
void jacl_gc_worker_unregister(void) {
  int w = jacl_gc_self();
  __vm_atomic_store32(&jacl_gc_active[w], 0);
  /* A collector waiting for us to park waits on `parked`: move it, so a wait that began after it
   * read `active` still ends. Any collection in progress has its epoch, so it counts as parked
   * (the order stays monotonic, and a later collection still needs a fresh park). */
  __vm_atomic_store32(&jacl_gc_parked[w], __vm_atomic_load32(&jacl_gc_epoch));
  __vm_notify(&jacl_gc_parked[w], 1);
}

/* The scheduler tells the runtime when it is running a task fiber: only then may a
 * safepoint suspend (there is a scheduler resume to return to). */
void jacl_gc_task_begin(void) { __vm_atomic_store32(&jacl_gc_in_task[jacl_gc_self()], 1); }
void jacl_gc_task_end(void)   { __vm_atomic_store32(&jacl_gc_in_task[jacl_gc_self()], 0); }

/* The elected collector's work (barrier + mark-sweep + publish); defined below. */
static inline __attribute__((always_inline)) long jacl_gc_quiesce_and_sweep(int w);

/* Task safepoint (called from jacl_alloc and from compiler-inserted loop back-edges):
 * if a collection is in progress and we are a mutator task (not the collector), SUSPEND
 * the running fiber back to the scheduler — which flushes our live roots onto the fiber
 * control stack and yields the vCPU so its scheduler can park. On resume the collection
 * is over and we continue. */
void jacl_gc_safepoint(void) {
  int w = jacl_gc_self();
  if (__vm_atomic_load32(&jacl_gc_epoch) == __vm_atomic_load32(&jacl_gc_done)) return;
  if (!__vm_atomic_load32(&jacl_gc_in_task[w])) return;   /* not in a fiber: scheduler will park us */
  if (w == __vm_atomic_load32(&jacl_gc_collector)) return; /* the collector drives the collection */
  __vm_fiber_suspend(0);                                 /* yield to the scheduler for the duration */
}

/* Scheduler-loop safepoint (called at the loop top, between tasks): if a collection is
 * in progress, park the (root-free) vCPU until it finishes. Publishing parked[w]=1 here
 * means this worker's task is suspended and its vCPU is quiesced.
 *
 * Refuses in-task: a vCPU with a RUNNING fiber must quiesce by SUSPENDING that fiber
 * (jacl_gc_safepoint) — the fiber switch spills its registers into the scanned table —
 * never by parking (the collector's gc.roots would fault on a fiber running on another
 * vCPU, and the fiber's roots would be unscanned). The worker parks once the suspend
 * unwinds to its bare loop (in_task=0). */
void jacl_gc_worker_park_if_requested(void) {
  int w = jacl_gc_self();
  /* Refuse in-task: a vCPU with a RUNNING fiber quiesces by SUSPENDING that fiber
   * (jacl_gc_safepoint) — the fiber switch spills its registers into the scanned
   * table — never by parking (the collector's gc.roots would fault on a fiber
   * running on another vCPU, and the fiber's roots would go unscanned). The worker
   * parks once the suspend unwinds to its bare loop (in_task=0). */
  if (__vm_atomic_load32(&jacl_gc_in_task[w])) return;
  /* Our own task won the collector election and suspended, handing us the collection
   * (jacl #142): run it HERE, on this vCPU's OS thread, so the quiesce wait blocks the
   * thread rather than parking a fiber. */
  if (__vm_atomic_load32(&jacl_gc_handoff[w])) {
    __vm_atomic_store32(&jacl_gc_handoff[w], 0);
    jacl_gc_swept[w] = jacl_gc_quiesce_and_sweep(w);
    return;
  }
  /* Never park while we hold the collection: only we can publish the `done` a park
   * waits for, so parking here would be waiting on ourselves. */
  if (w == __vm_atomic_load32(&jacl_gc_collector)) return;
  int e = __vm_atomic_load32(&jacl_gc_epoch);
  if (e == __vm_atomic_load32(&jacl_gc_done)) return;
  /* publish "parked for epoch e" — monotonic, so a later collection can't mistake a
   * stale flag from this cycle for a fresh park (the sticky-boolean bug). */
  __vm_atomic_store32(&jacl_gc_parked[w], e);
  __vm_notify(&jacl_gc_parked[w], 1);
  for (;;) {
    int d = __vm_atomic_load32(&jacl_gc_done);
    if (d == e) break;
    __vm_wait32(&jacl_gc_done, d, -1);   /* until the collector publishes `done` */
  }
}

long jacl_gc_violation_count(void) { return __vm_atomic_load32(&jacl_gc_violations); }

void jacl_gc_reset_pins(void) {
  int pw = jacl_gc_self();
  jacl_pin_depth[pw] = 0;
  jacl_pin_sp[pw] = 0;
}

/* The heap is exhausted: a collection reclaimed nothing and no cell fits. Every caller writes
 * into the cell it gets back — often immediately, often deep inside the HAMT or vector code —
 * so returning NULL turned out-of-memory into a write through address 0 (jacl #159). For a
 * spawned task (e.g. a REPL line, #217), abort only that job with `<error: out of memory>` so
 * the shell and sibling jobs survive and the next GC reclaims its allocations; otherwise stop
 * the guest here with this function's name on the backtrace. */
__attribute__((noinline, noreturn)) static void jacl_heap_exhausted(void) {
  jacl_sched_try_oom_abort();
  __builtin_trap();
}

__attribute__((noinline))
void* jacl_alloc(uint32_t obj_type, uint32_t payload) {
  if (!jacl_heap_base) jacl_heap_init();
  uint32_t cell = round_granule((uint32_t)sizeof(JaclObj) + payload);
  if (!jacl_task_charge_mem(cell)) jacl_heap_exhausted();
  jacl_gc_safepoint();                                 /* yield if another worker is collecting */
  uint32_t off = jacl_alloc_off(cell);
  for (int tries = 0; !off && tries < 64; tries++) {
    /* Out of room: first run a stop-the-world collection; if that leaves no fit, grow the
     * vm_map-backed heap (jacl_impl#161) and retry before trapping in jacl_heap_exhausted. */
    uint32_t seen_cap = (uint32_t)__vm_atomic_load32(&jacl_heap_cap);
    long r = jacl_gc_collect();
    off = jacl_alloc_off(cell);
    if (off) break;
    if (jacl_heap_grow(cell, seen_cap)) {
      off = jacl_alloc_off(cell);
      if (off) break;
      continue;
    }
    if (r == 0) break;                                 /* collected, reclaimed nothing, cannot grow → OOM */
    /* r < 0: another worker collected; retry. r > 0: reclaimed but no fit yet; retry/bound. */
  }
  if (!off) jacl_heap_exhausted();
  JaclObj* o = (JaclObj*)&jacl_heap_base[off];
  o->size = cell;
  o->obj_type = (uint8_t)obj_type;
  o->mark = 0;
  o->_rsv = 0;
  memset(jacl_obj_payload(o), 0, cell - (uint32_t)sizeof(JaclObj));
  startbit_set(off);
  int pw = jacl_gc_self();
  if (jacl_pin_depth[pw] > 0 && jacl_pin_sp[pw] < JACL_PIN_CAP) {
    jacl_pins[pw][jacl_pin_sp[pw]++] = jacl_pti(o);
  }
  return o;
}

long jacl_live_count(void) {
  long n = 0;
  uint32_t hi = jacl_region_hwm();                   /* high-water of claimed regions */
  uint32_t nbytes = (hi / JACL_GRANULE + 7) / 8;
  for (uint32_t byte = 0; byte < nbytes; byte++) {
    uint8_t bits = jacl_startmap_base[byte];
    if (!bits) continue;
    for (uint32_t b = 0; b < 8; b++) {
      if (!(bits & (1u << b))) continue;
      uint32_t off = (byte * 8 + b) * JACL_GRANULE;
      if (off >= hi) break;
      JaclObj* o = (JaclObj*)&jacl_heap_base[off];
      if (o->obj_type != JOBJ_FREE) n++;
    }
  }
  return n;
}

/* ---- mark phase: explicit worklist, conservative ---- */
#define MARK_STACK_CAP 65536
static uint32_t mark_stack[MARK_STACK_CAP];
static uint32_t mark_sp;
/* A push that found the stack full: the object is marked but was never queued, so no later push
 * will queue it either (it is already marked) and its payload goes untraced. mark_drain recovers
 * by rescanning the heap for marked nodes (jacl #175) — without that, whatever only such an
 * object reached was swept while live. */
static int mark_overflow;

/* Resolve a candidate window-offset word (possibly an INTERIOR pointer — the
 * optimizer often holds a pointer to an object's payload, not its cell start) to
 * the enclosing object and mark it. Scans the object-start bitmap back to the
 * nearest start at-or-below the candidate, then checks the object's extent
 * contains it. Conservative + non-moving, so interior pointers are first-class. */
#define INTERIOR_SCAN_GRANULES 8192   /* cap the back-scan (objects are small here) */
static void mark_push_word(long word) {
  long lo = jacl_heap_lo();
  if (word < lo || word >= jacl_heap_hi()) return;
  uint32_t off = (uint32_t)(word - lo);
  uint32_t g = off / JACL_GRANULE;                 /* candidate granule */
  uint32_t limit = g > INTERIOR_SCAN_GRANULES ? g - INTERIOR_SCAN_GRANULES : 0;
  while (g + 1 > limit + 1) {                       /* scan back to nearest start granule */
    if (startbit_test(g * JACL_GRANULE)) break;
    if (g == limit) return;                         /* no object start within reach */
    g--;
  }
  uint32_t soff = g * JACL_GRANULE;
  if (!startbit_test(soff)) return;
  JaclObj* o = (JaclObj*)&jacl_heap_base[soff];
  if (off >= soff + o->size) return;               /* candidate lies past this object */
  if (o->obj_type == JOBJ_FREE || (o->mark & JOBJ_MARK)) return;
  o->mark |= JOBJ_MARK;
  if (mark_sp < MARK_STACK_CAP) mark_stack[mark_sp++] = soff;
  else mark_overflow = 1;
}

/* Public: mark a heap-typed JaclVal as reachable. Used by jacl_mark_runtime_roots
 * (intern table, etc.) — the roots gc.roots cannot see (they are not on the stack). */
void jacl_gc_mark(JaclVal v) {
  if (jaclrt_is_heap(v)) {
    if (jaclrt_is_secret(v)) jacl_gc_mark_secret(v);
    mark_push_word((long)(v & JACL_PAYLOAD_MASK));
  }
}

/* Public: conservatively mark a raw word that may be a tagged JaclVal OR a bare heap
 * pointer (tag byte 0). Used by the scheduler's batch buffers, which hold either (a tagged
 * closure / heap result, or a raw JaclObj* arg). Tries both interpretations; non-heap
 * words fall outside the heap range and are ignored, exactly like a conservative root. */
void jacl_gc_mark_word(long w) {
  if (((uint64_t)w & JACL_FLAG_SECRET) && jaclrt_is_heap((JaclVal)w))
    jacl_gc_mark_secret((JaclVal)w);
  mark_push_word(w & (long)JACL_PAYLOAD_MASK);
  mark_push_word(w);
}

static inline void mark_trace(uint32_t off) {
  JaclObj* o = (JaclObj*)&jacl_heap_base[off];
  if (o->obj_type != JOBJ_NODE && o->obj_type != JOBJ_FUNC) return;   /* BLOBs have no outgoing pointers */
  /* conservative trace: scan payload words for candidate object-starts */
  uint8_t* p = (uint8_t*)jacl_obj_payload(o);
  uint8_t* end = (uint8_t*)o + o->size;
  for (; p + 8 <= end; p += 8) {
    long w = (long)*(uint64_t*)p;
    if (((uint64_t)w & JACL_FLAG_SECRET) && jaclrt_is_heap((JaclVal)w))
      jacl_gc_mark_secret((JaclVal)w);
    /* heap pointers are stored as JaclVal payloads or raw cell pointers; mask off
       any tag byte so a tagged heap JaclVal resolves to its cell offset */
    mark_push_word(w & (long)JACL_PAYLOAD_MASK);
    mark_push_word(w);
  }
}

/* Overflow recovery: some marked object was never queued, so rescan the heap and re-trace every
 * marked node (re-tracing is harmless: its children are marked already or get marked now),
 * draining as we go; repeat until a pass overflows nothing. Each overflow marked a new object, so
 * this ends.
 *
 * `noinline` is load-bearing, like `always_inline` on jacl_gc_quiesce_and_sweep: the roots were
 * scanned conservatively from the collector's own stack, and inlining this into the collection
 * grew that frame over dead stack whose stale words kept garbage alive (strings_gc's "garbage is
 * reclaimed" failed on the JIT). Kept out of line, the common path compiles as it did before. */
__attribute__((noinline)) static void mark_rescan(void) {
  while (mark_overflow) {
    mark_overflow = 0;
    uint32_t hi = jacl_region_hwm();
    for (uint32_t byte = 0; byte < (hi / JACL_GRANULE + 7) / 8; byte++) {
      uint8_t bits = jacl_startmap_base[byte];
      for (uint32_t b = 0; bits && b < 8; b++) {
        if (!(bits & (1u << b))) continue;
        uint32_t off = (byte * 8 + b) * JACL_GRANULE;
        if (!(((JaclObj*)&jacl_heap_base[off])->mark & JOBJ_MARK)) continue;
        mark_trace(off);
        while (mark_sp) mark_trace(mark_stack[--mark_sp]);
      }
    }
  }
}

/* Trace everything queued, then recover from any overflow (jacl #175). */
static void mark_drain(void) {
  while (mark_sp) mark_trace(mark_stack[--mark_sp]);
  if (mark_overflow) mark_rescan();
}

/* Hand regions [r, r+k) back to the pool (world stopped): clear their start bits, and retire
 * any worker's bump region among them — that worker refills on its next allocation. */
static void jacl_release_regions(uint32_t r, uint32_t k) {
  memset(&jacl_startmap_base[r * (JACL_REGION_BYTES / JACL_GRANULE / 8)], 0,
         k * (JACL_REGION_BYTES / JACL_GRANULE / 8));
  for (int w = 0; w < JACL_MAX_WORKERS; w++) {
    uint32_t lim = jacl_worker[w].limit;
    if (lim > r * JACL_REGION_BYTES && lim <= (r + k) * JACL_REGION_BYTES)
      jacl_worker[w].bump = jacl_worker[w].limit = 0;
  }
  for (uint32_t i = 0; i < k; i++) jacl_region_free[r + i] = 1;
}

/* #215: where a collection notes the slots of the closures and generators it keeps (seen[slot] = 1,
 * for a slot below jacl_gc_seen_len), while jacl_gc_collect_noting asks. Only a collection run on
 * the asking worker (jacl_gc_seen_by) reads them, so they are that thread's alone. */
static uint8_t *jacl_gc_seen;
static uint32_t jacl_gc_seen_len;
static int32_t  jacl_gc_seen_by = -1;

/* The mark-sweep itself, run only while the world is stopped (every other worker has
 * suspended its task and parked its vCPU). gc.roots scans all suspended fibers + this
 * collector's own (caller) frames, so all roots are found; single-threaded by
 * construction here, so it reuses the P1 algorithm verbatim. */
static long jacl_gc_collect_stw(void) {
  uint32_t hi = jacl_region_hwm();
  uint32_t nbytes = (hi / JACL_GRANULE + 7) / 8;
  /* 1. clear marks (walk the start bitmap; preserve JOBJ_SECRET bit!) */
  for (uint32_t byte = 0; byte < nbytes; byte++) {
    uint8_t bits = jacl_startmap_base[byte];
    if (!bits) continue;
    for (uint32_t b = 0; b < 8; b++) {
      if (!(bits & (1u << b))) continue;
      uint32_t off = (byte * 8 + b) * JACL_GRANULE;
      if (off >= hi) break;
      ((JaclObj*)&jacl_heap_base[off])->mark &= (uint8_t)~JOBJ_MARK;
    }
  }
  /* 2. Walk every worker's active in-window shadow-root chain and C allocation pin stack
   *    (replaces retired temen `gc.roots`, jacl_impl#304). Suspended fibers' shadow-root chains
   *    are walked below by `jacl_sched_mark_roots` and `jacl_fiber_mark_roots`. */
  mark_sp = 0;
  mark_overflow = 0;
  for (int w = 0; w < JACL_MAX_WORKERS; w++) {
    jacl_gc_mark_root_chain(jacl_root_head[w]);
    for (uint32_t i = 0; i < jacl_pin_sp[w]; i++) mark_push_word(jacl_pins[w][i]);
  }
  /* 2b. runtime-internal roots (intern table, scheduler jobs + fiber root chains, generators) */
  jacl_mark_runtime_roots();
  jacl_sched_mark_roots();
  jacl_fiber_mark_roots();
  /* 3. trace */
  mark_drain();
  /* 4. sweep, a region at a time. Unmarked cells become free; a region left with no live cell
   *    goes back to the pool (any size can reuse it); every other region's free cells are pushed
   *    onto its owner's free lists, which are rebuilt from scratch here so none can point into a
   *    region that was handed back. Returns the cells freed plus the regions handed back: either
   *    is room the caller's retry can use. */
  for (int w = 0; w < JACL_MAX_WORKERS; w++)
    for (uint32_t c = 0; c <= JACL_NCLASS; c++) jacl_worker[w].freelist[c] = 0;
  const uint32_t rbytes = JACL_REGION_BYTES / JACL_GRANULE / 8;   /* bitmap bytes per region */
  long swept = 0, released = 0;
  uint8_t *seen = __vm_atomic_load32(&jacl_gc_seen_by) == jacl_gc_self() ? jacl_gc_seen : 0;
  for (uint32_t r = 0; r < hi / JACL_REGION_BYTES; ) {
    uint32_t base = r * JACL_REGION_BYTES;
    if (jacl_region_free[r]) { r++; continue; }
    JaclObj* head = (JaclObj*)&jacl_heap_base[base];
    if (startbit_test(base) && head->size > JACL_REGION_BYTES) {   /* a large cell's own run */
      uint32_t span = (head->size + JACL_REGION_BYTES - 1) / JACL_REGION_BYTES;
      if (!(head->mark & JOBJ_MARK)) {
        if (head->mark & JOBJ_SECRET) jacl_zeroize_obj(head);
        jacl_prov_drop_obj(head);
        swept++; released += span; jacl_release_regions(r, span);
      }
      r += span;
      continue;
    }
    uint32_t live = 0;
    for (int pass = 0; pass < 2; pass++) {   /* 0: free the dead, count the live; 1: free lists */
      for (uint32_t byte = base / JACL_GRANULE / 8; byte < base / JACL_GRANULE / 8 + rbytes; byte++) {
        uint8_t bits = jacl_startmap_base[byte];
        for (uint32_t b = 0; bits && b < 8; b++) {
          if (!(bits & (1u << b))) continue;
          uint32_t off = (byte * 8 + b) * JACL_GRANULE;
          JaclObj* o = (JaclObj*)&jacl_heap_base[off];
          if (pass == 0) {
            if (o->obj_type == JOBJ_FREE) continue;
            if (!(o->mark & JOBJ_MARK)) {
              if (o->mark & JOBJ_SECRET) jacl_zeroize_obj(o);
              jacl_prov_drop_obj(o);
              o->obj_type = JOBJ_FREE; swept++; continue;
            }
            live++;
            if (seen && o->obj_type == JOBJ_FUNC) {
              uint64_t slot = *(uint64_t*)jacl_obj_payload(o);
              if (slot < jacl_gc_seen_len) seen[slot] = 1;
            }
          } else {
            uint32_t cls = o->size / JACL_GRANULE;
            if (o->obj_type != JOBJ_FREE || cls > JACL_NCLASS) continue;
            JaclWorker* wh = &jacl_worker[jacl_region_owner[r]];
            *free_next_slot(o) = wh->freelist[cls];
            wh->freelist[cls] = off;
          }
        }
      }
      if (pass == 0 && !live && r != 0) { released++; jacl_release_regions(r, 1); break; }
    }
    r++;
  }
  return swept + released;
}

/* The collector: elect one collector (CAS), stop every other registered worker (each
 * suspends its task at a safepoint and parks its vCPU), run the STW mark-sweep, then
 * resume everyone. Returns the swept count (cells freed plus regions handed back) when this
 * call did the collection, or -1 when another worker was already collecting (this call
 * yielded as a mutator instead — the caller should retry). On the single-thread path (only
 * worker 0 registered) the barrier is a no-op and this is just the P1 collection.
 *
 * Election happens here; the WAITING half lives in jacl_gc_quiesce_and_sweep and always
 * runs from a bare worker context, because a futex wait inside a fiber parks the fiber
 * (jacl #142). A winner that is in-task therefore suspends and lets its scheduler loop
 * finish the job. */
/* A collection that notes in `seen` the slot of every closure and generator it keeps (#215), so
 * the REPL can free a unit none of whose slots is noted. It must be a collection this call runs
 * (on this worker, or this worker's loop once this task hands it over): a call that only yielded
 * to another worker's (-1) collects again. */
long jacl_gc_collect_noting(uint8_t *seen, uint32_t n) {
  jacl_gc_seen = seen;
  jacl_gc_seen_len = n;
  __vm_atomic_store32(&jacl_gc_seen_by, jacl_gc_self());
  long r;
  while ((r = jacl_gc_collect()) < 0) {}
  __vm_atomic_store32(&jacl_gc_seen_by, -1);
  return r;
}

long jacl_gc_collect(void) {
  int w = jacl_gc_self();
  if (__vm_atomic_cas32(&jacl_gc_lock, 0, 1) != 0) {
    jacl_gc_safepoint();                 /* another collector is running: yield as a mutator */
    return -1;
  }
  __vm_atomic_store32(&jacl_gc_collector, w);
  /* request a stop: epoch != done now signals "collection in progress"; an idle worker wakes for it */
  __vm_atomic_add32(&jacl_gc_epoch, 1);
  pool_wake();
  if (__vm_atomic_load32(&jacl_gc_in_task[w])) {
    /* We are inside a task fiber, and the quiesce barrier must WAIT. A `memory.wait`
     * issued from a fiber parks the FIBER, not the OS thread (temen §3.6 slice 5a), so
     * waiting here would return our vCPU to its own scheduler loop with the collection
     * unfinished and the lock held — and that loop would then park the vCPU waiting for
     * the `done` our parked fiber owes it. Deadlock, one worker deep, with everyone else
     * queueing behind the held lock (jacl #142).
     *
     * So hand the collection to our scheduler loop and SUSPEND: the loop sees the
     * handoff at its next safepoint and runs the barrier + mark-sweep on the OS thread,
     * where a wait blocks the thread as the barrier intends. Suspending also spills this
     * fiber's roots into the scanned table, so our own live objects survive exactly as a
     * quiescing mutator's do. */
    jacl_gc_swept[w] = 0;
    __vm_atomic_store32(&jacl_gc_handoff[w], 1);
    __vm_fiber_suspend(0);
    return jacl_gc_swept[w];   /* `w` is the pre-suspend index, so a resume on another vCPU still reads our slot */
  }
  return jacl_gc_quiesce_and_sweep(w);   /* bare context (root / single-thread): wait inline */
}

/* The elected collector's work, always run from a BARE worker context (never inside a
 * fiber — see jacl_gc_collect): stop every other registered worker, run the STW
 * mark-sweep, publish `done`, release the lock. The caller holds the GC lock and has
 * already bumped the epoch, so re-reading `jacl_gc_epoch` here yields this
 * collection's epoch.
 *
 * `always_inline` is load-bearing, not taste: the mark phase scans the collector's live
 * stack conservatively, so an extra frame between jacl_gc_collect and the sweep widens
 * the scanned region over dead frames and spuriously retains their words (it made
 * `strings_gc`'s "garbage is reclaimed" assertion fail on the JIT). Inlining keeps the
 * collector's frame shape exactly what it was before the split. */
static inline __attribute__((always_inline)) long jacl_gc_quiesce_and_sweep(int w) {
  int e = __vm_atomic_load32(&jacl_gc_epoch);
  /* barrier: wait for every other registered worker to suspend its task and park */
  for (int i = 0; i < JACL_MAX_WORKERS; i++) {
    if (i == w) continue;
    for (;;) {
      if (!__vm_atomic_load32(&jacl_gc_active[i])) break;     /* not in the set (or exited) */
      int pe = __vm_atomic_load32(&jacl_gc_parked[i]);
      if (pe >= e) break;                                     /* parked for this epoch (or later) */
      __vm_wait32(&jacl_gc_parked[i], pe, -1);   /* until it parks, or leaves the set (both move it) */
    }
  }
  /* — world stopped — all other tasks suspended (scannable), all other vCPUs parked */
  __vm_atomic_store32(&jacl_gc_stopped, 1);
  long swept = jacl_gc_collect_stw();
  __vm_atomic_store32(&jacl_gc_stopped, 0);
  /* publish completion and resume the parked workers */
  __vm_atomic_store32(&jacl_gc_collector, -1);
  __vm_atomic_store32(&jacl_gc_done, e);
  __vm_notify(&jacl_gc_done, JACL_MAX_WORKERS);
  __vm_atomic_store32(&jacl_gc_lock, 0);
  return swept;
}
