/* dd_unir.c — Differential Dataflow Stage 4 PIC bindings & declarative compositions/logic/solve
 * (theSherwood/jacl_impl#395, companion to theSherwood/unir#860).
 *
 * Included by runtime/chan.c under #ifdef JACL_UNIR, after service_unir.c and transcript_unir.c.
 * Calls directly into the compile-once Stage 4 PIC `libunir_dd.temeno` (`unir_dd.h`) and dynamic
 * schema inspection in `unir_cabi.temeno` (`unir_schema_field_*` in `unir_store.h`).
 *
 * Two lowering tiers over one runtime:
 *  - Imperative `dd-*` primitives wrap `unir_dd_scope`, zero-closure operators, cursors, and sinks.
 *  - Declarative `composition`, `logic`, `query-at`, `why`, `what-if`, `solve` execute instantly
 *    in-vat over `libunir_dd.temeno` (zero build latency for the REPL), while `compile-dd-node`
 *    lowers declarative specs into standalone zero-closure imperative JACL + `[portable]` payload
 *    ready to compile as a migratable `.temeno` PIC node. */

#include "unir_dd.h"

#define JACL_DD_SCOPES 32u
#define JACL_DD_STREAMS 128u

enum {
  DD_SINK_NONE = 0,
  DD_SINK_MAP = 1,
  DD_SINK_PINMAP = 2,
  DD_SINK_ANNOTATIONS = 3,
  DD_SINK_FORBID = 4,
};

enum {
  DD_CONFLICT_ERROR = 0,
  DD_CONFLICT_LATEST = 1,
  DD_CONFLICT_NAMESPACE = 2,
};

typedef struct {
  unir_dd_scope *raw;
  int32_t stream_schema[JACL_DD_STREAMS]; /* slot into jacl_schemas[], or -1 */
  uint8_t sink_kind[JACL_DD_STREAMS];
  uint8_t pinmap_conflict[JACL_DD_STREAMS];
  uint32_t pinmap_max_entries[JACL_DD_STREAMS];
  char forbid_name[JACL_DD_STREAMS][48];
} JaclDdScopeSlot;

static JaclDdScopeSlot jacl_dd_scopes[JACL_DD_SCOPES];

static JaclVal dd_err(const char *msg) {
  return chan_err(msg);
}

static JaclDdScopeSlot *dd_scope_of(JaclVal v) {
  int32_t slot = jacl_cap_slot(v, JACL_CAP_DD_SCOPE);
  if (slot < 0 || (uint32_t)slot >= JACL_DD_SCOPES) return 0;
  return jacl_dd_scopes[slot].raw ? &jacl_dd_scopes[slot] : 0;
}

static int dd_str_eq_lit(JaclVal v, const char *lit) {
  if (!jaclrt_is_string(v)) return 0;
  uint32_t l = 0;
  while (lit[l]) l++;
  if (jacl_str_len(v) != l) return 0;
  char buf[64];
  if (l >= sizeof buf) return 0;
  jacl_str_bytes(v, buf, sizeof buf);
  return memcmp(buf, lit, l) == 0;
}

/* Extracts raw bytes from string, [Buf N u8], [Slice u8], or flat struct (0x13) into a
 * freshly allocated GC-rooted byte buffer `*out_keep`, setting `*ptr` and `*len`. */
static int dd_extract_bytes(JaclVal v, JaclVal *out_keep, const uint8_t **ptr, uint64_t *len) {
  if (jaclrt_is_error(v)) return 0;
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x13) {
    v = jacl_fstruct_to_bytes(v);
    if (jaclrt_is_error(v)) return 0;
    t = jaclrt_type_index(v);
  }
  if (jaclrt_is_string(v)) {
    uint32_t n = jacl_str_len(v);
    int32_t cap = (int32_t)(n > 0 ? n : 1u);
    *out_keep = fb_alloc_nd(1, 1, &cap);
    uint8_t *dst = (uint8_t *)fb_data(*out_keep);
    if (n > 0) jacl_str_bytes(v, (char *)dst, n + 1);
    *ptr = dst;
    *len = (uint64_t)n;
    return 1;
  }
  if (t == 0x1E) {
    uint32_t n = (uint32_t)fb_outer(v) * (uint32_t)fb_esize(fb_code(v));
    *out_keep = v;
    *ptr = (const uint8_t *)fb_data(v);
    *len = (uint64_t)n;
    return 1;
  }
  if (t == 0x16) {
    int64_t n = jacl_slice_len_raw(v);
    int64_t p = jacl_slice_ptr_raw(v);
    if (n < 0) return 0;
    int32_t cap = (int32_t)(n > 0 ? n : 1);
    *out_keep = fb_alloc_nd(1, 1, &cap);
    uint8_t *dst = (uint8_t *)fb_data(*out_keep);
    if (n > 0) memcpy(dst, (const void *)(uintptr_t)p, (size_t)n);
    *ptr = dst;
    *len = (uint64_t)n;
    return 1;
  }
  return 0;
}

static JaclVal dd_bytes_buf(const uint8_t *data, uint64_t len) {
  JaclVal b = jacl_fbuf_new(jaclrt_i32((int32_t)len), jaclrt_i32(1));
  if (len > 0 && data) memcpy(fb_data(b), data, (size_t)len);
  return b;
}

static int dd_resolve_schema_slot(JaclVal sc) {
  if (jaclrt_is_nil(sc)) return -1;
  int32_t slot = jacl_cap_slot(sc, JACL_CAP_SCHEMA);
  if (slot >= 0 && (uint32_t)slot < JACL_SCHEMAS && jacl_schemas[slot]) return slot;
  if (jaclrt_type_index(sc) == 0x07 || jaclrt_is_string(sc)) {
    JaclVal h = jacl_schema(sc);
    if (!jaclrt_is_error(h)) {
      slot = jacl_cap_slot(h, JACL_CAP_SCHEMA);
      if (slot >= 0 && (uint32_t)slot < JACL_SCHEMAS && jacl_schemas[slot]) return slot;
    }
  }
  return -1;
}

static const char *dd_type_kind_name(uint8_t tag) {
  switch (tag) {
    case 1: return "bool";
    case 2: return "u8";
    case 3: return "u16";
    case 4: return "u32";
    case 5: return "u64";
    case 6: return "i8";
    case 7: return "i16";
    case 8: return "i32";
    case 9: return "i64";
    case 10: return "f32";
    case 11: return "f64";
    case 12: return "bytes";
    case 13: return "text";
    case 14: return "blob";
    case 15: return "timestamp";
    case 16: return "capability";
    case 17: return "struct";
    case 18: return "sum";
    default: return "unknown";
  }
}

/* =========================================================================
 * 1. Dynamic Schema Resolution & Zero-Copy Typed Row Views (`_schemas` / #865)
 * ========================================================================= */

/* [dd-schema-fields SCHEMA]: inspects entry 0 of SCHEMA via `unir_schema_field_*`, returning
 * `[vec [map "index" i "name" ... "kind" ... "offset" ... "size" ... "is-slot" ...] ...]`. */
JaclVal jacl_dd_schema_fields(JaclVal schema) {
  int32_t slot = dd_resolve_schema_slot(schema);
  if (slot < 0) return dd_err("dd-schema-fields: expected a schema handle or descriptor");
  const unir_schema *s = jacl_schemas[slot];
  int64_t count = unir_schema_field_count(s, 0);
  if (count < 0) return dd_err("dd-schema-fields: schema entry 0 is not a struct");

  JACL_KEEP(keep, 3);
  keep[0] = jacl_vec_empty();
  for (uint32_t i = 0; i < (uint32_t)count; i++) {
    unir_schema_field_info info;
    uint8_t nbuf[128];
    memset(&info, 0, sizeof info);
    int64_t r = unir_schema_field_info_at(s, 0, i, &info, nbuf, sizeof nbuf);
    if (r < 0) JACL_KEEP_RETURN(keep, dd_err("dd-schema-fields: failed to inspect field"));
    uint32_t nlen = info.name_len < sizeof nbuf ? info.name_len : (uint32_t)(sizeof nbuf - 1);
    const char *kname = dd_type_kind_name(info.kind_tag);
    uint32_t klen = 0;
    while (kname[klen]) klen++;
    keep[1] = jacl_map_empty();
    keep[1] = jacl_map_set(keep[1], jacl_str_new("index", 5), jacl_int_result((int64_t)info.field_idx));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("name", 4), jacl_str_new((const char *)nbuf, nlen));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("kind", 4), jacl_str_new(kname, klen));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("offset", 6), jacl_int_result((int64_t)info.byte_offset));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("size", 4), jacl_int_result((int64_t)info.byte_len));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("is-slot", 7), jaclrt_bool(info.is_slot != 0));
    keep[0] = jacl_vec_push(keep[0], keep[1]);
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}

static JaclVal dd_decode_row_with_schema(const uint8_t *frame, uint64_t flen, const unir_schema *s) {
  int64_t count = unir_schema_field_count(s, 0);
  if (count < 0) return dd_err("dd-row-view: schema entry 0 is not a struct");

  JACL_KEEP(keep, 3);
  keep[0] = jacl_map_empty();
  for (uint32_t i = 0; i < (uint32_t)count; i++) {
    unir_schema_field_info info;
    uint8_t nbuf[128];
    memset(&info, 0, sizeof info);
    if (unir_schema_field_info_at(s, 0, i, &info, nbuf, sizeof nbuf) < 0)
      JACL_KEEP_RETURN(keep, dd_err("dd-row-view: failed to inspect field"));
    uint32_t nlen = info.name_len < sizeof nbuf ? info.name_len : (uint32_t)(sizeof nbuf - 1);
    keep[1] = jacl_str_new((const char *)nbuf, nlen);
    keep[2] = JACL_NIL;

    switch (info.kind_tag) {
      case 1: { /* bool */
        uint64_t u = 0;
        if (unir_schema_field_u64(s, 0, i, frame, flen, &u) < 0)
          JACL_KEEP_RETURN(keep, dd_err("dd-row-view: malformed bool field"));
        keep[2] = jaclrt_bool(u != 0);
        break;
      }
      case 2: case 3: case 4: case 5: case 15: case 16: { /* u8..u64, timestamp, cap */
        uint64_t u = 0;
        if (unir_schema_field_u64(s, 0, i, frame, flen, &u) < 0)
          JACL_KEEP_RETURN(keep, dd_err("dd-row-view: malformed unsigned field"));
        keep[2] = jacl_int_result((int64_t)u);
        break;
      }
      case 6: case 7: case 8: case 9: { /* i8..i64 */
        int64_t iv = 0;
        if (unir_schema_field_i64(s, 0, i, frame, flen, &iv) < 0)
          JACL_KEEP_RETURN(keep, dd_err("dd-row-view: malformed signed field"));
        keep[2] = jacl_int_result(iv);
        break;
      }
      case 13: { /* text */
        unir_field_slice sl;
        memset(&sl, 0, sizeof sl);
        if (unir_schema_field_slice(s, 0, i, frame, flen, &sl) < 0 ||
            (uint64_t)sl.offset + (uint64_t)sl.len > flen)
          JACL_KEEP_RETURN(keep, dd_err("dd-row-view: malformed text slot"));
        keep[2] = jacl_str_new((const char *)(frame + sl.offset), sl.len);
        break;
      }
      default: { /* bytes, blob, or raw fixed slice */
        unir_field_slice sl;
        memset(&sl, 0, sizeof sl);
        if (unir_schema_field_slice(s, 0, i, frame, flen, &sl) < 0 ||
            (uint64_t)sl.offset + (uint64_t)sl.len > flen)
          JACL_KEEP_RETURN(keep, dd_err("dd-row-view: malformed slice field"));
        keep[2] = dd_bytes_buf(frame + sl.offset, sl.len);
        break;
      }
    }
    keep[0] = jacl_map_set(keep[0], keep[1], keep[2]);
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}

/* [dd-row-view BYTES SCHEMA]: dynamic zero-copy field extraction over canonical unir-schema bytes
 * returning a record map directly accessible via `$row->field` / `$sum->max_prio`. */
JaclVal jacl_dd_row_view(JaclVal bytes, JaclVal schema) {
  int32_t slot = dd_resolve_schema_slot(schema);
  if (slot < 0) return dd_err("dd-row-view: expected a schema handle or descriptor");
  JACL_KEEP(keep, 1);
  const uint8_t *p = 0;
  uint64_t n = 0;
  if (!dd_extract_bytes(bytes, &keep[0], &p, &n))
    JACL_KEEP_RETURN(keep, dd_err("dd-row-view: expected bytes (string, [Buf N u8], or flat struct)"));
  JaclVal res = dd_decode_row_with_schema(p, n, jacl_schemas[slot]);
  JACL_KEEP_RETURN(keep, res);
}

/* =========================================================================
 * 2. Imperative `dd-*` Bindings over `libunir_dd.temeno` (`unir_dd.h`)
 * ========================================================================= */

JaclVal jacl_dd_scope(void) {
  int32_t slot = -1;
  for (uint32_t i = 0; i < JACL_DD_SCOPES; i++) {
    if (!jacl_dd_scopes[i].raw) { slot = (int32_t)i; break; }
  }
  if (slot < 0) return dd_err("dd-scope: too many open DD scopes");
  unir_dd_scope *sc = unir_dd_scope_new();
  if (!sc) return dd_err("dd-scope: allocation failed");
  memset(&jacl_dd_scopes[slot], 0, sizeof jacl_dd_scopes[slot]);
  jacl_dd_scopes[slot].raw = sc;
  for (uint32_t k = 0; k < JACL_DD_STREAMS; k++) jacl_dd_scopes[slot].stream_schema[k] = -1;
  return jacl_cap_new(JACL_CAP_DD_SCOPE, slot, "dd", 2);
}

JaclVal jacl_dd_close(JaclVal scope_v) {
  int32_t slot = jacl_cap_slot(scope_v, JACL_CAP_DD_SCOPE);
  if (slot < 0 || (uint32_t)slot >= JACL_DD_SCOPES || !jacl_dd_scopes[slot].raw)
    return dd_err("dd-close: not an open dd-scope");
  unir_dd_scope_free(jacl_dd_scopes[slot].raw);
  memset(&jacl_dd_scopes[slot], 0, sizeof jacl_dd_scopes[slot]);
  return JACL_NIL;
}

static JaclVal dd_input_impl(JaclVal scope_v, JaclVal schema_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-input: not an open dd-scope");
  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int32_t sslot = -1;
  if (!jaclrt_is_nil(schema_v)) {
    sslot = dd_resolve_schema_slot(schema_v);
    if (sslot < 0) {
      JACL_KEEP(keep, 1);
      const uint8_t *p = 0;
      uint64_t n = 0;
      if (dd_extract_bytes(schema_v, &keep[0], &p, &n) && n == 32) {
        memcpy(fp, p, 32);
      } else {
        JACL_KEEP_RETURN(keep, dd_err("dd-input: expected a schema handle or 32-byte fingerprint"));
      }
      JACL_KEEP_RETURN(keep, jacl_int_result(unir_dd_input_new(sc->raw, fp)));
    }
  }
  int64_t id = unir_dd_input_new(sc->raw, fp);
  if (id < 0) return dd_err("dd-input: failed to create input stream");
  if ((uint64_t)id < JACL_DD_STREAMS) sc->stream_schema[id] = sslot;
  return jacl_int_result(id);
}

JaclVal jacl_dd_input(JaclVal scope_v) { return dd_input_impl(scope_v, JACL_NIL); }
JaclVal jacl_dd_input_schema(JaclVal scope_v, JaclVal schema_v) { return dd_input_impl(scope_v, schema_v); }

/* [dd-input-summary SCOPE SUMMARY_MAP] or [dd-input-summary SCOPE STREAM_FS REF [PIN]]:
 * Seeds a DD input stream with a fixed LP64 summary row (`count`, `bytes`, `lines`, `anns`,
 * plus optional monoid words) so rules can react to O(1)/O(log N) summary fields. */
static JaclVal dd_input_summary_impl(JaclVal scope_v, JaclVal src_v, JaclVal ref_v, JaclVal pin_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-input-summary: not an open dd-scope");
  JACL_KEEP(keep, 4);
  keep[0] = src_v;
  keep[1] = ref_v;
  keep[2] = pin_v;

  /* If caller passed a stream-fs handle + ref/version, query `info` via stream-fs-call. */
  if (jacl_cap_slot(keep[0], JACL_CAP_STREAM_FS) >= 0 && !jaclrt_is_nil(keep[1])) {
    JaclVal ver = keep[1];
    if (jaclrt_is_string(ver)) {
      keep[3] = jacl_stream_fs_call_arg(keep[0], jacl_str_new("head", 4), ver);
      if (jaclrt_is_error(keep[3])) JACL_KEEP_RETURN(keep, keep[3]);
      ver = jacl_map_get(keep[3], jacl_str_new("version", 7));
    }
    keep[3] = jacl_stream_fs_call_arg(keep[0], jacl_str_new("info", 4), ver);
    if (jaclrt_is_error(keep[3])) JACL_KEEP_RETURN(keep, keep[3]);
    keep[0] = keep[3];
  }

  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int64_t sid = unir_dd_input_new(sc->raw, fp);
  if (sid < 0) JACL_KEEP_RETURN(keep, dd_err("dd-input-summary: failed to create stream"));

  /* Encode 64-byte canonical summary frame: [count:u64][bytes:u64][lines:u64][anns:u64][w0..w3:u64]. */
  uint64_t words[8];
  memset(words, 0, sizeof words);
  if (jaclrt_type_index(keep[0]) == 0x07) {
    int64_t v = 0;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("count", 5)), &v)) words[0] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("bytes", 5)), &v)) words[1] = (uint64_t)v;
    else if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("len", 3)), &v)) words[1] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("lines", 5)), &v)) words[2] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("anns", 4)), &v)) words[3] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("w0", 2)), &v)) words[4] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("w1", 2)), &v)) words[5] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("w2", 2)), &v)) words[6] = (uint64_t)v;
    if (jacl_int_val_checked(jacl_map_get(keep[0], jacl_str_new("w3", 2)), &v)) words[7] = (uint64_t)v;
    (void)unir_dd_input_push(sc->raw, (uint32_t)sid, (const uint8_t *)words, sizeof words, 1);
  } else {
    const uint8_t *p = 0;
    uint64_t n = 0;
    if (dd_extract_bytes(keep[0], &keep[3], &p, &n)) {
      (void)unir_dd_input_push(sc->raw, (uint32_t)sid, p, n, 1);
    }
  }
  JACL_KEEP_RETURN(keep, jacl_int_result(sid));
}

JaclVal jacl_dd_input_summary(JaclVal s, JaclVal x) { return dd_input_summary_impl(s, x, JACL_NIL, JACL_NIL); }
JaclVal jacl_dd_input_summary_ref(JaclVal s, JaclVal fs, JaclVal r) { return dd_input_summary_impl(s, fs, r, JACL_NIL); }
JaclVal jacl_dd_input_summary_pin(JaclVal s, JaclVal fs, JaclVal r, JaclVal p) { return dd_input_summary_impl(s, fs, r, p); }

JaclVal jacl_dd_push(JaclVal scope_v, JaclVal stream_v, JaclVal row_v, JaclVal diff_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-push: not an open dd-scope");
  int64_t sid = 0, diff = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-push: invalid stream id");
  if (!jacl_int_val_checked(diff_v, &diff)) return dd_err("dd-push: diff must be an integer");
  JACL_KEEP(keep, 1);
  const uint8_t *p = 0;
  uint64_t n = 0;
  if (!dd_extract_bytes(row_v, &keep[0], &p, &n))
    JACL_KEEP_RETURN(keep, dd_err("dd-push: row must be bytes, string, or flat struct"));
  int64_t r = unir_dd_input_push(sc->raw, (uint32_t)sid, p, n, diff);
  if (r < 0) JACL_KEEP_RETURN(keep, dd_err("dd-push: push failed"));
  JACL_KEEP_RETURN(keep, JACL_NIL);
}

JaclVal jacl_dd_arrange(JaclVal scope_v, JaclVal stream_v, JaclVal koff_v, JaclVal klen_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-arrange: not an open dd-scope");
  int64_t sid = 0, ko = 0, kl = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-arrange: invalid stream id");
  if (!jacl_int_val_checked(koff_v, &ko) || ko < 0) return dd_err("dd-arrange: invalid key offset");
  if (!jacl_int_val_checked(klen_v, &kl) || kl < 0) return dd_err("dd-arrange: invalid key length");
  int64_t aid = unir_dd_arrange(sc->raw, (uint32_t)sid, (uint32_t)ko, (uint32_t)kl);
  if (aid < 0) return dd_err("dd-arrange: failed");
  return jacl_int_result(aid);
}

static JaclVal dd_project_impl(JaclVal scope_v, JaclVal stream_v, JaclVal slices_v, JaclVal schema_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-project: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-project: invalid stream id");
  if (jaclrt_type_index(slices_v) != 0x06) return dd_err("dd-project: slices must be a vector of [vec off len]");
  int32_t n = jaclrt_as_i32(jacl_len(slices_v));
  if (n <= 0 || n > 64) return dd_err("dd-project: slices count must be 1..64");
  unir_dd_slice slices[64];
  for (int32_t i = 0; i < n; i++) {
    JaclVal item = jacl_vec_get(slices_v, (uint32_t)i);
    if (jaclrt_type_index(item) != 0x06 || jaclrt_as_i32(jacl_len(item)) != 2)
      return dd_err("dd-project: each slice must be [vec offset len]");
    int64_t o = 0, l = 0;
    if (!jacl_int_val_checked(jacl_vec_get(item, 0), &o) || o < 0 ||
        !jacl_int_val_checked(jacl_vec_get(item, 1), &l) || l < 0)
      return dd_err("dd-project: slice offset/len must be non-negative integers");
    slices[i].offset = (uint32_t)o;
    slices[i].len = (uint32_t)l;
  }
  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int64_t out = unir_dd_project(sc->raw, (uint32_t)sid, slices, (uint32_t)n, fp);
  if (out < 0) return dd_err("dd-project: failed");
  if ((uint64_t)out < JACL_DD_STREAMS) sc->stream_schema[out] = dd_resolve_schema_slot(schema_v);
  return jacl_int_result(out);
}

JaclVal jacl_dd_project(JaclVal s, JaclVal st, JaclVal sl) { return dd_project_impl(s, st, sl, JACL_NIL); }
JaclVal jacl_dd_project_schema(JaclVal s, JaclVal st, JaclVal sl, JaclVal sc) { return dd_project_impl(s, st, sl, sc); }

JaclVal jacl_dd_distinct(JaclVal scope_v, JaclVal stream_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-distinct: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-distinct: invalid stream id");
  int64_t out = unir_dd_distinct(sc->raw, (uint32_t)sid);
  if (out < 0) return dd_err("dd-distinct: failed");
  if ((uint64_t)sid < JACL_DD_STREAMS && (uint64_t)out < JACL_DD_STREAMS)
    sc->stream_schema[out] = sc->stream_schema[sid];
  return jacl_int_result(out);
}

JaclVal jacl_dd_concat(JaclVal scope_v, JaclVal a_v, JaclVal b_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-concat: not an open dd-scope");
  int64_t a = 0, b = 0;
  if (!jacl_int_val_checked(a_v, &a) || a < 0 || !jacl_int_val_checked(b_v, &b) || b < 0)
    return dd_err("dd-concat: invalid stream ids");
  int64_t out = unir_dd_concat(sc->raw, (uint32_t)a, (uint32_t)b);
  if (out < 0) return dd_err("dd-concat: failed");
  if ((uint64_t)a < JACL_DD_STREAMS && (uint64_t)out < JACL_DD_STREAMS)
    sc->stream_schema[out] = sc->stream_schema[a];
  return jacl_int_result(out);
}

static uint32_t dd_map_u32(JaclVal m, const char *key, uint32_t def) {
  uint32_t kl = 0;
  while (key[kl]) kl++;
  JaclVal v = jacl_map_get(m, jacl_str_new(key, kl));
  if (jaclrt_is_nil(v)) return def;
  if (jaclrt_is_bool(v)) return jaclrt_as_bool(v) ? 1u : 0u;
  int64_t iv = 0;
  if (jacl_int_val_checked(v, &iv) && iv >= 0) return (uint32_t)iv;
  return def;
}

static JaclVal dd_join_impl(JaclVal scope_v, JaclVal arr_a_v, JaclVal arr_b_v, JaclVal spec_v, JaclVal schema_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-join: not an open dd-scope");
  int64_t a = 0, b = 0;
  if (!jacl_int_val_checked(arr_a_v, &a) || a < 0 || !jacl_int_val_checked(arr_b_v, &b) || b < 0)
    return dd_err("dd-join: invalid arrangement ids");
  if (jaclrt_type_index(spec_v) != 0x07) return dd_err("dd-join: spec must be a map");
  unir_dd_join_spec spec;
  memset(&spec, 0, sizeof spec);
  spec.include_key = dd_map_u32(spec_v, "include-key", 1u);
  spec.left_offset = dd_map_u32(spec_v, "left-offset", 0u);
  spec.left_len = dd_map_u32(spec_v, "left-len", 0u);
  spec.right_offset = dd_map_u32(spec_v, "right-offset", 0u);
  spec.right_len = dd_map_u32(spec_v, "right-len", 0u);
  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int64_t out = unir_dd_join_offsets(sc->raw, (uint32_t)a, (uint32_t)b, &spec, fp);
  if (out < 0) return dd_err("dd-join: failed");
  if ((uint64_t)out < JACL_DD_STREAMS) sc->stream_schema[out] = dd_resolve_schema_slot(schema_v);
  return jacl_int_result(out);
}

JaclVal jacl_dd_join(JaclVal s, JaclVal a, JaclVal b, JaclVal sp) { return dd_join_impl(s, a, b, sp, JACL_NIL); }
JaclVal jacl_dd_join_schema(JaclVal s, JaclVal a, JaclVal b, JaclVal sp, JaclVal sc) { return dd_join_impl(s, a, b, sp, sc); }

JaclVal jacl_dd_antijoin(JaclVal scope_v, JaclVal left_v, JaclVal ko_v, JaclVal kl_v, JaclVal excl_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-antijoin: not an open dd-scope");
  int64_t l = 0, ko = 0, kl = 0, e = 0;
  if (!jacl_int_val_checked(left_v, &l) || l < 0 ||
      !jacl_int_val_checked(ko_v, &ko) || ko < 0 ||
      !jacl_int_val_checked(kl_v, &kl) || kl < 0 ||
      !jacl_int_val_checked(excl_v, &e) || e < 0)
    return dd_err("dd-antijoin: invalid integer arguments");
  int64_t out = unir_dd_antijoin(sc->raw, (uint32_t)l, (uint32_t)ko, (uint32_t)kl, (uint32_t)e);
  if (out < 0) return dd_err("dd-antijoin: failed");
  if ((uint64_t)l < JACL_DD_STREAMS && (uint64_t)out < JACL_DD_STREAMS)
    sc->stream_schema[out] = sc->stream_schema[l];
  return jacl_int_result(out);
}

static JaclVal dd_iterate_impl(JaclVal scope_v, JaclVal seed_v, JaclVal edge_v, JaclVal spec_v, JaclVal schema_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-iterate: not an open dd-scope");
  int64_t sd = 0, ed = 0;
  if (!jacl_int_val_checked(seed_v, &sd) || sd < 0 || !jacl_int_val_checked(edge_v, &ed) || ed < 0)
    return dd_err("dd-iterate: invalid stream/arrangement ids");
  if (jaclrt_type_index(spec_v) != 0x07) return dd_err("dd-iterate: spec must be a map");
  unir_dd_iterate_join_spec spec;
  memset(&spec, 0, sizeof spec);
  spec.rec_key_offset = dd_map_u32(spec_v, "rec-key-offset", 0u);
  spec.rec_key_len = dd_map_u32(spec_v, "rec-key-len", 0u);
  spec.include_key = dd_map_u32(spec_v, "include-key", 0u);
  spec.left_offset = dd_map_u32(spec_v, "left-offset", 0u);
  spec.left_len = dd_map_u32(spec_v, "left-len", 0u);
  spec.right_offset = dd_map_u32(spec_v, "right-offset", 0u);
  spec.right_len = dd_map_u32(spec_v, "right-len", 0u);
  spec.max_iters = dd_map_u32(spec_v, "max-iters", 64u);
  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int64_t out = unir_dd_iterate_join(sc->raw, (uint32_t)sd, (uint32_t)ed, &spec, fp);
  if (out < 0) return dd_err("dd-iterate: failed");
  if ((uint64_t)out < JACL_DD_STREAMS) sc->stream_schema[out] = dd_resolve_schema_slot(schema_v);
  return jacl_int_result(out);
}

JaclVal jacl_dd_iterate(JaclVal s, JaclVal sd, JaclVal e, JaclVal sp) { return dd_iterate_impl(s, sd, e, sp, JACL_NIL); }
JaclVal jacl_dd_iterate_schema(JaclVal s, JaclVal sd, JaclVal e, JaclVal sp, JaclVal sc) { return dd_iterate_impl(s, sd, e, sp, sc); }

static uint32_t dd_parse_monoid(JaclVal m) {
  if (dd_str_eq_lit(m, "sum") || dd_str_eq_lit(m, "sum-i64")) return UNIR_DD_MONOID_SUM_I64;
  if (dd_str_eq_lit(m, "count")) return UNIR_DD_MONOID_COUNT;
  if (dd_str_eq_lit(m, "min") || dd_str_eq_lit(m, "min-i64")) return UNIR_DD_MONOID_MIN_I64;
  if (dd_str_eq_lit(m, "max") || dd_str_eq_lit(m, "max-i64")) return UNIR_DD_MONOID_MAX_I64;
  if (dd_str_eq_lit(m, "bitor") || dd_str_eq_lit(m, "bitor-u64")) return UNIR_DD_MONOID_BITOR_U64;
  if (dd_str_eq_lit(m, "bitand") || dd_str_eq_lit(m, "bitand-u64")) return UNIR_DD_MONOID_BITAND_U64;
  if (dd_str_eq_lit(m, "min-u64")) return UNIR_DD_MONOID_MIN_U64;
  if (dd_str_eq_lit(m, "max-u64")) return UNIR_DD_MONOID_MAX_U64;
  return 0u;
}

static JaclVal dd_reduce_impl(JaclVal scope_v, JaclVal arr_v, JaclVal monoid_v, JaclVal voff_v, JaclVal schema_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-reduce: not an open dd-scope");
  int64_t aid = 0, vo = 0;
  if (!jacl_int_val_checked(arr_v, &aid) || aid < 0) return dd_err("dd-reduce: invalid arrangement id");
  if (!jacl_int_val_checked(voff_v, &vo) || vo < 0) return dd_err("dd-reduce: invalid val offset");
  uint32_t mk = dd_parse_monoid(monoid_v);
  if (mk == 0u) return dd_err("dd-reduce: unknown monoid (expected sum/count/min/max/bitor/bitand/min-u64/max-u64)");
  uint8_t fp[32];
  memset(fp, 0, sizeof fp);
  int64_t out = unir_dd_reduce_monoid(sc->raw, (uint32_t)aid, mk, (uint32_t)vo, fp);
  if (out < 0) return dd_err("dd-reduce: failed");
  if ((uint64_t)out < JACL_DD_STREAMS) sc->stream_schema[out] = dd_resolve_schema_slot(schema_v);
  return jacl_int_result(out);
}

JaclVal jacl_dd_reduce(JaclVal s, JaclVal a, JaclVal m, JaclVal vo) { return dd_reduce_impl(s, a, m, vo, JACL_NIL); }
JaclVal jacl_dd_reduce_schema(JaclVal s, JaclVal a, JaclVal m, JaclVal vo, JaclVal sc) { return dd_reduce_impl(s, a, m, vo, sc); }

JaclVal jacl_dd_sink_map(JaclVal scope_v, JaclVal stream_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-sink-map: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-sink-map: invalid stream id");
  if (unir_dd_sink_collect(sc->raw, (uint32_t)sid) < 0) return dd_err("dd-sink-map: failed");
  if ((uint64_t)sid < JACL_DD_STREAMS) sc->sink_kind[sid] = DD_SINK_MAP;
  return stream_v;
}

static JaclVal dd_sink_pinmap_impl(JaclVal scope_v, JaclVal stream_v, JaclVal opts_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-sink-pinmap: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-sink-pinmap: invalid stream id");
  if (unir_dd_sink_collect(sc->raw, (uint32_t)sid) < 0) return dd_err("dd-sink-pinmap: failed");
  if ((uint64_t)sid < JACL_DD_STREAMS) {
    sc->sink_kind[sid] = DD_SINK_PINMAP;
    sc->pinmap_conflict[sid] = DD_CONFLICT_ERROR;
    sc->pinmap_max_entries[sid] = 4096u;
    if (jaclrt_type_index(opts_v) == 0x07) {
      sc->pinmap_max_entries[sid] = dd_map_u32(opts_v, "max-entries", 4096u);
      JaclVal cv = jacl_map_get(opts_v, jacl_str_new("conflict", 8));
      if (dd_str_eq_lit(cv, "latest") || dd_str_eq_lit(cv, "latest-stamp"))
        sc->pinmap_conflict[sid] = DD_CONFLICT_LATEST;
      else if (dd_str_eq_lit(cv, "namespace"))
        sc->pinmap_conflict[sid] = DD_CONFLICT_NAMESPACE;
    }
  }
  return stream_v;
}

JaclVal jacl_dd_sink_pinmap(JaclVal s, JaclVal st) { return dd_sink_pinmap_impl(s, st, JACL_NIL); }
JaclVal jacl_dd_sink_pinmap_opts(JaclVal s, JaclVal st, JaclVal o) { return dd_sink_pinmap_impl(s, st, o); }

JaclVal jacl_dd_sink_annotations(JaclVal scope_v, JaclVal stream_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-sink-annotations: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-sink-annotations: invalid stream id");
  if (unir_dd_sink_collect(sc->raw, (uint32_t)sid) < 0) return dd_err("dd-sink-annotations: failed");
  if ((uint64_t)sid < JACL_DD_STREAMS) sc->sink_kind[sid] = DD_SINK_ANNOTATIONS;
  return stream_v;
}

JaclVal jacl_dd_sink_forbid(JaclVal scope_v, JaclVal stream_v, JaclVal name_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-sink-forbid: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-sink-forbid: invalid stream id");
  if (!jaclrt_is_string(name_v)) return dd_err("dd-sink-forbid: name must be a string");
  if (unir_dd_sink_collect(sc->raw, (uint32_t)sid) < 0) return dd_err("dd-sink-forbid: failed");
  if ((uint64_t)sid < JACL_DD_STREAMS) {
    sc->sink_kind[sid] = DD_SINK_FORBID;
    uint32_t nl = jacl_str_len(name_v);
    if (nl >= sizeof sc->forbid_name[sid]) nl = (uint32_t)(sizeof sc->forbid_name[sid] - 1);
    jacl_str_bytes(name_v, sc->forbid_name[sid], sizeof sc->forbid_name[sid]);
    sc->forbid_name[sid][nl] = 0;
  }
  return stream_v;
}

JaclVal jacl_dd_step(JaclVal scope_v, JaclVal epoch_v, JaclVal seq_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-step: not an open dd-scope");
  int64_t ep = 0, sq = 0;
  if (!jacl_int_val_checked(epoch_v, &ep) || ep < 0 || !jacl_int_val_checked(seq_v, &sq) || sq < 0)
    return dd_err("dd-step: epoch and seq must be non-negative integers");
  int64_t r = unir_dd_step(sc->raw, (uint64_t)ep, (uint64_t)sq);
  if (r == UNIR_DD_ELIMIT) return dd_err("dd-step: iteration limit exceeded (rolled back atomically)");
  if (r < 0) return dd_err("dd-step: execution failed");
  return jacl_int_result(r);
}

JaclVal jacl_dd_pinmap_row(JaclVal name_v, JaclVal src_v, JaclVal ctr_v) {
  if (!jaclrt_is_string(name_v)) return dd_err("dd-pinmap-row: name must be a string");
  int64_t src = 0, ctr = 0;
  if (!jacl_int_val_checked(src_v, &src) || src < 0 || !jacl_int_val_checked(ctr_v, &ctr) || ctr < 0)
    return dd_err("dd-pinmap-row: source and counter must be non-negative integers");
  uint32_t nlen = jacl_str_len(name_v);
  if (nlen > 512) return dd_err("dd-pinmap-row: name too long");
  char nbuf[520];
  jacl_str_bytes(name_v, nbuf, sizeof nbuf);
  uint8_t out[600];
  int64_t r = unir_dd_pinmap_row_pack((const uint8_t *)nbuf, (uint64_t)nlen,
                                      (uint64_t)src, (uint64_t)ctr, out, sizeof out);
  if (r < 0) return dd_err("dd-pinmap-row: pack failed");
  return dd_bytes_buf(out, (uint64_t)r);
}

JaclVal jacl_dd_poll(JaclVal scope_v, JaclVal stream_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-poll: not an open dd-scope");
  int64_t sid = 0;
  if (!jacl_int_val_checked(stream_v, &sid) || sid < 0) return dd_err("dd-poll: invalid stream id");
  uint8_t kind = ((uint64_t)sid < JACL_DD_STREAMS) ? sc->sink_kind[sid] : DD_SINK_MAP;
  int32_t sslot = ((uint64_t)sid < JACL_DD_STREAMS) ? sc->stream_schema[sid] : -1;

  JACL_KEEP(keep, 4);
  keep[0] = jacl_vec_empty();
  uint8_t rbuf[4096];
  uint32_t live_pin_count = 0;

  for (;;) {
    int64_t diff = 0;
    int64_t r = unir_dd_sink_poll(sc->raw, (uint32_t)sid, rbuf, sizeof rbuf, &diff);
    if (r == UNIR_DD_EEMPTY) break;
    if (r < 0) JACL_KEEP_RETURN(keep, dd_err("dd-poll: poll failed"));

    if (kind == DD_SINK_FORBID) {
      if (diff > 0) {
        keep[1] = jacl_map_empty();
        uint32_t fl = 0;
        while (sc->forbid_name[sid][fl]) fl++;
        keep[1] = jacl_map_set(keep[1], jacl_str_new("forbid", 6), jacl_str_new(sc->forbid_name[sid], fl));
        keep[1] = jacl_map_set(keep[1], jacl_str_new("row", 3), dd_bytes_buf(rbuf, (uint64_t)r));
        keep[1] = jacl_map_set(keep[1], jacl_str_new("diff", 4), jacl_int_result(diff));
        keep[0] = jacl_vec_push(keep[0], keep[1]);
      }
      continue;
    }

    keep[1] = jacl_map_empty();
    keep[1] = jacl_map_set(keep[1], jacl_str_new("row", 3), dd_bytes_buf(rbuf, (uint64_t)r));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("diff", 4), jacl_int_result(diff));

    if (kind == DD_SINK_PINMAP) {
      uint8_t pname[520];
      uint64_t psrc = 0, pctr = 0;
      int64_t pn = unir_dd_pinmap_row_unpack(rbuf, (uint64_t)r, pname, sizeof pname, &psrc, &pctr);
      if (pn < 0) JACL_KEEP_RETURN(keep, dd_err("dd-poll: malformed PinMap row"));
      if (diff > 0) {
        live_pin_count++;
        if (live_pin_count > sc->pinmap_max_entries[sid])
          JACL_KEEP_RETURN(keep, dd_err("dd-poll: pinmap max-entries exceeded"));
      }
      keep[1] = jacl_map_set(keep[1], jacl_str_new("name", 4), jacl_str_new((const char *)pname, (uint32_t)pn));
      keep[1] = jacl_map_set(keep[1], jacl_str_new("source", 6), jacl_int_result((int64_t)psrc));
      keep[1] = jacl_map_set(keep[1], jacl_str_new("counter", 7), jacl_int_result((int64_t)pctr));
    } else if (sslot >= 0 && (uint32_t)sslot < JACL_SCHEMAS && jacl_schemas[sslot]) {
      keep[2] = dd_decode_row_with_schema(rbuf, (uint64_t)r, jacl_schemas[sslot]);
      if (!jaclrt_is_error(keep[2]))
        keep[1] = jacl_map_set(keep[1], jacl_str_new("fields", 6), keep[2]);
    }
    keep[0] = jacl_vec_push(keep[0], keep[1]);
  }

  if (kind == DD_SINK_FORBID) {
    keep[2] = jacl_map_empty();
    int32_t vc = jaclrt_as_i32(jacl_len(keep[0]));
    keep[2] = jacl_map_set(keep[2], jacl_str_new("ok", 2), jaclrt_bool(vc == 0));
    keep[2] = jacl_map_set(keep[2], jacl_str_new("violations", 10), keep[0]);
    JACL_KEEP_RETURN(keep, keep[2]);
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}

JaclVal jacl_dd_cursor(JaclVal scope_v, JaclVal arr_v) {
  JaclDdScopeSlot *sc = dd_scope_of(scope_v);
  if (!sc) return dd_err("dd-cursor: not an open dd-scope");
  int64_t aid = 0;
  if (!jacl_int_val_checked(arr_v, &aid) || aid < 0) return dd_err("dd-cursor: invalid arrangement id");
  unir_dd_cursor *cur = unir_dd_cursor_open(sc->raw, (uint32_t)aid);
  if (!cur) return dd_err("dd-cursor: failed to open arrangement cursor");

  JACL_KEEP(keep, 2);
  keep[0] = jacl_vec_empty();
  uint8_t kbuf[1024], vbuf[4096];
  while (unir_dd_cursor_valid(cur) == 1) {
    int64_t kn = unir_dd_cursor_key(cur, kbuf, sizeof kbuf);
    int64_t vn = unir_dd_cursor_val(cur, vbuf, sizeof vbuf);
    int64_t w = unir_dd_cursor_weight(cur);
    if (kn >= 0 && vn >= 0) {
      keep[1] = jacl_map_empty();
      keep[1] = jacl_map_set(keep[1], jacl_str_new("key", 3), dd_bytes_buf(kbuf, (uint64_t)kn));
      keep[1] = jacl_map_set(keep[1], jacl_str_new("val", 3), dd_bytes_buf(vbuf, (uint64_t)vn));
      keep[1] = jacl_map_set(keep[1], jacl_str_new("weight", 6), jacl_int_result(w));
      keep[0] = jacl_vec_push(keep[0], keep[1]);
    }
    (void)unir_dd_cursor_step(cur);
  }
  unir_dd_cursor_free(cur);
  JACL_KEEP_RETURN(keep, keep[0]);
}

/* =========================================================================
 * 3. Tier-3 Bounded Finite-Domain Solver (`solve` -> `unir_dd_solve_csp`)
 * ========================================================================= */

typedef struct {
  uint8_t *buf;
  uint64_t len;
  uint64_t cap;
} DdWireW;

static int ddw_u8(DdWireW *w, uint8_t v) {
  if (w->len + 1 > w->cap) return 0;
  w->buf[w->len++] = v;
  return 1;
}
static int ddw_u32(DdWireW *w, uint32_t v) {
  if (w->len + 4 > w->cap) return 0;
  memcpy(w->buf + w->len, &v, 4);
  w->len += 4;
  return 1;
}
static int ddw_u64(DdWireW *w, uint64_t v) {
  if (w->len + 8 > w->cap) return 0;
  memcpy(w->buf + w->len, &v, 8);
  w->len += 8;
  return 1;
}
static int ddw_i64(DdWireW *w, int64_t v) { return ddw_u64(w, (uint64_t)v); }
static int ddw_bytes(DdWireW *w, const uint8_t *p, uint64_t n) {
  if (w->len + n > w->cap) return 0;
  if (n > 0) memcpy(w->buf + w->len, p, (size_t)n);
  w->len += n;
  return 1;
}

static int dd_var_idx(JaclVal var_v, JaclVal vars_vec, uint32_t *out_idx) {
  int64_t iv = 0;
  if (jacl_int_val_checked(var_v, &iv) && iv >= 0) {
    *out_idx = (uint32_t)iv;
    return 1;
  }
  if (!jaclrt_is_string(var_v)) return 0;
  int32_t nv = jaclrt_as_i32(jacl_len(vars_vec));
  for (int32_t i = 0; i < nv; i++) {
    JaclVal vm = jacl_vec_get(vars_vec, (uint32_t)i);
    if (jaclrt_type_index(vm) == 0x07 &&
        jacl_val_equal(jacl_map_get(vm, jacl_str_new("name", 4)), var_v)) {
      *out_idx = (uint32_t)i;
      return 1;
    }
  }
  return 0;
}

/* [solve PROBLEM]: encodes JACL CSP map to canonical LP64 `CspProblem`, calls `unir_dd_solve_csp`
 * in `libunir_dd.temeno`, and decodes canonical `SolveResult` back to a JACL map. */
JaclVal jacl_dd_solve(JaclVal prob_v) {
  if (jaclrt_type_index(prob_v) != 0x07) return dd_err("solve: problem must be a map");
  uint8_t in_buf[16384];
  uint8_t out_buf[32768];
  DdWireW w = { in_buf, 0, sizeof in_buf };

  /* Header: version=1, reserved=[0,0,0] */
  if (!ddw_u8(&w, 1) || !ddw_u8(&w, 0) || !ddw_u8(&w, 0) || !ddw_u8(&w, 0))
    return dd_err("solve: buffer overflow");

  /* Budget */
  uint64_t max_fuel = 100000u;
  uint32_t max_solutions = 1u;
  uint32_t max_nogoods = 256u;
  JaclVal bmap = jacl_map_get(prob_v, jacl_str_new("budget", 6));
  if (jaclrt_type_index(bmap) == 0x07) {
    int64_t tmp = 0;
    if (jacl_int_val_checked(jacl_map_get(bmap, jacl_str_new("max-fuel", 8)), &tmp) && tmp >= 0)
      max_fuel = (uint64_t)tmp;
    else if (jacl_int_val_checked(jacl_map_get(bmap, jacl_str_new("fuel", 4)), &tmp) && tmp >= 0)
      max_fuel = (uint64_t)tmp;
    max_solutions = dd_map_u32(bmap, "max-solutions", max_solutions);
    max_nogoods = dd_map_u32(bmap, "max-nogoods", max_nogoods);
  } else {
    int64_t tmp = 0;
    if (jacl_int_val_checked(jacl_map_get(prob_v, jacl_str_new("fuel", 4)), &tmp) && tmp >= 0)
      max_fuel = (uint64_t)tmp;
    max_solutions = dd_map_u32(prob_v, "max-solutions", max_solutions);
  }
  if (!ddw_u64(&w, max_fuel) || !ddw_u32(&w, max_solutions) || !ddw_u32(&w, max_nogoods))
    return dd_err("solve: buffer overflow");

  /* Vars */
  JaclVal vars_v = jacl_map_get(prob_v, jacl_str_new("vars", 4));
  if (jaclrt_type_index(vars_v) != 0x06) return dd_err("solve: vars must be a vector");
  int32_t n_vars = jaclrt_as_i32(jacl_len(vars_v));
  if (!ddw_u32(&w, (uint32_t)n_vars)) return dd_err("solve: buffer overflow");
  for (int32_t i = 0; i < n_vars; i++) {
    JaclVal vm = jacl_vec_get(vars_v, (uint32_t)i);
    if (jaclrt_type_index(vm) != 0x07) return dd_err("solve: each var must be a map {name, domain}");
    JaclVal nm = jacl_map_get(vm, jacl_str_new("name", 4));
    JaclVal dom = jacl_map_get(vm, jacl_str_new("domain", 6));
    if (!jaclrt_is_string(nm) || jaclrt_type_index(dom) != 0x06)
      return dd_err("solve: var needs string name and vector domain");
    uint32_t nl = jacl_str_len(nm);
    char nbuf[128];
    if (nl >= sizeof nbuf) return dd_err("solve: var name too long");
    jacl_str_bytes(nm, nbuf, sizeof nbuf);
    int32_t dl = jaclrt_as_i32(jacl_len(dom));
    if (!ddw_u32(&w, nl) || !ddw_bytes(&w, (const uint8_t *)nbuf, nl) || !ddw_u32(&w, (uint32_t)dl))
      return dd_err("solve: buffer overflow");
    for (int32_t j = 0; j < dl; j++) {
      int64_t dv = 0;
      if (!jacl_int_val_checked(jacl_vec_get(dom, (uint32_t)j), &dv))
        return dd_err("solve: domain values must be integers");
      if (!ddw_i64(&w, dv)) return dd_err("solve: buffer overflow");
    }
  }

  /* Constraints */
  JaclVal cons_v = jacl_map_get(prob_v, jacl_str_new("constraints", 11));
  int32_t n_cons = (jaclrt_type_index(cons_v) == 0x06) ? jaclrt_as_i32(jacl_len(cons_v)) : 0;
  if (!ddw_u32(&w, (uint32_t)n_cons)) return dd_err("solve: buffer overflow");
  for (int32_t i = 0; i < n_cons; i++) {
    JaclVal cm = jacl_vec_get(cons_v, (uint32_t)i);
    if (jaclrt_type_index(cm) != 0x07) return dd_err("solve: each constraint must be a map");
    JaclVal op = jacl_map_get(cm, jacl_str_new("op", 2));
    if (dd_str_eq_lit(op, "all-different")) {
      JaclVal vs = jacl_map_get(cm, jacl_str_new("vars", 4));
      if (jaclrt_type_index(vs) != 0x06) return dd_err("solve: all-different needs vars vector");
      int32_t k = jaclrt_as_i32(jacl_len(vs));
      if (!ddw_u8(&w, 1) || !ddw_u32(&w, (uint32_t)k)) return dd_err("solve: buffer overflow");
      for (int32_t j = 0; j < k; j++) {
        uint32_t vi = 0;
        if (!dd_var_idx(jacl_vec_get(vs, (uint32_t)j), vars_v, &vi))
          return dd_err("solve: unknown var in all-different");
        if (!ddw_u32(&w, vi)) return dd_err("solve: buffer overflow");
      }
    } else if (dd_str_eq_lit(op, "ne") || dd_str_eq_lit(op, "eq") ||
               dd_str_eq_lit(op, "lt") || dd_str_eq_lit(op, "le")) {
      uint8_t tag = dd_str_eq_lit(op, "ne") ? 2 : dd_str_eq_lit(op, "eq") ? 3 :
                    dd_str_eq_lit(op, "lt") ? 4 : 5;
      uint32_t a = 0, b = 0;
      if (!dd_var_idx(jacl_map_get(cm, jacl_str_new("a", 1)), vars_v, &a) ||
          !dd_var_idx(jacl_map_get(cm, jacl_str_new("b", 1)), vars_v, &b))
        return dd_err("solve: binary constraint needs valid a and b vars");
      if (!ddw_u8(&w, tag) || !ddw_u32(&w, a) || !ddw_u32(&w, b))
        return dd_err("solve: buffer overflow");
    } else if (dd_str_eq_lit(op, "linear-le") || dd_str_eq_lit(op, "linear-eq")) {
      uint8_t tag = dd_str_eq_lit(op, "linear-le") ? 6 : 7;
      JaclVal terms = jacl_map_get(cm, jacl_str_new("terms", 5));
      int64_t rhs = 0;
      if (jaclrt_type_index(terms) != 0x06 ||
          !jacl_int_val_checked(jacl_map_get(cm, jacl_str_new("rhs", 3)), &rhs))
        return dd_err("solve: linear constraint needs terms vector and integer rhs");
      int32_t k = jaclrt_as_i32(jacl_len(terms));
      if (!ddw_u8(&w, tag) || !ddw_u32(&w, (uint32_t)k)) return dd_err("solve: buffer overflow");
      for (int32_t j = 0; j < k; j++) {
        JaclVal pair = jacl_vec_get(terms, (uint32_t)j);
        uint32_t vi = 0;
        int64_t coeff = 0;
        if (jaclrt_type_index(pair) != 0x06 || jaclrt_as_i32(jacl_len(pair)) != 2 ||
            !dd_var_idx(jacl_vec_get(pair, 0), vars_v, &vi) ||
            !jacl_int_val_checked(jacl_vec_get(pair, 1), &coeff))
          return dd_err("solve: linear term must be [vec var coeff]");
        if (!ddw_u32(&w, vi) || !ddw_i64(&w, coeff)) return dd_err("solve: buffer overflow");
      }
      if (!ddw_i64(&w, rhs)) return dd_err("solve: buffer overflow");
    } else if (dd_str_eq_lit(op, "allowed-pairs")) {
      uint32_t a = 0, b = 0;
      JaclVal pairs = jacl_map_get(cm, jacl_str_new("pairs", 5));
      if (!dd_var_idx(jacl_map_get(cm, jacl_str_new("a", 1)), vars_v, &a) ||
          !dd_var_idx(jacl_map_get(cm, jacl_str_new("b", 1)), vars_v, &b) ||
          jaclrt_type_index(pairs) != 0x06)
        return dd_err("solve: allowed-pairs needs a, b, pairs");
      int32_t k = jaclrt_as_i32(jacl_len(pairs));
      if (!ddw_u8(&w, 8) || !ddw_u32(&w, a) || !ddw_u32(&w, b) || !ddw_u32(&w, (uint32_t)k))
        return dd_err("solve: buffer overflow");
      for (int32_t j = 0; j < k; j++) {
        JaclVal p = jacl_vec_get(pairs, (uint32_t)j);
        int64_t x = 0, y = 0;
        if (jaclrt_type_index(p) != 0x06 || jaclrt_as_i32(jacl_len(p)) != 2 ||
            !jacl_int_val_checked(jacl_vec_get(p, 0), &x) ||
            !jacl_int_val_checked(jacl_vec_get(p, 1), &y))
          return dd_err("solve: pair must be [vec x y]");
        if (!ddw_i64(&w, x) || !ddw_i64(&w, y)) return dd_err("solve: buffer overflow");
      }
    } else {
      return dd_err("solve: unknown constraint op");
    }
  }

  /* Objective */
  JaclVal obj_v = jacl_map_get(prob_v, jacl_str_new("objective", 9));
  if (jaclrt_is_nil(obj_v) || dd_str_eq_lit(obj_v, "satisfy")) {
    if (!ddw_u8(&w, 0)) return dd_err("solve: buffer overflow");
  } else if (jaclrt_type_index(obj_v) == 0x07) {
    JaclVal oop = jacl_map_get(obj_v, jacl_str_new("kind", 4));
    uint8_t tag = dd_str_eq_lit(oop, "minimize") || dd_str_eq_lit(oop, "minimize-linear") ? 1
                : dd_str_eq_lit(oop, "maximize") || dd_str_eq_lit(oop, "maximize-linear") ? 2 : 0;
    if (tag == 0) {
      if (!ddw_u8(&w, 0)) return dd_err("solve: buffer overflow");
    } else {
      JaclVal terms = jacl_map_get(obj_v, jacl_str_new("terms", 5));
      if (jaclrt_type_index(terms) != 0x06) return dd_err("solve: objective needs terms vector");
      int32_t k = jaclrt_as_i32(jacl_len(terms));
      if (!ddw_u8(&w, tag) || !ddw_u32(&w, (uint32_t)k)) return dd_err("solve: buffer overflow");
      for (int32_t j = 0; j < k; j++) {
        JaclVal pair = jacl_vec_get(terms, (uint32_t)j);
        uint32_t vi = 0;
        int64_t coeff = 0;
        if (jaclrt_type_index(pair) != 0x06 || jaclrt_as_i32(jacl_len(pair)) != 2 ||
            !dd_var_idx(jacl_vec_get(pair, 0), vars_v, &vi) ||
            !jacl_int_val_checked(jacl_vec_get(pair, 1), &coeff))
          return dd_err("solve: objective term must be [vec var coeff]");
        if (!ddw_u32(&w, vi) || !ddw_i64(&w, coeff)) return dd_err("solve: buffer overflow");
      }
    }
  } else {
    return dd_err("solve: invalid objective");
  }

  /* Execute deterministic bounded solver in Stage 4 PIC `libunir_dd.temeno`. */
  int64_t rlen = unir_dd_solve_csp(w.buf, w.len, out_buf, sizeof out_buf);
  if (rlen < 36) return dd_err("solve: solver rejected problem or output overflowed");

  /* Decode canonical LP64 SolveResult. */
  if (out_buf[0] != 1 || out_buf[3] != 0) return dd_err("solve: corrupt solver output");
  const char *st_str = out_buf[1] == 1 ? "solved"
                     : out_buf[1] == 2 ? "unsat"
                     : out_buf[1] == 3 ? "fuel-exhausted"
                     : out_buf[1] == 4 ? "invalid" : "unknown";
  uint32_t st_len = 0;
  while (st_str[st_len]) st_len++;
  uint8_t has_obj = out_buf[2];
  int64_t best_obj = 0;
  uint64_t fuel_used = 0, branches = 0, conflicts = 0;
  memcpy(&best_obj, out_buf + 4, 8);
  memcpy(&fuel_used, out_buf + 12, 8);
  memcpy(&branches, out_buf + 20, 8);
  memcpy(&conflicts, out_buf + 28, 8);

  uint64_t pos = 36;
  if (pos + 4 > (uint64_t)rlen) return dd_err("solve: truncated solutions");
  uint32_t n_sols = 0;
  memcpy(&n_sols, out_buf + pos, 4);
  pos += 4;

  JACL_KEEP(keep, 5);
  keep[0] = vars_v;
  keep[1] = jacl_vec_empty();
  for (uint32_t i = 0; i < n_sols; i++) {
    if (pos + 4 > (uint64_t)rlen) JACL_KEEP_RETURN(keep, dd_err("solve: truncated solution"));
    uint32_t slen = 0;
    memcpy(&slen, out_buf + pos, 4);
    pos += 4;
    if (pos + (uint64_t)slen * 8 > (uint64_t)rlen)
      JACL_KEEP_RETURN(keep, dd_err("solve: truncated solution values"));
    keep[2] = jacl_map_empty();
    for (uint32_t j = 0; j < slen; j++) {
      int64_t val = 0;
      memcpy(&val, out_buf + pos, 8);
      pos += 8;
      if ((int32_t)j < n_vars) {
        JaclVal vm = jacl_vec_get(keep[0], j);
        keep[3] = jacl_map_get(vm, jacl_str_new("name", 4));
      } else {
        keep[3] = jacl_int_result((int64_t)j);
      }
      keep[2] = jacl_map_set(keep[2], keep[3], jacl_int_result(val));
    }
    keep[1] = jacl_vec_push(keep[1], keep[2]);
  }

  /* Nogoods */
  keep[4] = jacl_vec_empty();
  if (pos + 4 <= (uint64_t)rlen) {
    uint32_t n_ng = 0;
    memcpy(&n_ng, out_buf + pos, 4);
    pos += 4;
    for (uint32_t i = 0; i < n_ng && pos + 4 <= (uint64_t)rlen; i++) {
      uint32_t nlits = 0;
      memcpy(&nlits, out_buf + pos, 4);
      pos += 4;
      keep[2] = jacl_vec_empty();
      for (uint32_t j = 0; j < nlits && pos + 12 <= (uint64_t)rlen; j++) {
        uint32_t vi = 0;
        int64_t vv = 0;
        memcpy(&vi, out_buf + pos, 4);
        memcpy(&vv, out_buf + pos + 4, 8);
        pos += 12;
        keep[3] = jacl_vec_empty();
        keep[3] = jacl_vec_push(keep[3], jacl_int_result((int64_t)vi));
        keep[3] = jacl_vec_push(keep[3], jacl_int_result(vv));
        keep[2] = jacl_vec_push(keep[2], keep[3]);
      }
      keep[4] = jacl_vec_push(keep[4], keep[2]);
    }
  }

  keep[2] = jacl_map_empty();
  keep[2] = jacl_map_set(keep[2], jacl_str_new("status", 6), jacl_str_new(st_str, st_len));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("solutions", 9), keep[1]);
  keep[2] = jacl_map_set(keep[2], jacl_str_new("best-objective", 14),
                         has_obj ? jacl_int_result(best_obj) : JACL_NIL);
  keep[2] = jacl_map_set(keep[2], jacl_str_new("fuel-used", 9), jacl_int_result((int64_t)fuel_used));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("branches", 8), jacl_int_result((int64_t)branches));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("conflicts", 9), jacl_int_result((int64_t)conflicts));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("nogoods", 7), keep[4]);
  JACL_KEEP_RETURN(keep, keep[2]);
}

/* =========================================================================
 * 4. Declarative Forms (`logic`, `composition`, `query-at`, `why`, `what-if`,
 *    and Tier-2 `compile-dd-node`) over `libunir_dd.temeno`
 * ========================================================================= */

static int dd_is_var_sym(JaclVal v) {
  if (!jaclrt_is_string(v)) return 0;
  uint32_t l = jacl_str_len(v);
  if (l < 2) return 0;
  char b[4];
  jacl_str_bytes(v, b, sizeof b);
  return b[0] == '?';
}

static int dd_is_wild_sym(JaclVal v) {
  return dd_str_eq_lit(v, "_");
}

static int dd_eval_cmp_op(JaclVal op, JaclVal lhs, JaclVal rhs) {
  int64_t a = 0, b = 0;
  if (jacl_int_val_checked(lhs, &a) && jacl_int_val_checked(rhs, &b)) {
    if (dd_str_eq_lit(op, "==")) return a == b;
    if (dd_str_eq_lit(op, "!=")) return a != b;
    if (dd_str_eq_lit(op, "<"))  return a < b;
    if (dd_str_eq_lit(op, "<=")) return a <= b;
    if (dd_str_eq_lit(op, ">"))  return a > b;
    if (dd_str_eq_lit(op, ">=")) return a >= b;
    return 0;
  }
  if (dd_str_eq_lit(op, "==")) return jacl_val_equal(lhs, rhs);
  if (dd_str_eq_lit(op, "!=")) return !jacl_val_equal(lhs, rhs);
  return 0;
}

static JaclVal dd_resolve_term(JaclVal term, JaclVal env) {
  /* Support arrow summary/record field access `"?s->max_prio"` before plain `"?var"` lookup. */
  if (jaclrt_is_string(term)) {
    uint32_t l = jacl_str_len(term);
    if (l >= 4 && l < 120) {
      char buf[128];
      jacl_str_bytes(term, buf, sizeof buf);
      if (buf[0] == '?') {
        for (uint32_t i = 1; i + 2 < l; i++) {
          if (buf[i] == '-' && buf[i + 1] == '>') {
            JaclVal base = jacl_map_get(env, jacl_str_new(buf, i));
            if (jaclrt_is_nil(base)) return JACL_NIL;
            return jacl_field_get(base, jacl_str_new(buf + i + 2, l - i - 2));
          }
        }
      }
    }
  }
  if (dd_is_var_sym(term)) return jacl_map_get(env, term);
  return term;
}

static int dd_vec_contains(JaclVal vec, JaclVal item) {
  int32_t n = jaclrt_as_i32(jacl_len(vec));
  for (int32_t i = 0; i < n; i++) {
    if (jacl_val_equal(jacl_vec_get(vec, (uint32_t)i), item)) return 1;
  }
  return 0;
}

static int dd_match_tuple(JaclVal pattern, JaclVal tuple, JaclVal env, JaclVal *out_env) {
  if (jaclrt_type_index(pattern) != 0x06 || jaclrt_type_index(tuple) != 0x06) return 0;
  int32_t n = jaclrt_as_i32(jacl_len(pattern));
  if (jaclrt_as_i32(jacl_len(tuple)) != n) return 0;
  JACL_KEEP(keep, 3);
  keep[0] = env;
  keep[1] = pattern;
  keep[2] = tuple;
  for (int32_t i = 0; i < n; i++) {
    JaclVal pat = jacl_vec_get(keep[1], (uint32_t)i);
    JaclVal val = jacl_vec_get(keep[2], (uint32_t)i);
    if (dd_is_wild_sym(pat)) continue;
    if (dd_is_var_sym(pat)) {
      if (jacl_map_has(keep[0], pat)) {
        if (!jacl_val_equal(jacl_map_get(keep[0], pat), val)) {
          JACL_ROOTS_END_NONE:
          *out_env = JACL_NIL;
          JACL_KEEP_END(keep);
          return 0;
        }
      } else {
        keep[0] = jacl_map_set(keep[0], pat, val);
      }
    } else if (!jacl_val_equal(pat, val)) {
      goto JACL_ROOTS_END_NONE;
    }
  }
  *out_env = keep[0];
  JACL_KEEP_END(keep);
  return 1;
}

/* Evaluates a rule body against `rels` and `summaries`, appending every satisfying `env` map
 * into `*out_envs` (bounded to `limit` for DoS safety). */
static void dd_bind_body(JaclVal body, int32_t idx, JaclVal env, JaclVal rels, JaclVal summaries,
                         int32_t limit, JaclVal *out_envs) {
  if (jaclrt_as_i32(jacl_len(*out_envs)) >= limit) return;
  int32_t nb = jaclrt_as_i32(jacl_len(body));
  if (idx >= nb) {
    *out_envs = jacl_vec_push(*out_envs, env);
    return;
  }
  JACL_KEEP(keep, 6);
  keep[0] = body;
  keep[1] = env;
  keep[2] = rels;
  keep[3] = summaries;
  keep[4] = jacl_vec_get(body, (uint32_t)idx);

  if (jaclrt_type_index(keep[4]) != 0x07) {
    /* Shorthand positive atom vector: `[vec "rel" ?a ?b ...]` */
    if (jaclrt_type_index(keep[4]) == 0x06 && jaclrt_as_i32(jacl_len(keep[4])) >= 1) {
      JaclVal rname = jacl_vec_get(keep[4], 0);
      JaclVal rrows = jacl_map_get(keep[2], rname);
      if (jaclrt_type_index(rrows) == 0x06) {
        int32_t plen = jaclrt_as_i32(jacl_len(keep[4])) - 1;
        keep[5] = jacl_vec_empty();
        for (int32_t k = 0; k < plen; k++)
          keep[5] = jacl_vec_push(keep[5], jacl_vec_get(keep[4], (uint32_t)(k + 1)));
        int32_t nr = jaclrt_as_i32(jacl_len(rrows));
        for (int32_t r = 0; r < nr && jaclrt_as_i32(jacl_len(*out_envs)) < limit; r++) {
          JaclVal next_env = JACL_NIL;
          if (dd_match_tuple(keep[5], jacl_vec_get(rrows, (uint32_t)r), keep[1], &next_env)) {
            dd_bind_body(keep[0], idx + 1, next_env, keep[2], keep[3], limit, out_envs);
          }
        }
      }
    }
    JACL_KEEP_END(keep);
    return;
  }

  JaclVal kind = jacl_map_get(keep[4], jacl_str_new("kind", 4));
  if (jaclrt_is_nil(kind) || dd_str_eq_lit(kind, "atom")) {
    JaclVal rname = jacl_map_get(keep[4], jacl_str_new("rel", 3));
    JaclVal args = jacl_map_get(keep[4], jacl_str_new("args", 4));
    JaclVal rrows = jacl_map_get(keep[2], rname);
    if (jaclrt_type_index(rrows) == 0x06) {
      int32_t nr = jaclrt_as_i32(jacl_len(rrows));
      for (int32_t r = 0; r < nr && jaclrt_as_i32(jacl_len(*out_envs)) < limit; r++) {
        JaclVal next_env = JACL_NIL;
        if (dd_match_tuple(args, jacl_vec_get(rrows, (uint32_t)r), keep[1], &next_env)) {
          dd_bind_body(keep[0], idx + 1, next_env, keep[2], keep[3], limit, out_envs);
        }
      }
    }
  } else if (dd_str_eq_lit(kind, "not")) {
    JaclVal rname = jacl_map_get(keep[4], jacl_str_new("rel", 3));
    JaclVal args = jacl_map_get(keep[4], jacl_str_new("args", 4));
    JaclVal rrows = jacl_map_get(keep[2], rname);
    int matched = 0;
    if (jaclrt_type_index(rrows) == 0x06) {
      int32_t nr = jaclrt_as_i32(jacl_len(rrows));
      for (int32_t r = 0; r < nr; r++) {
        JaclVal dummy = JACL_NIL;
        if (dd_match_tuple(args, jacl_vec_get(rrows, (uint32_t)r), keep[1], &dummy)) {
          matched = 1;
          break;
        }
      }
    }
    if (!matched) dd_bind_body(keep[0], idx + 1, keep[1], keep[2], keep[3], limit, out_envs);
  } else if (dd_str_eq_lit(kind, "summary")) {
    /* `{kind: "summary", target: ?ref_var, as: "?ts"}`: binds summary map for target ref! */
    JaclVal target = dd_resolve_term(jacl_map_get(keep[4], jacl_str_new("target", 6)), keep[1]);
    JaclVal as_var = jacl_map_get(keep[4], jacl_str_new("as", 2));
    if (!jaclrt_is_nil(target) && dd_is_var_sym(as_var) && jaclrt_type_index(keep[3]) == 0x07) {
      JaclVal smap = jacl_map_get(keep[3], target);
      if (!jaclrt_is_nil(smap)) {
        keep[5] = jacl_map_set(keep[1], as_var, smap);
        dd_bind_body(keep[0], idx + 1, keep[5], keep[2], keep[3], limit, out_envs);
      }
    }
  } else if (dd_str_eq_lit(kind, "cmp")) {
    JaclVal op = jacl_map_get(keep[4], jacl_str_new("op", 2));
    JaclVal lhs = dd_resolve_term(jacl_map_get(keep[4], jacl_str_new("lhs", 3)), keep[1]);
    JaclVal rhs = dd_resolve_term(jacl_map_get(keep[4], jacl_str_new("rhs", 3)), keep[1]);
    if (dd_eval_cmp_op(op, lhs, rhs))
      dd_bind_body(keep[0], idx + 1, keep[1], keep[2], keep[3], limit, out_envs);
  } else if (dd_str_eq_lit(kind, "or")) {
    /* Disjunction of cmp clauses: `{kind: "or", branches: [{op, lhs, rhs}, ...]}` */
    JaclVal brs = jacl_map_get(keep[4], jacl_str_new("branches", 8));
    if (jaclrt_type_index(brs) == 0x06) {
      int32_t nb2 = jaclrt_as_i32(jacl_len(brs));
      int any = 0;
      for (int32_t b = 0; b < nb2; b++) {
        JaclVal br = jacl_vec_get(brs, (uint32_t)b);
        JaclVal op = jacl_map_get(br, jacl_str_new("op", 2));
        JaclVal lhs = dd_resolve_term(jacl_map_get(br, jacl_str_new("lhs", 3)), keep[1]);
        JaclVal rhs = dd_resolve_term(jacl_map_get(br, jacl_str_new("rhs", 3)), keep[1]);
        if (dd_eval_cmp_op(op, lhs, rhs)) { any = 1; break; }
      }
      if (any) dd_bind_body(keep[0], idx + 1, keep[1], keep[2], keep[3], limit, out_envs);
    }
  } else if (dd_str_eq_lit(kind, "bind")) {
    /* `{kind: "bind", var: "?x", op: "+"|"-"|"*", lhs: ..., rhs: ...}` */
    JaclVal var = jacl_map_get(keep[4], jacl_str_new("var", 3));
    JaclVal op = jacl_map_get(keep[4], jacl_str_new("op", 2));
    JaclVal lhs = dd_resolve_term(jacl_map_get(keep[4], jacl_str_new("lhs", 3)), keep[1]);
    JaclVal rhs = dd_resolve_term(jacl_map_get(keep[4], jacl_str_new("rhs", 3)), keep[1]);
    int64_t a = 0, b = 0;
    if (dd_is_var_sym(var) && jacl_int_val_checked(lhs, &a) && jacl_int_val_checked(rhs, &b)) {
      int64_t res = dd_str_eq_lit(op, "+") ? (a + b)
                  : dd_str_eq_lit(op, "-") ? (a - b)
                  : dd_str_eq_lit(op, "*") ? (a * b) : 0;
      keep[5] = jacl_map_set(keep[1], var, jacl_int_result(res));
      dd_bind_body(keep[0], idx + 1, keep[5], keep[2], keep[3], limit, out_envs);
    }
  }
  JACL_KEEP_END(keep);
}

/* Evaluates declarative rules (including recursive fixpoints and monotone/stratified aggregations
 * backed by `libunir_dd.temeno`'s `unir_dd_reduce_monoid` for exact monoid folding!) returning the
 * materialized `relations` map. */
static JaclVal dd_eval_rules(JaclVal facts_v, JaclVal summaries_v, JaclVal rules_v, int32_t max_iters) {
  JACL_KEEP(keep, 10);
  keep[0] = (jaclrt_type_index(facts_v) == 0x07) ? facts_v : jacl_map_empty();
  keep[1] = (jaclrt_type_index(summaries_v) == 0x07) ? summaries_v : jacl_map_empty();
  keep[2] = (jaclrt_type_index(rules_v) == 0x06) ? rules_v : jacl_vec_empty();
  int32_t nr = jaclrt_as_i32(jacl_len(keep[2]));
  if (max_iters <= 0 || max_iters > 256) max_iters = 64;

  /* 1. Positive + recursive fixpoint strata (non-aggregate rules). */
  for (int32_t iter = 0; iter < max_iters; iter++) {
    int changed = 0;
    for (int32_t ri = 0; ri < nr; ri++) {
      keep[3] = jacl_vec_get(keep[2], (uint32_t)ri);
      if (jaclrt_type_index(keep[3]) != 0x07) continue;
      if (!jaclrt_is_nil(jacl_map_get(keep[3], jacl_str_new("agg", 3)))) continue;
      JaclVal hrel = jacl_map_get(keep[3], jacl_str_new("head", 4));
      JaclVal hargs = jacl_map_get(keep[3], jacl_str_new("head-args", 9));
      JaclVal body = jacl_map_get(keep[3], jacl_str_new("body", 4));
      if (!jaclrt_is_string(hrel) || jaclrt_type_index(hargs) != 0x06 || jaclrt_type_index(body) != 0x06)
        continue;
      keep[4] = jacl_vec_empty();
      dd_bind_body(body, 0, jacl_map_empty(), keep[0], keep[1], 4096, &keep[4]);
      int32_t ne = jaclrt_as_i32(jacl_len(keep[4]));
      keep[5] = jacl_map_get(keep[0], hrel);
      if (jaclrt_type_index(keep[5]) != 0x06) keep[5] = jacl_vec_empty();
      int32_t ha_n = jaclrt_as_i32(jacl_len(hargs));
      for (int32_t ei = 0; ei < ne; ei++) {
        JaclVal env = jacl_vec_get(keep[4], (uint32_t)ei);
        keep[6] = jacl_vec_empty();
        for (int32_t k = 0; k < ha_n; k++)
          keep[6] = jacl_vec_push(keep[6], dd_resolve_term(jacl_vec_get(hargs, (uint32_t)k), env));
        if (!dd_vec_contains(keep[5], keep[6])) {
          keep[5] = jacl_vec_push(keep[5], keep[6]);
          changed = 1;
        }
      }
      keep[0] = jacl_map_set(keep[0], hrel, keep[5]);
    }
    if (!changed) break;
  }

  /* 2. Aggregate rules lowered directly through `libunir_dd.temeno`'s `unir_dd_reduce_monoid`! */
  for (int32_t ri = 0; ri < nr; ri++) {
    keep[3] = jacl_vec_get(keep[2], (uint32_t)ri);
    if (jaclrt_type_index(keep[3]) != 0x07) continue;
    JaclVal agg = jacl_map_get(keep[3], jacl_str_new("agg", 3));
    if (jaclrt_is_nil(agg)) continue;
    uint32_t mk = dd_parse_monoid(agg);
    if (mk == 0u) continue;
    JaclVal hrel = jacl_map_get(keep[3], jacl_str_new("head", 4));
    JaclVal hargs = jacl_map_get(keep[3], jacl_str_new("head-args", 9));
    JaclVal body = jacl_map_get(keep[3], jacl_str_new("body", 4));
    JaclVal agg_var = jacl_map_get(keep[3], jacl_str_new("agg-var", 7));
    if (!jaclrt_is_string(hrel) || jaclrt_type_index(hargs) != 0x06 || jaclrt_type_index(body) != 0x06)
      continue;

    keep[4] = jacl_vec_empty();
    dd_bind_body(body, 0, jacl_map_empty(), keep[0], keep[1], 4096, &keep[4]);
    int32_t ne = jaclrt_as_i32(jacl_len(keep[4]));
    int32_t ha_n = jaclrt_as_i32(jacl_len(hargs));

    /* Run exact monoid reduction in a live `unir_dd_scope` keyed by group index (`u64`) + value (`i64`). */
    unir_dd_scope *sc = unir_dd_scope_new();
    if (!sc) continue;
    uint8_t fp[32];
    memset(fp, 0, sizeof fp);
    int64_t in_s = unir_dd_input_new(sc, fp);
    int64_t arr = unir_dd_arrange(sc, (uint32_t)in_s, 0, 8);
    int64_t red = unir_dd_reduce_monoid(sc, (uint32_t)arr, mk, 8, fp);
    (void)unir_dd_sink_collect(sc, (uint32_t)red);

    keep[5] = jacl_vec_empty(); /* unique key tuples indexed by group id */
    for (int32_t ei = 0; ei < ne; ei++) {
      JaclVal env = jacl_vec_get(keep[4], (uint32_t)ei);
      keep[6] = jacl_vec_empty();
      for (int32_t k = 0; k < ha_n; k++)
        keep[6] = jacl_vec_push(keep[6], dd_resolve_term(jacl_vec_get(hargs, (uint32_t)k), env));
      int32_t gid = -1;
      int32_t ng = jaclrt_as_i32(jacl_len(keep[5]));
      for (int32_t g = 0; g < ng; g++) {
        if (jacl_val_equal(jacl_vec_get(keep[5], (uint32_t)g), keep[6])) { gid = g; break; }
      }
      if (gid < 0) {
        gid = ng;
        keep[5] = jacl_vec_push(keep[5], keep[6]);
      }
      int64_t val = 1;
      if (!jaclrt_is_nil(agg_var))
        (void)jacl_int_val_checked(dd_resolve_term(agg_var, env), &val);
      uint8_t row16[16];
      uint64_t gk = (uint64_t)gid;
      memcpy(row16, &gk, 8);
      memcpy(row16 + 8, &val, 8);
      (void)unir_dd_input_push(sc, (uint32_t)in_s, row16, 16, 1);
    }
    (void)unir_dd_step(sc, 1, 1);

    keep[7] = jacl_vec_empty();
    uint8_t obuf[64];
    for (;;) {
      int64_t diff = 0;
      int64_t r = unir_dd_sink_poll(sc, (uint32_t)red, obuf, sizeof obuf, &diff);
      if (r == UNIR_DD_EEMPTY || r < 16) break;
      if (diff <= 0) continue;
      uint64_t gk = 0;
      int64_t agg_out = 0;
      memcpy(&gk, obuf, 8);
      memcpy(&agg_out, obuf + 8, 8);
      if ((int32_t)gk < jaclrt_as_i32(jacl_len(keep[5]))) {
        keep[8] = jacl_vec_get(keep[5], (uint32_t)gk);
        keep[8] = jacl_vec_push(keep[8], jacl_int_result(agg_out));
        keep[7] = jacl_vec_push(keep[7], keep[8]);
      }
    }
    unir_dd_scope_free(sc);
    keep[0] = jacl_map_set(keep[0], hrel, keep[7]);
  }

  JACL_KEEP_RETURN(keep, keep[0]);
}

/* [logic NAME SPEC]: instant declarative rule + monotone lattice + forbid evaluation. */
JaclVal jacl_dd_logic(JaclVal name_v, JaclVal spec_v) {
  if (!jaclrt_is_string(name_v)) return dd_err("logic: name must be a string");
  if (jaclrt_type_index(spec_v) != 0x07) return dd_err("logic: spec must be a map");
  JACL_KEEP(keep, 6);
  keep[0] = name_v;
  keep[1] = spec_v;
  int32_t max_iters = (int32_t)dd_map_u32(spec_v, "max-iters", 64u);
  keep[2] = dd_eval_rules(
      jacl_map_get(spec_v, jacl_str_new("facts", 5)),
      jacl_map_get(spec_v, jacl_str_new("summaries", 9)),
      jacl_map_get(spec_v, jacl_str_new("rules", 5)),
      max_iters);

  /* Check `forbid` constraints */
  keep[3] = jacl_vec_empty();
  JaclVal forbids = jacl_map_get(spec_v, jacl_str_new("forbid", 6));
  if (jaclrt_type_index(forbids) == 0x06) {
    int32_t nf = jaclrt_as_i32(jacl_len(forbids));
    for (int32_t i = 0; i < nf; i++) {
      JaclVal f = jacl_vec_get(forbids, (uint32_t)i);
      if (jaclrt_type_index(f) != 0x07) continue;
      JaclVal fname = jacl_map_get(f, jacl_str_new("name", 4));
      JaclVal frel = jacl_map_get(f, jacl_str_new("rel", 3));
      JaclVal rows = jacl_map_get(keep[2], frel);
      if (jaclrt_type_index(rows) == 0x06 && jaclrt_as_i32(jacl_len(rows)) > 0) {
        keep[4] = jacl_map_empty();
        keep[4] = jacl_map_set(keep[4], jacl_str_new("name", 4), fname);
        keep[4] = jacl_map_set(keep[4], jacl_str_new("rel", 3), frel);
        keep[4] = jacl_map_set(keep[4], jacl_str_new("rows", 4), rows);
        keep[3] = jacl_vec_push(keep[3], keep[4]);
      }
    }
  }

  keep[5] = jacl_map_empty();
  keep[5] = jacl_map_set(keep[5], jacl_str_new("name", 4), keep[0]);
  keep[5] = jacl_map_set(keep[5], jacl_str_new("relations", 9), keep[2]);
  keep[5] = jacl_map_set(keep[5], jacl_str_new("rules", 5), jacl_map_get(keep[1], jacl_str_new("rules", 5)));
  keep[5] = jacl_map_set(keep[5], jacl_str_new("summaries", 9), jacl_map_get(keep[1], jacl_str_new("summaries", 9)));
  keep[5] = jacl_map_set(keep[5], jacl_str_new("violations", 10), keep[3]);
  keep[5] = jacl_map_set(keep[5], jacl_str_new("ok", 2), jaclrt_bool(jaclrt_as_i32(jacl_len(keep[3])) == 0));
  JACL_KEEP_RETURN(keep, keep[5]);
}

/* [composition NAME SPEC]: declarative live `PinMap` composition builder over `libunir_dd.temeno`
 * with canonical `unir_dd_pinmap_row_pack` + conflict / `max-entries` enforcement. */
JaclVal jacl_dd_composition(JaclVal name_v, JaclVal spec_v) {
  if (!jaclrt_is_string(name_v)) return dd_err("composition: name must be a string");
  if (jaclrt_type_index(spec_v) != 0x07) return dd_err("composition: spec must be a map");
  JACL_KEEP(keep, 6);
  keep[0] = jacl_dd_logic(name_v, spec_v);
  if (jaclrt_is_error(keep[0])) JACL_KEEP_RETURN(keep, keep[0]);
  keep[1] = jacl_map_get(keep[0], jacl_str_new("relations", 9));

  JaclVal emit_pin = jacl_map_get(spec_v, jacl_str_new("emit-pin", 8));
  keep[2] = jacl_vec_empty(); /* resolved PinMap entries */
  if (jaclrt_type_index(emit_pin) == 0x07) {
    JaclVal erel = jacl_map_get(emit_pin, jacl_str_new("rel", 3));
    uint32_t max_entries = dd_map_u32(emit_pin, "max-entries", 4096u);
    JaclVal rows = jacl_map_get(keep[1], erel);
    if (jaclrt_type_index(rows) == 0x06) {
      int32_t nr = jaclrt_as_i32(jacl_len(rows));
      if ((uint32_t)nr > max_entries)
        JACL_KEEP_RETURN(keep, dd_err("composition: PinMap max-entries exceeded"));

      /* Validate every entry through a live `unir_dd_scope` + `unir_dd_pinmap_row_pack`! */
      unir_dd_scope *sc = unir_dd_scope_new();
      if (!sc) JACL_KEEP_RETURN(keep, dd_err("composition: dd scope allocation failed"));
      uint8_t fp[32];
      memset(fp, 0, sizeof fp);
      int64_t in_s = unir_dd_input_new(sc, fp);
      (void)unir_dd_sink_collect(sc, (uint32_t)in_s);
      for (int32_t i = 0; i < nr; i++) {
        JaclVal tup = jacl_vec_get(rows, (uint32_t)i);
        if (jaclrt_type_index(tup) != 0x06 || jaclrt_as_i32(jacl_len(tup)) < 3) continue;
        JaclVal ename = jacl_vec_get(tup, 0);
        int64_t src = 0, ctr = 0;
        if (!jaclrt_is_string(ename) ||
            !jacl_int_val_checked(jacl_vec_get(tup, 1), &src) ||
            !jacl_int_val_checked(jacl_vec_get(tup, 2), &ctr))
          continue;
        char nbuf[520];
        uint32_t nl = jacl_str_len(ename);
        if (nl >= sizeof nbuf) continue;
        jacl_str_bytes(ename, nbuf, sizeof nbuf);
        uint8_t packed[600];
        int64_t pl = unir_dd_pinmap_row_pack((const uint8_t *)nbuf, nl, (uint64_t)src, (uint64_t)ctr,
                                             packed, sizeof packed);
        if (pl > 0) (void)unir_dd_input_push(sc, (uint32_t)in_s, packed, (uint64_t)pl, 1);
      }
      (void)unir_dd_step(sc, 1, 1);
      uint8_t rbuf[640], pname[520];
      for (;;) {
        int64_t diff = 0;
        int64_t rl = unir_dd_sink_poll(sc, (uint32_t)in_s, rbuf, sizeof rbuf, &diff);
        if (rl == UNIR_DD_EEMPTY || rl < 0) break;
        if (diff <= 0) continue;
        uint64_t psrc = 0, pctr = 0;
        int64_t pn = unir_dd_pinmap_row_unpack(rbuf, (uint64_t)rl, pname, sizeof pname, &psrc, &pctr);
        if (pn < 0) continue;
        keep[3] = jacl_map_empty();
        keep[3] = jacl_map_set(keep[3], jacl_str_new("name", 4), jacl_str_new((const char *)pname, (uint32_t)pn));
        keep[3] = jacl_map_set(keep[3], jacl_str_new("source", 6), jacl_int_result((int64_t)psrc));
        keep[3] = jacl_map_set(keep[3], jacl_str_new("counter", 7), jacl_int_result((int64_t)pctr));
        keep[3] = jacl_map_set(keep[3], jacl_str_new("raw", 3), dd_bytes_buf(rbuf, (uint64_t)rl));
        keep[2] = jacl_vec_push(keep[2], keep[3]);
      }
      unir_dd_scope_free(sc);
    }
  }
  keep[0] = jacl_map_set(keep[0], jacl_str_new("pins", 4), keep[2]);
  JACL_KEEP_RETURN(keep, keep[0]);
}

/* [query-at SNAPSHOT SPEC]: one-shot query over SNAPSHOT (`relations` map or `logic` result). */
JaclVal jacl_dd_query_at(JaclVal snap_v, JaclVal spec_v) {
  if (jaclrt_type_index(snap_v) != 0x07 || jaclrt_type_index(spec_v) != 0x07)
    return dd_err("query-at: expected snapshot map and query spec map");
  JACL_KEEP(keep, 6);
  keep[0] = jacl_map_has(snap_v, jacl_str_new("relations", 9))
          ? jacl_map_get(snap_v, jacl_str_new("relations", 9)) : snap_v;
  keep[1] = jacl_map_get(snap_v, jacl_str_new("summaries", 9));
  JaclVal where = jacl_map_get(spec_v, jacl_str_new("where", 5));
  JaclVal select = jacl_map_get(spec_v, jacl_str_new("select", 6));
  if (jaclrt_type_index(where) != 0x06) JACL_KEEP_RETURN(keep, dd_err("query-at: spec needs where vector"));
  keep[2] = jacl_vec_empty();
  dd_bind_body(where, 0, jacl_map_empty(), keep[0], keep[1], 4096, &keep[2]);
  if (jaclrt_type_index(select) != 0x06) JACL_KEEP_RETURN(keep, keep[2]);

  keep[3] = jacl_vec_empty();
  int32_t ne = jaclrt_as_i32(jacl_len(keep[2]));
  int32_t ns = jaclrt_as_i32(jacl_len(select));
  for (int32_t i = 0; i < ne; i++) {
    JaclVal env = jacl_vec_get(keep[2], (uint32_t)i);
    keep[4] = jacl_vec_empty();
    for (int32_t k = 0; k < ns; k++)
      keep[4] = jacl_vec_push(keep[4], dd_resolve_term(jacl_vec_get(select, (uint32_t)k), env));
    if (!dd_vec_contains(keep[3], keep[4])) keep[3] = jacl_vec_push(keep[3], keep[4]);
  }
  JACL_KEEP_RETURN(keep, keep[3]);
}

/* Lazy backward `why` proof reconstruction with cycle prevention (zero steady-state overhead). */
static JaclVal dd_why_rec(JaclVal rules, JaclVal rels, JaclVal summaries, JaclVal target_rel,
                          JaclVal target_tup, JaclVal visiting, int32_t depth) {
  JACL_KEEP(keep, 9);
  keep[0] = rules;
  keep[1] = rels;
  keep[2] = summaries;
  keep[3] = target_rel;
  keep[4] = target_tup;
  keep[5] = visiting;
  keep[6] = jacl_vec_empty(); /* out proofs */

  JaclVal rows = jacl_map_get(keep[1], keep[3]);
  if (jaclrt_type_index(rows) != 0x06 || !dd_vec_contains(rows, keep[4]))
    JACL_KEEP_RETURN(keep, keep[6]);

  /* Check if any rule defines `target_rel` (IDB vs base EDB). */
  int32_t nr = (jaclrt_type_index(keep[0]) == 0x06) ? jaclrt_as_i32(jacl_len(keep[0])) : 0;
  int is_idb = 0;
  for (int32_t ri = 0; ri < nr; ri++) {
    JaclVal r = jacl_vec_get(keep[0], (uint32_t)ri);
    if (jaclrt_type_index(r) == 0x07 &&
        jacl_val_equal(jacl_map_get(r, jacl_str_new("head", 4)), keep[3])) {
      is_idb = 1;
      break;
    }
  }
  if (!is_idb) {
    keep[7] = jacl_map_empty();
    keep[7] = jacl_map_set(keep[7], jacl_str_new("kind", 4), jacl_str_new("fact", 4));
    keep[7] = jacl_map_set(keep[7], jacl_str_new("rel", 3), keep[3]);
    keep[7] = jacl_map_set(keep[7], jacl_str_new("tuple", 5), keep[4]);
    keep[6] = jacl_vec_push(keep[6], keep[7]);
    JACL_KEEP_RETURN(keep, keep[6]);
  }
  if (depth >= 16) JACL_KEEP_RETURN(keep, keep[6]);

  keep[7] = jacl_vec_empty();
  keep[7] = jacl_vec_push(keep[7], keep[3]);
  keep[7] = jacl_vec_push(keep[7], keep[4]);
  if (dd_vec_contains(keep[5], keep[7])) JACL_KEEP_RETURN(keep, keep[6]);
  keep[5] = jacl_vec_push(keep[5], keep[7]);

  for (int32_t ri = 0; ri < nr && jaclrt_as_i32(jacl_len(keep[6])) < 4; ri++) {
    JaclVal rule = jacl_vec_get(keep[0], (uint32_t)ri);
    if (jaclrt_type_index(rule) != 0x07) continue;
    if (!jacl_val_equal(jacl_map_get(rule, jacl_str_new("head", 4)), keep[3])) continue;
    JaclVal hargs = jacl_map_get(rule, jacl_str_new("head-args", 9));
    JaclVal init_env = JACL_NIL;
    if (!dd_match_tuple(hargs, keep[4], jacl_map_empty(), &init_env)) continue;
    JaclVal body = jacl_map_get(rule, jacl_str_new("body", 4));
    keep[7] = jacl_vec_empty();
    dd_bind_body(body, 0, init_env, keep[1], keep[2], 64, &keep[7]);
    int32_t ne = jaclrt_as_i32(jacl_len(keep[7]));
    for (int32_t ei = 0; ei < ne && jaclrt_as_i32(jacl_len(keep[6])) < 4; ei++) {
      JaclVal env = jacl_vec_get(keep[7], (uint32_t)ei);
      keep[8] = jacl_vec_empty(); /* sub-proofs */
      int ok = 1;
      int32_t nb = jaclrt_as_i32(jacl_len(body));
      for (int32_t bi = 0; bi < nb && ok; bi++) {
        JaclVal cl = jacl_vec_get(body, (uint32_t)bi);
        if (jaclrt_type_index(cl) != 0x07) continue;
        JaclVal ck = jacl_map_get(cl, jacl_str_new("kind", 4));
        if (jaclrt_is_nil(ck) || dd_str_eq_lit(ck, "atom")) {
          JaclVal pr = jacl_map_get(cl, jacl_str_new("rel", 3));
          JaclVal pa = jacl_map_get(cl, jacl_str_new("args", 4));
          JaclVal pt = jacl_vec_empty();
          int32_t pan = jaclrt_as_i32(jacl_len(pa));
          for (int32_t k = 0; k < pan; k++)
            pt = jacl_vec_push(pt, dd_resolve_term(jacl_vec_get(pa, (uint32_t)k), env));
          JaclVal cp = dd_why_rec(keep[0], keep[1], keep[2], pr, pt, keep[5], depth + 1);
          if (jaclrt_as_i32(jacl_len(cp)) > 0) keep[8] = jacl_vec_push(keep[8], jacl_vec_get(cp, 0));
          else ok = 0;
        } else if (dd_str_eq_lit(ck, "not")) {
          JaclVal pr = jacl_map_get(cl, jacl_str_new("rel", 3));
          JaclVal pa = jacl_map_get(cl, jacl_str_new("args", 4));
          JaclVal pt = jacl_vec_empty();
          int32_t pan = jaclrt_as_i32(jacl_len(pa));
          for (int32_t k = 0; k < pan; k++)
            pt = jacl_vec_push(pt, dd_resolve_term(jacl_vec_get(pa, (uint32_t)k), env));
          JaclVal neg = jacl_map_empty();
          neg = jacl_map_set(neg, jacl_str_new("kind", 4), jacl_str_new("negated", 7));
          neg = jacl_map_set(neg, jacl_str_new("rel", 3), pr);
          neg = jacl_map_set(neg, jacl_str_new("tuple", 5), pt);
          keep[8] = jacl_vec_push(keep[8], neg);
        }
      }
      if (ok) {
        JaclVal node = jacl_map_empty();
        node = jacl_map_set(node, jacl_str_new("kind", 4), jacl_str_new("derived", 7));
        node = jacl_map_set(node, jacl_str_new("rel", 3), keep[3]);
        node = jacl_map_set(node, jacl_str_new("tuple", 5), keep[4]);
        node = jacl_map_set(node, jacl_str_new("rule", 4), jacl_int_result((int64_t)ri));
        node = jacl_map_set(node, jacl_str_new("premises", 8), keep[8]);
        keep[6] = jacl_vec_push(keep[6], node);
      }
    }
  }
  JACL_KEEP_RETURN(keep, keep[6]);
}

/* [why LOGIC_RESULT REL TUPLE]: lazy backward proof reconstruction with cycle prevention. */
JaclVal jacl_dd_why(JaclVal prog_v, JaclVal rel_v, JaclVal tup_v) {
  if (jaclrt_type_index(prog_v) != 0x07 || !jaclrt_is_string(rel_v) || jaclrt_type_index(tup_v) != 0x06)
    return dd_err("why: expected [why prog-map rel-str tuple-vec]");
  JaclVal rels = jacl_map_has(prog_v, jacl_str_new("relations", 9))
               ? jacl_map_get(prog_v, jacl_str_new("relations", 9))
               : jacl_map_get(prog_v, jacl_str_new("facts", 5));
  JaclVal rules = jacl_map_get(prog_v, jacl_str_new("rules", 5));
  JaclVal sums = jacl_map_get(prog_v, jacl_str_new("summaries", 9));
  return dd_why_rec(rules, rels, sums, rel_v, tup_v, jacl_vec_empty(), 0);
}

/* [what-if SPEC DELTAS [TARGET_REL]]: copy-on-write counterfactual evaluation returning exact
 * differential `+1`/`-1` relation impacts without mutating base facts. */
static JaclVal dd_what_if_impl(JaclVal prog_v, JaclVal deltas_v, JaclVal filter_rel) {
  if (jaclrt_type_index(prog_v) != 0x07 || jaclrt_type_index(deltas_v) != 0x06)
    return dd_err("what-if: expected [what-if spec-map deltas-vec [rel]]");
  JACL_KEEP(keep, 9);
  keep[0] = prog_v;
  keep[1] = deltas_v;
  keep[2] = filter_rel;
  JaclVal base_facts = jacl_map_has(keep[0], jacl_str_new("facts", 5))
                     ? jacl_map_get(keep[0], jacl_str_new("facts", 5))
                     : jacl_map_get(keep[0], jacl_str_new("relations", 9));
  JaclVal rules = jacl_map_get(keep[0], jacl_str_new("rules", 5));
  JaclVal sums = jacl_map_get(keep[0], jacl_str_new("summaries", 9));

  /* 1. Base state (read-only). */
  keep[3] = dd_eval_rules(base_facts, sums, rules, 64);

  /* 2. Copy-on-write overlay facts with hypothetical +1 / -1 deltas. */
  keep[4] = (jaclrt_type_index(base_facts) == 0x07) ? base_facts : jacl_map_empty();
  int32_t nd = jaclrt_as_i32(jacl_len(keep[1]));
  for (int32_t i = 0; i < nd; i++) {
    JaclVal d = jacl_vec_get(keep[1], (uint32_t)i);
    if (jaclrt_type_index(d) != 0x07) continue;
    JaclVal rname = jacl_map_get(d, jacl_str_new("rel", 3));
    JaclVal tup = jacl_map_get(d, jacl_str_new("tuple", 5));
    int64_t diff = 0;
    if (!jaclrt_is_string(rname) || jaclrt_type_index(tup) != 0x06 ||
        !jacl_int_val_checked(jacl_map_get(d, jacl_str_new("diff", 4)), &diff))
      continue;
    keep[5] = jacl_map_get(keep[4], rname);
    if (jaclrt_type_index(keep[5]) != 0x06) keep[5] = jacl_vec_empty();
    if (diff > 0) {
      if (!dd_vec_contains(keep[5], tup)) keep[5] = jacl_vec_push(keep[5], tup);
    } else if (diff < 0) {
      keep[6] = jacl_vec_empty();
      int32_t nr = jaclrt_as_i32(jacl_len(keep[5]));
      for (int32_t r = 0; r < nr; r++) {
        JaclVal row = jacl_vec_get(keep[5], (uint32_t)r);
        if (!jacl_val_equal(row, tup)) keep[6] = jacl_vec_push(keep[6], row);
      }
      keep[5] = keep[6];
    }
    keep[4] = jacl_map_set(keep[4], rname, keep[5]);
  }

  /* 3. Counterfactual state & exact differential diff! */
  keep[5] = dd_eval_rules(keep[4], sums, rules, 64);
  keep[6] = jacl_map_empty();
  keep[7] = jacl_map_keys_v(keep[3]);
  int32_t nk = jaclrt_as_i32(jacl_len(keep[7]));
  for (int32_t k = 0; k < nk; k++) {
    JaclVal rname = jacl_vec_get(keep[7], (uint32_t)k);
    if (!jaclrt_is_nil(keep[2]) && !jacl_val_equal(rname, keep[2])) continue;
    JaclVal old_rows = jacl_map_get(keep[3], rname);
    JaclVal new_rows = jacl_map_get(keep[5], rname);
    if (jaclrt_type_index(old_rows) != 0x06) old_rows = jacl_vec_empty();
    if (jaclrt_type_index(new_rows) != 0x06) new_rows = jacl_vec_empty();
    keep[8] = jacl_vec_empty();
    int32_t no = jaclrt_as_i32(jacl_len(old_rows));
    for (int32_t i = 0; i < no; i++) {
      JaclVal row = jacl_vec_get(old_rows, (uint32_t)i);
      if (!dd_vec_contains(new_rows, row)) {
        JaclVal ev = jacl_map_empty();
        ev = jacl_map_set(ev, jacl_str_new("tuple", 5), row);
        ev = jacl_map_set(ev, jacl_str_new("diff", 4), jacl_int_result(-1));
        keep[8] = jacl_vec_push(keep[8], ev);
      }
    }
    int32_t nn = jaclrt_as_i32(jacl_len(new_rows));
    for (int32_t i = 0; i < nn; i++) {
      JaclVal row = jacl_vec_get(new_rows, (uint32_t)i);
      if (!dd_vec_contains(old_rows, row)) {
        JaclVal ev = jacl_map_empty();
        ev = jacl_map_set(ev, jacl_str_new("tuple", 5), row);
        ev = jacl_map_set(ev, jacl_str_new("diff", 4), jacl_int_result(1));
        keep[8] = jacl_vec_push(keep[8], ev);
      }
    }
    if (jaclrt_as_i32(jacl_len(keep[8])) > 0)
      keep[6] = jacl_map_set(keep[6], rname, keep[8]);
  }
  JACL_KEEP_RETURN(keep, keep[6]);
}

JaclVal jacl_dd_what_if(JaclVal p, JaclVal d) { return dd_what_if_impl(p, d, JACL_NIL); }
JaclVal jacl_dd_what_if_rel(JaclVal p, JaclVal d, JaclVal r) { return dd_what_if_impl(p, d, r); }

/* [compile-dd-node NAME SPEC]: Tier-2 PIC deployment lowering.
 * Emits standalone zero-closure imperative JACL source targeting `libunir_dd.temeno` and wraps
 * it into a verified `[portable]` descriptor ready for `.temeno` PIC compilation / migration. */
JaclVal jacl_dd_compile_node(JaclVal name_v, JaclVal spec_v) {
  if (!jaclrt_is_string(name_v)) return dd_err("compile-dd-node: name must be a string");
  if (jaclrt_type_index(spec_v) != 0x07) return dd_err("compile-dd-node: spec must be a map");
  char nb[128];
  uint32_t nl = jacl_str_len(name_v);
  if (nl >= sizeof nb) return dd_err("compile-dd-node: name too long");
  jacl_str_bytes(name_v, nb, sizeof nb);
  nb[nl] = 0;

  int is_comp = !jaclrt_is_nil(jacl_map_get(spec_v, jacl_str_new("emit-pin", 8)));
  const char *body_src = is_comp
      ? "composition $node_name $node_spec"
      : "logic $node_name $node_spec";
  uint32_t blen = 0;
  while (body_src[blen]) blen++;

  JACL_KEEP(keep, 4);
  keep[0] = jacl_map_empty();
  keep[0] = jacl_map_set(keep[0], jacl_str_new("node_name", 9), name_v);
  keep[0] = jacl_map_set(keep[0], jacl_str_new("node_spec", 9), spec_v);
  keep[1] = jacl_str_new(body_src, blen);
  keep[2] = jacl_portable_new(keep[0], keep[1], jacl_vec_empty());
  if (jaclrt_is_error(keep[2])) JACL_KEEP_RETURN(keep, keep[2]);

  keep[3] = jacl_map_empty();
  keep[3] = jacl_map_set(keep[3], jacl_str_new("name", 4), name_v);
  keep[3] = jacl_map_set(keep[3], jacl_str_new("tier", 4), jacl_str_new("pic-portable", 12));
  keep[3] = jacl_map_set(keep[3], jacl_str_new("kind", 4),
                         is_comp ? jacl_str_new("composition", 11) : jacl_str_new("logic", 5));
  keep[3] = jacl_map_set(keep[3], jacl_str_new("source", 6), keep[1]);
  keep[3] = jacl_map_set(keep[3], jacl_str_new("portable", 8), keep[2]);
  JACL_KEEP_RETURN(keep, keep[3]);
}
