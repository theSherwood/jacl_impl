/* jaclrt.h — JACL runtime, value representation (Phase 1, P1.1)
 *
 * JaclVal is a 64-bit tagged value: an 8-bit tag byte (top) over a 56-bit
 * payload. Heap pointers are window offsets, which fit in 56 bits (the TEMEN window
 * is ~2^40). The tag/type layout mirrors the existing bytecode VM (src/jacl.h) so
 * ported builtins/collections stay compatible.
 *
 * P1.1 covers the inline scalars (nil/bool/i32/f32) + tag classification; heap
 * types (string/vector/map/i64/f64/...) get constructors once the allocator (P1.2)
 * and GC (P1.3) land.
 */
#ifndef JACLRT_H
#define JACLRT_H

#include <stdint.h>
#include <stdbool.h>

#ifndef JACL_VAL_TYPEDEF
#define JACL_VAL_TYPEDEF
typedef uint64_t JaclVal;
#endif

#define JACL_TAG_SHIFT     56
#define JACL_TAG_MASK      ((uint64_t)0xFF << JACL_TAG_SHIFT)
#define JACL_PAYLOAD_MASK  ((((uint64_t)1) << JACL_TAG_SHIFT) - 1)
#define JACL_TYPE_MASK     ((uint64_t)0x1F << JACL_TAG_SHIFT)   /* 5-bit type, ignores flag bits */

/* Type tags (index << shift). Mirrors src/jacl.h. */
#define JACL_TAG_NIL           ((uint64_t)0x00 << JACL_TAG_SHIFT)
#define JACL_TAG_BOOL          ((uint64_t)0x01 << JACL_TAG_SHIFT)
#define JACL_TAG_I32           ((uint64_t)0x02 << JACL_TAG_SHIFT)
#define JACL_TAG_F32           ((uint64_t)0x03 << JACL_TAG_SHIFT)
#define JACL_TAG_INLINE_STRING ((uint64_t)0x04 << JACL_TAG_SHIFT)
#define JACL_TAG_STRING        ((uint64_t)0x05 << JACL_TAG_SHIFT)
#define JACL_TAG_VECTOR        ((uint64_t)0x06 << JACL_TAG_SHIFT)
#define JACL_TAG_MAP           ((uint64_t)0x07 << JACL_TAG_SHIFT)
#define JACL_TAG_CLOSURE       ((uint64_t)0x08 << JACL_TAG_SHIFT)
#define JACL_TAG_BIGNUM        ((uint64_t)0x09 << JACL_TAG_SHIFT)
#define JACL_TAG_CELL          ((uint64_t)0x0A << JACL_TAG_SHIFT)
#define JACL_TAG_BOX           ((uint64_t)0x0B << JACL_TAG_SHIFT)
#define JACL_TAG_ATOM          ((uint64_t)0x0C << JACL_TAG_SHIFT)
#define JACL_TAG_U32           ((uint64_t)0x0D << JACL_TAG_SHIFT)
#define JACL_TAG_I64           ((uint64_t)0x0E << JACL_TAG_SHIFT)
#define JACL_TAG_U64           ((uint64_t)0x0F << JACL_TAG_SHIFT)
#define JACL_TAG_F64           ((uint64_t)0x10 << JACL_TAG_SHIFT)
#define JACL_TAG_CAP           ((uint64_t)0x11 << JACL_TAG_SHIFT)   /* first-class Unir capability handle (#370) */
#define JACL_TAG_STRUCT        ((uint64_t)0x12 << JACL_TAG_SHIFT)
#define JACL_TAG_FSTRUCT       ((uint64_t)0x13 << JACL_TAG_SHIFT)   /* flat LP64 LE C-ABI struct (#340) */
#define JACL_TAG_ROPE_STRING   ((uint64_t)0x14 << JACL_TAG_SHIFT)
#define JACL_TAG_STREAM        ((uint64_t)0x15 << JACL_TAG_SHIFT)
#define JACL_TAG_SLICE         ((uint64_t)0x16 << JACL_TAG_SHIFT)   /* [Slice T]: {ptr, len, owner, esz, ecode} */
#define JACL_TAG_FNPTR         ((uint64_t)0x17 << JACL_TAG_SHIFT)   /* [FnPtr]: inline funcref index */
#define JACL_TAG_DECIMAL       ((uint64_t)0x18 << JACL_TAG_SHIFT)   /* exact fixed-point Decimal64/128 (#387) */
#define JACL_TAG_ARR           ((uint64_t)0x1A << JACL_TAG_SHIFT)   /* mutable array (mirrors src/jacl.h) */
/* Typed vector `[Vec T]` — SAME representation as a plain vector (RRB root cell), a distinct
 * tag only so print renders it comma-style (`[1, 2, 3]`) vs a dynamic `[vec 1 2 3]`. temen's
 * conservative root scan is tag-agnostic (masks the top byte), so a fresh tag is GC-safe. */
#define JACL_TAG_TVEC          ((uint64_t)0x1B << JACL_TAG_SHIFT)
/* Typed pointer `[Ptr T]` produced by ptr-cast / ptr-null — a 2-slot object
 * { address, pointee-name(string) } so print renders `Ptr<T>(0xADDR)` while ptr-addr
 * recovers the raw address. Same GC-safe story as TVEC (top-byte tag, conservative scan). */
#define JACL_TAG_PTR           ((uint64_t)0x1C << JACL_TAG_SHIFT)
/* Fat pointer produced by `[addr $buf->i]` — a 2-slot object { base(array), offset } into
 * a buffer. A distinct tag (vs a plain vector) so arrow ops (`$p->N`, `set $p->N`,
 * `set $p->field`) dispatch to a deref/write-through rather than reading the object's own
 * slots. GC-safe like the other top-byte tags (conservative scan traces the base). */
#define JACL_TAG_FATPTR        ((uint64_t)0x1D << JACL_TAG_SHIFT)
/* Flat scalar buffer — a `[Buf N T]` with a scalar element type, backed by REAL contiguous
 * memory: a traced 3-slot header { count, elem-code, data-blob } over a JOBJ_BLOB of
 * N*sizeof(T) raw bytes. `[addr $b]` yields the blob's genuine linear-memory address, so a
 * compiled-to-TEMEN extern can dereference it with C semantics. Heap-element buffers keep the
 * JaclVal-array model (their slots are real references the GC must follow). */
#define JACL_TAG_FBUF          ((uint64_t)0x1E << JACL_TAG_SHIFT)
/* Flat pointer into a scalar buffer — a 2-slot { address, elem-code } produced by `[addr]`;
 * ptr-deref/ptr-offset read/stride raw memory at the address. */
#define JACL_TAG_FPTR          ((uint64_t)0x1F << JACL_TAG_SHIFT)

/* Sub-kinds carried in slot 0 of a JACL_TAG_CAP (3-slot vector {kind, slot, label}). */
enum {
  JACL_CAP_SERVICE    = 1,
  JACL_CAP_SCHEMA     = 2,
  JACL_CAP_TRANSCRIPT = 3,
  JACL_CAP_MUX        = 4,
  JACL_CAP_STREAM_FS  = 5,
  JACL_CAP_DD_SCOPE   = 6,
};

/* Bitmask of heap-managed type indices (after >> shift) — O(1) is-heap test.
 * Mirrors src/jacl.h's JACL_HEAP_TAG_MASK, with CAP (0x11), FSTRUCT (0x13), STREAM (0x15),
 * SLICE (0x16), DECIMAL (0x18), ARR (0x1A), TVEC (0x1B), PTR (0x1C), FATPTR (0x1D),
 * FBUF (0x1E), FPTR (0x1F). */
#define JACL_HEAP_TAG_MASK     (0x07D7DFE0u | (1u << 0x11) | (1u << 0x13) | (1u << 0x15) | (1u << 0x16) | (1u << 0x18) | (1u << 0x1A) | (1u << 0x1B) | (1u << 0x1C) | (1u << 0x1D) | (1u << 0x1E) | (1u << 0x1F))

/* Flag bits (61..63), above the 5-bit type (mirrors src/value.c). */
#define JACL_FLAG_TAINTED      ((uint64_t)1 << 63)
#define JACL_FLAG_SECRET       ((uint64_t)1 << 62)
#define JACL_FLAG_ERROR        ((uint64_t)1 << 61)

#define JACL_NIL    ((JaclVal)JACL_TAG_NIL)
#define JACL_TRUE   ((JaclVal)(JACL_TAG_BOOL | 1))
#define JACL_FALSE  ((JaclVal)(JACL_TAG_BOOL))

/* ----- type queries ----- */
static inline uint32_t jaclrt_type_index(JaclVal v) {
  return (uint32_t)((v >> JACL_TAG_SHIFT) & 0x1F);
}
static inline bool jaclrt_is_nil(JaclVal v)     { return jaclrt_type_index(v) == 0x00; }
static inline bool jaclrt_is_bool(JaclVal v)    { return jaclrt_type_index(v) == 0x01; }
static inline bool jaclrt_is_i32(JaclVal v)     { return jaclrt_type_index(v) == 0x02; }
static inline bool jaclrt_is_f32(JaclVal v)     { return jaclrt_type_index(v) == 0x03; }
static inline bool jaclrt_is_cap(JaclVal v)     { return jaclrt_type_index(v) == 0x11; }
static inline bool jaclrt_is_decimal(JaclVal v) { return jaclrt_type_index(v) == 0x18; }
/* Is this value a heap-managed pointer (the GC must trace/scan its payload)? */
static inline bool jaclrt_is_heap(JaclVal v) {
  return (JACL_HEAP_TAG_MASK >> jaclrt_type_index(v)) & 1u;
}
static inline bool jaclrt_is_error(JaclVal v) { return (v & JACL_FLAG_ERROR) != 0; }
static inline bool jaclrt_is_tainted(JaclVal v) { return (v & JACL_FLAG_TAINTED) != 0; }
static inline bool jaclrt_is_secret(JaclVal v) { return (v & JACL_FLAG_SECRET) != 0; }
static inline uint64_t jaclrt_data_flags(JaclVal v) { return v & (JACL_FLAG_TAINTED | JACL_FLAG_SECRET); }
static inline JaclVal jaclrt_set_error(JaclVal v) { return v | JACL_FLAG_ERROR; }
static inline JaclVal jaclrt_error(void) { return JACL_NIL | JACL_FLAG_ERROR; }

/* ----- constructors (inline scalars) ----- */
static inline JaclVal jaclrt_nil(void)        { return JACL_NIL; }
static inline JaclVal jaclrt_bool(bool b)     { return b ? JACL_TRUE : JACL_FALSE; }
static inline JaclVal jaclrt_i32(int32_t x)   { return JACL_TAG_I32 | (uint64_t)(uint32_t)x; }

/* ----- extractors ----- */
static inline bool    jaclrt_as_bool(JaclVal v) { return (v & 1u) != 0; }
static inline int32_t jaclrt_as_i32(JaclVal v)  { return (int32_t)(uint32_t)(v & 0xFFFFFFFFu); }
/* Heap payload as a window offset (for P1.2+). */
static inline uint64_t jaclrt_payload(JaclVal v) { return v & JACL_PAYLOAD_MASK; }

/* Heap pointer <-> tagged value. Heap pointers are window offsets, so they round
 * trip through the 56-bit payload. */
static inline void*   jaclrt_as_ptr(JaclVal v) { return (void*)(uintptr_t)(v & JACL_PAYLOAD_MASK); }
static inline JaclVal jaclrt_from_ptr(uint64_t tag, void *p) {
  return tag | ((uint64_t)(uintptr_t)p & JACL_PAYLOAD_MASK);
}

/* ----- inline strings (<=7 bytes packed into the payload; length = first NUL) ----- */
static inline JaclVal jaclrt_inline_string(const char *s, uint32_t len) {
  uint64_t payload = 0;
  for (uint32_t i = 0; i < len && i < 7; i++) {
    if (s[i] == '\0') break;
    payload |= ((uint64_t)(unsigned char)s[i]) << (i * 8);
  }
  return JACL_TAG_INLINE_STRING | payload;
}
static inline bool jaclrt_is_inline_string(JaclVal v) { return jaclrt_type_index(v) == 0x04; }
static inline uint32_t jaclrt_inline_len(JaclVal v) {
  uint64_t p = v & JACL_PAYLOAD_MASK; uint32_t n = 0;
  for (uint32_t i = 0; i < 7; i++) { if (((p >> (i * 8)) & 0xFF) == 0) break; n++; }
  return n;
}
static inline void jaclrt_inline_get(JaclVal v, char *buf, uint32_t buflen) {
  uint64_t p = v & JACL_PAYLOAD_MASK; uint32_t i = 0;
  for (; i < 7 && i + 1 < buflen; i++) {
    unsigned char c = (unsigned char)((p >> (i * 8)) & 0xFF);
    if (c == '\0') break; buf[i] = (char)c;
  }
  if (buflen) buf[i] = '\0';
}
static inline bool jaclrt_is_string(JaclVal v) {
  uint32_t t = jaclrt_type_index(v);
  return t == 0x04 || t == 0x05 || t == 0x14;   /* inline / heap / rope */
}

/* ===================================================================
 * Heap + GC (P1.2 / P1.3) — non-inline; defined in heap_gc.c.
 * Conservative, non-moving mark-sweep over a heap region; roots via the
 * temen `gc.roots` op (__vm_gc_roots). Object pointers are the cell address
 * (header included). See heap_gc.c.
 * =================================================================== */

/* GC object types (expands as real heap types land in P1.4/P1.5). */
enum {
  JOBJ_FREE = 0,   /* a swept/free cell (skipped by tracing) */
  JOBJ_BLOB = 1,   /* opaque payload, no outgoing pointers   */
  JOBJ_NODE = 2,   /* payload may contain heap pointers (conservatively traced) */
  JOBJ_STR  = 3,   /* heap string: { u32 len; bytes[] } — no outgoing pointers */
  JOBJ_FUNC = 4,   /* a closure or a generator: payload word 0 is its function's table slot, and
                    * the payload is traced as a node's. A collection can note the slots of those
                    * it keeps (jacl_gc_collect_noting, #215). */
};

/* Bit layout of JaclObj.mark (1-byte header field; avoids clobbering closure shape in _rsv). */
#define JOBJ_MARK   ((uint8_t)0x01) /* GC reachability mark bit */
#define JOBJ_SECRET ((uint8_t)0x80) /* volatile-zero payload on GC sweep (#326) */

typedef struct JaclObj {
  uint32_t size;     /* total cell size in bytes (header + payload), granule-aligned */
  uint8_t  obj_type; /* JOBJ_* */
  uint8_t  mark;     /* JOBJ_MARK | JOBJ_SECRET */
  uint16_t _rsv;
} JaclObj;

/* In-window shadow root stack (jacl_impl#304, retiring temen gc.roots).
 * Layout (16-byte header + count*8 slots, shared with codegen/irbuilder.c):
 *   offset 0 : JaclRootFrame *prev
 *   offset 8 : uint64_t       count
 *   offset 16: int64_t        slots[count] */
typedef struct JaclRootFrame {
  struct JaclRootFrame *prev;
  uint64_t              count;
} JaclRootFrame;

void           jacl_root_enter(JaclRootFrame *frame);
void           jacl_root_leave(JaclRootFrame *frame);
JaclRootFrame *jacl_root_swap(JaclRootFrame *next);
void           jacl_gc_mark_root_chain(JaclRootFrame *head);
void           jacl_fiber_mark_roots(void);
uint32_t       jacl_pin_scope_enter(void);
void           jacl_pin_scope_leave(uint32_t saved_sp);

#define JACL_ROOTS_0() \
  uint32_t _jpin_sp = jacl_pin_scope_enter()
#define JACL_ROOTS_0_END() \
  jacl_pin_scope_leave(_jpin_sp)
#define JACL_ROOTS_1(a) \
  struct { JaclRootFrame hdr; volatile int64_t slots[1]; } _jrf; \
  _jrf.slots[0] = (int64_t)(a); \
  jacl_root_enter(&_jrf.hdr); _jrf.hdr.count = 1; \
  uint32_t _jpin_sp = jacl_pin_scope_enter()
#define JACL_ROOTS_2(a, b) \
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } _jrf; \
  _jrf.slots[0] = (int64_t)(a); _jrf.slots[1] = (int64_t)(b); \
  jacl_root_enter(&_jrf.hdr); _jrf.hdr.count = 2; \
  uint32_t _jpin_sp = jacl_pin_scope_enter()
#define JACL_ROOTS_3(a, b, c) \
  struct { JaclRootFrame hdr; volatile int64_t slots[3]; } _jrf; \
  _jrf.slots[0] = (int64_t)(a); _jrf.slots[1] = (int64_t)(b); _jrf.slots[2] = (int64_t)(c); \
  jacl_root_enter(&_jrf.hdr); _jrf.hdr.count = 3; \
  uint32_t _jpin_sp = jacl_pin_scope_enter()
#define JACL_ROOTS_4(a, b, c, d) \
  struct { JaclRootFrame hdr; volatile int64_t slots[4]; } _jrf; \
  _jrf.slots[0] = (int64_t)(a); _jrf.slots[1] = (int64_t)(b); \
  _jrf.slots[2] = (int64_t)(c); _jrf.slots[3] = (int64_t)(d); \
  jacl_root_enter(&_jrf.hdr); _jrf.hdr.count = 4; \
  uint32_t _jpin_sp = jacl_pin_scope_enter()
#define JACL_ROOTS_END() \
  do { jacl_pin_scope_leave(_jpin_sp); jacl_root_leave(&_jrf.hdr); } while (0)
#define JACL_KEEP(name, n) \
  struct { JaclRootFrame hdr; JaclVal slots[n]; } _jkeep_##name; \
  jacl_root_enter(&_jkeep_##name.hdr); \
  for (uint32_t _jki = 0; _jki < (uint32_t)(n); _jki++) _jkeep_##name.slots[_jki] = JACL_NIL; \
  _jkeep_##name.hdr.count = (uint64_t)(n); \
  JaclVal *name = _jkeep_##name.slots
#define JACL_KEEP_END(name) \
  jacl_root_leave(&_jkeep_##name.hdr)
#define JACL_KEEP_RETURN(name, val) \
  do { JaclVal _jkr = (val); jacl_root_leave(&_jkeep_##name.hdr); return _jkr; } while (0)

void   jacl_heap_init(void);                              /* reset the heap */
void*  jacl_alloc(uint32_t obj_type, uint32_t payload);   /* -> object cell (header+payload), zeroed payload */
long   jacl_gc_collect(void);                             /* mark-sweep; returns #cells reclaimed */
long   jacl_gc_collect_noting(uint8_t *seen, uint32_t n); /* a collection of its own; seen[slot] = 1 for each kept JOBJ_FUNC's slot < n */
long   jacl_live_count(void);                             /* #live (non-free) cells */
long   jacl_heap_lo(void);                                /* window-offset bounds */
long   jacl_heap_hi(void);
void   jacl_gc_mark(JaclVal v);                           /* mark a heap value as reachable (for runtime roots) */
void   jacl_gc_mark_word(long w);                         /* conservatively mark a tagged-or-raw heap word */
static inline void*    jacl_obj_payload(JaclObj* o) { return (void*)((uint8_t*)o + sizeof(JaclObj)); }

/* Multi-vCPU stop-the-world quiesce over the fiber scheduler (P3.4c). A worker (vCPU)
 * registers before it allocates and unregisters before it blocks off a safepoint or
 * exits. The scheduler brackets each task resume with task_begin/end and calls
 * worker_park_if_requested at its loop top; a task safepoint (jacl_alloc + loop
 * back-edges) suspends the task to the scheduler so its roots are scannable. Any worker
 * in jacl_gc_collect becomes the collector, stops the others, scans, and resumes. The
 * main thread is worker 0, registered by jacl_heap_init. */
void   jacl_gc_worker_register(void);
void   jacl_gc_worker_unregister(void);
void   jacl_gc_task_begin(void);                         /* scheduler: a task fiber is now running */
void   jacl_gc_task_end(void);                           /* scheduler: the task suspended/returned */
void   jacl_gc_safepoint(void);                          /* task code: suspend if a collection is in progress */
void   jacl_gc_worker_park_if_requested(void);           /* scheduler loop top: park the vCPU if stopping */
long   jacl_gc_violation_count(void);                    /* STW mutual-exclusion violations (must be 0) */

/* Reusable worker-pool batch scheduler (P3.4d, sched.c): run n task fibers across
 * nworkers vCPU workers, GC-safe via the quiesce primitives above. The substrate
 * parallel/race/await move onto. */
typedef long (*JaclTaskFn)(long);
void   jacl_sched_run_batch(JaclTaskFn *fn, long *arg, long *result, long n, int nworkers);
JaclVal jacl_parallel(JaclVal closures);   /* run each 0-arg closure on the pool → vector of results */
JaclVal jacl_race(JaclVal closures);       /* run each on the pool → first block's result */
void    jacl_main_begin(void);             /* inline prologue for non-concurrent programs (#96) */
JaclVal jacl_main_finish(JaclVal result);  /* inline epilogue: stage finish + uncaught error print */
JaclVal jacl_sched_run_main(JaclVal fnref);/* run the program body as the root task fiber (program-as-a-job) */
JaclVal jacl_spawn(JaclVal closure);       /* record a pending task; returns a future */
JaclVal jacl_await(JaclVal future);        /* flush pending tasks onto the pool; return this one's result */
void   jacl_sched_mark_roots(void);        /* GC: root pending futures during a flush (STW hook) */

/* Runtime-internal roots the collector must also mark (intern table, …) — JACL
 * obligation #3. Defined in string.c (extends as more runtime state lands). */
void   jacl_mark_runtime_roots(void);

/* ===================================================================
 * Strings (P1.4) — inline / heap / interned. Defined in string.c.
 * =================================================================== */
/* Host I/O (P3.5, io.c) — through the temen powerbox Stream capability. */
JaclVal  jacl_print(JaclVal v);                           /* write V's text + newline to stdout; -> nil */

void     jacl_intern_init(void);                          /* reset the intern table */
JaclVal  jacl_str_new(const char *s, uint32_t len);       /* inline if <=7, else a fresh heap string */
JaclVal  jacl_str_intern(const char *s, uint32_t len);    /* canonical (pointer-equal) string */
uint32_t jacl_str_len(JaclVal v);          /* byte length (inline or heap) */
uint32_t jacl_str_grapheme_len(JaclVal v); /* UAX #29 grapheme cluster count (#199) */
void     jacl_str_bytes(JaclVal v, char *buf, uint32_t buflen);  /* NUL-terminated copy */
bool     jacl_str_eq(JaclVal a, JaclVal b);
uint32_t jacl_str_hash(JaclVal v);                        /* hash of string bytes (inline or heap) */
JaclVal  jacl_str_concat(JaclVal a, JaclVal b);           /* a ++ b */
JaclVal  jacl_str_concat_one(JaclVal a);                  /* [concat a] -> string */
JaclVal  jacl_str_concat_n(JaclRootFrame *frame, uint64_t count); /* [concat a b c ...] single-alloc */
JaclVal  jacl_str_find(JaclVal s, JaclVal needle);        /* [find S N] -> grapheme idx or nil */
JaclVal  jacl_str_find_from(JaclVal s, JaclVal needle, JaclVal from); /* [find S N FROM] */
JaclVal  jacl_str_split(JaclVal s, JaclVal sep);          /* [split S SEP] -> vec of strings */
JaclVal  jacl_str_replace(JaclVal s, JaclVal from, JaclVal to); /* [replace S FROM TO] */
JaclVal  jacl_str_starts_with(JaclVal s, JaclVal prefix); /* [starts-with? S P] -> bool */
JaclVal  jacl_str_ends_with(JaclVal s, JaclVal suffix);   /* [ends-with? S P] -> bool */

/* ===================================================================
 * Collections (P1.5) — persistent vector over the GC heap. Defined in
 * collections.c (instantiates lib/rrb_vec for JaclVal). A vector value is
 * JACL_TAG_VECTOR over the RRB root cell; nodes are JOBJ_NODE (traced), so
 * the GC keeps the whole structure — including heap-valued elements — alive.
 * =================================================================== */
JaclVal  jacl_vec_empty(void);
JaclVal  jacl_vec_push(JaclVal vec, JaclVal elem);   /* persistent: returns a new vector */
JaclVal  jacl_vec_get(JaclVal vec, uint32_t idx);    /* element, or JACL_NIL if out of range */
uint32_t jacl_vec_count(JaclVal vec);

/* persistent map (HAMT) over the GC heap; keys/values are JaclVals (value-aware
 * hash/eq for strings + scalars). An empty map is JACL_TAG_MAP over a NULL root. */
void     jacl_map_init(void);                        /* install key handlers (call once) */
JaclVal  jacl_map_empty(void);

/* A runtime-global persistent map — the module globals, the proc-signature registry, the in-memory
 * filesystem — is read and replaced by every worker of a parallel run. Plain loads and stores of its
 * root race: on temen's tree-walker a program whose workers registered signatures concurrently
 * faulted on a garbage root (jacl #167). So the root is read with an atomic load and replaced only
 * by a compare-and-swap against the root the new map was built from; an updater that loses the race
 * rebuilds from the winner's map (`for (;;) { seen = jacl_root_peek(&r); next = f(jacl_root_map(seen));
 * if (jacl_root_replace(&r, seen, next)) break; }`). Maps are persistent, so an older root a reader
 * still holds is a whole map. */
#ifdef JACL_SINGLE_THREADED
static inline JaclVal jacl_root_peek(JaclVal *root) { return *root; }
static inline JaclVal jacl_root_map(JaclVal seen) { return jaclrt_is_nil(seen) ? jacl_map_empty() : seen; }
static inline bool jacl_root_replace(JaclVal *root, JaclVal seen, JaclVal next) {
  if (*root != seen) return false;
  *root = next;
  return true;
}
#else
static inline JaclVal jacl_root_peek(JaclVal *root) { return __atomic_load_n(root, __ATOMIC_ACQUIRE); }
/* The map a peeked root denotes: nil (never written) is the empty map. */
static inline JaclVal jacl_root_map(JaclVal seen) { return jaclrt_is_nil(seen) ? jacl_map_empty() : seen; }
static inline bool jacl_root_replace(JaclVal *root, JaclVal seen, JaclVal next) {
  return __atomic_compare_exchange_n(root, &seen, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#endif
JaclVal  jacl_map_set(JaclVal map, JaclVal key, JaclVal val);   /* persistent: returns a new map */
JaclVal  jacl_map_get(JaclVal map, JaclVal key);     /* value, or JACL_NIL if absent */
int      jacl_map_has(JaclVal map, JaclVal key);
JaclVal  jacl_map_remove(JaclVal map, JaclVal key);  /* persistent */
uint32_t jacl_map_count(JaclVal map);

/* ===================================================================
 * Streams (P1.6) — stackless pull-based iterators. Defined in stream.c.
 * No fibers, no state machines: each combinator is a heap object (JOBJ_NODE,
 * JACL_TAG_STREAM) holding its source + state; `next` pulls from the source.
 * Transforms/predicates are C function pointers here (stand-ins for JACL
 * closures, which arrive with Phase-2 codegen).
 * =================================================================== */
typedef JaclVal (*JaclMapFn)(JaclVal);   /* element -> element */
typedef int     (*JaclPredFn)(JaclVal);  /* element -> keep? (nonzero = keep) */

JaclVal jacl_stream_range(int64_t n);                 /* 0..n-1 as i32 */
JaclVal jacl_stream_vec(JaclVal vec);                 /* a vector's elements */
JaclVal jacl_stream_map(JaclVal src, JaclMapFn f);
JaclVal jacl_stream_filter(JaclVal src, JaclPredFn p);
JaclVal jacl_stream_take(JaclVal src, int64_t k);
int     jacl_stream_next(JaclVal s, JaclVal *out);    /* 1 + *out if a value; 0 if done */
JaclVal jacl_stream_collect(JaclVal s);               /* drain into a vector */

/* ===================================================================
 * Builtins (P1.7) — the dynamic value-op layer JACL codegen calls into.
 * Errors short-circuit (an error operand is returned as-is); type/domain
 * errors return an error-flagged value (the NaN-like propagation model).
 * The full opcode surface is ported incrementally (continues into Phase 2).
 * =================================================================== */
JaclVal jacl_add(JaclVal a, JaclVal b);
JaclVal jacl_sub(JaclVal a, JaclVal b);
JaclVal jacl_mul(JaclVal a, JaclVal b);
JaclVal jacl_div(JaclVal a, JaclVal b);    /* div-by-zero -> error */
JaclVal jacl_mod(JaclVal a, JaclVal b);    /* mod-by-zero -> error */
/* Raw <-> tagged for a typed i64 (an untagged 64-bit word); the box direction canonicalizes. */
int64_t jacl_i64_unbox(JaclVal v);
JaclVal jacl_i64_box(int64_t x);
int64_t jacl_i64_mul_ovf(int64_t a, int64_t b);   /* 1 when a*b overflows 64 bits */
/* Raw <-> tagged for a typed u32/u64 (an untagged, **zero-extended** word; jacl #119). The
 * box direction canonicalizes into the *signed* tower — past INT64_MAX that means a bigint. */
JaclVal jacl_u64_box(int64_t bits);
int64_t jacl_u64_unbox(JaclVal v);
int64_t jacl_u64_mul_ovf(int64_t a, int64_t b);   /* 1 when a*b carries out of 64 bits */
/* `+% -% *%` — wrap modulo the operand width (i32 or wide); non-integers are a type error. */
JaclVal jacl_wrap_add(JaclVal a, JaclVal b);
JaclVal jacl_wrap_sub(JaclVal a, JaclVal b);
JaclVal jacl_wrap_mul(JaclVal a, JaclVal b);
JaclVal jacl_neg(JaclVal a);
JaclVal jacl_eq(JaclVal a, JaclVal b);     /* bitwise type+payload equality -> bool */
JaclVal jacl_ne(JaclVal a, JaclVal b);
JaclVal jacl_lt(JaclVal a, JaclVal b);     /* ordered comparisons: i32 (else error) */
JaclVal jacl_le(JaclVal a, JaclVal b);
JaclVal jacl_gt(JaclVal a, JaclVal b);
JaclVal jacl_ge(JaclVal a, JaclVal b);
JaclVal jacl_not(JaclVal a);               /* bool negation */
JaclVal jacl_typeof(JaclVal v);            /* -> type-name string */
JaclVal jacl_len(JaclVal v);               /* string/vec/map length -> i32 (else error) */
JaclVal jacl_byte_len(JaclVal v);          /* [byte-length S]: a string's bytes -> i32 (else error) */
JaclVal jacl_vec_get_at(JaclVal v, JaclVal idx);   /* JaclVal-uniform vec-get (i32 index) */
JaclVal jacl_map_has_v(JaclVal m, JaclVal k);      /* JaclVal-uniform map-has? -> bool */
int     jacl_val_equal(JaclVal a, JaclVal b);      /* structural equality (vec/map recursive) */
JaclVal jacl_vec_set(JaclVal v, uint32_t idx, JaclVal elem);       /* persistent update */
uint32_t jacl_map_entries(JaclVal m, JaclVal *ks, JaclVal *vs, uint32_t cap);
JaclVal jacl_is_error_v(JaclVal v);                /* error? -> bool */
JaclVal jacl_error_new(JaclVal v);                 /* [error V]: set the error flag */
JaclVal jacl_error_val(JaclVal v);                 /* payload with the error flag cleared */
JaclVal jacl_set_taint_v(JaclVal v);               /* [set-taint V]: mark value tainted */
JaclVal jacl_set_taint_v2(JaclVal v, JaclVal p);   /* [set-taint V PROVENANCE] */
JaclVal jacl_clear_taint_v(JaclVal v);             /* [clear-taint V]: clear taint flag */
JaclVal jacl_clear_taint_v2(JaclVal v, JaclVal p); /* [clear-taint V REASON] */
JaclVal jacl_is_tainted_v(JaclVal v);              /* [tainted? V] -> bool */
JaclVal jacl_set_secret_v(JaclVal v);              /* [set-secret V]: mark value secret */
JaclVal jacl_set_secret_v2(JaclVal v, JaclVal p);  /* [set-secret V PROVENANCE] */
JaclVal jacl_clear_secret_v(JaclVal v);            /* [clear-secret V]: clear secret flag */
JaclVal jacl_clear_secret_v2(JaclVal v, JaclVal p);/* [clear-secret V REASON] */
JaclVal jacl_is_secret_v(JaclVal v);               /* [secret? V] -> bool */
JaclVal jacl_taint_origin_v(JaclVal v);            /* [taint-origin V] -> str | nil (#326) */
JaclVal jacl_secret_origin_v(JaclVal v);           /* [secret-origin V] -> str | nil (#326) */
void    jacl_gc_mark_secret(JaclVal v);            /* tag heap cell (+ flatbuf blob) for sweep wipe */
long    jacl_gc_zeroized_count(void);              /* number of secret heap cells zeroized on sweep */
void    jacl_prov_mark_roots(void);                /* GC root walker for provenance labels */
void    jacl_prov_drop_obj(JaclObj *o);            /* drop weak provenance entries for swept cell */
void    jacl_prov_reset(void);                     /* clear provenance table on heap init */
JaclVal jacl_exec_capture(JaclVal argv);           /* `!cmd args...` host exec capture */
void    jacl_repl_call_enter(void);                /* REPL proc/closure entry: depth + fuel (#216, #217) */
void    jacl_repl_call_leave(void);                /* REPL proc/closure exit: depth-- */
void    jacl_task_set_budgets(int64_t fuel, int64_t mem, int64_t *prev_fuel, int64_t *prev_mem);
void    jacl_task_set_repl_unit(int32_t unit, void (*on_cancel)(int32_t));
int     jacl_task_charge_mem(uint32_t bytes);      /* 0 when per-task mem budget exhausted */
void    jacl_sched_try_oom_abort(void);            /* aborts non-root job with OOM error instead of trapping */
void    jacl_gc_reset_pins(void);                  /* reset current worker's GC pin stack on task abort */
int     jacl_task_is_ending(void);                 /* non-zero when owning job is aborting (JOB_ENDS) */
JaclVal jacl_repl_eval(JaclVal src);               /* [repl-eval SRC] */
JaclVal jacl_repl_eval_fuel(JaclVal src, JaclVal fuel);
JaclVal jacl_repl_eval_budget(JaclVal src, JaclVal fuel, JaclVal mem);
void    jacl_repl_register(const char *name, void (*fn)(void)); /* register app export for repl-eval (#291) */
JaclVal jacl_struct_new(JaclVal typename_, JaclVal nfields);
JaclVal jacl_struct_init_field(JaclVal s, JaclVal idx, JaclVal name, JaclVal value);
JaclVal jacl_struct_get(JaclVal s, JaclVal name);
JaclVal jacl_struct_put(JaclVal s, JaclVal name, JaclVal v);
JaclVal jacl_box_new(JaclVal v);                   /* [box V] — mutable single-slot ref */
JaclVal jacl_box_get(JaclVal b);                   /* [deref B] */
JaclVal jacl_box_set(JaclVal b, JaclVal v);        /* [reset B V] */
JaclVal jacl_box_cas(JaclVal b, JaclVal cur, JaclVal nv); /* [swap B F]'s commit: true iff B held CUR */
JaclVal jacl_is_box_v(JaclVal v);                  /* box? */
JaclVal jacl_field_get(JaclVal v, JaclVal name);   /* struct field / map entry by name */
JaclVal jacl_field_or_index(JaclVal v, JaclVal name, JaclVal idx); /* destructure: name|pos */
/* Byte channels (chan.c; docs/UNIR_CHANNELS.md). An end is a JACL_TAG_STREAM over a JOBJ_BLOB. */
JaclVal jacl_channel(void);                        /* [channel] -> [w r], 16 frames */
JaclVal jacl_channel_n(JaclVal cap);               /* [channel CAP] */
JaclVal jacl_chan_write(JaclVal w, JaclVal bytes); /* [write W BYTES]: nil, or an error value */
JaclVal jacl_chan_read(JaclVal r, JaclVal n);      /* [read R N]: [Buf k u8], nil at EOF, or error */
JaclVal jacl_chan_close(JaclVal ch);               /* [close CH]: complete (w) / cancel (r) */
JaclVal jacl_collect(JaclVal src);                 /* [collect R]: a read end's bytes as a str, or its values as a vec */
JaclVal jacl_emit(JaclVal v);                      /* [emit V]: V as a message of the enclosing output */
JaclVal jacl_emit_as(JaclVal v, JaclVal schema);   /* [emit V S]: in a job, V as a value of schema S */
JaclVal jacl_service(JaclVal name);                /* [service NAME]: a session with a granted service */
JaclVal jacl_service_n(JaclVal name, JaclVal n);   /* [service NAME N]: its events signal the vat's notification N */
JaclVal jacl_service_call(JaclVal s, JaclVal req); /* [service-call S REQ]: its reply */
JaclVal jacl_service_event(JaclVal s, JaclVal wait); /* [service-event S WAIT]: its next event, or nil */
JaclVal jacl_service_send(JaclVal s, JaclVal msg);  /* [service-send S [map NAME V]]: V on entry NAME */
/* The transcript (transcript_unir.c): a shell's blocks, written by unir's writer. */
JaclVal jacl_service_schema(JaclVal s, JaclVal name); /* [service-schema S NAME]: S's entry NAME alone, as a schema */
/* Multiplexed streams (unir-stream::MuxCore, service_unir.c, jacl_impl#308). */
JaclVal jacl_mux(JaclVal name);                                  /* [mux NAME] */
JaclVal jacl_mux_n(JaclVal name, JaclVal n);                     /* [mux NAME N] */
JaclVal jacl_mux_opts(JaclVal name, JaclVal n, JaclVal opts);    /* [mux NAME N OPTS] */
JaclVal jacl_mux_stream(JaclVal m);                              /* [mux-stream M] */
JaclVal jacl_mux_stream_p(JaclVal m, JaclVal profile);           /* [mux-stream M PROFILE] */
JaclVal jacl_mux_accept(JaclVal m, JaclVal wait);                /* [mux-accept M WAIT] */
JaclVal jacl_mux_send(JaclVal m, JaclVal sid, JaclVal val);      /* [mux-send M SID VAL] */
JaclVal jacl_mux_send_entry(JaclVal m, JaclVal sid, JaclVal entry, JaclVal val); /* [mux-send M SID ENTRY VAL] */
JaclVal jacl_mux_recv(JaclVal m, JaclVal sid, JaclVal wait);     /* [mux-recv M SID WAIT] */
JaclVal jacl_mux_finish(JaclVal m, JaclVal sid);                 /* [mux-finish M SID] */
JaclVal jacl_mux_reset(JaclVal m, JaclVal sid);                  /* [mux-reset M SID] */
JaclVal jacl_mux_reset_c(JaclVal m, JaclVal sid, JaclVal cause); /* [mux-reset M SID CAUSE] */
JaclVal jacl_mux_close(JaclVal m);                               /* [mux-close M] */
/* Stream-FS store protocol (unir_stream_fs, service_unir.c, unir#218, unir#768). */
JaclVal jacl_stream_fs(JaclVal name);                            /* [stream-fs NAME] */
JaclVal jacl_stream_fs_n(JaclVal name, JaclVal n);               /* [stream-fs NAME N] */
JaclVal jacl_stream_fs_opts(JaclVal name, JaclVal n, JaclVal opts); /* [stream-fs NAME N OPTS] */
JaclVal jacl_stream_fs_call(JaclVal s, JaclVal op);              /* [stream-fs-call S OP] */
JaclVal jacl_stream_fs_call_arg(JaclVal s, JaclVal op, JaclVal arg); /* [stream-fs-call S OP ARG] */
/* Endowed host directory & typed unir_conn builtins (service_unir.c, jacl_impl#378, unir#769). */
JaclVal jacl_mount_stat_def(JaclVal path);
JaclVal jacl_mount_stat(JaclVal cap, JaclVal path);
JaclVal jacl_mount_list_root(void);
JaclVal jacl_mount_list_def(JaclVal path);
JaclVal jacl_mount_list(JaclVal cap, JaclVal path);
JaclVal jacl_mount_read_def(JaclVal path);
JaclVal jacl_mount_read(JaclVal cap, JaclVal path);
JaclVal jacl_conn_connect(JaclVal name, JaclVal schema);
JaclVal jacl_conn_connect_n(JaclVal name, JaclVal schema, JaclVal note);
JaclVal jacl_conn_serve(JaclVal name, JaclVal schema);
JaclVal jacl_conn_serve_n(JaclVal name, JaclVal schema, JaclVal note);
JaclVal jacl_conn_send(JaclVal c, JaclVal entry, JaclVal frame);
JaclVal jacl_conn_recv(JaclVal c);
JaclVal jacl_conn_recv_w(JaclVal c, JaclVal wait);
JaclVal jacl_conn_close(JaclVal c);
JaclVal jacl_rpc_connect(JaclVal name, JaclVal schema);
JaclVal jacl_rpc_connect_n(JaclVal name, JaclVal schema, JaclVal note);
JaclVal jacl_rpc_serve(JaclVal name, JaclVal schema);
JaclVal jacl_rpc_serve_n(JaclVal name, JaclVal schema, JaclVal note);
JaclVal jacl_rpc_send(JaclVal r, JaclVal entry, JaclVal frame);
JaclVal jacl_rpc_recv(JaclVal r);
JaclVal jacl_rpc_recv_w(JaclVal r, JaclVal wait);
JaclVal jacl_rpc_call(JaclVal r, JaclVal req_entry, JaclVal req_frame, JaclVal rep_entry);
JaclVal jacl_rpc_call_w(JaclVal r, JaclVal req_entry, JaclVal req_frame, JaclVal rep_entry, JaclVal wait);
JaclVal jacl_rpc_queued(JaclVal r);
JaclVal jacl_rpc_close(JaclVal r);
/* Capability namespace reflection via Temen CAP_SELF LIST/LABEL (jacl_impl#304). */
JaclVal jacl_caps(void);                              /* [caps]: map of live named capabilities */
JaclVal jacl_bins(void);                              /* [bins]: map of bin.<name> / bin/<name> capabilities */
JaclVal jacl_cap_label(JaclVal cap);                  /* [cap-label C]: registered label of capability C, or nil */
/* First-class capability handle values (JACL_TAG_CAP, #370). */
JaclVal jacl_cap_new(int32_t kind, int32_t slot, const char *label, uint32_t len);
int32_t jacl_cap_kind(JaclVal v);
int32_t jacl_cap_slot(JaclVal v, int32_t expected_kind);
JaclVal jacl_cap_p(JaclVal v);                        /* [cap? X]: bool */
JaclVal jacl_schema_info(JaclVal handle);             /* [schema-info S]: reflected ConnectionSchema map */
/* Explicit-capture [portable], query.usc lowering, and $$resolver pins (#374). */
int     jacl_portable_val_ok(JaclVal v, int depth);
JaclVal jacl_portable_new(JaclVal captures, JaclVal body, JaclVal caps);
JaclVal jacl_run_portable(JaclVal p, JaclVal arg, JaclVal fuel, JaclVal mem);
JaclVal jacl_query_field(JaclVal fields, JaclVal name);
JaclVal jacl_query_lit(JaclVal val);
JaclVal jacl_query_unary(JaclVal op, JaclVal arg_idx);
JaclVal jacl_query_binary(JaclVal op, JaclVal lhs_idx, JaclVal rhs_idx);
JaclVal jacl_query_finish(JaclVal exprs, JaclVal root, JaclVal limit);
JaclVal jacl_resolve_pin(JaclVal spec);
JaclVal jacl_use_pin(JaclVal spec);
JaclVal jacl_use_eval(JaclVal spec, JaclVal syms);
JaclVal jacl_isolated_eval(JaclVal src, JaclVal fuel, JaclVal mem); /* [isolated {expr} [fuel [mem]]] (#375) */
JaclVal jacl_home(JaclVal name, JaclVal n);       /* [home NAME N]: a replica's home, the session granted as NAME */
JaclVal jacl_home_limits(JaclVal h);              /* [home-limits H]: [vec REQUESTS WINDOW REPLIES] */
JaclVal jacl_home_put(JaclVal h, JaclVal buf, JaclVal len); /* [home-put H BUF LEN]: a held sync's frame sent */
JaclVal jacl_home_next(JaclVal h, JaclVal buf);   /* [home-next H BUF]: [vec ENTRY LEN], or nil */
JaclVal jacl_home_ended(JaclVal h);               /* [home-ended H]: the session's *_ended word */
JaclVal jacl_job_wait(JaclVal ns);                /* [job-wait NS]: true once something may be ready */
JaclVal jacl_region(JaclVal name, JaclVal n);     /* [region NAME N]: the region granted as NAME */
JaclVal jacl_region_present(JaclVal r, JaclVal cells, JaclVal rows, JaclVal cols, JaclVal crow,
                            JaclVal ccol);        /* [region-present R CELLS ROWS COLS CROW CCOL] */
JaclVal jacl_region_next(JaclVal r, JaclVal buf); /* [region-next R BUF]: the event into BUF, its kind */
JaclVal jacl_region_close(JaclVal r);             /* [region-close R]: its last frame reported */
#ifdef JACL_UNIR
JaclVal jacl_tui_new(void);
JaclVal jacl_tui_free(JaclVal t);
JaclVal jacl_tui_event(JaclVal t, JaclVal ev);
JaclVal jacl_tui_pending(JaclVal t);
JaclVal jacl_tui_begin(JaclVal t);
JaclVal jacl_tui_split(JaclVal rect, JaclVal across, JaclVal parts);
JaclVal jacl_tui_put(JaclVal t, JaclVal row, JaclVal col, JaclVal cell);
JaclVal jacl_tui_fill(JaclVal t, JaclVal rect, JaclVal cell);
JaclVal jacl_tui_text(JaclVal t, JaclVal rect, JaclVal text, JaclVal style);
JaclVal jacl_tui_list(JaclVal t, JaclVal id, JaclVal rect, JaclVal items, JaclVal state);
JaclVal jacl_tui_table(JaclVal t, JaclVal id, JaclVal rect, JaclVal headers, JaclVal widths,
                       JaclVal rows, JaclVal state);
JaclVal jacl_tui_input(JaclVal t, JaclVal id, JaclVal rect, JaclVal buf, JaclVal state);
JaclVal jacl_tui_password(JaclVal t, JaclVal id, JaclVal rect, JaclVal buf, JaclVal state);
JaclVal jacl_tui_button(JaclVal t, JaclVal id, JaclVal rect, JaclVal label);
JaclVal jacl_tui_key(JaclVal t);
JaclVal jacl_tui_present(JaclVal t, JaclVal region);
#endif
JaclVal jacl_schema(JaclVal desc);                 /* [schema DESC]: a connection schema, by structure */
JaclVal jacl_transcript(JaclVal name, JaclVal t, JaclVal line); /* [transcript NAME T L]: a writer */
JaclVal jacl_transcript_line(JaclVal t, JaclVal text);
JaclVal jacl_transcript_line_full(JaclVal t, JaclVal text, JaclVal cursor, JaclVal styles,
                                  JaclVal hint);
JaclVal jacl_transcript_line_full_overlay(JaclVal t, JaclVal text, JaclVal cursor, JaclVal styles,
                                          JaclVal hint, JaclVal overlay);
JaclVal jacl_transcript_overlay(JaclVal t, JaclVal block, JaclVal text, JaclVal fg, JaclVal bg,
                                JaclVal style);
JaclVal jacl_transcript_block(JaclVal t, JaclVal command, JaclVal job, JaclVal schema);
JaclVal jacl_transcript_output(JaclVal t, JaclVal command, JaclVal job);
JaclVal jacl_transcript_push(JaclVal t, JaclVal block, JaclVal v);
JaclVal jacl_transcript_write(JaclVal t, JaclVal block, JaclVal text);
JaclVal jacl_transcript_end(JaclVal t, JaclVal block);
JaclVal jacl_transcript_flush(JaclVal t);
JaclVal jacl_transcript_job(JaclVal t, JaclVal command, JaclVal job); /* a job's place: `$ctx.out` */
JaclVal jacl_transcript_job_end(JaclVal s, JaclVal complete);
JaclVal jacl_transcript_job_block(JaclVal s);
JaclVal jacl_transcript_pick(JaclVal t, JaclVal block, JaclVal value); /* a reference's name */
JaclVal jacl_repl_analyze(JaclVal src);
JaclVal jacl_repl_env(void);
JaclVal jacl_analyze_caps(JaclVal src);
/* What a shell starts beside its transcript: a handler for a file, and the legacy adapter as a
 * full-screen job in a region. */
JaclVal jacl_handler_open(JaclVal image, JaclVal args, JaclVal text, JaclVal fuel, JaclVal memory);
JaclVal jacl_legacy_job(JaclVal image, JaclVal args, JaclVal fuel, JaclVal memory);
JaclVal jacl_full_screen(JaclVal image, JaclVal args, JaclVal fuel, JaclVal memory);
/* Pipelines of vats (pipe_unir.c; docs/UNIR_PIPELINES.md). STAGES is a vector of argvs. */
JaclVal jacl_pipeline(JaclVal stages);             /* output to jacl_out; the exit record */
JaclVal jacl_pipeline_stream(JaclVal stages);      /* the output as a read end */
JaclVal jacl_pipeline_in(JaclVal stages, JaclVal input);        /* $val | !prog (#336) */
JaclVal jacl_pipeline_stream_in(JaclVal stages, JaclVal input); /* $val | !prog | f (#336) */
void    jacl_pipe_mark_roots(void);                /* GC: root active pipeline stdin sources */
JaclVal jacl_env(void);                            /* $env: this vat's environment (docs/CTX_ENV.md) */
JaclVal jacl_root_env(void);                       /* the host's environment block, as a map */
void    jacl_args_blob(const unsigned char *b, uint64_t len, JaclVal *argv, JaclVal *env);
/* Job control on Futures (sched.c): true if the request reached a live task. */
JaclVal jacl_cancel(JaclVal fut);
JaclVal jacl_suspend(JaclVal fut);
JaclVal jacl_resume(JaclVal fut);
JaclVal jacl_done(JaclVal fut);   /* [done? F]: whether F's task has finished; never waits */
JaclVal jacl_clock(void);         /* [clock]: the host's time, in ns (clockcap.c) */
JaclVal jacl_entropy(void);       /* [entropy]: 64 random bits, the granted entropy's (entropycap.c) */
#define JACL_CTL_CANCEL  1
#define JACL_CTL_SUSPEND 2
int  jacl_ctl_pending(void);   /* the running task's pending request, or 0 */
int32_t *jacl_cancel_word(void);   /* moves to 1 when the running task is cancelled: a wait a cancel ends waits on it */
void jacl_ctl_point(void);     /* act on it: end (cancel) or hold (suspend) the task */
void jacl_loop_point(void);    /* a shell line's loop header: a job-control point every slice */
void jacl_task_end(JaclVal v); /* end the running task (the program's own too) with value V */
JaclVal jacl_sleep(JaclVal secs);                  /* [sleep S] — futex-timeout sleep */
JaclVal jacl_timeout_begin(JaclVal secs);          /* [timeout D { body }] — open a deadline */
JaclVal jacl_timeout_end(JaclVal body_val);        /* close it: error if the deadline fired */
JaclVal jacl_atom_new(JaclVal v);                  /* [atom V] */
JaclVal jacl_is_atom_v(JaclVal v);                 /* atom? */
JaclVal jacl_atom_watchers(JaclVal a);             /* the atom's [k0 cb0 …] watcher list or nil */
JaclVal jacl_watch(JaclVal a, JaclVal key, JaclVal cb);  /* [watch $atom KEY CB] */
JaclVal jacl_unwatch(JaclVal a, JaclVal key);            /* [unwatch $atom KEY] */
JaclVal jacl_is_future_v(JaclVal v);               /* future? */
JaclVal jacl_is_map_v(JaclVal v);                  /* is-map (filter/transform dispatch) */
JaclVal jacl_tvec_mark(JaclVal v);                 /* re-tag a vec as typed [Vec T] */
JaclVal jacl_global_get(JaclVal name);             /* module global read */
JaclVal jacl_global_set(JaclVal name, JaclVal v);  /* module global write */
JaclVal jacl_read_file(JaclVal path);                     /* read-file (cap or guest VFS) */
JaclVal jacl_read_line(void);                             /* read-line: the host stdin's next line */
JaclVal jacl_try_read_line(void);                         /* try-read-line: the same, or false if not yet */
JaclVal jacl_write_file(JaclVal content, JaclVal path);   /* write-file */
JaclVal jacl_append_file(JaclVal content, JaclVal path);  /* append-file */
JaclVal jacl_delete_file(JaclVal path);                   /* delete-file: nil, or error on missing */
JaclVal jacl_file_exists(JaclVal path);                   /* file-exists?: bool */
JaclVal jacl_list_dir(JaclVal path);                      /* list-dir: sorted vec of names, or error */
JaclVal jacl_file_info(JaclVal path);                     /* file-info: {size, dir}, or error */
JaclVal jacl_file_info_map(int64_t size, int dir);        /* the map file-info returns */
/* "fs" named-capability adapter (fscap.c; docs/TEMEN_FS_DESIGN.md). Granted -> the file
 * builtins route through real cap ops; absent -> the pure-guest VFS above serves. */
int     jacl_fs_granted(void);
JaclVal jacl_fscap_read_file(JaclVal path);
JaclVal jacl_fscap_write_file(JaclVal content, JaclVal path);
JaclVal jacl_fscap_append_file(JaclVal content, JaclVal path);
JaclVal jacl_fscap_delete_file(JaclVal path);
JaclVal jacl_fscap_file_exists(JaclVal path);
JaclVal jacl_fscap_list_dir(JaclVal path);
JaclVal jacl_fscap_file_info(JaclVal path);
JaclVal jacl_names_sorted_vec(JaclVal arr);               /* sort an arr of names -> vec */
JaclVal jacl_range_vec(JaclVal a, JaclVal b);      /* [range A B) as a vector */
JaclVal jacl_range_inclusive(JaclVal a, JaclVal b);/* [range-inclusive A B] as a vector */
JaclVal jacl_vec_push_v(JaclVal v, JaclVal elem);  /* error-propagating [vec-push V E] */
JaclVal jacl_vec_slice(JaclVal v, JaclVal s, JaclVal e); /* [vec-slice V S E) sub-vector */
JaclVal jacl_assert_failed(JaclVal v, JaclVal msg); /* a failed [assert PRED] -> error */
JaclVal jacl_ctx_get(void);                        /* the ambient \$ctx map */
JaclVal jacl_ctx_swap(JaclVal m);                  /* replace \$ctx, returning the old */
JaclVal jacl_ctx_set_field(JaclVal name, JaclVal v);
int     jacl_ctx_cap_lookup(const char *name, uint32_t len, JaclVal *out);
JaclVal jacl_closure_invoke(JaclVal c, uint32_t argc, const JaclVal *argv);
JaclVal jacl_wide_new(uint32_t tidx, int64_t bits); /* heap i64/u64/f64 cell */
/* ---- bigint: the third representation of a dynamic integer (bigint.c, jacl #106) ----
 * Canonical form is an invariant: a bigint whose value fits an i64 does not exist, so `==`,
 * ordering and map-key hashing agree across the whole tower. All of these take *any* dynamic
 * integers (inline i32, boxed i64, or bigint) and return a canonical result. */
int      jacl_is_bigint(JaclVal v);
JaclVal  jacl_big_add(JaclVal a, JaclVal b);
JaclVal  jacl_big_sub(JaclVal a, JaclVal b);
JaclVal  jacl_big_mul(JaclVal a, JaclVal b);
JaclVal  jacl_big_divmod(JaclVal a, JaclVal b, int want_rem);
int      jacl_big_cmp(JaclVal a, JaclVal b);        /* -1 / 0 / 1 */
uint32_t jacl_big_hash(JaclVal v);                  /* by value, never by cell address */
double   jacl_big_to_f64(JaclVal v);                /* lossy past 2^53, as asking for a float means */
uint32_t jacl_big_to_decimal(JaclVal v, char *buf, uint32_t cap);
JaclVal  jacl_big_from_decimal(JaclVal s);           /* how a bigint *literal* is built */
JaclVal  jacl_big_from_u64(uint64_t x);              /* a raw u64 crossing into the signed tower */
int      jacl_big_to_u64(JaclVal v, uint64_t *out);  /* 1 when it has a u64 form */
/* Enough for the limb bound bigint.c enforces, plus a sign and a terminator. */
#define JACL_BIG_DECIMAL_MAX 1300
JaclVal jacl_widen_to(JaclVal v, JaclVal kind);     /* typed-def widening */
JaclVal jacl_to_cast(JaclVal v, JaclVal tname);     /* [to TYPE V] */
JaclVal jacl_dot_dyn(JaclVal v, JaclVal k);         /* dynamic ->: index or field */
JaclVal jacl_qdot(JaclVal v, JaclVal key);          /* [?. V KEY] optional chaining */
JaclVal jacl_dot_dyn_set(JaclVal v, JaclVal k, JaclVal nv);
JaclVal jacl_vec_concat(JaclVal a, JaclVal b);      /* persistent vector concat */
JaclVal jacl_lines(JaclVal s);                      /* split on newlines -> vec */
JaclVal jacl_assert_type(JaclVal v, JaclVal tname);/* dynamic type assertion */
JaclVal jacl_vec_set_at(JaclVal v, JaclVal idx, JaclVal elem);     /* uniform vec-set */
JaclVal jacl_map_keys_v(JaclVal m);                /* keys as a vector */
JaclVal jacl_map_vals_v(JaclVal m);                /* values as a vector */
JaclVal jacl_arr_new(void);                        /* mutable array (aliasing-visible) */
JaclVal jacl_arr_push(JaclVal a, JaclVal v);       /* in-place append -> a */
JaclVal jacl_arr_pop(JaclVal a);                   /* remove + return last (error if empty) */
JaclVal jacl_arr_copy(JaclVal a);                  /* deep-by-value copy (by-value buf params) */
JaclVal jacl_arr_get_at(JaclVal a, JaclVal idx);   /* i32 index -> element */
JaclVal jacl_arr_set_at(JaclVal a, JaclVal idx, JaclVal v); /* in-place -> v */
JaclVal jacl_arr_set_at_zero(JaclVal a, JaclVal idx, JaclVal v); /* OOB grow zero-fills */
uint32_t jacl_arr_count(JaclVal a);
JaclVal jacl_arr_get(JaclVal a, uint32_t i);       /* raw-index get (internal users) */
JaclVal jacl_index_get(JaclVal coll, JaclVal idx); /* vec OR arr element (for-each) */
JaclVal jacl_iter_val_at(JaclVal c, JaclVal idx);  /* i-th value (vec/arr/map) */
JaclVal jacl_iter_key_at(JaclVal c, JaclVal idx);  /* i-th key (vec/arr index; map key) */
JaclVal jacl_str_index(JaclVal s, JaclVal idx);    /* [index STR i] -> i-th grapheme cluster */
JaclVal jacl_str_slice(JaclVal s, JaclVal a, JaclVal b); /* [slice STR a b) grapheme substring */
JaclVal jacl_index_op(JaclVal x, JaclVal idx);     /* [index X i] string/vec/arr */
JaclVal jacl_slice_op(JaclVal x, JaclVal a, JaclVal b); /* [slice X a b) string/vec */
JaclVal jacl_first(JaclVal c);                     /* [first C] first element */
JaclVal jacl_addr_of(JaclVal base, JaclVal idx);   /* [addr $buf->i] -> fat pointer */
JaclVal jacl_ptr_deref(JaclVal p);                 /* [ptr-deref P] -> base[offset] */
JaclVal jacl_ptr_offset(JaclVal p, JaclVal n);     /* [ptr-offset P N] -> advanced ptr */
JaclVal jacl_ptr_cast(JaclVal addr, JaclVal name); /* [ptr-cast [Ptr T] A] -> typed pointer */
JaclVal jacl_ptr_addr(JaclVal p);                  /* [ptr-addr P] -> raw address */
int jacl_fatptr_parts(JaclVal p, JaclVal *base, JaclVal *off); /* fat-ptr { base, offset } */
JaclVal jacl_proc_sig_register(JaclVal fnref, JaclVal sig);   /* record a proc/closure signature */
JaclVal jacl_proc_sig_get(JaclVal fnref);                     /* look up a proc/closure signature */
JaclVal jacl_proc_sig_forget(JaclVal fnref);                  /* the slot is another function's now (#215) */
JaclVal jacl_trace_push(JaclVal name);   /* push a call-stack frame (name; line 0) */
JaclVal jacl_trace_line(JaclVal line);   /* set the top frame's current line */
JaclVal jacl_trace_snapshot(void);       /* capture the stack into jacl_last_trace */
JaclVal jacl_error_msg_i(const char *prefix, int32_t n);  /* error carrying prefix + decimal(n) */
JaclVal jacl_error_msg_i_s(const char *prefix, int32_t n, JaclVal suffix);  /* + trailing string */
JaclVal jacl_buf_get_checked(JaclVal buf, JaclVal idx, JaclVal size, JaclVal typestr);
JaclVal jacl_buf_offset_checked(JaclVal buf, JaclVal idx, JaclVal dim);  /* dim-checked step */
/* ---- flat, C-ABI scalar buffers (flatbuf.c) ---- */
JaclVal jacl_fbuf_new(JaclVal count, JaclVal elem_code);   /* zeroed [Buf N T] over a raw blob */
JaclVal jacl_fbuf_new_nd(JaclVal code, JaclVal ndims, JaclVal d0, JaclVal d1,
                         JaclVal d2, JaclVal d3, JaclVal d4, JaclVal d5);  /* nested [Buf …] */
JaclVal jacl_fbuf_copy(JaclVal b);                         /* independent by-value copy */
JaclVal jacl_fbuf_len(JaclVal b);
JaclVal jacl_fbuf_string(JaclVal b);   /* [buf-string B]: a byte buffer's bytes as a string */
JaclVal jacl_fbuf_get(JaclVal b, JaclVal idx);
JaclVal jacl_fbuf_set(JaclVal b, JaclVal idx, JaclVal v);
JaclVal jacl_fbuf_addr(JaclVal b, JaclVal idx);            /* [addr $b->i] -> flat pointer */
int     jacl_is_fptr(JaclVal p);
JaclVal jacl_fptr_deref(JaclVal p);
JaclVal jacl_fptr_offset(JaclVal p, JaclVal n);
JaclVal jacl_fptr_get(JaclVal p, JaclVal idx);             /* $p->i read through flat pointer */
JaclVal jacl_fptr_set(JaclVal p, JaclVal idx, JaclVal v);  /* set $p->i through flat pointer */
JaclVal jacl_fptr_raw(JaclVal p);                          /* raw address for a C-ABI decay */
long    jacl_raw_ptr(JaclVal p);                           /* bare i64 address for an extern arg */
JaclVal jacl_is_closure_v(JaclVal v);    /* is V a closure (0x08)? */
JaclVal jacl_cannot_call(void);          /* the "cannot call" error value */
JaclVal jacl_stack_trace(void);          /* [stack-trace] -> last captured trace or "" */
void    jacl_trace_mark_roots(void);     /* GC-mark the shadow stack + last snapshot */
JaclVal jacl_arr_push_v(JaclVal a, JaclVal e);     /* [arr-push A E] -> new length */
JaclVal jacl_vec_reduce(JaclVal c, JaclVal opid);  /* fold an arith op over a collection */
JaclVal jacl_to_string(JaclVal v);         /* i32/bool/nil/string -> string */

/* P2.6 closures + cells (see closure.c). fnref/index/count are raw i64; values are
 * JaclVals. A closure holds [fnref, upvals…]; a cell is a shared mutable box. */
JaclVal jacl_closure_new(JaclVal fnref, JaclVal nupvals);
/* A closure's shape (closure.c): its parameter count, and this bit when the last collects the rest */
#define JACL_CLOSURE_REST 0x8000u
JaclVal jacl_closure_new_shape(JaclVal fnref, JaclVal nupvals, JaclVal shape);
JaclVal jacl_closure_fn_for(JaclVal c, JaclVal argc);         /* fnref, | 1<<32 to pack, or -1 */
JaclVal jacl_closure_arity_error(JaclVal name, JaclVal c, JaclVal argc);
JaclVal jacl_destructure_rest(JaclVal v, JaclVal start, JaclVal names); /* `def {a, ..rest} V` */
JaclVal jacl_closure_set(JaclVal c, JaclVal i, JaclVal v);
JaclVal jacl_closure_fn(JaclVal c);
JaclVal jacl_closure_upval(JaclVal c, JaclVal i);
void    jacl_closure_keep(JaclVal c);                 /* a REPL closure's function, returning (#215) */
JaclVal jacl_cell_new(JaclVal v);
JaclVal jacl_cell_get(JaclVal c);
JaclVal jacl_cell_set(JaclVal c, JaclVal v);

/* P3.1 generators on fibers (see fiber.c). fnref is a raw funcref (from ref.func). */
JaclVal jacl_gen_new(JaclVal fnref, JaclVal arg);
JaclVal jacl_gen_next(JaclVal gen);
JaclVal jacl_gen_done(JaclVal gen);

/* P3.2 spawn/await: a future is a task fiber driven to completion by await. */
JaclVal jacl_spawn(JaclVal closure);
JaclVal jacl_await(JaclVal future);

/* Type System v2 (flat_v2.c): flat LP64 LE structs, slices, explicit unbox, float box/unbox, Unir wire (#337/#340/#94/#210). */
#define JACL_FSTRUCT_DATA_OFF 16u

JaclVal jacl_f64_box(int64_t bits);
int64_t jacl_f64_unbox(JaclVal v);
JaclVal jacl_f32_box(int64_t bits);
int64_t jacl_f32_unbox(JaclVal v);

JaclVal jacl_fstruct_new(int64_t desc_ptr);
JaclVal jacl_fstruct_copy(JaclVal v);
int64_t jacl_fstruct_data_ptr(JaclVal v);
int     jacl_fstruct_equal(JaclVal a, JaclVal b);
JaclVal jacl_fstruct_get(JaclVal sv, JaclVal name);
JaclVal jacl_fstruct_put(JaclVal sv, JaclVal name, JaclVal val);
JaclVal jacl_fstruct_addr_field(JaclVal sv, JaclVal name);
JaclVal jacl_fbuf_subview_blob(JaclVal owner, int64_t payload_byte_off, int64_t count, int64_t elem_code);
JaclVal jacl_fstruct_typeof(JaclVal sv);
JaclVal jacl_fstruct_to_bytes(JaclVal sv);
JaclVal jacl_unbox_fstruct(JaclVal v, int64_t desc_ptr);
JaclVal jacl_unbox_scalar(JaclVal v, int64_t type_code);
JaclVal jacl_frame_view(JaclVal bytes, int64_t desc_ptr);

JaclVal jacl_slice_new(int64_t ptr, int64_t len, JaclVal owner, int64_t elem_size, int64_t elem_code);
JaclVal jacl_slice_from(JaclVal src);
int64_t jacl_slice_len_raw(JaclVal s);
int64_t jacl_slice_ptr_raw(JaclVal s);
JaclVal jacl_slice_len_v(JaclVal s);
JaclVal jacl_slice_get(JaclVal s, JaclVal idx);
JaclVal jacl_slice_set(JaclVal s, JaclVal idx, JaclVal val);
int     jacl_slice_equal(JaclVal a, JaclVal b);
void    jacl_fstruct_repr(void *rb, JaclVal sv);
void    jacl_slice_repr(void *rb, JaclVal sv);
JaclVal jacl_fstruct_destructure_rest(JaclVal v, JaclVal names, int32_t nn);

/* Exact fixed-point Decimal64(S) and Decimal128(S) (#387). */
JaclVal  jacl_decimal1(JaclVal v);
JaclVal  jacl_decimal(JaclVal v, JaclVal scale_v);
JaclVal  jacl_decimal64_1(JaclVal v);
JaclVal  jacl_decimal64(JaclVal v, JaclVal scale_v);
JaclVal  jacl_decimal128_1(JaclVal v);
JaclVal  jacl_decimal128(JaclVal v, JaclVal scale_v);
JaclVal  jacl_is_decimal(JaclVal v);
JaclVal  jacl_dec_scale(JaclVal v);
JaclVal  jacl_dec_width(JaclVal v);
JaclVal  jacl_dec_unscaled(JaclVal v);
JaclVal  jacl_dec_bytes(JaclVal v);
JaclVal  jacl_dec_add(JaclVal a, JaclVal b);
JaclVal  jacl_dec_sub(JaclVal a, JaclVal b);
JaclVal  jacl_dec_mul(JaclVal a, JaclVal b);
JaclVal  jacl_dec_div2(JaclVal a, JaclVal b);
JaclVal  jacl_dec_div(JaclVal a, JaclVal b, JaclVal scale_v);
JaclVal  jacl_dec_cmp(JaclVal a, JaclVal b);
JaclVal  jacl_dec_typeof(JaclVal v);
void     jacl_dec_raw_parts(JaclVal v, uint64_t *lo, int64_t *hi, uint8_t *scale, uint8_t *width);
int      jacl_dec_cmp_raw(JaclVal a, JaclVal b);
uint32_t jacl_dec_format(JaclVal v, char *out, uint32_t cap);
uint32_t jacl_dec_hash(JaclVal v);

/* Differential Dataflow PIC runtime & declarative logic/compositions/solve (#395). */
JaclVal jacl_dd_scope(void);
JaclVal jacl_dd_close(JaclVal scope);
JaclVal jacl_dd_input(JaclVal scope);
JaclVal jacl_dd_input_schema(JaclVal scope, JaclVal schema_or_fp);
JaclVal jacl_dd_input_summary(JaclVal scope, JaclVal summary_or_sfs);
JaclVal jacl_dd_input_summary_ref(JaclVal scope, JaclVal sfs, JaclVal ref_or_ver);
JaclVal jacl_dd_input_summary_pin(JaclVal scope, JaclVal sfs, JaclVal ref_or_ver, JaclVal pin);
JaclVal jacl_dd_push(JaclVal scope, JaclVal stream, JaclVal row, JaclVal diff);
JaclVal jacl_dd_arrange(JaclVal scope, JaclVal stream, JaclVal key_off, JaclVal key_len);
JaclVal jacl_dd_project(JaclVal scope, JaclVal stream, JaclVal slices);
JaclVal jacl_dd_project_schema(JaclVal scope, JaclVal stream, JaclVal slices, JaclVal out_schema);
JaclVal jacl_dd_distinct(JaclVal scope, JaclVal stream);
JaclVal jacl_dd_concat(JaclVal scope, JaclVal a, JaclVal b);
JaclVal jacl_dd_join(JaclVal scope, JaclVal arr_a, JaclVal arr_b, JaclVal spec);
JaclVal jacl_dd_join_schema(JaclVal scope, JaclVal arr_a, JaclVal arr_b, JaclVal spec, JaclVal out_schema);
JaclVal jacl_dd_antijoin(JaclVal scope, JaclVal left, JaclVal key_off, JaclVal key_len, JaclVal exclude_arr);
JaclVal jacl_dd_iterate(JaclVal scope, JaclVal seed, JaclVal edge_arr, JaclVal spec);
JaclVal jacl_dd_iterate_schema(JaclVal scope, JaclVal seed, JaclVal edge_arr, JaclVal spec, JaclVal out_schema);
JaclVal jacl_dd_reduce(JaclVal scope, JaclVal arr, JaclVal monoid, JaclVal val_off);
JaclVal jacl_dd_reduce_schema(JaclVal scope, JaclVal arr, JaclVal monoid, JaclVal val_off, JaclVal out_schema);
JaclVal jacl_dd_sink_map(JaclVal scope, JaclVal stream);
JaclVal jacl_dd_sink_pinmap(JaclVal scope, JaclVal stream);
JaclVal jacl_dd_sink_pinmap_opts(JaclVal scope, JaclVal stream, JaclVal opts);
JaclVal jacl_dd_sink_annotations(JaclVal scope, JaclVal stream);
JaclVal jacl_dd_sink_forbid(JaclVal scope, JaclVal stream, JaclVal name);
JaclVal jacl_dd_step(JaclVal scope, JaclVal epoch, JaclVal seq);
JaclVal jacl_dd_poll(JaclVal scope, JaclVal stream);
JaclVal jacl_dd_cursor(JaclVal scope, JaclVal arr);
JaclVal jacl_dd_pinmap_row(JaclVal name, JaclVal src, JaclVal ctr);
JaclVal jacl_dd_row_view(JaclVal bytes, JaclVal schema);
JaclVal jacl_dd_schema_fields(JaclVal schema);
JaclVal jacl_dd_composition(JaclVal name, JaclVal spec);
JaclVal jacl_dd_logic(JaclVal name, JaclVal spec);
JaclVal jacl_dd_query_at(JaclVal snapshot, JaclVal spec);
JaclVal jacl_dd_why(JaclVal prog, JaclVal rel, JaclVal tuple);
JaclVal jacl_dd_what_if(JaclVal prog, JaclVal deltas);
JaclVal jacl_dd_what_if_rel(JaclVal prog, JaclVal deltas, JaclVal rel);
JaclVal jacl_dd_solve(JaclVal problem);
JaclVal jacl_dd_compile_node(JaclVal name, JaclVal spec);

#endif /* JACLRT_H */
