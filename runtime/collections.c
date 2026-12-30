/* collections.c — JACL runtime collections (P1.5): persistent vector.
 *
 * Instantiates the real `lib/rrb_vec` (an include-as-template, proven to compile
 * through temen-llvm in Spike-1b) for `JaclVal` elements, with its allocation hooks
 * wired to the GC heap:
 *   - nodes (leaf/internal/root) -> jacl_alloc(JOBJ_NODE) so the GC traces them
 *     (conservative payload scan + interior-pointer resolution finds child node
 *     pointers AND heap-valued elements);
 *   - size tables / temp arrays -> jacl_alloc(JOBJ_BLOB) (marked via the owning
 *     node's pointer, never traced; freed by the GC, so the allocator's free is a
 *     no-op).
 *
 * A vector value is JACL_TAG_VECTOR over the RRB root cell. Reachability flows
 * value -> root -> internals -> leaves -> elements, so a live vector keeps its
 * heap elements alive; a dropped vector's nodes (and exclusively-owned elements)
 * are reclaimed.
 */
#include "jaclrt.h"
#include <stddef.h>

/* node allocation -> a traced GC cell; returns the node payload (rrb's storage). */
static void* jvec_gc_alloc(int obj_type, unsigned long sz) {
  (void)obj_type;
  return jacl_obj_payload((JaclObj*)jacl_alloc(JOBJ_NODE, (uint32_t)sz));
}
/* size-table / temp allocator -> an untraced GC blob; free is a no-op (GC owns it). */
static void* jvec_aux_alloc(void *c, size_t n) { (void)c; return jacl_obj_payload((JaclObj*)jacl_alloc(JOBJ_BLOB, (uint32_t)n)); }
static void* jvec_aux_realloc(void *c, void *p, size_t n) { (void)c; (void)p; return jvec_aux_alloc(c, n); }
static void  jvec_aux_free(void *c, void *p) { (void)c; (void)p; }

#define RRB_VEC_T               JaclVal
#define RRB_VEC_NAME            jvec
#define RRB_VEC_GC_ALLOC(ot,sz) jvec_gc_alloc((ot),(sz))
#define RRB_VEC_GC_OBJ_INTERNAL JOBJ_NODE
#define RRB_VEC_GC_OBJ_LEAF     JOBJ_NODE
#define RRB_VEC_GC_OBJ_ROOT     JOBJ_NODE
#define RRB_VEC_ALLOCATOR       ((Allocator){ .alloc=jvec_aux_alloc, .realloc=jvec_aux_realloc, .free=jvec_aux_free, .ctx=0 })
#include "../lib/rrb_vec/rrb_vec.h"

/* Public vector API — noinline so vectors are opaque runtime values (live on the
 * stack across a collection, visible to gc.roots), per the runtime-opacity rule. */
__attribute__((noinline)) JaclVal jacl_vec_empty(void) {
  JACL_ROOTS_0();
  JaclVal res = jaclrt_from_ptr(JACL_TAG_VECTOR, jvec_empty());
  JACL_ROOTS_0_END();
  return res;
}
__attribute__((noinline)) JaclVal jacl_vec_push(JaclVal vec, JaclVal elem) {
  JACL_ROOTS_2(vec, elem);
  jvec_root *r = (jvec_root*)jaclrt_as_ptr(vec);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_VECTOR, jvec_push_back(r, elem)) | jaclrt_data_flags(vec);
  JACL_ROOTS_END();
  return res;
}
__attribute__((noinline)) JaclVal jacl_vec_get(JaclVal vec, uint32_t idx) {
  jvec_root *r = (jvec_root*)jaclrt_as_ptr(vec);
  jvec_get_result g = jvec_get(r, idx);
  return g.found ? (g.value | jaclrt_data_flags(vec)) : JACL_NIL;
}
__attribute__((noinline)) uint32_t jacl_vec_count(JaclVal vec) {
  return jvec_count((jvec_root*)jaclrt_as_ptr(vec));
}

/* ===================================================================
 * Persistent map (HAMT) over the GC heap — JaclVal -> JaclVal (P1.5).
 * Nodes are JOBJ_NODE (traced: leaf slots hold key/value JaclVals, internal
 * nodes hold child pointers — all found by the conservative payload scan).
 * Empty map = JACL_TAG_MAP over a NULL root.
 * =================================================================== */
static void* jmap_gc_alloc(int obj_type, unsigned long sz) {
  (void)obj_type;
  return jacl_obj_payload((JaclObj*)jacl_alloc(JOBJ_NODE, (uint32_t)sz));
}

/* value-aware key hash/eq: strings by content, vectors structurally (elementwise,
 * recursive — consistent with jacl_val_equal so composite keys work), everything
 * else by bits. jacl_val_equal lives in builtins.c (later in the unity TU). */
int jacl_val_equal(JaclVal a, JaclVal b); /* fwd (unity) */
static uint32_t jmap_key_hash(JaclVal k) {
  if (jaclrt_is_string(k)) return jacl_str_hash(k);
  if (jaclrt_type_index(k) == 0x06) {              /* VECTOR: FNV over element hashes */
    uint32_t n = jacl_vec_count(k);
    uint32_t h = 0x811c9dc5u ^ n;
    for (uint32_t i = 0; i < n; i++) h = (h ^ jmap_key_hash(jacl_vec_get(k, i))) * 16777619u;
    return h;
  }
  /* A bigint is a pointer, and hashing the pointer would put two equal numbers in different
   * buckets — the exact failure #107 was. It hashes its limbs instead. */
  if (jaclrt_type_index(k) == 0x09) return jacl_big_hash(k);
  if (jaclrt_type_index(k) == 0x18) return jacl_dec_hash(k);
  uint64_t x = k & (JACL_TYPE_MASK | JACL_PAYLOAD_MASK); /* scalar: ignore flag bits, matching jacl_val_equal */
  x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
  return (uint32_t)x;
}
static bool jmap_key_eq(JaclVal a, JaclVal b) { return jacl_val_equal(a, b) != 0; }

#define HAMT_KEY_T              JaclVal
#define HAMT_VAL_T              JaclVal
#define HAMT_NAME               jmap
#define HAMT_GC_ALLOC(ot,sz)    jmap_gc_alloc((ot),(sz))
#define HAMT_GC_OBJ_INTERNAL    JOBJ_NODE
#define HAMT_GC_OBJ_LEAF        JOBJ_NODE
#define HAMT_GC_OBJ_COLLISION   JOBJ_NODE
#include "../lib/hamt/hamt.h"

void jacl_map_init(void) { jmap_set_key_handlers(jmap_key_hash, jmap_key_eq); }

__attribute__((noinline)) JaclVal jacl_map_empty(void) {
  return jaclrt_from_ptr(JACL_TAG_MAP, (void*)0);
}
__attribute__((noinline)) JaclVal jacl_map_set(JaclVal m, JaclVal key, JaclVal val) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_is_error(key)) return key;
  if (jaclrt_is_error(val)) return val;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  JACL_ROOTS_3(m, key, val);
  jmap_node *r = (jmap_node*)jaclrt_as_ptr(m);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_MAP, jmap_set(r, key, val)) | jaclrt_data_flags(m);
  JACL_ROOTS_END();
  return res;
}
/* Internal map-set variant for globals and `$ctx`: stores `val` verbatim even when `val` is a
 * first-class error value (`def r [fallible]`), so binding an error never poisons the map. */
__attribute__((noinline)) JaclVal jacl_map_set_raw(JaclVal m, JaclVal key, JaclVal val) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_is_error(key)) return key;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  JACL_ROOTS_3(m, key, val);
  jmap_node *r = (jmap_node*)jaclrt_as_ptr(m);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_MAP, jmap_set(r, key, val)) | jaclrt_data_flags(m);
  JACL_ROOTS_END();
  return res;
}
__attribute__((noinline)) int jacl_map_has(JaclVal m, JaclVal key) {
  if (jaclrt_type_index(m) != 0x07) return 0;
  return jmap_has((jmap_node*)jaclrt_as_ptr(m), key);
}
__attribute__((noinline)) JaclVal jacl_map_get(JaclVal m, JaclVal key) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_is_error(key)) return key;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  jmap_node *r = (jmap_node*)jaclrt_as_ptr(m);
  if (!jmap_has(r, key)) return JACL_NIL;
  return jmap_get(r, key) | jaclrt_data_flags(m);
}
__attribute__((noinline)) JaclVal jacl_map_remove(JaclVal m, JaclVal key) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_is_error(key)) return key;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  JACL_ROOTS_2(m, key);
  jmap_node *r = (jmap_node*)jaclrt_as_ptr(m);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_MAP, jmap_unset(r, key)) | jaclrt_data_flags(m);
  JACL_ROOTS_END();
  return res;
}
/* Persistent element update: a new vector with v[idx] = elem (nil-vec/OOB -> error). */
__attribute__((noinline)) JaclVal jacl_vec_set(JaclVal vec, uint32_t idx, JaclVal elem) {
  jvec_root *r = (jvec_root*)jaclrt_as_ptr(vec);
  uint32_t n = jvec_count(r);
  uint64_t flags = jaclrt_data_flags(vec);
  if (idx < n) {                                   /* in-bounds persistent update */
    JACL_ROOTS_2(vec, elem);
    jvec_root *out = jvec_set(r, idx, elem);
    JaclVal res = out ? (jaclrt_from_ptr(JACL_TAG_VECTOR, out) | flags) : jaclrt_error();
    JACL_ROOTS_END();
    return res;
  }
  if (idx - n > (1u << 20)) return jaclrt_error();  /* absurd grow */
  /* lenient: setting past the end grows the vector with nil gaps, then places elem. */
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } rf;
  rf.slots[0] = (int64_t)vec; rf.slots[1] = (int64_t)elem;
  jacl_root_enter(&rf.hdr); rf.hdr.count = 2;
  JaclVal v = vec;
  for (uint32_t i = n; i < idx; i++) { v = jacl_vec_push(v, JACL_NIL); rf.slots[0] = (int64_t)v; }
  v = jacl_vec_push(v, elem);
  jacl_root_leave(&rf.hdr);
  return v | flags;
}
/* Persistent concatenation of two vectors (dynamic or typed). Anything else is an error, not a
 * root cell to read: `[vec-concat …]` and a spread `..$xs` hand this whatever the program has. */
__attribute__((noinline)) JaclVal jacl_vec_concat(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  uint32_t ta = jaclrt_type_index(a), tb = jaclrt_type_index(b);
  if ((ta != 0x06 && ta != 0x1B) || (tb != 0x06 && tb != 0x1B)) return jaclrt_error();
  uint64_t flags = jaclrt_data_flags(a) | jaclrt_data_flags(b);
  JACL_ROOTS_2(a, b);
  jvec_root *ra = (jvec_root*)jaclrt_as_ptr(a), *rb = (jvec_root*)jaclrt_as_ptr(b);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_VECTOR, jvec_concat(ra, rb)) | flags;
  JACL_ROOTS_END();
  return res;
}
/* Copy up to `cap` (key, value) entries into ks/vs; returns the number written.
 * Structural equality, rendering, and map-keys/vals build on this. */
__attribute__((noinline)) uint32_t jacl_map_entries(JaclVal m, JaclVal *ks, JaclVal *vs, uint32_t cap) {
  if (jaclrt_type_index(m) != 0x07) return 0;
  jmap_node *root = (jmap_node*)jaclrt_as_ptr(m);
  if (!root) return 0;
  jmap_iter it = jmap_iter_init(root);
  uint32_t n = 0;
  while (n < cap) {
    jmap_iter_result r = jmap_next_leaf(&it);
    if (r.done) break;
    ks[n] = r.item->slots[0];
    vs[n] = *(JaclVal *)((char *)r.item->slots + sizeof(JaclVal) * r.item->key_stride);
    n++;
  }
  return n;
}
__attribute__((noinline)) uint32_t jacl_map_count(JaclVal m) {
  if (jaclrt_type_index(m) != 0x07) return 0;
  return (uint32_t)jmap_count((jmap_node*)jaclrt_as_ptr(m));
}

/* ===================================================================
 * Mutable array (JACL_TAG_ARR, mirrors the old VM's [Arr T] semantics
 * dynamically): a HEADER cell so every alias sees mutations —
 *   header (JOBJ_NODE): [0] count (JaclVal i32), [1] cap (JaclVal i32),
 *                       [2] data (JaclVal -> data cell)
 *   data   (JOBJ_NODE): cap JaclVal element slots (traced).
 * Growth allocates a doubled data cell and repoints the header, so
 * outstanding references (aliases) keep observing the same array.
 * =================================================================== */
#define JACL_ARR_MIN_CAP 8
static JaclVal arr_data_new(int32_t cap) {
  JaclObj *d = (JaclObj *)jacl_alloc(JOBJ_NODE, (uint32_t)cap * 8u);
  return jaclrt_from_ptr(JACL_TAG_VECTOR, d);   /* tag irrelevant; traced via header */
}
__attribute__((noinline)) JaclVal jacl_arr_new(void) {
  JACL_ROOTS_0();
  JaclObj *h = (JaclObj *)jacl_alloc(JOBJ_NODE, 3 * 8u);
  JaclVal *p = (JaclVal *)jacl_obj_payload(h);
  p[0] = jaclrt_i32(0);
  p[1] = jaclrt_i32(JACL_ARR_MIN_CAP);
  p[2] = arr_data_new(JACL_ARR_MIN_CAP);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_ARR, h);
  JACL_ROOTS_0_END();
  return res;
}
static JaclVal *arr_hdr(JaclVal a) {
  if (jaclrt_type_index(a) != 0x1A) return 0;
  return (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(a));
}
__attribute__((noinline)) uint32_t jacl_arr_count(JaclVal a) {
  JaclVal *h = arr_hdr(a);
  return h ? (uint32_t)jaclrt_as_i32(h[0]) : 0;
}
__attribute__((noinline)) JaclVal jacl_arr_get(JaclVal a, uint32_t i) {
  JaclVal *h = arr_hdr(a);
  if (!h) return jaclrt_error();                                  /* not an array */
  if (i >= (uint32_t)jaclrt_as_i32(h[0])) return JACL_NIL;        /* lenient OOB -> nil */
  return ((JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2])))[i] | jaclrt_data_flags(a);
}
__attribute__((noinline)) JaclVal jacl_arr_push(JaclVal a, JaclVal v) {
  JaclVal *h = arr_hdr(a);
  if (!h) return jaclrt_error();
  int32_t n = jaclrt_as_i32(h[0]), cap = jaclrt_as_i32(h[1]);
  if (n == cap) {                                  /* grow: copy into a doubled data cell */
    JACL_ROOTS_2(a, v);
    int32_t ncap = cap * 2;
    JaclVal nd = arr_data_new(ncap);
    h = arr_hdr(a);                                /* re-read: alloc may have collected */
    JaclVal *src = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2]));
    JaclVal *dst = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(nd));
    for (int32_t k = 0; k < n; k++) dst[k] = src[k];
    h[2] = nd;
    h[1] = jaclrt_i32(ncap);
    JACL_ROOTS_END();
  }
  ((JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2])))[n] = v;
  h[0] = jaclrt_i32(n + 1);
  return a;
}
/* A fresh independent copy of an array (the by-value `[Buf N T]` proc-param model): the
 * new array has the same length/contents, and any nested array element (an inner buffer)
 * is copied recursively so a `[Buf N [Buf M T]]` is deep by-value. Non-array elements are
 * shared by value (they are immutable JaclVals). A non-array input is returned unchanged. */
__attribute__((noinline)) JaclVal jacl_arr_copy(JaclVal a) {
  if (jaclrt_type_index(a) == 0x1E) return jacl_fbuf_copy(a) | jaclrt_data_flags(a);   /* flat buffer: independent copy */
  JaclVal *h = arr_hdr(a);
  if (!h) return a;
  uint64_t flags = jaclrt_data_flags(a);
  uint32_t n = (uint32_t)jaclrt_as_i32(h[0]);
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } rf;
  rf.slots[0] = (int64_t)a; rf.slots[1] = 0;
  jacl_root_enter(&rf.hdr); rf.hdr.count = 2;
  JaclVal out = jacl_arr_new();
  rf.slots[1] = (int64_t)out;
  for (uint32_t i = 0; i < n; i++) {
    JaclVal e = jacl_arr_get(a, i);
    if (jaclrt_type_index(e) == 0x1A) e = jacl_arr_copy(e);   /* nested buffer: deep copy */
    out = jacl_arr_push(out, e);
    rf.slots[1] = (int64_t)out;
  }
  jacl_root_leave(&rf.hdr);
  return out | flags;
}
__attribute__((noinline)) JaclVal jacl_arr_pop(JaclVal a) {
  JaclVal *h = arr_hdr(a);
  if (!h) return jaclrt_error();
  int32_t n = jaclrt_as_i32(h[0]);
  if (n <= 0) return JACL_NIL;                     /* lenient: pop empty -> nil */
  JaclVal *d = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2]));
  JaclVal v = d[n - 1] | jaclrt_data_flags(a);
  d[n - 1] = JACL_NIL;
  h[0] = jaclrt_i32(n - 1);
  return v;
}
JaclVal jacl_arr_get_at(JaclVal a, JaclVal idx) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_type_index(a) == 0x1E) return jacl_fbuf_get(a, idx);   /* flat scalar buffer */
  if (jaclrt_type_index(a) == 0x1F) return jacl_fptr_get(a, idx);   /* flat pointer: $p->i */
  if (jaclrt_type_index(a) == 0x16) return jacl_slice_get(a, idx);  /* [Slice T] */
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  if (jaclrt_as_i32(idx) < 0) return JACL_NIL;     /* lenient: negative index -> nil */
  return jacl_arr_get(a, (uint32_t)jaclrt_as_i32(idx));
}
JaclVal jacl_arr_set_at(JaclVal a, JaclVal idx, JaclVal v) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_type_index(a) == 0x1E) return jacl_fbuf_set(a, idx, v);   /* flat scalar buffer */
  if (jaclrt_type_index(a) == 0x1F) return jacl_fptr_set(a, idx, v);   /* flat pointer: set $p->i */
  if (jaclrt_type_index(a) == 0x16) return jacl_slice_set(a, idx, v);  /* [Slice T] */
  /* A fat pointer target (`set $p->N V`) writes base[offset+N] in place. */
  if (jaclrt_type_index(a) == 0x1D && jaclrt_is_i32(idx)) {
    JaclVal base, off;
    if (!jacl_fatptr_parts(a, &base, &off)) return jaclrt_error();
    return jacl_arr_set_at(base, jaclrt_i32(jaclrt_as_i32(off) + jaclrt_as_i32(idx)), v);
  }
  if (!arr_hdr(a) || !jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (i < 0) return jaclrt_error();                /* negative set stays an error */
  if (i - jaclrt_as_i32(arr_hdr(a)[0]) > (1 << 20)) return jaclrt_error();  /* absurd grow */
  /* lenient: setting past the end grows the array with nil gaps (re-read the header
   * after each push — growth may reallocate the data cell / trigger a collection). */
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } rf;
  rf.slots[0] = (int64_t)a; rf.slots[1] = (int64_t)v;
  jacl_root_enter(&rf.hdr); rf.hdr.count = 2;
  while (jaclrt_as_i32(arr_hdr(a)[0]) <= i) jacl_arr_push(a, JACL_NIL);
  JaclVal *h = arr_hdr(a);
  ((JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2])))[i] = v;
  jacl_root_leave(&rf.hdr);
  return v;
}
/* Like jacl_arr_set_at but back-fills an OOB grow with 0 rather than nil — the typed
 * default for a `[Arr <int>]`, so a subsequent in-bounds read returns 0, not nil. */
JaclVal jacl_arr_set_at_zero(JaclVal a, JaclVal idx, JaclVal v) {
  if (jaclrt_is_error(a)) return a;
  if (!arr_hdr(a) || !jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (i < 0) return jaclrt_error();
  if (i - jaclrt_as_i32(arr_hdr(a)[0]) > (1 << 20)) return jaclrt_error();
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } rf;
  rf.slots[0] = (int64_t)a; rf.slots[1] = (int64_t)v;
  jacl_root_enter(&rf.hdr); rf.hdr.count = 2;
  while (jaclrt_as_i32(arr_hdr(a)[0]) <= i) jacl_arr_push(a, jaclrt_i32(0));
  JaclVal *h = arr_hdr(a);
  ((JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(h[2])))[i] = v;
  jacl_root_leave(&rf.hdr);
  return v;
}
/* Element access across index-able collections (for-each's accessor). */
JaclVal jacl_index_get(JaclVal coll, JaclVal idx) {
  if (jaclrt_type_index(coll) == 0x1E) return jacl_fbuf_get(coll, idx);   /* flat scalar buffer */
  if (jaclrt_type_index(coll) == 0x1F) return jacl_fptr_get(coll, idx);   /* flat pointer: $p->N */
  if (jaclrt_type_index(coll) == 0x16) return jacl_slice_get(coll, idx);  /* [Slice T] */
  /* A fat pointer (`$p->N`) reads base[offset+N] — a deref, not a slot read. */
  if (jaclrt_type_index(coll) == 0x1D && jaclrt_is_i32(idx)) {
    JaclVal base, off;
    if (!jacl_fatptr_parts(coll, &base, &off)) return jaclrt_error();
    return jacl_index_get(base, jaclrt_i32(jaclrt_as_i32(off) + jaclrt_as_i32(idx)));
  }
  if (jaclrt_type_index(coll) == 0x1A) return jacl_arr_get_at(coll, idx);
  return jacl_vec_get_at(coll, idx);
}
