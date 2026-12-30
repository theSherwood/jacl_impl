/* decimal.c — First-class exact fixed-point Decimal64(S) and Decimal128(S) (#387).
 *
 * Mirrors Unir Alphabet 4 (`unir-schema` `Type::Decimal64(S)` / `Type::Decimal128(S)`,
 * `theSherwood/unir#799`):
 *   - Decimal64:  signed 64-bit unscaled integer, scale 0..18, 8-byte little-endian on wire.
 *   - Decimal128: signed 128-bit unscaled integer (`lo: u64, hi: i64`), scale 0..38, 16-byte LE.
 *
 * Stored as a flat 24-byte JOBJ_BLOB tagged `JACL_TAG_DECIMAL` (`0x18`), with zero GC child
 * slots. All 128-bit arithmetic uses pure 64-bit helpers so freestanding TEMEN guest binaries
 * never emit calls to libgcc `__multi3` / `__divti3`. */

#define JACL_DEC64_MAX_SCALE  18u
#define JACL_DEC128_MAX_SCALE 38u

typedef struct {
  uint64_t lo;
  int64_t  hi;
  uint8_t  scale;
  uint8_t  width;   /* 64 or 128 */
  uint8_t  pad[6];
} JaclDecObj;

typedef struct {
  uint64_t lo;
  uint64_t hi;
} JDecU128;

static inline JaclDecObj *dec_obj(JaclVal v) {
  return (JaclDecObj *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(v));
}

static inline int dec_is_neg(uint64_t lo, int64_t hi) { (void)lo; return hi < 0; }

static inline JDecU128 dec_mag(uint64_t lo, int64_t hi, int *neg_out) {
  if (hi < 0) {
    *neg_out = 1;
    uint64_t nlo = ~lo + 1u;
    uint64_t nhi = ~(uint64_t)hi + (nlo == 0 ? 1u : 0u);
    return (JDecU128){nlo, nhi};
  }
  *neg_out = 0;
  return (JDecU128){lo, (uint64_t)hi};
}

/* Convert sign + magnitude into signed two's-complement (lo, hi); returns 0 on i128 overflow. */
static inline int dec_from_mag(int neg, JDecU128 m, uint64_t *lo_out, int64_t *hi_out) {
  if (m.lo == 0 && m.hi == 0) { *lo_out = 0; *hi_out = 0; return 1; }
  if (!neg) {
    if (m.hi > 0x7FFFFFFFFFFFFFFFULL) return 0;
    *lo_out = m.lo;
    *hi_out = (int64_t)m.hi;
    return 1;
  }
  if (m.hi > 0x8000000000000000ULL || (m.hi == 0x8000000000000000ULL && m.lo != 0)) return 0;
  uint64_t nlo = ~m.lo + 1u;
  uint64_t nhi = ~m.hi + (nlo == 0 ? 1u : 0u);
  *lo_out = nlo;
  *hi_out = (int64_t)nhi;
  return 1;
}

static inline int dec_fits_i64(uint64_t lo, int64_t hi) {
  return (hi == 0 && (int64_t)lo >= 0) || (hi == -1 && (int64_t)lo < 0);
}

static inline int u128_cmp(JDecU128 a, JDecU128 b) {
  if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}

static inline JDecU128 u128_add(JDecU128 a, JDecU128 b, int *ovf) {
  uint64_t lo = a.lo + b.lo;
  uint64_t c = (lo < a.lo) ? 1u : 0u;
  uint64_t hi = a.hi + b.hi + c;
  if (hi < a.hi || (c && hi == a.hi)) *ovf = 1;
  return (JDecU128){lo, hi};
}

static inline JDecU128 u128_sub(JDecU128 a, JDecU128 b) {
  uint64_t lo = a.lo - b.lo;
  uint64_t borrow = (a.lo < b.lo) ? 1u : 0u;
  uint64_t hi = a.hi - b.hi - borrow;
  return (JDecU128){lo, hi};
}

/* Exact 64x64 -> 128 unsigned multiply without __uint128_t. */
static JDecU128 u64_mul_wide(uint64_t a, uint64_t b) {
  uint64_t a0 = a & 0xFFFFFFFFULL, a1 = a >> 32;
  uint64_t b0 = b & 0xFFFFFFFFULL, b1 = b >> 32;
  uint64_t p00 = a0 * b0;
  uint64_t p01 = a0 * b1;
  uint64_t p10 = a1 * b0;
  uint64_t p11 = a1 * b1;
  uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
  uint64_t lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
  uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
  return (JDecU128){lo, hi};
}

static JDecU128 u128_mul_u64(JDecU128 a, uint64_t m, int *ovf) {
  JDecU128 lo_p = u64_mul_wide(a.lo, m);
  JDecU128 hi_p = u64_mul_wide(a.hi, m);
  if (hi_p.hi != 0) *ovf = 1;
  uint64_t hi = lo_p.hi + hi_p.lo;
  if (hi < lo_p.hi) *ovf = 1;
  return (JDecU128){lo_p.lo, hi};
}

static JDecU128 u128_mul(JDecU128 a, JDecU128 b, int *ovf) {
  if (a.hi != 0 && b.hi != 0) { *ovf = 1; return (JDecU128){0, 0}; }
  JDecU128 p00 = u64_mul_wide(a.lo, b.lo);
  JDecU128 p01 = u64_mul_wide(a.lo, b.hi);
  JDecU128 p10 = u64_mul_wide(a.hi, b.lo);
  if (p01.hi != 0 || p10.hi != 0) *ovf = 1;
  uint64_t hi = p00.hi + p01.lo;
  if (hi < p00.hi) *ovf = 1;
  uint64_t hi2 = hi + p10.lo;
  if (hi2 < hi) *ovf = 1;
  return (JDecU128){p00.lo, hi2};
}

static JDecU128 u128_divmod(JDecU128 a, JDecU128 b, JDecU128 *rem_out) {
  JDecU128 q = {0, 0}, r = {0, 0};
  for (int i = 127; i >= 0; i--) {
    r.hi = (r.hi << 1) | (r.lo >> 63);
    r.lo = (r.lo << 1);
    uint64_t bit = (i >= 64) ? ((a.hi >> (i - 64)) & 1u) : ((a.lo >> i) & 1u);
    r.lo |= bit;
    if (u128_cmp(r, b) >= 0) {
      r = u128_sub(r, b);
      if (i >= 64) q.hi |= (1ULL << (i - 64));
      else q.lo |= (1ULL << i);
    }
  }
  if (rem_out) *rem_out = r;
  return q;
}

static JDecU128 u128_divmod_u64(JDecU128 a, uint64_t d, uint64_t *rem_out) {
  JDecU128 rem;
  JDecU128 q = u128_divmod(a, (JDecU128){d, 0}, &rem);
  if (rem_out) *rem_out = rem.lo;
  return q;
}

/* Multiply `m` by 10^k; returns 0 on u128 overflow. */
static int u128_scale_up(JDecU128 *m, uint32_t k) {
  static const uint64_t p10[19] = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
    100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL, 1000000000000ULL,
    10000000000000ULL, 100000000000000ULL, 1000000000000000ULL, 10000000000000000ULL,
    100000000000000000ULL, 1000000000000000000ULL
  };
  if (m->lo == 0 && m->hi == 0) return 1;
  while (k > 0) {
    uint32_t step = k > 18u ? 18u : k;
    int ovf = 0;
    *m = u128_mul_u64(*m, p10[step], &ovf);
    if (ovf) return 0;
    k -= step;
  }
  return 1;
}

static JaclVal dec_err(const char *msg) {
  uint32_t n = 0;
  while (msg[n]) n++;
  return jaclrt_set_error(jacl_str_new(msg, n));
}

static JaclVal jacl_dec_alloc(uint64_t lo, int64_t hi, uint8_t scale, uint8_t width) {
  if (width == 64) {
    if (scale > JACL_DEC64_MAX_SCALE) return dec_err("decimal64: scale exceeds 18");
    if (!dec_fits_i64(lo, hi)) return dec_err("decimal64: overflow");
  } else {
    if (scale > JACL_DEC128_MAX_SCALE) return dec_err("decimal128: scale exceeds 38");
  }
  JaclObj *o = jacl_alloc(JOBJ_BLOB, (uint32_t)sizeof(JaclDecObj));
  JaclDecObj *d = (JaclDecObj *)jacl_obj_payload(o);
  d->lo = lo;
  d->hi = hi;
  d->scale = scale;
  d->width = width;
  memset(d->pad, 0, sizeof d->pad);
  return jaclrt_from_ptr(JACL_TAG_DECIMAL, o);
}

static int dec_extract(JaclVal v, uint64_t *lo, int64_t *hi, uint8_t *scale, uint8_t *width) {
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x18) {
    JaclDecObj *d = dec_obj(v);
    *lo = d->lo; *hi = d->hi; *scale = d->scale; *width = d->width;
    return 1;
  }
  if (t == 0x02) {
    int64_t x = (int64_t)jaclrt_as_i32(v);
    *lo = (uint64_t)x; *hi = x < 0 ? -1 : 0; *scale = 0; *width = 64;
    return 1;
  }
  if (t == 0x0E) {
    int64_t x = jacl_wide_bits(v);
    *lo = (uint64_t)x; *hi = x < 0 ? -1 : 0; *scale = 0; *width = 64;
    return 1;
  }
  return 0;
}

static JaclVal dec_parse_str(const char *s, uint32_t n, int req_scale, uint8_t req_width) {
  uint32_t i = 0;
  while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
  while (n > i && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
  if (i >= n) return dec_err("decimal: empty string");
  int neg = 0;
  if (s[i] == '-') { neg = 1; i++; }
  else if (s[i] == '+') { i++; }
  if (i >= n) return dec_err("decimal: missing digits");

  JDecU128 mag = {0, 0};
  int seen_dot = 0, seen_digit = 0;
  uint32_t frac = 0;
  uint32_t max_scale = (req_width == 64) ? JACL_DEC64_MAX_SCALE : JACL_DEC128_MAX_SCALE;
  for (; i < n; i++) {
    char c = s[i];
    if (c == '.') {
      if (seen_dot) return dec_err("decimal: multiple decimal points");
      seen_dot = 1;
      continue;
    }
    if (c < '0' || c > '9') return dec_err("decimal: invalid character");
    seen_digit = 1;
    uint32_t dig = (uint32_t)(c - '0');
    if (seen_dot) {
      if (req_scale >= 0 && frac >= (uint32_t)req_scale) {
        if (dig != 0) return dec_err("decimal: scale truncation");
        continue;
      }
      frac++;
      if (frac > max_scale) return dec_err("decimal: scale out of range");
    }
    int ovf = 0;
    mag = u128_mul_u64(mag, 10u, &ovf);
    if (!ovf) mag = u128_add(mag, (JDecU128){dig, 0}, &ovf);
    if (ovf) return dec_err("decimal: overflow");
  }
  if (!seen_digit) return dec_err("decimal: missing digits");

  uint32_t scale = (req_scale >= 0) ? (uint32_t)req_scale : frac;
  if (scale > max_scale) return dec_err("decimal: scale out of range");
  if (scale > frac) {
    if (!u128_scale_up(&mag, scale - frac)) return dec_err("decimal: overflow");
  }
  uint64_t lo = 0;
  int64_t hi = 0;
  if (!dec_from_mag(neg, mag, &lo, &hi)) return dec_err("decimal: overflow");

  uint8_t width = req_width;
  if (width == 0) {
    width = (scale <= JACL_DEC64_MAX_SCALE && dec_fits_i64(lo, hi)) ? 64u : 128u;
  }
  return jacl_dec_alloc(lo, hi, (uint8_t)scale, width);
}

/* [decimal val [scale]] — parses string/int/decimal, auto-selecting Decimal64 or Decimal128. */
static JaclVal dec_construct(JaclVal v, JaclVal scale_v, uint8_t req_width) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(scale_v)) return scale_v;
  int req_scale = -1;
  if (!jaclrt_is_nil(scale_v)) {
    if (!jacl_is_anyint(scale_v) || jacl_is_bigint(scale_v))
      return dec_err("decimal: scale must be an integer");
    int64_t sv = jacl_int_val(scale_v);
    int maxs = (req_width == 64) ? (int)JACL_DEC64_MAX_SCALE : (int)JACL_DEC128_MAX_SCALE;
    if (sv < 0 || sv > maxs) return dec_err("decimal: scale out of range");
    req_scale = (int)sv;
  }
  uint64_t fl = jaclrt_data_flags(v) | jaclrt_data_flags(scale_v);

  if (jaclrt_is_string(v)) {
    uint32_t slen = jacl_str_len(v);
    if (slen > 120) return dec_err("decimal: string too long");
    char buf[128];
    jacl_str_bytes(v, buf, sizeof buf);
    return dec_parse_str(buf, slen, req_scale, req_width) | fl;
  }
  /* Raw Unir Alphabet 4 wire buffer: [Buf 8 u8] for Decimal64 or [Buf 16 u8] for Decimal128. */
  if (jaclrt_type_index(v) == 0x1E && fb_ndims(v) == 1 && fb_code(v) <= 1) {
    uint32_t blen = (uint32_t)fb_outer(v);
    const uint8_t *b = (const uint8_t *)fb_data(v);
    int sc = req_scale >= 0 ? req_scale : 0;
    if (blen == 8 && (req_width == 0 || req_width == 64)) {
      uint64_t lo = 0;
      for (int k = 0; k < 8; k++) lo |= (uint64_t)b[k] << (8 * k);
      int64_t hi = ((int64_t)lo < 0) ? -1 : 0;
      return jacl_dec_alloc(lo, hi, (uint8_t)sc, 64) | fl;
    }
    if (blen == 16 && (req_width == 0 || req_width == 128)) {
      uint64_t lo = 0, hi_u = 0;
      for (int k = 0; k < 8; k++) lo |= (uint64_t)b[k] << (8 * k);
      for (int k = 0; k < 8; k++) hi_u |= (uint64_t)b[8 + k] << (8 * k);
      return jacl_dec_alloc(lo, (int64_t)hi_u, (uint8_t)sc, 128) | fl;
    }
    return dec_err("decimal: buffer must be 8 bytes (Decimal64) or 16 bytes (Decimal128)");
  }
  /* Unscaled integer + explicit scale (or scale 0 if omitted). */
  if (jacl_is_anyint(v) && !jacl_is_bigint(v)) {
    int64_t raw = jacl_int_val(v);
    uint8_t sc = (uint8_t)(req_scale >= 0 ? req_scale : 0);
    uint8_t w = req_width ? req_width : 64u;
    return jacl_dec_alloc((uint64_t)raw, raw < 0 ? -1 : 0, sc, w) | fl;
  }
  /* Rescale / widen an existing Decimal value. */
  if (jaclrt_type_index(v) == 0x18) {
    JaclDecObj *d = dec_obj(v);
    uint8_t w = req_width ? req_width : d->width;
    uint8_t sc = (uint8_t)(req_scale >= 0 ? req_scale : d->scale);
    int neg = 0;
    JDecU128 m = dec_mag(d->lo, d->hi, &neg);
    if (sc > d->scale) {
      if (!u128_scale_up(&m, sc - d->scale)) return dec_err("decimal: overflow");
    } else if (sc < d->scale) {
      for (uint32_t k = 0; k < (uint32_t)(d->scale - sc); k++) {
        uint64_t rem = 0;
        m = u128_divmod_u64(m, 10u, &rem);
        if (rem != 0) return dec_err("decimal: scale truncation");
      }
    }
    uint64_t lo = 0; int64_t hi = 0;
    if (!dec_from_mag(neg, m, &lo, &hi)) return dec_err("decimal: overflow");
    return jacl_dec_alloc(lo, hi, sc, w) | fl;
  }
  return dec_err("decimal: expected string, integer, buffer, or decimal");
}

JaclVal jacl_decimal1(JaclVal v) { return dec_construct(v, JACL_NIL, 0); }
JaclVal jacl_decimal(JaclVal v, JaclVal scale_v) { return dec_construct(v, scale_v, 0); }
JaclVal jacl_decimal64_1(JaclVal v) { return dec_construct(v, JACL_NIL, 64); }
JaclVal jacl_decimal64(JaclVal v, JaclVal scale_v) { return dec_construct(v, scale_v, 64); }
JaclVal jacl_decimal128_1(JaclVal v) { return dec_construct(v, JACL_NIL, 128); }
JaclVal jacl_decimal128(JaclVal v, JaclVal scale_v) { return dec_construct(v, scale_v, 128); }

JaclVal jacl_is_decimal(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  return jaclrt_bool(jaclrt_type_index(v) == 0x18) | jaclrt_data_flags(v);
}

JaclVal jacl_dec_scale(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(v) != 0x18) return dec_err("dec-scale: expected decimal");
  return jaclrt_i32((int32_t)dec_obj(v)->scale) | jaclrt_data_flags(v);
}

JaclVal jacl_dec_width(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(v) != 0x18) return dec_err("dec-width: expected decimal");
  return jaclrt_i32((int32_t)dec_obj(v)->width) | jaclrt_data_flags(v);
}

JaclVal jacl_dec_typeof(JaclVal v) {
  return dec_obj(v)->width == 128 ? jacl_str_new("decimal128", 10) : jacl_str_new("decimal64", 9);
}

void jacl_dec_raw_parts(JaclVal v, uint64_t *lo, int64_t *hi, uint8_t *scale, uint8_t *width) {
  JaclDecObj *d = dec_obj(v);
  if (lo) *lo = d->lo;
  if (hi) *hi = d->hi;
  if (scale) *scale = d->scale;
  if (width) *width = d->width;
}

/* Format exact unscaled i128 integer into decimal ASCII (for bigint fallback). */
static uint32_t dec_format_unscaled(uint64_t lo, int64_t hi, char *out, uint32_t cap) {
  int neg = 0;
  JDecU128 m = dec_mag(lo, hi, &neg);
  char digits[48];
  uint32_t nd = 0;
  if (m.lo == 0 && m.hi == 0) {
    digits[nd++] = '0';
  } else {
    while (m.lo != 0 || m.hi != 0) {
      uint64_t rem = 0;
      m = u128_divmod_u64(m, 10u, &rem);
      digits[nd++] = (char)('0' + rem);
    }
  }
  uint32_t pos = 0;
  if (neg && pos + 1 < cap) out[pos++] = '-';
  while (nd > 0 && pos + 1 < cap) out[pos++] = digits[--nd];
  if (pos < cap) out[pos] = 0;
  return pos;
}

JaclVal jacl_dec_unscaled(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(v) != 0x18) return dec_err("dec-unscaled: expected decimal");
  JaclDecObj *d = dec_obj(v);
  uint64_t fl = jaclrt_data_flags(v);
  if (dec_fits_i64(d->lo, d->hi)) return jacl_int_result((int64_t)d->lo) | fl;
  char buf[48];
  uint32_t n = dec_format_unscaled(d->lo, d->hi, buf, sizeof buf);
  return jacl_big_from_decimal(jacl_str_new(buf, n)) | fl;
}

/* Canonical Unir Alphabet 4 little-endian wire bytes: [Buf 8 u8] (Decimal64) or [Buf 16 u8] (Decimal128). */
JaclVal jacl_dec_bytes(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(v) != 0x18) return dec_err("dec-bytes: expected decimal");
  JaclDecObj *d = dec_obj(v);
  uint64_t lo = d->lo;
  uint64_t hi = (uint64_t)d->hi;
  int32_t len = (d->width == 128) ? 16 : 8;
  uint64_t fl = jaclrt_data_flags(v);
  JaclVal buf = fb_alloc_nd(1, 1, &len);
  uint8_t *p = (uint8_t *)fb_data(buf);
  for (int k = 0; k < 8; k++) p[k] = (uint8_t)((lo >> (8 * k)) & 0xFFu);
  if (len == 16) {
    for (int k = 0; k < 8; k++) p[8 + k] = (uint8_t)((hi >> (8 * k)) & 0xFFu);
  }
  return buf | fl;
}

uint32_t jacl_dec_format(JaclVal v, char *out, uint32_t cap) {
  JaclDecObj *d = dec_obj(v);
  int neg = 0;
  JDecU128 m = dec_mag(d->lo, d->hi, &neg);
  uint32_t sc = d->scale;
  char digits[48];
  uint32_t nd = 0;
  if (m.lo == 0 && m.hi == 0) {
    digits[nd++] = '0';
  } else {
    while (m.lo != 0 || m.hi != 0) {
      uint64_t rem = 0;
      m = u128_divmod_u64(m, 10u, &rem);
      digits[nd++] = (char)('0' + rem);
    }
  }
  uint32_t pos = 0;
  if (neg && pos + 1 < cap) out[pos++] = '-';
  if (sc == 0) {
    while (nd > 0 && pos + 1 < cap) out[pos++] = digits[--nd];
  } else if (nd <= sc) {
    if (pos + 2 < cap) { out[pos++] = '0'; out[pos++] = '.'; }
    for (uint32_t z = 0; z < sc - nd && pos + 1 < cap; z++) out[pos++] = '0';
    while (nd > 0 && pos + 1 < cap) out[pos++] = digits[--nd];
  } else {
    uint32_t int_d = nd - sc;
    for (uint32_t k = 0; k < int_d && pos + 1 < cap; k++) out[pos++] = digits[nd - 1 - k];
    if (pos + 1 < cap) out[pos++] = '.';
    for (uint32_t k = int_d; k < nd && pos + 1 < cap; k++) out[pos++] = digits[nd - 1 - k];
  }
  if (pos < cap) out[pos] = 0;
  return pos;
}

/* Exact cross-scale comparison returning -1, 0, or +1 (never overflows). */
int jacl_dec_cmp_raw(JaclVal a, JaclVal b) {
  uint64_t alo = 0, blo = 0;
  int64_t ahi = 0, bhi = 0;
  uint8_t asc = 0, bsc = 0, aw = 64, bw = 64;
  if (!dec_extract(a, &alo, &ahi, &asc, &aw) || !dec_extract(b, &blo, &bhi, &bsc, &bw)) return 0;
  int aneg = 0, bneg = 0;
  JDecU128 am = dec_mag(alo, ahi, &aneg);
  JDecU128 bm = dec_mag(blo, bhi, &bneg);
  int az = (am.lo == 0 && am.hi == 0);
  int bz = (bm.lo == 0 && bm.hi == 0);
  if (az && bz) return 0;
  if (az) return bneg ? 1 : -1;
  if (bz) return aneg ? -1 : 1;
  if (aneg != bneg) return aneg ? -1 : 1;
  /* Same non-zero sign: strip trailing zeros from both scales first to minimize scale-up diff. */
  while (asc > 0) {
    uint64_t r = 0;
    JDecU128 q = u128_divmod_u64(am, 10u, &r);
    if (r != 0) break;
    am = q; asc--;
  }
  while (bsc > 0) {
    uint64_t r = 0;
    JDecU128 q = u128_divmod_u64(bm, 10u, &r);
    if (r != 0) break;
    bm = q; bsc--;
  }
  int cmp = 0;
  if (asc < bsc) {
    if (!u128_scale_up(&am, (uint32_t)(bsc - asc))) cmp = 1; /* |a| overflows u128 > |b| */
    else cmp = u128_cmp(am, bm);
  } else if (bsc < asc) {
    if (!u128_scale_up(&bm, (uint32_t)(asc - bsc))) cmp = -1; /* |b| overflows u128 > |a| */
    else cmp = u128_cmp(am, bm);
  } else {
    cmp = u128_cmp(am, bm);
  }
  return aneg ? -cmp : cmp;
}

uint32_t jacl_dec_hash(JaclVal v) {
  JaclDecObj *d = dec_obj(v);
  int neg = 0;
  JDecU128 m = dec_mag(d->lo, d->hi, &neg);
  uint32_t sc = d->scale;
  if (m.lo == 0 && m.hi == 0) { neg = 0; sc = 0; }
  else {
    while (sc > 0) {
      uint64_t r = 0;
      JDecU128 q = u128_divmod_u64(m, 10u, &r);
      if (r != 0) break;
      m = q; sc--;
    }
  }
  uint64_t h = 0x9E3779B97F4A7C15ULL ^ m.lo;
  h ^= m.hi * 0xBF58476D1CE4E5B9ULL;
  h ^= ((uint64_t)sc << 8) | (uint64_t)(neg & 1);
  h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
  return (uint32_t)h;
}

JaclVal jacl_dec_cmp(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (jacl_is_anyfloat(a) || jacl_is_anyfloat(b)) return dec_err("decimal: cannot mix float and decimal");
  uint64_t alo, blo; int64_t ahi, bhi; uint8_t asc, bsc, aw, bw;
  if (!dec_extract(a, &alo, &ahi, &asc, &aw) || !dec_extract(b, &blo, &bhi, &bsc, &bw))
    return dec_err("dec-cmp: expected decimal or integer");
  return jaclrt_i32((int32_t)jacl_dec_cmp_raw(a, b)) | (jaclrt_data_flags(a) | jaclrt_data_flags(b));
}

static JaclVal dec_addsub(JaclVal a, JaclVal b, int is_sub) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (jacl_is_anyfloat(a) || jacl_is_anyfloat(b)) return dec_err("decimal: cannot mix float and decimal");
  uint64_t alo = 0, blo = 0;
  int64_t ahi = 0, bhi = 0;
  uint8_t asc = 0, bsc = 0, aw = 64, bw = 64;
  if (!dec_extract(a, &alo, &ahi, &asc, &aw) || !dec_extract(b, &blo, &bhi, &bsc, &bw))
    return dec_err(is_sub ? "dec-sub: expected decimal or integer" : "dec-add: expected decimal or integer");

  int aneg = 0, bneg = 0;
  JDecU128 am = dec_mag(alo, ahi, &aneg);
  JDecU128 bm = dec_mag(blo, bhi, &bneg);
  if (is_sub && !(bm.lo == 0 && bm.hi == 0)) bneg = !bneg;

  uint8_t sc = asc > bsc ? asc : bsc;
  uint8_t w = (aw == 128 || bw == 128) ? 128u : 64u;
  if (asc < sc && !u128_scale_up(&am, (uint32_t)(sc - asc))) return dec_err("decimal: overflow");
  if (bsc < sc && !u128_scale_up(&bm, (uint32_t)(sc - bsc))) return dec_err("decimal: overflow");

  int rneg = 0;
  JDecU128 rm = {0, 0};
  if (aneg == bneg) {
    int ovf = 0;
    rm = u128_add(am, bm, &ovf);
    if (ovf) return dec_err("decimal: overflow");
    rneg = aneg;
  } else {
    int c = u128_cmp(am, bm);
    if (c == 0) { rm = (JDecU128){0, 0}; rneg = 0; }
    else if (c > 0) { rm = u128_sub(am, bm); rneg = aneg; }
    else { rm = u128_sub(bm, am); rneg = bneg; }
  }
  uint64_t rlo = 0; int64_t rhi = 0;
  if (!dec_from_mag(rneg, rm, &rlo, &rhi)) return dec_err("decimal: overflow");
  return jacl_dec_alloc(rlo, rhi, sc, w) | (jaclrt_data_flags(a) | jaclrt_data_flags(b));
}

JaclVal jacl_dec_add(JaclVal a, JaclVal b) { return dec_addsub(a, b, 0); }
JaclVal jacl_dec_sub(JaclVal a, JaclVal b) { return dec_addsub(a, b, 1); }

JaclVal jacl_dec_mul(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (jacl_is_anyfloat(a) || jacl_is_anyfloat(b)) return dec_err("decimal: cannot mix float and decimal");
  uint64_t alo = 0, blo = 0;
  int64_t ahi = 0, bhi = 0;
  uint8_t asc = 0, bsc = 0, aw = 64, bw = 64;
  if (!dec_extract(a, &alo, &ahi, &asc, &aw) || !dec_extract(b, &blo, &bhi, &bsc, &bw))
    return dec_err("dec-mul: expected decimal or integer");

  uint8_t w = (aw == 128 || bw == 128) ? 128u : 64u;
  uint32_t max_sc = (w == 64) ? JACL_DEC64_MAX_SCALE : JACL_DEC128_MAX_SCALE;
  uint32_t sc = (uint32_t)asc + (uint32_t)bsc;
  if (sc > max_sc) return dec_err("decimal: multiply scale exceeds maximum");

  int aneg = 0, bneg = 0;
  JDecU128 am = dec_mag(alo, ahi, &aneg);
  JDecU128 bm = dec_mag(blo, bhi, &bneg);
  int ovf = 0;
  JDecU128 rm = u128_mul(am, bm, &ovf);
  if (ovf) return dec_err("decimal: overflow");
  uint64_t rlo = 0; int64_t rhi = 0;
  if (!dec_from_mag(aneg ^ bneg, rm, &rlo, &rhi)) return dec_err("decimal: overflow");
  return jacl_dec_alloc(rlo, rhi, (uint8_t)sc, w) | (jaclrt_data_flags(a) | jaclrt_data_flags(b));
}

/* [dec-div a b [out_scale]] — deterministic half-to-even fixed-point division. */
JaclVal jacl_dec_div(JaclVal a, JaclVal b, JaclVal scale_v) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (jaclrt_is_error(scale_v)) return scale_v;
  if (jacl_is_anyfloat(a) || jacl_is_anyfloat(b)) return dec_err("decimal: cannot mix float and decimal");
  uint64_t alo = 0, blo = 0;
  int64_t ahi = 0, bhi = 0;
  uint8_t asc = 0, bsc = 0, aw = 64, bw = 64;
  if (!dec_extract(a, &alo, &ahi, &asc, &aw) || !dec_extract(b, &blo, &bhi, &bsc, &bw))
    return dec_err("dec-div: expected decimal or integer");

  int aneg = 0, bneg = 0;
  JDecU128 am = dec_mag(alo, ahi, &aneg);
  JDecU128 bm = dec_mag(blo, bhi, &bneg);
  if (bm.lo == 0 && bm.hi == 0) return dec_err("decimal: division by zero");

  uint8_t w = (aw == 128 || bw == 128) ? 128u : 64u;
  uint32_t max_sc = (w == 64) ? JACL_DEC64_MAX_SCALE : JACL_DEC128_MAX_SCALE;
  uint32_t out_sc = (asc > bsc) ? asc : bsc;
  if (!jaclrt_is_nil(scale_v)) {
    if (!jacl_is_anyint(scale_v) || jacl_is_bigint(scale_v))
      return dec_err("dec-div: scale must be an integer");
    int64_t sv = jacl_int_val(scale_v);
    if (sv < 0 || sv > (int64_t)max_sc) return dec_err("dec-div: scale out of range");
    out_sc = (uint32_t)sv;
  }

  /* Target quotient = round_half_even(am * 10^(out_sc + bsc - asc) / bm). */
  int32_t shift = (int32_t)out_sc + (int32_t)bsc - (int32_t)asc;
  if (shift > 0) {
    if (!u128_scale_up(&am, (uint32_t)shift)) return dec_err("decimal: overflow");
  } else if (shift < 0) {
    if (!u128_scale_up(&bm, (uint32_t)(-shift))) return dec_err("decimal: overflow");
  }
  JDecU128 rem = {0, 0};
  JDecU128 q = u128_divmod(am, bm, &rem);
  /* Half-to-even rounding: compare 2*rem vs bm without overflowing 2*rem. */
  int half_cmp = 0;
  if (rem.hi & 0x8000000000000000ULL) {
    half_cmp = 1;
  } else {
    JDecU128 rem2 = {rem.lo << 1, (rem.hi << 1) | (rem.lo >> 63)};
    half_cmp = u128_cmp(rem2, bm);
  }
  if (half_cmp > 0 || (half_cmp == 0 && (q.lo & 1u) != 0)) {
    int ovf = 0;
    q = u128_add(q, (JDecU128){1u, 0}, &ovf);
    if (ovf) return dec_err("decimal: overflow");
  }
  uint64_t rlo = 0; int64_t rhi = 0;
  if (!dec_from_mag(aneg ^ bneg, q, &rlo, &rhi)) return dec_err("decimal: overflow");
  uint64_t fl = jaclrt_data_flags(a) | jaclrt_data_flags(b) | jaclrt_data_flags(scale_v);
  return jacl_dec_alloc(rlo, rhi, (uint8_t)out_sc, w) | fl;
}

JaclVal jacl_dec_div2(JaclVal a, JaclVal b) { return jacl_dec_div(a, b, JACL_NIL); }
