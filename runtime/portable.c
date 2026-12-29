/* portable.c — explicit-capture [portable], query.usc lowering, sandboxed [run-portable],
 * and content-addressed / petname $$resolver pins (#374). Included at the end of jaclrt.c
 * after flatbuf.c, interpcap.c, and chan.c. */

/* ============================================================================
 * Explicit-capture [portable], query.usc lowering, and $$resolver pins (#374)
 * ============================================================================ */
#include "blake3_mini.h"

static JaclVal portable_err(const char *msg) {
  return jacl_error_new(jacl_str_new(msg, (uint32_t)strlen(msg)));
}

/* Returns 1 iff V is immutable, non-secret, non-tainted, and value.usc-encodable (#374).
 * Refuses mut-containers (box/atom/arr/fbuf), raw pointers (ptr/fatptr/fptr), closures,
 * capabilities (cap), streams/channels/futures, errors, and secret/tainted values fail-closed. */
int jacl_portable_val_ok(JaclVal v, int depth) {
  if (depth > 16) return 0;
  if (jaclrt_is_error(v) || jaclrt_is_secret(v) || jaclrt_is_tainted(v)) return 0;
  uint32_t t = jaclrt_type_index(v);
  switch (t) {
    case 0x00: /* NIL */
    case 0x01: /* BOOL */
    case 0x02: /* I32 */
    case 0x03: /* F32 */
    case 0x04: /* INLINE_STRING */
    case 0x05: /* STRING */
    case 0x0E: /* I64 */
    case 0x0F: /* U64 */
    case 0x10: /* F64 */
    case 0x14: /* ROPE_STRING */
      return 1;
    case 0x06: { /* VECTOR */
      uint32_t n = jacl_vec_count(v);
      for (uint32_t i = 0; i < n; i++) {
        if (!jacl_portable_val_ok(jacl_vec_get(v, i), depth + 1)) return 0;
      }
      return 1;
    }
    case 0x07: { /* MAP */
      JACL_KEEP(keep, 2);
      keep[0] = v;
      keep[1] = jacl_map_keys_v(keep[0]);
      uint32_t n = jacl_vec_count(keep[1]);
      for (uint32_t i = 0; i < n; i++) {
        JaclVal k = jacl_vec_get(keep[1], i);
        if (!jacl_portable_val_ok(k, depth + 1) ||
            !jacl_portable_val_ok(jacl_map_get(keep[0], k), depth + 1)) {
          JACL_KEEP_END(keep);
          return 0;
        }
      }
      JACL_KEEP_END(keep);
      return 1;
    }
    case 0x12: { /* STRUCT (immutable boxed struct) */
      JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(v));
      uint32_t n = jacl_vec_count(vec);
      for (uint32_t i = 0; i < n; i++) {
        if (!jacl_portable_val_ok(jacl_vec_get(vec, i), depth + 1)) return 0;
      }
      return 1;
    }
    default:
      /* Refuses CLOSURE (0x08), BOX (0x0B), ATOM (0x0C), CAP (0x11), FSTRUCT (0x13),
       * STREAM (0x15), SLICE (0x16), ARR (0x1A), TVEC (0x1B), PTR (0x1C),
       * FATPTR (0x1D), FBUF (0x1E), FPTR (0x1F), etc. */
      return 0;
  }
}

/* [portable {captures} [caps] {body}] runtime constructor: validates every captured value
 * fail-closed and packages a plain value.usc-serializable map. */
JaclVal jacl_portable_new(JaclVal captures, JaclVal body, JaclVal caps) {
  if (jaclrt_is_error(captures)) return captures;
  if (jaclrt_is_error(body)) return body;
  if (jaclrt_is_error(caps)) return caps;
  if (jaclrt_type_index(captures) != 0x07)
    return portable_err("portable: captures must be a map");
  if (!jaclrt_is_string(body))
    return portable_err("portable: body must be a string");
  if (!jacl_portable_val_ok(captures, 0))
    return portable_err("portable: capture is not value.usc-encodable or is secret/tainted");
  JACL_KEEP(keep, 4);
  keep[0] = captures;
  keep[1] = body;
  keep[2] = jaclrt_type_index(caps) == 0x06 ? caps : jacl_vec_empty();
  keep[3] = jacl_map_empty();
  keep[3] = jacl_map_set(keep[3], jacl_str_new("__portable", 10), JACL_TRUE);
  keep[3] = jacl_map_set(keep[3], jacl_str_new("body", 4), keep[1]);
  keep[3] = jacl_map_set(keep[3], jacl_str_new("captures", 8), keep[0]);
  keep[3] = jacl_map_set(keep[3], jacl_str_new("caps", 4), keep[2]);
  JACL_KEEP_RETURN(keep, keep[3]);
}

/* --- query.usc pushdown IR constructors (matches unir/crates/unir-fs-vat/query.usc, #799) --- */
JaclVal jacl_query_field(JaclVal fields, JaclVal name) {
  if (jaclrt_is_error(fields)) return fields;
  if (jaclrt_is_error(name)) return name;
  if (!jaclrt_is_string(name)) return portable_err("query-ir: field name must be a string");
  int64_t idx = -1;
  uint32_t ft = jaclrt_type_index(fields);
  if (ft == 0x07) {
    if (!jacl_map_has(fields, name))
      return portable_err("query-ir: unknown field name");
    JaclVal iv = jacl_map_get(fields, name);
    if (!jacl_int_val_checked(iv, &idx) || idx < 0 || idx > 65535)
      return portable_err("query-ir: field index must be u16");
  } else if (ft == 0x06) {
    uint32_t n = jacl_vec_count(fields);
    for (uint32_t i = 0; i < n; i++) {
      if (jacl_val_equal(jacl_vec_get(fields, i), name)) { idx = (int64_t)i; break; }
    }
    if (idx < 0 || idx > 65535) return portable_err("query-ir: unknown field name");
  } else {
    return portable_err("query-ir: fields must be a map or vector");
  }
  JACL_KEEP(keep, 1);
  keep[0] = jacl_map_empty();
  keep[0] = jacl_map_set(keep[0], jacl_str_new("Field", 5), jaclrt_i32((int32_t)idx));
  JACL_KEEP_RETURN(keep, keep[0]);
}

JaclVal jacl_query_lit(JaclVal val) {
  if (jaclrt_is_error(val)) return val;
  if (jaclrt_is_secret(val) || jaclrt_is_tainted(val))
    return portable_err("query-ir: cannot embed secret or tainted literal");
  uint32_t t = jaclrt_type_index(val);
  if (t == 0x00) return jacl_str_new("Null", 4);
  JACL_KEEP(keep, 2);
  keep[0] = val;
  keep[1] = jacl_map_empty();
  if (t == 0x01) {
    keep[1] = jacl_map_set(keep[1], jacl_str_new("LitBool", 7), keep[0]);
  } else if (t == 0x02 || t == 0x0E) {
    keep[1] = jacl_map_set(keep[1], jacl_str_new("LitI64", 6), keep[0]);
  } else if (t == 0x0F) {
    keep[1] = jacl_map_set(keep[1], jacl_str_new("LitU64", 6), keep[0]);
  } else if (t == 0x03 || t == 0x10) {
    keep[1] = jacl_map_set(keep[1], jacl_str_new("LitF64", 6), keep[0]);
  } else if (t == 0x04 || t == 0x05 || t == 0x14) {
    keep[1] = jacl_map_set(keep[1], jacl_str_new("LitText", 7), keep[0]);
  } else {
    JACL_KEEP_RETURN(keep, portable_err("query-ir: unsupported literal value type"));
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}

JaclVal jacl_query_unary(JaclVal op, JaclVal arg_idx) {
  if (jaclrt_is_error(op)) return op;
  if (jaclrt_is_error(arg_idx)) return arg_idx;
  JACL_KEEP(keep, 2);
  keep[0] = jacl_map_empty();
  keep[0] = jacl_map_set(keep[0], jacl_str_new("op", 2), op);
  keep[0] = jacl_map_set(keep[0], jacl_str_new("arg", 3), arg_idx);
  keep[1] = jacl_map_empty();
  keep[1] = jacl_map_set(keep[1], jacl_str_new("Unary", 5), keep[0]);
  JACL_KEEP_RETURN(keep, keep[1]);
}

JaclVal jacl_query_binary(JaclVal op, JaclVal lhs_idx, JaclVal rhs_idx) {
  if (jaclrt_is_error(op)) return op;
  if (jaclrt_is_error(lhs_idx)) return lhs_idx;
  if (jaclrt_is_error(rhs_idx)) return rhs_idx;
  JACL_KEEP(keep, 2);
  keep[0] = jacl_map_empty();
  keep[0] = jacl_map_set(keep[0], jacl_str_new("op", 2), op);
  keep[0] = jacl_map_set(keep[0], jacl_str_new("lhs", 3), lhs_idx);
  keep[0] = jacl_map_set(keep[0], jacl_str_new("rhs", 3), rhs_idx);
  keep[1] = jacl_map_empty();
  keep[1] = jacl_map_set(keep[1], jacl_str_new("Binary", 6), keep[0]);
  JACL_KEEP_RETURN(keep, keep[1]);
}

JaclVal jacl_query_finish(JaclVal exprs, JaclVal root, JaclVal limit) {
  if (jaclrt_is_error(exprs)) return exprs;
  if (jaclrt_is_error(root)) return root;
  if (jaclrt_is_error(limit)) return limit;
  if (jaclrt_type_index(exprs) != 0x06)
    return portable_err("query-ir: internal expr list corrupted");
  uint32_t n = jacl_vec_count(exprs);
  if (n == 0 || n > 64)
    return portable_err("query-ir: expression DAG must contain 1..64 nodes");
  for (uint32_t i = 0; i < n; i++) {
    JaclVal el = jacl_vec_get(exprs, i);
    if (jaclrt_is_error(el)) return el;
  }
  int64_t ridx = -1;
  if (!jacl_int_val_checked(root, &ridx) || ridx < 0 || (uint64_t)ridx >= n)
    return portable_err("query-ir: root index out of range");
  if (!jaclrt_is_nil(limit)) {
    int64_t lim = -1;
    if (!jacl_int_val_checked(limit, &lim) || lim < 0)
      return portable_err("query-ir: limit must be a non-negative integer or nil");
  }
  JACL_KEEP(keep, 3);
  keep[0] = exprs;
  keep[1] = limit;
  keep[2] = jacl_map_empty();
  keep[2] = jacl_map_set(keep[2], jacl_str_new("exprs", 5), keep[0]);
  keep[2] = jacl_map_set(keep[2], jacl_str_new("root", 4), jaclrt_i32((int32_t)ridx));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("limit", 5), keep[1]);
  JACL_KEEP_RETURN(keep, keep[2]);
}

/* --- Content-addressed & petname resolution strictly via $$resolver (#374, unir#801) --- */
static int jacl_extract_digest32(JaclVal v, uint8_t out[32]) {
  if (jaclrt_is_string(v)) {
    uint32_t sl = jacl_str_len(v);
    if (sl != 64) return 0;
    char hb[65];
    jacl_str_bytes(v, hb, sizeof hb);
    return jacl_hex_to_32(hb, 64, out);
  }
  if (jaclrt_type_index(v) == 0x06 && jacl_vec_count(v) == 32) {
    for (uint32_t i = 0; i < 32; i++) {
      int64_t b = -1;
      if (!jacl_int_val_checked(jacl_vec_get(v, i), &b) || b < 0 || b > 255) return 0;
      out[i] = (uint8_t)b;
    }
    return 1;
  }
  if (jaclrt_type_index(v) == 0x1E && fb_ndims(v) == 1 && fb_esize(fb_code(v)) == 1 &&
      fb_outer(v) == 32) {
    memcpy(out, fb_data(v), 32);
    return 1;
  }
  return 0;
}

static JaclVal jacl_digest32_vec(const uint8_t d[32]) {
  JACL_KEEP(keep, 1);
  keep[0] = jacl_vec_empty();
  for (uint32_t i = 0; i < 32; i++) {
    keep[0] = jacl_vec_push(keep[0], jaclrt_i32((int32_t)d[i]));
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}

static int jacl_get_resolver_cap(JaclVal *out) {
  JaclVal cv = JACL_NIL;
  if (!jacl_ctx_cap_lookup("resolver", 8, &cv)) return 0;
  if (jaclrt_is_nil(cv) || (jaclrt_is_bool(cv) && !jaclrt_as_bool(cv))) return 0;
  *out = cv;
  return 1;
}

/* [resolve-pin "@petname/path"]: interactive helper that resolves an unpinned petname via
 * $$resolver (`Resolve`) and returns the pinned string `"@petname/path#blake3:<64-hex>"`. */
JaclVal jacl_resolve_pin(JaclVal spec) {
  if (jaclrt_is_error(spec)) return spec;
  if (!jaclrt_is_string(spec))
    return portable_err("resolve-pin: expected \"@petname/path\" string");
  JaclVal res_cap = JACL_NIL;
  if (!jacl_get_resolver_cap(&res_cap))
    return portable_err("resolve-pin: $$resolver capability not granted");
  uint32_t sl = jacl_str_len(spec);
  if (sl < 4 || sl >= 256)
    return portable_err("resolve-pin: invalid @petname/path");
  char buf[256];
  jacl_str_bytes(spec, buf, sizeof buf);
  if (buf[0] != '@') return portable_err("resolve-pin: expected leading '@'");
  uint32_t slash = 0;
  for (uint32_t i = 1; i < sl; i++) {
    if (buf[i] == '/') { slash = i; break; }
    if (buf[i] == '#') return portable_err("resolve-pin: spec is already pinned");
  }
  if (slash <= 1 || slash + 1 >= sl)
    return portable_err("resolve-pin: expected \"@petname/path\"");

  JACL_KEEP(keep, 4);
  keep[0] = res_cap;
  keep[1] = jacl_map_empty();
  keep[1] = jacl_map_set(keep[1], jacl_str_new("petname", 7), jacl_str_new(buf + 1, slash - 1));
  keep[1] = jacl_map_set(keep[1], jacl_str_new("path", 4),
                         jacl_str_new(buf + slash + 1, sl - slash - 1));
  keep[2] = jacl_map_empty();
  keep[2] = jacl_map_set(keep[2], jacl_str_new("Resolve", 7), keep[1]);
  keep[3] = jacl_service_call(keep[0], keep[2]);
  if (jaclrt_is_error(keep[3])) JACL_KEEP_RETURN(keep, keep[3]);
  if (jaclrt_type_index(keep[3]) != 0x07 || !jacl_map_has(keep[3], jacl_str_new("Resolved", 8)))
    JACL_KEEP_RETURN(keep, portable_err("resolve-pin: petname not resolved or untrusted"));
  JaclVal rv = jacl_map_get(keep[3], jacl_str_new("Resolved", 8));
  if (jaclrt_type_index(rv) != 0x07 || !jacl_map_has(rv, jacl_str_new("digest", 6)))
    JACL_KEEP_RETURN(keep, portable_err("resolve-pin: malformed Resolved reply"));
  uint8_t digest[32];
  if (!jacl_extract_digest32(jacl_map_get(rv, jacl_str_new("digest", 6)), digest))
    JACL_KEEP_RETURN(keep, portable_err("resolve-pin: invalid digest in Resolved reply"));
  char hex[65];
  jacl_32_to_hex(digest, hex);
  char out[384];
  uint32_t olen = 0;
  memcpy(out + olen, buf, sl); olen += sl;
  memcpy(out + olen, "#blake3:", 8); olen += 8;
  memcpy(out + olen, hex, 64); olen += 64;
  JACL_KEEP_RETURN(keep, jacl_str_new(out, olen));
}

/* [use-pin SPEC]: fetches immutable module source for `#blake3:<64-hex>` or
 * `@petname/path#blake3:<64-hex>` strictly via $$resolver (`Resolve` + `FetchPin`),
 * independently verifying `blake3(bytes) == pin` fail-closed. */
JaclVal jacl_use_pin(JaclVal spec) {
  if (jaclrt_is_error(spec)) return spec;
  if (!jaclrt_is_string(spec))
    return portable_err("use: pin spec must be a string");
  JaclVal res_cap = JACL_NIL;
  if (!jacl_get_resolver_cap(&res_cap))
    return portable_err("use: $$resolver capability not granted");
  uint32_t sl = jacl_str_len(spec);
  if (sl < 72 || sl >= 384)
    return portable_err("use: invalid pin spec");
  char buf[384];
  jacl_str_bytes(spec, buf, sizeof buf);

  int has_pet = 0;
  uint32_t slash = 0, hash_pos = 0;
  if (buf[0] == '#') {
    hash_pos = 0;
  } else if (buf[0] == '@') {
    has_pet = 1;
    for (uint32_t i = 1; i < sl; i++) {
      if (buf[i] == '/' && slash == 0) slash = i;
      if (buf[i] == '#') { hash_pos = i; break; }
    }
    if (hash_pos == 0)
      return portable_err("use: unpinned @petname is forbidden; pin with #blake3:<64-hex>");
    if (slash <= 1 || slash + 1 >= hash_pos)
      return portable_err("use: invalid @petname/path");
  } else {
    return portable_err("use: expected #blake3:<64-hex> or @petname/path#blake3:<64-hex>");
  }
  if (sl - hash_pos != 72 || memcmp(buf + hash_pos, "#blake3:", 8) != 0)
    return portable_err("use: pin must be #blake3:<64-hex>");
  uint8_t expected[32];
  if (!jacl_hex_to_32(buf + hash_pos + 8, 64, expected))
    return portable_err("use: invalid hex digest in #blake3 pin");

  JACL_KEEP(keep, 5);
  keep[0] = res_cap;
  keep[1] = JACL_NIL;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  keep[4] = JACL_NIL;

  /* If `@petname/path#blake3:<hex>`, first verify via Resolve that the petname maps to this pin. */
  if (has_pet) {
    keep[1] = jacl_map_empty();
    keep[1] = jacl_map_set(keep[1], jacl_str_new("petname", 7), jacl_str_new(buf + 1, slash - 1));
    keep[1] = jacl_map_set(keep[1], jacl_str_new("path", 4),
                           jacl_str_new(buf + slash + 1, hash_pos - slash - 1));
    keep[2] = jacl_map_empty();
    keep[2] = jacl_map_set(keep[2], jacl_str_new("Resolve", 7), keep[1]);
    keep[3] = jacl_service_call(keep[0], keep[2]);
    if (jaclrt_is_error(keep[3])) JACL_KEEP_RETURN(keep, keep[3]);
    if (jaclrt_type_index(keep[3]) != 0x07 || !jacl_map_has(keep[3], jacl_str_new("Resolved", 8)))
      JACL_KEEP_RETURN(keep, portable_err("use: petname not resolved or untrusted"));
    JaclVal rv = jacl_map_get(keep[3], jacl_str_new("Resolved", 8));
    uint8_t resolved[32];
    if (jaclrt_type_index(rv) != 0x07 || !jacl_map_has(rv, jacl_str_new("digest", 6)) ||
        !jacl_extract_digest32(jacl_map_get(rv, jacl_str_new("digest", 6)), resolved))
      JACL_KEEP_RETURN(keep, portable_err("use: malformed Resolved reply"));
    if (memcmp(resolved, expected, 32) != 0)
      JACL_KEEP_RETURN(keep, portable_err("use: petname digest does not match pin"));
  }

  /* Fetch immutable bytes via FetchPin. */
  keep[1] = jacl_digest32_vec(expected);
  keep[2] = jacl_map_empty();
  keep[2] = jacl_map_set(keep[2], jacl_str_new("digest", 6), keep[1]);
  keep[3] = jacl_map_empty();
  keep[3] = jacl_map_set(keep[3], jacl_str_new("FetchPin", 8), keep[2]);
  keep[4] = jacl_service_call(keep[0], keep[3]);
  if (jaclrt_is_error(keep[4])) JACL_KEEP_RETURN(keep, keep[4]);
  if (jaclrt_type_index(keep[4]) != 0x07 || !jacl_map_has(keep[4], jacl_str_new("PinBytes", 8)))
    JACL_KEEP_RETURN(keep, portable_err("use: pin not found or corrupt"));

  JaclVal payload = jacl_map_get(keep[4], jacl_str_new("PinBytes", 8));
  uint32_t plen = 0;
  const uint8_t *pdata = 0;
  if (jaclrt_is_string(payload)) {
    plen = jacl_str_len(payload);
    int32_t cap = (int32_t)plen + 1;
    keep[1] = fb_alloc_nd(1, 1, &cap);
    char *s = (char *)fb_data(keep[1]);
    jacl_str_bytes(payload, s, (uint32_t)cap);
    pdata = (const uint8_t *)s;
  } else if (jaclrt_type_index(payload) == 0x1E && fb_ndims(payload) == 1 &&
             fb_esize(fb_code(payload)) == 1) {
    plen = (uint32_t)fb_outer(payload);
    pdata = (const uint8_t *)fb_data(payload);
  } else {
    JACL_KEEP_RETURN(keep, portable_err("use: FetchPin reply PinBytes must be bytes or string"));
  }

  /* Defense-in-depth independent BLAKE3 verification (fail closed on any mismatch). */
  uint8_t actual[32];
  jacl_blake3_256(pdata, plen, actual);
  if (memcmp(actual, expected, 32) != 0)
    JACL_KEEP_RETURN(keep, portable_err("use: digest mismatch (corrupt pin)"));

  JACL_KEEP_RETURN(keep, jacl_str_new((const char *)pdata, plen));
}




/* ============================================================================
 * Sandboxed [run-portable] & verified [use-eval] (#374)
 * ============================================================================ */

/* Serialize a validated value.usc-encodable JACL value to canonical JACL literal source.
 * Returns 1 on success, 0 on overflow or unsupported value. */
static int jacl_lit_append(char *buf, uint32_t cap, uint32_t *pos, const char *s, uint32_t n) {
  if (*pos + n >= cap) return 0;
  if (n > 0) memcpy(buf + *pos, s, n);
  *pos += n;
  buf[*pos] = '\0';
  return 1;
}

static int jacl_val_to_jacl_lit(JaclVal v, char *buf, uint32_t cap, uint32_t *pos, int depth) {
  if (depth > 12 || !jacl_portable_val_ok(v, 0)) return 0;
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x00) return jacl_lit_append(buf, cap, pos, "$nil", 4);
  if (t == 0x01)
    return jaclrt_as_bool(v) ? jacl_lit_append(buf, cap, pos, "$true", 5)
                             : jacl_lit_append(buf, cap, pos, "$false", 6);
  if (t == 0x02 || t == 0x0E || t == 0x0F || t == 0x03 || t == 0x10) {
    JaclVal s = jacl_to_string(v);
    if (jaclrt_is_error(s)) return 0;
    uint32_t sl = jacl_str_len(s);
    if (*pos + sl >= cap) return 0;
    jacl_str_bytes(s, buf + *pos, sl + 1);
    *pos += sl;
    return 1;
  }
  if (t == 0x04 || t == 0x05 || t == 0x14) {
    uint32_t sl = jacl_str_len(v);
    if (!jacl_lit_append(buf, cap, pos, "\"", 1)) return 0;
    char tmp[1024];
    if (sl >= sizeof tmp) return 0;
    jacl_str_bytes(v, tmp, sl + 1);
    for (uint32_t i = 0; i < sl; i++) {
      unsigned char ch = (unsigned char)tmp[i];
      if (ch == '"' || ch == '\\') {
        char esc[2] = {'\\', (char)ch};
        if (!jacl_lit_append(buf, cap, pos, esc, 2)) return 0;
      } else if (ch == '$') {
        if (!jacl_lit_append(buf, cap, pos, "\\x24", 4)) return 0;
      } else if (ch == '\n') {
        if (!jacl_lit_append(buf, cap, pos, "\\n", 2)) return 0;
      } else if (ch == '\r') {
        if (!jacl_lit_append(buf, cap, pos, "\\r", 2)) return 0;
      } else if (ch == '\t') {
        if (!jacl_lit_append(buf, cap, pos, "\\t", 2)) return 0;
      } else {
        if (!jacl_lit_append(buf, cap, pos, (const char *)&ch, 1)) return 0;
      }
    }
    return jacl_lit_append(buf, cap, pos, "\"", 1);
  }
  if (t == 0x06) {
    if (!jacl_lit_append(buf, cap, pos, "[vec", 4)) return 0;
    uint32_t n = jacl_vec_count(v);
    for (uint32_t i = 0; i < n; i++) {
      if (!jacl_lit_append(buf, cap, pos, " ", 1)) return 0;
      if (!jacl_val_to_jacl_lit(jacl_vec_get(v, i), buf, cap, pos, depth + 1)) return 0;
    }
    return jacl_lit_append(buf, cap, pos, "]", 1);
  }
  if (t == 0x07) {
    if (!jacl_lit_append(buf, cap, pos, "[map", 4)) return 0;
    JACL_KEEP(keep, 2);
    keep[0] = v;
    keep[1] = jacl_map_keys_v(keep[0]);
    uint32_t n = jacl_vec_count(keep[1]);
    for (uint32_t i = 0; i < n; i++) {
      JaclVal k = jacl_vec_get(keep[1], i);
      if (!jacl_lit_append(buf, cap, pos, " ", 1) ||
          !jacl_val_to_jacl_lit(k, buf, cap, pos, depth + 1) ||
          !jacl_lit_append(buf, cap, pos, " ", 1) ||
          !jacl_val_to_jacl_lit(jacl_map_get(keep[0], k), buf, cap, pos, depth + 1)) {
        JACL_KEEP_END(keep);
        return 0;
      }
    }
    JACL_KEEP_END(keep);
    return jacl_lit_append(buf, cap, pos, "]", 1);
  }
  return 0;
}

#ifdef JACL_REPL
static long portable_eval_task(long arg) {
  JaclVal cl = (JaclVal)(uint64_t)arg;
  JaclVal src = jacl_closure_upval(cl, 0);
  int64_t f = -1, m = -1;
  (void)repl_parse_budget(jacl_closure_upval(cl, 1), &f);
  (void)repl_parse_budget(jacl_closure_upval(cl, 2), &m);
  return (long)jacl_repl_eval_budget_impl(src, f, m);
}
#endif

/* [run-portable P ARG [FUEL [MEM]]]: verifies a received `[portable]` map fail-closed
 * (re-validates captures + body purity) and evaluates it in a zero-capability budgeted sandbox. */
JaclVal jacl_run_portable(JaclVal p, JaclVal arg, JaclVal fuel, JaclVal mem) {
  if (jaclrt_is_error(p)) return p;
  if (jaclrt_is_error(arg)) return arg;
  if (jaclrt_is_error(fuel)) return fuel;
  if (jaclrt_is_error(mem)) return mem;
  if (jaclrt_type_index(p) != 0x07) {
    static const char m[] = "run-portable: expected a portable map";
    return jacl_error_new(jacl_str_new(m, sizeof m - 1));
  }
  JaclVal tag = jacl_map_get(p, jacl_str_new("__portable", 10));
  if (!jaclrt_is_bool(tag) || !jaclrt_as_bool(tag)) {
    static const char m[] = "run-portable: missing __portable tag";
    return jacl_error_new(jacl_str_new(m, sizeof m - 1));
  }
  JACL_KEEP(keep, 6);
  keep[0] = p;
  keep[1] = arg;
  keep[2] = jacl_map_get(keep[0], jacl_str_new("body", 4));
  keep[3] = jacl_map_get(keep[0], jacl_str_new("captures", 8));
  keep[4] = jacl_map_keys_v(keep[3]);
  keep[5] = JACL_NIL;
  if (!jaclrt_is_string(keep[2]) || jaclrt_type_index(keep[3]) != 0x07) {
    static const char m[] = "run-portable: malformed portable payload";
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
  }
  if (!jacl_portable_val_ok(keep[3], 0) || !jacl_portable_val_ok(keep[1], 0)) {
    static const char m[] = "run-portable: non-portable or secret/tainted value";
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
  }

  /* Build sandboxed JACL program: explicit capture defs + $it + body inside zero-cap $ctx. */
  int32_t scap = 16384;
  keep[5] = fb_alloc_nd(1, 1, &scap);
  char *src = (char *)fb_data(keep[5]);
  uint32_t pos = 0;
  src[0] = '\0';

  /* First verify the body is pure (zero capabilities) using static #caps: pure check. */
  uint32_t blen = jacl_str_len(keep[2]);
  if (blen >= 8192) {
    static const char m[] = "run-portable: body too large";
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
  }
  static char btmp[8192];
  jacl_str_bytes(keep[2], btmp, blen + 1);
  /* Strip outer `{ ... }` braces from pretty-printed AST_BLOCK body if present. */
  const char *bstart = btmp;
  uint32_t bl = blen;
  while (bl > 0 && (*bstart == ' ' || *bstart == '\n' || *bstart == '\t')) { bstart++; bl--; }
  while (bl > 0 && (bstart[bl - 1] == ' ' || bstart[bl - 1] == '\n' || bstart[bl - 1] == '\t')) bl--;
  if (bl >= 2 && bstart[0] == '{' && bstart[bl - 1] == '}') {
    bstart++;
    bl -= 2;
  }

#ifdef JACL_REPL
  {
    /* Enforce `# caps: []` (pure) on received body fail-closed before evaluation. */
    static char check_buf[8400];
    static char caps_out[512];
    static const char hdr[] = "# caps: []\n";
    uint32_t hl = sizeof hdr - 1;
    memcpy(check_buf, hdr, hl);
    memcpy(check_buf + hl, bstart, bl);
    check_buf[hl + bl] = '\0';
    int32_t cr = jacl_analyze_caps_raw(check_buf, hl + bl, caps_out, sizeof caps_out);
    if (cr < 0) {
      JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(caps_out, (uint32_t)strlen(caps_out))));
    }
  }
#endif

#ifdef JACL_REPL
  static const char open_ctx[] =
      "with-ctx {store $nil; mount $nil; vault $nil; pane $nil; resolver $nil; "
      "fs $false; exec $false; clock $false; entropy $false; bin $nil} {\n";
#else
  static const char open_ctx[] =
      "with-ctx {resolver $nil; fs $false; exec $false; clock $false; entropy $false; bin $nil} {\n";
#endif
  if (!jacl_lit_append(src, (uint32_t)scap, &pos, open_ctx, sizeof open_ctx - 1)) {
    static const char m[] = "run-portable: source buffer overflow";
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
  }

  uint32_t nk = jacl_vec_count(keep[4]);
  for (uint32_t i = 0; i < nk; i++) {
    JaclVal k = jacl_vec_get(keep[4], i);
    if (!jaclrt_is_string(k)) continue;
    uint32_t kl = jacl_str_len(k);
    if (kl == 0 || kl >= 64) continue;
    char kn[64];
    jacl_str_bytes(k, kn, kl + 1);
    if (!jacl_lit_append(src, (uint32_t)scap, &pos, "  def ", 6) ||
        !jacl_lit_append(src, (uint32_t)scap, &pos, kn, kl) ||
        !jacl_lit_append(src, (uint32_t)scap, &pos, " ", 1) ||
        !jacl_val_to_jacl_lit(jacl_map_get(keep[3], k), src, (uint32_t)scap, &pos, 0) ||
        !jacl_lit_append(src, (uint32_t)scap, &pos, "\n", 1)) {
      static const char m[] = "run-portable: failed to serialize capture";
      JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
    }
  }
  if (!jacl_lit_append(src, (uint32_t)scap, &pos, "  def it ", 9) ||
      !jacl_val_to_jacl_lit(keep[1], src, (uint32_t)scap, &pos, 0) ||
      !jacl_lit_append(src, (uint32_t)scap, &pos, "\n  ", 3) ||
      !jacl_lit_append(src, (uint32_t)scap, &pos, bstart, bl) ||
      !jacl_lit_append(src, (uint32_t)scap, &pos, "\n}\n", 3)) {
    static const char m[] = "run-portable: failed to serialize body";
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(m, sizeof m - 1)));
  }

  keep[5] = jacl_str_new(src, pos);
#ifdef JACL_REPL
  int64_t f = 1000000, m = 4194304;
  if (!jaclrt_is_nil(fuel)) {
    if (!repl_parse_budget(fuel, &f)) {
      static const char em[] = "run-portable: FUEL must be an integer";
      JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(em, sizeof em - 1)));
    }
  }
  if (!jaclrt_is_nil(mem)) {
    if (!repl_parse_budget(mem, &m)) {
      static const char em[] = "run-portable: MEM must be an integer";
      JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(em, sizeof em - 1)));
    }
  }
  keep[4] = jacl_closure_new((JaclVal)(uint64_t)(uintptr_t)portable_eval_task, 3);
  jacl_closure_set(keep[4], 0, keep[5]);
  jacl_closure_set(keep[4], 1, jacl_int_result(f));
  jacl_closure_set(keep[4], 2, jacl_int_result(m));
  keep[5] = jacl_spawn(keep[4]);
  JACL_KEEP_RETURN(keep, jacl_await(keep[5]));
#else
  (void)fuel; (void)mem;
  JACL_KEEP_RETURN(keep, jacl_interpret1(keep[5]));
#endif
}

/* [use-eval SPEC SYMS]: runtime backing for `use #blake3:... {sym}` and
 * `use @petname/path#blake3:... {sym}` (#374): fetches + verifies bytes via $$resolver
 * and evaluates the verified module source in the live REPL / interpreter. */
JaclVal jacl_use_eval(JaclVal spec, JaclVal syms) {
  (void)syms;
  JACL_KEEP(keep, 1);
  keep[0] = jacl_use_pin(spec);
  if (jaclrt_is_error(keep[0])) JACL_KEEP_RETURN(keep, keep[0]);
#ifdef JACL_REPL
  JACL_KEEP_RETURN(keep, jacl_repl_eval_budget_impl(keep[0], -1, -1));
#else
  JACL_KEEP_RETURN(keep, keep[0]);
#endif
}

/* [isolated {expr} [fuel [mem]]] (#375): evaluates a risky or [Ptr T] expression in a one-shot
 * budgeted child vat (on Unir) or an isolated budgeted child task (standalone REPL), returning
 * its value.usc result or a catchable error without risking the parent session's live state. */
JaclVal jacl_isolated_eval(JaclVal src, JaclVal fuel, JaclVal mem) {
  if (jaclrt_is_error(src)) return src;
  if (jaclrt_is_error(fuel)) return fuel;
  if (jaclrt_is_error(mem)) return mem;
  if (!jaclrt_is_string(src)) return portable_err("isolated: expression must be a block or string");

  int64_t f = -1, m = -1;
#ifdef JACL_REPL
  if (!jaclrt_is_nil(fuel) && !repl_parse_budget(fuel, &f))
    return portable_err("isolated: FUEL must be an integer");
  if (!jaclrt_is_nil(mem) && !repl_parse_budget(mem, &m))
    return portable_err("isolated: MEM must be an integer");
#else
  if (!jaclrt_is_nil(fuel) && !jacl_int_val_checked(fuel, &f))
    return portable_err("isolated: FUEL must be an integer");
  if (!jaclrt_is_nil(mem) && !jacl_int_val_checked(mem, &m))
    return portable_err("isolated: MEM must be an integer");
#endif

  /* Strip outer `{ ... }` braces produced by ast_pretty_print on AST_BLOCK. */
  uint32_t slen = jacl_str_len(src);
  if (slen >= 8192) return portable_err("isolated: expression too large");
  static char ibuf[8192];
  jacl_str_bytes(src, ibuf, slen + 1);
  const char *s = ibuf;
  uint32_t sl = slen;
  while (sl > 0 && (*s == ' ' || *s == '\n' || *s == '\t')) { s++; sl--; }
  while (sl > 0 && (s[sl - 1] == ' ' || s[sl - 1] == '\n' || s[sl - 1] == '\t')) sl--;
  if (sl >= 2 && s[0] == '{' && s[sl - 1] == '}') {
    s++;
    sl -= 2;
  }

  JACL_KEEP(keep, 3);
  keep[0] = jacl_str_new(s, sl);
  keep[1] = JACL_NIL;
  keep[2] = JACL_NIL;

#ifdef JACL_UNIR
  {
    JaclVal ures = JACL_NIL;
    if (jacl_unir_isolated_eval(keep[0], f, m, &ures)) {
      JACL_KEEP_RETURN(keep, ures);
    }
  }
#endif

#ifdef JACL_REPL
  keep[1] = jacl_closure_new((JaclVal)(uint64_t)(uintptr_t)portable_eval_task, 3);
  jacl_closure_set(keep[1], 0, keep[0]);
  jacl_closure_set(keep[1], 1, jacl_int_result(f));
  jacl_closure_set(keep[1], 2, jacl_int_result(m));
  keep[2] = jacl_spawn(keep[1]);
  JACL_KEEP_RETURN(keep, jacl_await(keep[2]));
#else
  JACL_KEEP_RETURN(keep, jacl_interpret1(keep[0]));
#endif
}

