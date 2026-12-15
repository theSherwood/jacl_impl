/* flat_v2.c — Type System v2 runtime support (#337, #340, #94, #210).
 *
 * Implements:
 *   - Float raw boxing/unboxing (`jacl_f64_box`/`unbox`, `jacl_f32_box`/`unbox`) for #94.
 *   - Flat LP64 LE C-ABI structs (`JACL_TAG_FSTRUCT` over `JOBJ_BLOB`):
 *       offset  0..8  : JaclObj hdr (JOBJ_BLOB — TEMEN_GC_FLAG_LEAF, zeroed on alloc)
 *       offset  8..16 : uint64_t desc_ptr (read-only static JaclFlatDesc in module `data ro`)
 *       offset 16..   : raw LP64 LE bytes[byte_size] (16-byte aligned, zeroed padding)
 *   - Fat slices (`JACL_TAG_SLICE` over `JOBJ_NODE`, traced so `owner` stays alive):
 *       [0] raw ptr (i64)  [1] len (i64)  [2] owner (JaclVal)  [3] elem_size  [4] elem_code
 *   - Explicit `[unbox T $v]` with #95 taint/secret refusal.
 *   - Unir flat wire `[frame-view T $bytes]` and `jacl_fstruct_to_bytes` (#210).
 */
#include <string.h>

typedef struct {
  uint32_t offset;
  uint32_t size;
  uint16_t type_code; /* 0..9 scalar, 10 bool, 11 ptr, 12 slice, 13 fnptr, 14 struct, 15 buf */
  uint16_t name_len;
  uint32_t name_off;
  uint64_t aux;       /* struct: rel desc off; buf: (ecode<<32)|count; slice: ecode */
} JaclFlatFieldDesc;

typedef struct {
  uint32_t type_id;
  uint32_t byte_size;
  uint32_t name_len;
  uint32_t field_count;
} JaclFlatDesc;

/* ---- #94: raw float boxing / unboxing ---- */

JaclVal jacl_f64_box(int64_t bits) {
  return jacl_wide_new(0x10, bits);
}

int64_t jacl_f64_unbox(JaclVal v) {
  union { double d; int64_t b; } c;
  c.d = jacl_num_f64(v);
  return c.b;
}

JaclVal jacl_f32_box(int64_t bits) {
  return JACL_TAG_F32 | ((uint64_t)(uint32_t)bits);
}

int64_t jacl_f32_unbox(JaclVal v) {
  if (jaclrt_type_index(v) == 0x03) return (int64_t)(uint64_t)(uint32_t)(v & 0xFFFFFFFFu);
  union { float f; uint32_t b; } c;
  c.f = (float)jacl_num_f64(v);
  return (int64_t)(uint64_t)c.b;
}

/* ---- Flat LP64 LE struct helpers ---- */

static inline const JaclFlatDesc *fstruct_desc(JaclVal sv) {
  const uint64_t *p = (const uint64_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(sv));
  return (const JaclFlatDesc *)(uintptr_t)p[0];
}

static inline uint8_t *fstruct_bytes(JaclVal sv) {
  return (uint8_t *)jaclrt_as_ptr(sv) + JACL_FSTRUCT_DATA_OFF;
}

static inline const JaclFlatFieldDesc *fdesc_fields(const JaclFlatDesc *d) {
  return (const JaclFlatFieldDesc *)((const uint8_t *)d + sizeof(JaclFlatDesc));
}

static inline const char *fdesc_name(const JaclFlatDesc *d) {
  return (const char *)((const uint8_t *)d + sizeof(JaclFlatDesc) +
                        (size_t)d->field_count * sizeof(JaclFlatFieldDesc));
}

JaclVal jacl_fstruct_new(int64_t desc_ptr) {
  const JaclFlatDesc *d = (const JaclFlatDesc *)(uintptr_t)desc_ptr;
  uint32_t sz = d ? d->byte_size : 0;
  /* jacl_alloc(JOBJ_BLOB, ...) returns zeroed memory -> guaranteed zeroed padding! */
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_BLOB, 8u + sz);
  uint64_t *p = (uint64_t *)jacl_obj_payload(o);
  p[0] = (uint64_t)desc_ptr;
  return jaclrt_from_ptr(JACL_TAG_FSTRUCT, o);
}

JaclVal jacl_fstruct_copy(JaclVal v) {
  if (jaclrt_type_index(v) != 0x13) return v;
  JACL_ROOTS_1(v);
  const JaclFlatDesc *d = fstruct_desc(v);
  uint32_t sz = d ? d->byte_size : 0;
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_BLOB, 8u + sz);
  uint64_t *p = (uint64_t *)jacl_obj_payload(o);
  p[0] = (uint64_t)(uintptr_t)d;
  if (sz > 0) memcpy((uint8_t *)o + JACL_FSTRUCT_DATA_OFF, fstruct_bytes(v), sz);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_FSTRUCT, o) | jaclrt_data_flags(v);
  JACL_ROOTS_END();
  return res;
}

int64_t jacl_fstruct_data_ptr(JaclVal v) {
  if (jaclrt_type_index(v) != 0x13) return 0;
  return (int64_t)jacl_fb_pti(fstruct_bytes(v));
}

int jacl_fstruct_equal(JaclVal a, JaclVal b) {
  const JaclFlatDesc *da = fstruct_desc(a);
  const JaclFlatDesc *db = fstruct_desc(b);
  if (!da || !db) return da == db;
  if (da->type_id != db->type_id || da->byte_size != db->byte_size) return 0;
  if (da->byte_size == 0) return 1;
  return memcmp(fstruct_bytes(a), fstruct_bytes(b), da->byte_size) == 0;
}

JaclVal jacl_fstruct_typeof(JaclVal sv) {
  const JaclFlatDesc *d = fstruct_desc(sv);
  if (!d) return jacl_str_new("struct", 6);
  return jacl_str_new(fdesc_name(d), d->name_len);
}

JaclVal jacl_fbuf_subview_blob(JaclVal owner, int64_t payload_byte_off, int64_t count, int64_t elem_code) {
  int32_t ec = (int32_t)elem_code;
  int es = fb_esize(ec);
  int32_t base = (int32_t)(payload_byte_off / (int64_t)es);
  JACL_ROOTS_1(owner);
  JaclObj *hdr = (JaclObj *)jacl_alloc(JOBJ_NODE, 5u * 8u);
  JaclVal *h = (JaclVal *)jacl_obj_payload(hdr);
  h[0] = jaclrt_i32(ec);
  h[1] = jaclrt_i32(base);
  h[2] = owner;
  h[3] = jaclrt_i32(1);
  h[4] = jaclrt_i32((int32_t)count);
  JaclVal res = jaclrt_from_ptr(JACL_TAG_FBUF, hdr) | jaclrt_data_flags(owner);
  JACL_ROOTS_END();
  return res;
}

static JaclVal fstruct_load_field(JaclVal owner, const JaclFlatDesc *d,
                                  const JaclFlatFieldDesc *f, const uint8_t *slot) {
  uint16_t tc = f->type_code;
  if (tc < 10) return fb_load(slot, (int32_t)tc);
  if (tc == 10) return jaclrt_bool(*slot != 0);
  if (tc == 11) {
    uint64_t addr = 0;
    memcpy(&addr, slot, 8);
    return jacl_ptr_cast(jacl_u64_box((int64_t)addr), jacl_str_new("void", 4));
  }
  if (tc == 12) {
    uint64_t ptr = 0, len = 0;
    memcpy(&ptr, slot, 8);
    memcpy(&len, slot + 8, 8);
    int32_t ec = (int32_t)(f->aux & 0xFFFFFFFFu);
    return jacl_slice_new((int64_t)ptr, (int64_t)len, owner, (int64_t)fb_esize(ec), (int64_t)ec);
  }
  if (tc == 13) {
    uint64_t fn = 0;
    memcpy(&fn, slot, 8);
    return JACL_TAG_FNPTR | (fn & JACL_PAYLOAD_MASK);
  }
  if (tc == 14) {
    const uint8_t *sub = (const uint8_t *)d + (int64_t)f->aux;
    JACL_ROOTS_1(owner);
    JaclVal res = jacl_fstruct_new((int64_t)(uintptr_t)sub);
    if (f->size > 0) memcpy(fstruct_bytes(res), slot, f->size);
    JACL_ROOTS_END();
    return res;
  }
  if (tc == 15) {
    int32_t ec = (int32_t)(f->aux >> 32);
    int32_t cnt = (int32_t)(f->aux & 0xFFFFFFFFu);
    return jacl_fbuf_subview_blob(owner, 8 + (int64_t)f->offset, (int64_t)cnt, (int64_t)ec);
  }
  return JACL_NIL;
}

static void fstruct_store_field(const JaclFlatFieldDesc *f, uint8_t *slot, JaclVal v) {
  uint16_t tc = f->type_code;
  if (tc < 10) { fb_store(slot, (int32_t)tc, v); return; }
  if (tc == 10) { *slot = jaclrt_as_bool(v) ? 1u : 0u; return; }
  if (tc == 11) {
    uint64_t addr = (uint64_t)jacl_raw_ptr(v);
    memcpy(slot, &addr, 8);
    return;
  }
  if (tc == 12 && jaclrt_type_index(v) == 0x16) {
    uint64_t ptr = (uint64_t)jacl_slice_ptr_raw(v);
    uint64_t len = (uint64_t)jacl_slice_len_raw(v);
    memcpy(slot, &ptr, 8);
    memcpy(slot + 8, &len, 8);
    return;
  }
  if (tc == 13) {
    uint64_t fn = (jaclrt_type_index(v) == 0x08) ? (uint64_t)jacl_closure_fn(v) : (v & JACL_PAYLOAD_MASK);
    memcpy(slot, &fn, 8);
    return;
  }
  if (tc == 14 && jaclrt_type_index(v) == 0x13) {
    if (f->size > 0) memcpy(slot, fstruct_bytes(v), f->size);
    return;
  }
  if (tc == 15 && jaclrt_type_index(v) == 0x1E) {
    if (f->size > 0) memcpy(slot, fb_data(v), f->size);
    return;
  }
}

static inline JaclVal jacl_err_str(const char *s) {
  uint32_t n = 0;
  while (s[n]) n++;
  return jaclrt_set_error(jacl_str_new(s, n));
}

JaclVal jacl_fstruct_get(JaclVal sv, JaclVal name) {
  if (jaclrt_is_error(sv)) return sv;
  if (jaclrt_type_index(sv) != 0x13) return jaclrt_error();
  const JaclFlatDesc *d = fstruct_desc(sv);
  if (!d) return jaclrt_error();
  uint32_t nl = jacl_str_len(name);
  char nbuf[128];
  if (nl >= sizeof(nbuf)) return jaclrt_error();
  jacl_str_bytes(name, nbuf, (uint32_t)sizeof(nbuf));
  const JaclFlatFieldDesc *fs = fdesc_fields(d);
  for (uint32_t i = 0; i < d->field_count; i++) {
    if (fs[i].name_len == nl &&
        memcmp((const uint8_t *)d + fs[i].name_off, nbuf, nl) == 0) {
      return fstruct_load_field(sv, d, &fs[i], fstruct_bytes(sv) + fs[i].offset) |
             jaclrt_data_flags(sv);
    }
  }
  return jaclrt_error();
}

JaclVal jacl_fstruct_put(JaclVal sv, JaclVal name, JaclVal val) {
  if (jaclrt_is_error(sv)) return sv;
  if (jaclrt_is_error(val)) return val;
  if (jaclrt_type_index(sv) != 0x13) return jaclrt_error();
  const JaclFlatDesc *d = fstruct_desc(sv);
  if (!d) return jaclrt_error();
  uint32_t nl = jacl_str_len(name);
  char nbuf[128];
  if (nl >= sizeof(nbuf)) return jaclrt_error();
  jacl_str_bytes(name, nbuf, (uint32_t)sizeof(nbuf));
  const JaclFlatFieldDesc *fs = fdesc_fields(d);
  for (uint32_t i = 0; i < d->field_count; i++) {
    if (fs[i].name_len == nl &&
        memcmp((const uint8_t *)d + fs[i].name_off, nbuf, nl) == 0) {
      fstruct_store_field(&fs[i], fstruct_bytes(sv) + fs[i].offset, val);
      return val;
    }
  }
  return jaclrt_error();
}

JaclVal jacl_fstruct_addr_field(JaclVal sv, JaclVal name) {
  if (jaclrt_is_error(sv)) return sv;
  if (jaclrt_type_index(sv) != 0x13) return jaclrt_error();
  if (jaclrt_is_nil(name)) {
    JACL_ROOTS_1(sv);
    JaclVal tn = jacl_fstruct_typeof(sv);
    JaclVal res = jacl_ptr_cast(jacl_u64_box(jacl_fstruct_data_ptr(sv)), tn);
    JACL_ROOTS_END();
    return res;
  }
  if (!jaclrt_is_string(name)) return jaclrt_error();
  const JaclFlatDesc *d = fstruct_desc(sv);
  if (!d) return jaclrt_error();
  uint32_t nl = jacl_str_len(name);
  char nbuf[128];
  if (nl >= sizeof(nbuf)) return jaclrt_error();
  jacl_str_bytes(name, nbuf, (uint32_t)sizeof(nbuf));
  const JaclFlatFieldDesc *fs = fdesc_fields(d);
  for (uint32_t i = 0; i < d->field_count; i++) {
    if (fs[i].name_len == nl &&
        memcmp((const uint8_t *)d + fs[i].name_off, nbuf, nl) == 0) {
      int64_t addr = jacl_fstruct_data_ptr(sv) + (int64_t)fs[i].offset;
      if (fs[i].type_code < 10) {
        JACL_ROOTS_0();
        JaclObj *p = (JaclObj *)jacl_alloc(JOBJ_NODE, 2 * 8);
        JaclVal *pp = (JaclVal *)jacl_obj_payload(p);
        pp[0] = jacl_int_result(addr);
        pp[1] = jaclrt_i32((int32_t)fs[i].type_code);
        JaclVal res = jaclrt_from_ptr(JACL_TAG_FPTR, p);
        JACL_ROOTS_0_END();
        return res;
      }
      return jacl_ptr_cast(jacl_u64_box(addr), jacl_str_new("void", 4));
    }
  }
  return jaclrt_error();
}

void jacl_fstruct_repr(void *rb_v, JaclVal sv) {
  JaclRepr *rb = (JaclRepr *)rb_v;
  uint64_t sf = jaclrt_data_flags(sv);
  const JaclFlatDesc *d = fstruct_desc(sv);
  if (!d) { repr_put(rb, "[struct]", 8); return; }
  repr_put(rb, "[", 1);
  repr_put(rb, fdesc_name(d), d->name_len);
  const JaclFlatFieldDesc *fs = fdesc_fields(d);
  for (uint32_t i = 0; i < d->field_count; i++) {
    repr_put(rb, " ", 1);
    repr_put(rb, (const char *)((const uint8_t *)d + fs[i].name_off), fs[i].name_len);
    repr_put(rb, " ", 1);
    JaclVal fv = fstruct_load_field(sv, d, &fs[i], fstruct_bytes(sv) + fs[i].offset) | sf;
    repr_val(rb, fv, 1, 1);
  }
  repr_put(rb, "]", 1);
}

JaclVal jacl_fstruct_destructure_rest(JaclVal v, JaclVal names, int32_t nn) {
  const JaclFlatDesc *d = fstruct_desc(v);
  if (!d) return jacl_map_empty();
  JACL_KEEP(keep, 3);
  keep[0] = v;
  keep[1] = names;
  keep[2] = jacl_map_empty();
  const JaclFlatFieldDesc *fs = fdesc_fields(d);
  for (uint32_t f = 0; f < d->field_count; f++) {
    JaclVal fname = jacl_str_new((const char *)((const uint8_t *)d + fs[f].name_off), fs[f].name_len);
    int named = 0;
    for (int32_t i = 0; i < nn && !named; i++)
      named = jacl_str_eq(jacl_vec_get_at(keep[1], jaclrt_i32(i)), fname);
    if (!named) {
      JaclVal fv = fstruct_load_field(keep[0], d, &fs[f], fstruct_bytes(keep[0]) + fs[f].offset);
      keep[2] = jacl_map_set(keep[2], fname, fv);
    }
  }
  JaclVal res = keep[2];
  JACL_KEEP_END(keep);
  return res;
}

/* ---- Explicit [unbox T $v] with #95 taint/secret refusal ---- */

JaclVal jacl_unbox_fstruct(JaclVal v, int64_t desc_ptr) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_tainted(v) || jaclrt_is_secret(v))
    return jacl_err_str("unbox refused: tainted or secret value cannot cross into static memory");
  if (jaclrt_type_index(v) == 0x0B) {
    v = jacl_box_get(v);
    if (jaclrt_is_tainted(v) || jaclrt_is_secret(v))
      return jacl_err_str("unbox refused: tainted or secret value cannot cross into static memory");
  }
  if (jaclrt_type_index(v) != 0x13)
    return jacl_err_str("unbox failed: expected flat struct value");
  const JaclFlatDesc *want = (const JaclFlatDesc *)(uintptr_t)desc_ptr;
  const JaclFlatDesc *got = fstruct_desc(v);
  if (!want || !got || want->type_id != got->type_id || want->byte_size != got->byte_size)
    return jacl_err_str("unbox failed: struct type mismatch");
  return jacl_fstruct_copy(v);
}

/* Scalar type_code: 0 i8, 1 u8, 2 i16, 3 u16, 4 i32, 5 u32, 6 i64, 7 u64, 8 f32, 9 f64, 10 bool */
JaclVal jacl_unbox_scalar(JaclVal v, int64_t type_code) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_tainted(v) || jaclrt_is_secret(v))
    return jacl_err_str("unbox refused: tainted or secret value cannot cross into static type");
  if (jaclrt_type_index(v) == 0x0B) {
    v = jacl_box_get(v);
    if (jaclrt_is_tainted(v) || jaclrt_is_secret(v))
      return jacl_err_str("unbox refused: tainted or secret value cannot cross into static type");
  }
  if (type_code == 10) {
    if (!jaclrt_is_bool(v)) return jacl_err_str("unbox failed: expected bool");
    return v;
  }
  if (type_code == 8) {
    if (!jacl_is_anyfloat(v) && !jacl_is_anyint(v))
      return jacl_err_str("unbox failed: expected numeric value for f32");
    return jaclrt_f32v((float)jacl_num_f64(v));
  }
  if (type_code == 9) {
    if (!jacl_is_anyfloat(v) && !jacl_is_anyint(v))
      return jacl_err_str("unbox failed: expected numeric value for f64");
    return jacl_f64_new(jacl_num_f64(v));
  }
  /* Integer target codes 0..7. */
  if (type_code == 7) {
    if (jaclrt_type_index(v) == 0x09) {
      uint64_t u = 0;
      if (!jacl_big_to_u64(v, &u)) return jacl_err_str("unbox failed: integer out of range for u64");
      return jacl_u64_box((int64_t)u);
    }
    int64_t iv = 0;
    if (!jacl_int_val_checked(v, &iv) || iv < 0)
      return jacl_err_str("unbox failed: expected non-negative integer for u64");
    return jacl_u64_box(iv);
  }
  int64_t iv = 0;
  if (!jacl_int_val_checked(v, &iv))
    return jacl_err_str("unbox failed: expected integer");
  switch (type_code) {
    case 0: if (iv < -128 || iv > 127) return jacl_err_str("unbox failed: out of range for i8"); return jaclrt_i32((int32_t)iv);
    case 1: if (iv < 0 || iv > 255) return jacl_err_str("unbox failed: out of range for u8"); return jaclrt_i32((int32_t)iv);
    case 2: if (iv < -32768 || iv > 32767) return jacl_err_str("unbox failed: out of range for i16"); return jaclrt_i32((int32_t)iv);
    case 3: if (iv < 0 || iv > 65535) return jacl_err_str("unbox failed: out of range for u16"); return jaclrt_i32((int32_t)iv);
    case 4: if (iv < INT32_MIN || iv > INT32_MAX) return jacl_err_str("unbox failed: out of range for i32"); return jaclrt_i32((int32_t)iv);
    case 5: if (iv < 0 || iv > (int64_t)UINT32_MAX) return jacl_err_str("unbox failed: out of range for u32"); return jacl_int_result(iv);
    case 6: return jacl_int_result(iv);
    default: return jacl_err_str("unbox failed: unknown target type");
  }
}

/* ---- [Slice T] runtime support ---- */

static inline JaclVal *slice_slots(JaclVal s) {
  return (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(s));
}

JaclVal jacl_slice_new(int64_t ptr, int64_t len, JaclVal owner, int64_t elem_size, int64_t elem_code) {
  JACL_ROOTS_1(owner);
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_NODE, 5u * 8u);
  JaclVal *p = (JaclVal *)jacl_obj_payload(o);
  p[0] = (JaclVal)ptr;
  p[1] = (JaclVal)(len < 0 ? 0 : len);
  p[2] = owner;
  p[3] = (JaclVal)(elem_size > 0 ? elem_size : 1);
  p[4] = (JaclVal)elem_code;
  JaclVal res = jaclrt_from_ptr(JACL_TAG_SLICE, o);
  JACL_ROOTS_END();
  return res;
}

JaclVal jacl_slice_from(JaclVal src) {
  if (jaclrt_is_error(src)) return src;
  uint32_t t = jaclrt_type_index(src);
  if (t == 0x16) return src;
  if (t == 0x1E) {
    int32_t ec = fb_code(src);
    int32_t cnt = fb_outer(src);
    int64_t ptr = (int64_t)jacl_fb_pti(fb_data(src));
    return jacl_slice_new(ptr, (int64_t)cnt, src, (int64_t)fb_esize(ec), (int64_t)ec);
  }
  return jacl_err_str("as-slice requires a flat [Buf N T] or [Slice T]");
}

int64_t jacl_slice_len_raw(JaclVal s) {
  if (jaclrt_type_index(s) != 0x16) return 0;
  return (int64_t)slice_slots(s)[1];
}

int64_t jacl_slice_ptr_raw(JaclVal s) {
  if (jaclrt_type_index(s) != 0x16) return 0;
  return (int64_t)slice_slots(s)[0];
}

JaclVal jacl_slice_len_v(JaclVal s) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_type_index(s) != 0x16) return jaclrt_error();
  return jacl_u64_box((int64_t)slice_slots(s)[1]);
}

JaclVal jacl_slice_get(JaclVal s, JaclVal idx) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(idx)) return idx;
  if (jaclrt_type_index(s) != 0x16) return jaclrt_error();
  int64_t i = 0;
  if (!jacl_int_val_checked(idx, &i)) return jaclrt_error();
  JaclVal *p = slice_slots(s);
  int64_t len = (int64_t)p[1];
  if (i < 0 || i >= len) return jacl_err_str("slice-get index out of bounds");
  const uint8_t *base = (const uint8_t *)(uintptr_t)p[0];
  int64_t esz = (int64_t)p[3];
  int32_t ec = (int32_t)(int64_t)p[4];
  if (ec >= 0 && ec < 10) return fb_load(base + i * esz, ec);
  if (ec == 10) return jaclrt_bool(base[i] != 0);
  return JACL_NIL;
}

JaclVal jacl_slice_set(JaclVal s, JaclVal idx, JaclVal val) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(idx)) return idx;
  if (jaclrt_is_error(val)) return val;
  if (jaclrt_type_index(s) != 0x16) return jaclrt_error();
  int64_t i = 0;
  if (!jacl_int_val_checked(idx, &i)) return jaclrt_error();
  JaclVal *p = slice_slots(s);
  int64_t len = (int64_t)p[1];
  if (i < 0 || i >= len) return jacl_err_str("slice-set index out of bounds");
  uint8_t *base = (uint8_t *)(uintptr_t)p[0];
  int64_t esz = (int64_t)p[3];
  int32_t ec = (int32_t)(int64_t)p[4];
  if (ec >= 0 && ec < 10) { fb_store(base + i * esz, ec, val); return val; }
  if (ec == 10) { base[i] = jaclrt_as_bool(val) ? 1u : 0u; return val; }
  return jaclrt_error();
}

int jacl_slice_equal(JaclVal a, JaclVal b) {
  JaclVal *pa = slice_slots(a);
  JaclVal *pb = slice_slots(b);
  if (pa[1] != pb[1] || pa[3] != pb[3] || pa[4] != pb[4]) return 0;
  size_t nbytes = (size_t)pa[1] * (size_t)pa[3];
  if (nbytes == 0) return 1;
  return memcmp((const void *)(uintptr_t)pa[0], (const void *)(uintptr_t)pb[0], nbytes) == 0;
}

void jacl_slice_repr(void *rb_v, JaclVal sv) {
  JaclRepr *rb = (JaclRepr *)rb_v;
  repr_put(rb, "[slice", 6);
  int64_t n = jacl_slice_len_raw(sv);
  for (int64_t i = 0; i < n; i++) {
    repr_put(rb, " ", 1);
    repr_val(rb, jacl_slice_get(sv, jacl_int_result(i)), 1, 1);
  }
  repr_put(rb, "]", 1);
}

/* ---- #210: Unir flat wire interop (`frame-view` / `fstruct-to-bytes`) ---- */

JaclVal jacl_frame_view(JaclVal bytes, int64_t desc_ptr) {
  if (jaclrt_is_error(bytes)) return bytes;
  if (jaclrt_is_tainted(bytes) || jaclrt_is_secret(bytes))
    return jacl_err_str("frame-view refused: tainted or secret bytes");
  const JaclFlatDesc *d = (const JaclFlatDesc *)(uintptr_t)desc_ptr;
  if (!d) return jaclrt_error();
  uint32_t want = d->byte_size;
  JACL_ROOTS_1(bytes);
  JaclVal sv = jacl_fstruct_new(desc_ptr);
  uint8_t *dst = fstruct_bytes(sv);
  uint32_t t = jaclrt_type_index(bytes);
  if (jaclrt_is_string(bytes)) {
    uint32_t n = jacl_str_len(bytes);
    if (n < want) { JACL_ROOTS_END(); return jacl_err_str("frame-view: byte buffer shorter than struct size"); }
    if (want > 0) {
      if (jaclrt_is_inline_string(bytes)) {
        char tmp[16];
        jacl_str_bytes(bytes, tmp, (uint32_t)sizeof(tmp));
        memcpy(dst, tmp, want);
      } else {
        memcpy(dst, str_data(bytes), want);
      }
    }
  } else if (t == 0x1E) {
    uint32_t n = (uint32_t)fb_outer(bytes) * (uint32_t)fb_esize(fb_code(bytes));
    if (n < want) { JACL_ROOTS_END(); return jacl_err_str("frame-view: flat buf shorter than struct size"); }
    if (want > 0) memcpy(dst, fb_data(bytes), want);
  } else if (t == 0x16) {
    JaclVal *sp = slice_slots(bytes);
    uint64_t n = (uint64_t)sp[1] * (uint64_t)sp[3];
    if (n < (uint64_t)want) { JACL_ROOTS_END(); return jacl_err_str("frame-view: slice shorter than struct size"); }
    if (want > 0) memcpy(dst, (const void *)(uintptr_t)sp[0], want);
  } else {
    JACL_ROOTS_END();
    return jacl_err_str("frame-view: expected bytes (str, [Buf N u8], or [Slice u8])");
  }
  JACL_ROOTS_END();
  return sv;
}

JaclVal jacl_fstruct_to_bytes(JaclVal sv) {
  if (jaclrt_is_error(sv)) return sv;
  if (jaclrt_type_index(sv) != 0x13) return jaclrt_error();
  const JaclFlatDesc *d = fstruct_desc(sv);
  uint32_t sz = d ? d->byte_size : 0;
  JACL_ROOTS_1(sv);
  JaclVal b = jacl_fbuf_new(jaclrt_i32((int32_t)sz), jaclrt_i32(1)); /* [Buf sz u8] */
  if (sz > 0) memcpy(fb_data(b), fstruct_bytes(sv), sz);
  JACL_ROOTS_END();
  return b;
}
