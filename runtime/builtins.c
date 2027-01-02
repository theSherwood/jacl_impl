/* builtins.c — JACL runtime builtins (P1.7): the dynamic value-op layer that
 * Phase-2 codegen lowers operator/builtin calls to.
 *
 * Error model (mirrors src/value.c): an error operand short-circuits (returned as
 * is); a type/domain error returns an error-flagged value. Tainted/secret flags
 * propagate as the union of the operands'. Ordered comparisons are i32-only for
 * now (string ordering, f64 arithmetic, etc. continue into Phase 2). This is a
 * representative core, not the full opcode surface.
 */
#include "jaclrt.h"

static inline uint64_t prop_flags(JaclVal a, JaclVal b) {
  return (a | b) & (JACL_FLAG_TAINTED | JACL_FLAG_SECRET);
}
/* Is this value carrying taint or secret? A statically typed value never does — the crossings
 * refuse one rather than dropping its flags (jacl #95, INVARIANTS.md). An untagged word has
 * nowhere to put them, so "refuse" is what keeps the unboxed fast path sound instead of a
 * silent laundering of a flagged value into a plain number. */
static inline int jacl_is_flagged(JaclVal v) {
  return (v & (JACL_FLAG_TAINTED | JACL_FLAG_SECRET)) != 0;
}
/* The error a refused crossing produces. Keeps the flags, so the fact that the value was
 * tainted or secret is not lost along with the cast. */
static inline JaclVal jacl_flagged_refusal(JaclVal v) {
  return jaclrt_set_error(jaclrt_i32(0)) | (v & (JACL_FLAG_TAINTED | JACL_FLAG_SECRET));
}
/* ---- inline f32 (tag 0x03, bits in the low payload word) ---- */
static inline JaclVal jaclrt_f32v(float f) {
  union { float f; uint32_t u; } c; c.f = f;
  return JACL_TAG_F32 | (uint64_t)c.u;
}
static inline float jaclrt_as_f32(JaclVal v) {
  union { float f; uint32_t u; } c; c.u = (uint32_t)(v & 0xFFFFFFFFu);
  return c.f;
}
static inline int jacl_is_num(JaclVal v) {
  uint32_t t = jaclrt_type_index(v);
  return t == 0x02 || t == 0x03;
}
static inline float jacl_num_f32(JaclVal v) {
  return jaclrt_is_i32(v) ? (float)jaclrt_as_i32(v) : jaclrt_as_f32(v);
}
/* ---- wide numbers (heap cells: i64 0x0E, f64 0x10 — 8 payload bytes) ----
 *
 * There used to be a third, `0x0F` "wide but unsigned", and its deletion is jacl #119 step 3.
 * It recorded that a value was meant to be unsigned and **no operation honoured it**: every
 * read went through `jacl_int_val` into an `int64_t` and used the signed op, so `/`, `%` and
 * every ordering answered wrongly above `INT64_MAX` while the representation and the printer
 * were right across the whole range. That is the cost of tracking unsignedness with none of
 * the benefit, and it is why the tag was deleted rather than taught to compute.
 *
 * What replaced it: signedness now lives entirely on the static side (`REP_U32`/`REP_U64` raw
 * words with the real unsigned opcodes), and a u64 crossing into `dyn` becomes a plain signed
 * dynamic integer by magnitude — inline i32, boxed i64, or bigint. The tower below is purely
 * signed, which is what `docs/TEMEN_NUMERICS.md` § "The integer model" always said it was. */
JaclVal jacl_wide_new(uint32_t tidx, int64_t bits) {
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_BLOB, 8);
  *(int64_t *)jacl_obj_payload(o) = bits;
  return jaclrt_from_ptr((uint64_t)tidx << JACL_TAG_SHIFT, o);
}
static inline int64_t jacl_wide_bits(JaclVal v) {
  return *(int64_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(v));
}
static inline int jacl_is_iwide(JaclVal v) {
  return jaclrt_type_index(v) == 0x0E;
}
/* `is_iwide` is the *machine*-wide test (a 64-bit cell); `is_anyint` spans the whole dynamic
 * integer tower, bigint included. Anything that reads a payload as an int64 must use the
 * former — a bigint has no int64 to read. */
static inline int jacl_is_anyint(JaclVal v) {
  return jaclrt_is_i32(v) || jacl_is_iwide(v) || jaclrt_type_index(v) == 0x09;
}
/* PRECONDITION: v is an i32 or an IWIDE cell. **Not** valid for a bigint — `jacl_is_anyint`
 * admits one (tag 0x09) and this does not handle it, so the else-branch reads the `JaclBig`
 * header (`sign`, `n`) as an int64 and returns a plausible-looking number with no relation to
 * the value (jacl #138: a 2-limb positive bigint reads as 8589934593). Three callers made
 * exactly that pairing. If you are reaching for this after an `is_anyint` test, you want
 * `jacl_int_val_checked` instead. */
static inline int64_t jacl_int_val(JaclVal v) {
  return jaclrt_is_i32(v) ? (int64_t)jaclrt_as_i32(v) : jacl_wide_bits(v);
}

/* `jacl_int_val` with the precondition checked: writes the exact int64 to *out and returns 1,
 * or returns 0 when the value has no int64 form at all — a bigint (by canonical form its
 * magnitude exceeds what an i64 holds), a float, or a non-number. Callers that must not guess
 * use this; the bare form stays for the paths that have already routed bigints away. */
static inline int jacl_int_val_checked(JaclVal v, int64_t *out) {
  if (jaclrt_is_i32(v)) { *out = (int64_t)jaclrt_as_i32(v); return 1; }
  if (jacl_is_iwide(v)) { *out = jacl_wide_bits(v); return 1; }
  return 0;
}
static inline int jacl_is_f64(JaclVal v) { return jaclrt_type_index(v) == 0x10; }
static inline int jacl_is_anyfloat(JaclVal v) { return jaclrt_type_index(v) == 0x03 || jacl_is_f64(v); }
static inline double jacl_num_f64(JaclVal v) {
  if (jaclrt_is_i32(v)) return (double)jaclrt_as_i32(v);
  if (jaclrt_type_index(v) == 0x03) return (double)jaclrt_as_f32(v);
  if (jacl_is_f64(v)) { union { int64_t b; double d; } c; c.b = jacl_wide_bits(v); return c.d; }
  if (jaclrt_type_index(v) == 0x09) return jacl_big_to_f64(v);
  return (double)jacl_wide_bits(v);
}
static JaclVal jacl_f64_new(double d) {
  union { double d; int64_t b; } c; c.d = d;
  return jacl_wide_new(0x10, c.b);
}
/* Wide-int arithmetic with the overflow detected rather than left to wrap.
 *
 * Signed 64-bit overflow is UB in C, so the wide branches below cannot simply add and hope:
 * they ask `__builtin_*_overflow` first. An overflowing op **promotes to a bigint** — the
 * model's rule that a `dyn` integer never fails on magnitude, which until bigint.c existed
 * the docs had to label a violation rather than a rule (#106 slice 6). `+% -% *%` are
 * unaffected: they are defined to wrap and compute through unsigned types.
 *
 * `u64` used to be the exception — an overflowing one errored rather than promoting, because
 * promoting would drop the `0x0F` tag that recorded the value as unsigned. With the tag gone
 * (jacl #119 step 3) there is no exception left: every dynamic integer promotes, and a static
 * `u64` gets its overflow error from its own typed lowering instead, where the width is a
 * compile-time fact rather than something the tower has to remember. */
#define JACL_WIDE_OP(fn, builtin, bigfn)                                             \
  static inline JaclVal fn(JaclVal a, JaclVal b) {                                   \
    int64_t r;                                                                       \
    if (builtin(jacl_int_val(a), jacl_int_val(b), &r))                               \
      return bigfn(a, b) | prop_flags(a, b);                                         \
    return jacl_int_result(r) | prop_flags(a, b);                                    \
  }
/* ---- canonical dynamic integers (#107) ----
 *
 * A dynamic integer takes the narrowest representation that holds it, so the representation
 * is a function of the magnitude and never of the path that computed it. Without that, two
 * spellings of the same number coexist — and they are distinguishable, because
 * `jacl_val_equal` settles integers by value while `jmap_key_hash` mixes the raw bits (a
 * pointer, for a heap wide int). A wide-computed `37` then hashes to a different bucket
 * than the inline `37` it compares equal to, and a map lookup silently misses.
 *
 * Every *dynamic* wide result returns through here, with no exceptions — it used to take the
 * result tag and skip canonicalizing for `0x0F`, which is gone (jacl #119 step 3). Explicit
 * widening (`def i64 x 37`, `[to "i64" 37]`) is the one thing that does not come through
 * here: that is the *typed* side of the rule, where a declared type should mean exactly that
 * representation at runtime. */
static inline JaclVal jacl_int_result(int64_t bits) {
  if (bits >= INT32_MIN && bits <= INT32_MAX) return jaclrt_i32((int32_t)bits);
  return jacl_wide_new(0x0E, bits);
}
JACL_WIDE_OP(jacl_wide_add, __builtin_add_overflow, jacl_big_add)
JACL_WIDE_OP(jacl_wide_sub, __builtin_sub_overflow, jacl_big_sub)
JACL_WIDE_OP(jacl_wide_mul, __builtin_mul_overflow, jacl_big_mul)

#define ERR_IF_ERR(a, b) do { if (jaclrt_is_error(a)) return (a); if (jaclrt_is_error(b)) return (b); } while (0)

/* ---- arithmetic (i32) ---- */
JaclVal jacl_add(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) return jacl_dec_add(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b)) {
    int32_t r;
    if (!__builtin_add_overflow(jaclrt_as_i32(a), jaclrt_as_i32(b), &r))
      return jaclrt_i32(r) | prop_flags(a, b);
    return jacl_int_result((int64_t)jaclrt_as_i32(a) + (int64_t)jaclrt_as_i32(b)) | prop_flags(a, b);
  }
  if ((jacl_is_f64(a) && (jacl_is_anyfloat(b) || jacl_is_anyint(b))) ||
      (jacl_is_f64(b) && (jacl_is_anyfloat(a) || jacl_is_anyint(a))))
    return jacl_f64_new(jacl_num_f64(a) + jacl_num_f64(b)) | prop_flags(a, b);
  /* Either side already a bigint: stay in the top tier. It dispatches ahead of the machine-
   * wide branch below, which reads both payloads as int64 and has none to read here. */
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jacl_big_add(a, b) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jacl_wide_add(a, b);
  if (jacl_is_num(a) && jacl_is_num(b))
    return jaclrt_f32v(jacl_num_f32(a) + jacl_num_f32(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_sub(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) return jacl_dec_sub(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b)) {
    int32_t r;
    if (!__builtin_sub_overflow(jaclrt_as_i32(a), jaclrt_as_i32(b), &r))
      return jaclrt_i32(r) | prop_flags(a, b);
    return jacl_int_result((int64_t)jaclrt_as_i32(a) - (int64_t)jaclrt_as_i32(b)) | prop_flags(a, b);
  }
  if ((jacl_is_f64(a) && (jacl_is_anyfloat(b) || jacl_is_anyint(b))) ||
      (jacl_is_f64(b) && (jacl_is_anyfloat(a) || jacl_is_anyint(a))))
    return jacl_f64_new(jacl_num_f64(a) - jacl_num_f64(b)) | prop_flags(a, b);
  /* Either side already a bigint: stay in the top tier. It dispatches ahead of the machine-
   * wide branch below, which reads both payloads as int64 and has none to read here. */
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jacl_big_sub(a, b) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jacl_wide_sub(a, b);
  if (jacl_is_num(a) && jacl_is_num(b))
    return jaclrt_f32v(jacl_num_f32(a) - jacl_num_f32(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_mul(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) return jacl_dec_mul(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b)) {
    int32_t r;
    if (!__builtin_mul_overflow(jaclrt_as_i32(a), jaclrt_as_i32(b), &r))
      return jaclrt_i32(r) | prop_flags(a, b);
    return jacl_int_result((int64_t)jaclrt_as_i32(a) * (int64_t)jaclrt_as_i32(b)) | prop_flags(a, b);
  }
  if ((jacl_is_f64(a) && (jacl_is_anyfloat(b) || jacl_is_anyint(b))) ||
      (jacl_is_f64(b) && (jacl_is_anyfloat(a) || jacl_is_anyint(a))))
    return jacl_f64_new(jacl_num_f64(a) * jacl_num_f64(b)) | prop_flags(a, b);
  /* Either side already a bigint: stay in the top tier. It dispatches ahead of the machine-
   * wide branch below, which reads both payloads as int64 and has none to read here. */
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jacl_big_mul(a, b) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jacl_wide_mul(a, b);
  if (jacl_is_num(a) && jacl_is_num(b))
    return jaclrt_f32v(jacl_num_f32(a) * jacl_num_f32(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_div(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) return jacl_dec_div(a, b, JACL_NIL);
  if ((jacl_is_f64(a) || jacl_is_f64(b)) && (jacl_is_anyint(a) || jacl_is_anyfloat(a)) &&
      (jacl_is_anyint(b) || jacl_is_anyfloat(b)))
    return jacl_f64_new(jacl_num_f64(a) / jacl_num_f64(b)) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jacl_big_divmod(a, b, /*want_rem=*/0) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b))) {
    int64_t x = jacl_int_val(a), y = jacl_int_val(b);
    if (y == 0) return jaclrt_set_error(jaclrt_i32(0)) | prop_flags(a, b);
    /* INT64_MIN / -1 is C undefined behaviour, and its true value (2^63) does not fit an
     * i64 at all. `dyn` promotes rather than failing on magnitude, so hand this one case to
     * the bigint tier, which canonicalizes it back down if it ever fits again (#104, #121). */
    if (x == INT64_MIN && y == -1) return jacl_big_divmod(a, b, /*want_rem=*/0) | prop_flags(a, b);
    return jacl_int_result(x / y) | prop_flags(a, b);
  }
  if (jacl_is_num(a) && jacl_is_num(b) && !(jaclrt_is_i32(a) && jaclrt_is_i32(b)))
    return jaclrt_f32v(jacl_num_f32(a) / jacl_num_f32(b)) | prop_flags(a, b);
  if (!jaclrt_is_i32(a) || !jaclrt_is_i32(b)) return jaclrt_error();
  int32_t x = jaclrt_as_i32(a), y = jaclrt_as_i32(b);
  if (y == 0) return jaclrt_set_error(jaclrt_i32(0)) | prop_flags(a, b);
  /* `INT32_MIN / -1` is C undefined behaviour, and its true value (2^31) does not fit an i32.
   * These are `dyn` operands, so the rule is the same one the wide tier above uses and the one
   * `[* INT32_MIN -1]` right beside this already followed: **promote, never wrap**. Computing
   * in 64 bits and handing the result to `jacl_int_result` does both — it boxes 2^31 and
   * canonicalizes anything that still fits back to an inline i32 (jacl #94 item 1; this
   * returned a wrapped `INT32_MIN` before, so `[/ -2147483648 -1]` and `[* -2147483648 -1]`
   * disagreed about the same number). */
  if (x == INT32_MIN && y == -1) return jacl_int_result(-(int64_t)INT32_MIN) | prop_flags(a, b);
  return jaclrt_i32(x / y) | prop_flags(a, b);
}
JaclVal jacl_mod(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jacl_big_divmod(a, b, /*want_rem=*/1) | prop_flags(a, b);
  /* The boxed-i64 tier, which `jacl_div` has always had and this did not: without it every
   * `%` on a wide int was a domain error, so `[% [* 3000000000 2] 7]` failed while the `/`
   * beside it worked. Found by the jacl #121 division tests. */
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b))) {
    int64_t x = jacl_int_val(a), y = jacl_int_val(b);
    if (y == 0) return jaclrt_set_error(jaclrt_i32(0)) | prop_flags(a, b);
    if (x == INT64_MIN && y == -1) return jaclrt_i32(0) | prop_flags(a, b);   /* exact; no UB */
    return jacl_int_result(x % y) | prop_flags(a, b);
  }
  if (!jaclrt_is_i32(a) || !jaclrt_is_i32(b)) return jaclrt_error();
  int32_t x = jaclrt_as_i32(a), y = jaclrt_as_i32(b);
  if (y == 0) return jaclrt_set_error(jaclrt_i32(0)) | prop_flags(a, b);
  int32_t r = (x == INT32_MIN && y == -1) ? 0 : x % y;
  return jaclrt_i32(r) | prop_flags(a, b);
}
/* ---- wrapping arithmetic (`+%` `-%` `*%`) ----
 *
 * The explicit opt-out from the overflow rules above: two i32s wrap modulo 2^32 and two wide
 * ints modulo 2^64, with no promotion and no error. Anything else is a type error — wrapping
 * a float (or a string) has no meaning, and silently coercing would defeat the point of
 * asking for wrapping. Computed through unsigned types so the wrap is defined, not UB. */
JaclVal jacl_wrap_add(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_i32((int32_t)((uint32_t)jaclrt_as_i32(a) + (uint32_t)jaclrt_as_i32(b))) |
           prop_flags(a, b);
  { int64_t x, y;
    if (jacl_int_val_checked(a, &x) && jacl_int_val_checked(b, &y))
      return jacl_int_result((int64_t)((uint64_t)x + (uint64_t)y)) |
             prop_flags(a, b); }
  return jaclrt_error();   /* incl. a bigint: wrapping modulo 2^64 is not defined for one (#138) */
}
JaclVal jacl_wrap_sub(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_i32((int32_t)((uint32_t)jaclrt_as_i32(a) - (uint32_t)jaclrt_as_i32(b))) |
           prop_flags(a, b);
  { int64_t x, y;
    if (jacl_int_val_checked(a, &x) && jacl_int_val_checked(b, &y))
      return jacl_int_result((int64_t)((uint64_t)x - (uint64_t)y)) |
             prop_flags(a, b); }
  return jaclrt_error();   /* incl. a bigint: wrapping modulo 2^64 is not defined for one (#138) */
}
JaclVal jacl_wrap_mul(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_i32((int32_t)((uint32_t)jaclrt_as_i32(a) * (uint32_t)jaclrt_as_i32(b))) |
           prop_flags(a, b);
  { int64_t x, y;
    if (jacl_int_val_checked(a, &x) && jacl_int_val_checked(b, &y))
      return jacl_int_result((int64_t)((uint64_t)x * (uint64_t)y)) |
             prop_flags(a, b); }
  return jaclrt_error();   /* incl. a bigint: wrapping modulo 2^64 is not defined for one (#138) */
}
/* ---- raw <-> tagged for typed i64 (#106) ----
 *
 * A binding the typer proved is `i64` holds an untagged 64-bit word — a C variable, with no
 * tag and no spare bits. These two are the boundary between that world and the dynamic one.
 * `jacl_i64_box` canonicalizes on the way out, which is what makes a typed i64 coerced to
 * `dyn` interchangeable with any other spelling of the same number (#107). */
int64_t jacl_i64_unbox(JaclVal v) {
  /* Codegen branches on the flags before it ever calls this (`emit_has_any_flag`), so reaching
   * here with one set means some other entry point. An int64 return has no way to signal, so
   * the value it cannot represent becomes 0 — the same answer a non-number gets below, and
   * never a laundered payload. */
  if (jacl_is_flagged(v)) return 0;
  if (jaclrt_is_i32(v)) return (int64_t)jaclrt_as_i32(v);
  if (jacl_is_iwide(v)) return jacl_wide_bits(v);
  if (jacl_is_anyfloat(v)) return (int64_t)jacl_num_f64(v);
  /* Non-number or out-of-range bigint: int64_t has no error channel, so the crossing (typer
   * or explicit [to i64 ...]) is responsible for refusing values that do not fit in i64 (#147). */
  return 0;
}
JaclVal jacl_i64_box(int64_t x) { return jacl_int_result(x); }
/* Did `a * b` overflow 64 bits? Add and subtract are checked inline in the emitted code from
 * the operand and result signs; multiply has no such trick, and the obvious "divide back and
 * compare" traps the host on `INT64_MIN / -1`. So it asks the compiler here instead. */
int64_t jacl_i64_mul_ovf(int64_t a, int64_t b) {
  int64_t r;
  return __builtin_mul_overflow(a, b, &r) ? 1 : 0;
}

/* ---- raw <-> tagged for typed u32/u64 (jacl #119) ----
 *
 * A `u32`/`u64` binding the typer proved holds an untagged, **zero-extended** machine word.
 * These are its boundary with the dynamic world, and they differ from the i64 pair in exactly
 * one place: the signed tower has no unsigned form, so the box direction reads the word as a
 * `uint64_t` and hands anything above `INT64_MAX` to bigint. A u32 never reaches that, so a
 * boxed u32 is always an inline i32 or a boxed i64.
 *
 * (`bits` is `int64_t` because that is the only integer type the emitted IR has. The value is
 * a bit pattern, not a signed number — every use casts.) */
JaclVal jacl_u64_box(int64_t bits) {
  uint64_t x = (uint64_t)bits;
  if (x <= (uint64_t)INT64_MAX) return jacl_int_result((int64_t)x);
  return jacl_big_from_u64(x);
}
/* The other direction. Codegen branches on the flags before it ever calls this, so a flagged
 * value here means some other entry point; and an `int64_t` return has no way to signal, so
 * the values it cannot represent become 0 — the same answer a non-number gets, never a
 * laundered payload. That hole is closed on the *typer* side: a `dyn` value only reaches a
 * static width through an explicit, range-checked cast (#112), so a negative or an
 * out-of-range magnitude cannot arrive here from source. */
int64_t jacl_u64_unbox(JaclVal v) {
  if (jacl_is_flagged(v)) return 0;
  if (jaclrt_is_i32(v)) { int32_t x = jaclrt_as_i32(v); return x < 0 ? 0 : (int64_t)x; }
  if (jacl_is_bigint(v)) {
    /* A bigint is above INT64_MAX by its canonical-form invariant, and negative ones are out
     * of range, so the only representable case is a positive 2-limb magnitude. */
    uint64_t u;
    return jacl_big_to_u64(v, &u) ? (int64_t)u : 0;
  }
  if (jacl_is_iwide(v)) {
    /* A wide cell is signed, so a negative value has no u64 form. */
    int64_t x = jacl_wide_bits(v);
    return x < 0 ? 0 : x;
  }
  return 0;                      /* not an integer: the typer should have refused this */
}
/* Did `a * b` carry out of 64 bits, read as unsigned? Add and subtract are checked inline in
 * the emitted code (a carry-out is `r <u a`, a borrow is `a <u b`); multiply has no such
 * trick, so it asks the compiler here — the unsigned sibling of `jacl_i64_mul_ovf`. */
int64_t jacl_u64_mul_ovf(int64_t a, int64_t b) {
  uint64_t r;
  return __builtin_mul_overflow((uint64_t)a, (uint64_t)b, &r) ? 1 : 0;
}

/* Unary minus is `0 - a`, as codegen emits it, so it covers the whole tower (an i32 that leaves
 * range promotes, as -INT32_MIN does) and keeps a's flags; an error passes through. */
JaclVal jacl_neg(JaclVal a) { return jacl_sub(jaclrt_i32(0), a); }

/* ---- comparisons ---- */
/* Structural equality: strings by content, vectors elementwise, maps by content
 * (order-independent; both must have the same count and every (k,v) of `a` must
 * match in `b`), everything else bitwise type+payload. Recursive, so nested
 * collections compare deeply. Also the map key-equality handler (jmap_key_eq). */
#define JACL_EQ_MAP_CAP 64
int jacl_val_equal(JaclVal a, JaclVal b) {
  uint64_t mask = JACL_TYPE_MASK | JACL_PAYLOAD_MASK;
  if (((a ^ b) & mask) == 0) return 1;
  if (jaclrt_is_string(a) && jaclrt_is_string(b)) return jacl_str_eq(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) {
    if ((jaclrt_is_decimal(a) || (jacl_is_anyint(a) && !jacl_is_bigint(a))) &&
        (jaclrt_is_decimal(b) || (jacl_is_anyint(b) && !jacl_is_bigint(b))))
      return jacl_dec_cmp_raw(a, b) == 0;
    return 0;
  }
  if ((jacl_is_anyint(a) || jacl_is_anyfloat(a)) && (jacl_is_anyint(b) || jacl_is_anyfloat(b))) {
    if (jacl_is_anyint(a) && jacl_is_anyint(b)) {
      /* A bigint has no int64 to read, so the comparison goes through the tower-wide one.
       * (Canonical form means a bigint never equals an i32 or i64 — the narrow value would
       * not have been a bigint — but settling it by magnitude keeps the rule true of any
       * value that reaches here, rather than true only of values built correctly.) */
      if (jacl_is_bigint(a) || jacl_is_bigint(b)) return jacl_big_cmp(a, b) == 0;
      return jacl_int_val(a) == jacl_int_val(b);
    }
    return jacl_num_f64(a) == jacl_num_f64(b);
  }
  uint32_t t = jaclrt_type_index(a), tb2 = jaclrt_type_index(b);
  /* A typed vector `[Vec T]` (0x1B) shares the vector representation and compares equal to
   * a dynamic vector (0x06) with the same elements — normalize both to the vector kind. */
  if (t == 0x1B) t = 0x06;
  if (tb2 == 0x1B) tb2 = 0x06;
  if (t != tb2) return 0;
  if (t == 0x06) {                                       /* VECTOR (dynamic or typed) */
    uint32_t n = jacl_vec_count(a);
    if (n != jacl_vec_count(b)) return 0;
    for (uint32_t i = 0; i < n; i++)
      if (!jacl_val_equal(jacl_vec_get(a, i), jacl_vec_get(b, i))) return 0;
    return 1;
  }
  /* ARR (0x1A) is a mutable REFERENCE type: `==` is identity, not structural (the
   * fast-path pointer compare above already returns 1 for the same object), so two
   * distinct arrays with equal contents are NOT equal. See ARR_DESIGN.md. */
  if (t == 0x12) {                                       /* STRUCT */
    JaclVal *pa = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(a));
    JaclVal *pb = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(b));
    if (!jacl_str_eq(pa[0], pb[0])) return 0;
    int32_t n = jaclrt_as_i32(pa[1]);
    if (n != jaclrt_as_i32(pb[1])) return 0;
    for (int32_t k = 0; k < n; k++) {
      if (!jacl_str_eq(pa[2 + 2 * k], pb[2 + 2 * k])) return 0;
      if (!jacl_val_equal(pa[3 + 2 * k], pb[3 + 2 * k])) return 0;
    }
    return 1;
  }
  if (t == 0x13) return jacl_fstruct_equal(a, b);        /* FLAT STRUCT (LP64 LE memcmp) */
  if (t == 0x16) return jacl_slice_equal(a, b);          /* SLICE */
  if (t == 0x07) {                                       /* MAP */
    uint32_t n = jacl_map_count(a);
    if (n != jacl_map_count(b)) return 0;
    if (n > JACL_EQ_MAP_CAP) return 0;                   /* over cap: conservative not-equal */
    JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
    uint32_t m = jacl_map_entries(a, ks, vs, JACL_EQ_MAP_CAP);
    for (uint32_t i = 0; i < m; i++) {
      if (!jacl_map_has(b, ks[i])) return 0;
      if (!jacl_val_equal(vs[i], jacl_map_get(b, ks[i]))) return 0;
    }
    return 1;
  }
  if (t == 0x11) {                                       /* CAP: equal iff same kind & slot */
    JaclVal va = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(a));
    JaclVal vb = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(b));
    return jaclrt_as_i32(jacl_vec_get(va, 0)) == jaclrt_as_i32(jacl_vec_get(vb, 0)) &&
           jaclrt_as_i32(jacl_vec_get(va, 1)) == jaclrt_as_i32(jacl_vec_get(vb, 1));
  }
  return 0;
}
/* Immediate-scalar `==`: 1/0 for a pair the tag alone settles, -1 when the generic
 * structural walk is needed. Two same-typed nil/bool/i32 values are the overwhelmingly
 * common comparison, and answering them here keeps `jacl_eq` from making a second
 * out-of-line call into `jacl_val_equal` for what is one payload compare (#98).
 * Equivalent to `jacl_val_equal` by construction: for i32 that function settles on
 * `jacl_int_val` (the sign-extended low 32 bits), for nil/bool on the type+payload
 * compare reproduced here. */
static inline int jacl_scalar_equal(JaclVal a, JaclVal b) {
  uint32_t t = jaclrt_type_index(a);
  if (t != jaclrt_type_index(b)) return -1;
  if (t == 0x02) return jaclrt_as_i32(a) == jaclrt_as_i32(b);                  /* i32 */
  if (t == 0x00 || t == 0x01)                                                  /* nil / bool */
    return (a & JACL_PAYLOAD_MASK) == (b & JACL_PAYLOAD_MASK);
  return -1;
}
JaclVal jacl_eq(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  int s = jacl_scalar_equal(a, b);
  if (s >= 0) return jaclrt_bool(s != 0) | prop_flags(a, b);
  return jaclrt_bool(jacl_val_equal(a, b) != 0) | prop_flags(a, b);
}
JaclVal jacl_ne(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  int s = jacl_scalar_equal(a, b);
  if (s >= 0) return jaclrt_bool(s == 0) | prop_flags(a, b);
  return jaclrt_bool(jacl_val_equal(a, b) == 0) | prop_flags(a, b);
}
JaclVal jacl_lt(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) {
    JaclVal c = jacl_dec_cmp(a, b);
    if (jaclrt_is_error(c)) return c;
    return jaclrt_bool(jaclrt_as_i32(c) < 0) | prop_flags(a, b);
  }
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_bool(jaclrt_as_i32(a) < jaclrt_as_i32(b)) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jaclrt_bool(jacl_big_cmp(a, b) < 0) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jaclrt_bool(jacl_int_val(a) < jacl_int_val(b)) | prop_flags(a, b);
  if ((jacl_is_anyfloat(a) || jacl_is_anyint(a)) && (jacl_is_anyfloat(b) || jacl_is_anyint(b)))
    return jaclrt_bool(jacl_num_f64(a) < jacl_num_f64(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_le(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) {
    JaclVal c = jacl_dec_cmp(a, b);
    if (jaclrt_is_error(c)) return c;
    return jaclrt_bool(jaclrt_as_i32(c) <= 0) | prop_flags(a, b);
  }
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_bool(jaclrt_as_i32(a) <= jaclrt_as_i32(b)) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jaclrt_bool(jacl_big_cmp(a, b) <= 0) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jaclrt_bool(jacl_int_val(a) <= jacl_int_val(b)) | prop_flags(a, b);
  if ((jacl_is_anyfloat(a) || jacl_is_anyint(a)) && (jacl_is_anyfloat(b) || jacl_is_anyint(b)))
    return jaclrt_bool(jacl_num_f64(a) <= jacl_num_f64(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_gt(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) {
    JaclVal c = jacl_dec_cmp(a, b);
    if (jaclrt_is_error(c)) return c;
    return jaclrt_bool(jaclrt_as_i32(c) > 0) | prop_flags(a, b);
  }
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_bool(jaclrt_as_i32(a) > jaclrt_as_i32(b)) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jaclrt_bool(jacl_big_cmp(a, b) > 0) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jaclrt_bool(jacl_int_val(a) > jacl_int_val(b)) | prop_flags(a, b);
  if ((jacl_is_anyfloat(a) || jacl_is_anyint(a)) && (jacl_is_anyfloat(b) || jacl_is_anyint(b)))
    return jaclrt_bool(jacl_num_f64(a) > jacl_num_f64(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_ge(JaclVal a, JaclVal b) {
  ERR_IF_ERR(a, b);
  if (jaclrt_is_decimal(a) || jaclrt_is_decimal(b)) {
    JaclVal c = jacl_dec_cmp(a, b);
    if (jaclrt_is_error(c)) return c;
    return jaclrt_bool(jaclrt_as_i32(c) >= 0) | prop_flags(a, b);
  }
  if (jaclrt_is_i32(a) && jaclrt_is_i32(b))
    return jaclrt_bool(jaclrt_as_i32(a) >= jaclrt_as_i32(b)) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_bigint(a) || jacl_is_bigint(b)))
    return jaclrt_bool(jacl_big_cmp(a, b) >= 0) | prop_flags(a, b);
  if (jacl_is_anyint(a) && jacl_is_anyint(b) && (jacl_is_iwide(a) || jacl_is_iwide(b)))
    return jaclrt_bool(jacl_int_val(a) >= jacl_int_val(b)) | prop_flags(a, b);
  if ((jacl_is_anyfloat(a) || jacl_is_anyint(a)) && (jacl_is_anyfloat(b) || jacl_is_anyint(b)))
    return jaclrt_bool(jacl_num_f64(a) >= jacl_num_f64(b)) | prop_flags(a, b);
  return jaclrt_error();
}
JaclVal jacl_not(JaclVal a) {
  if (jaclrt_is_error(a)) return a;
  if (!jaclrt_is_bool(a)) return jaclrt_error();
  return jaclrt_bool(!jaclrt_as_bool(a));
}

/* ---- type ops ---- */
JaclVal jacl_typeof(JaclVal v) {
  switch (jaclrt_type_index(v)) {        /* switch on the i32 type index (temen-llvm OK) */
    case 0x00: return jacl_str_new("nil", 3);
    case 0x01: return jacl_str_new("bool", 4);
    case 0x02: return jacl_str_new("i32", 3);
    case 0x03: return jacl_str_new("f32", 3);
    case 0x04: case 0x05: case 0x14: return jacl_str_new("string", 6);
    case 0x06: return jacl_str_new("vec", 3);
    case 0x07: return jacl_str_new("map", 3);
    case 0x11: return jacl_str_new("cap", 3);
    case 0x13: return jacl_fstruct_typeof(v);
    case 0x15: return jacl_str_new("stream", 6);
    case 0x16: return jacl_str_new("slice", 5);
    case 0x17: return jacl_str_new("fnptr", 5);
    case 0x18: return jacl_dec_typeof(v);
    default:   return jacl_str_new("value", 5);
  }
}
JaclVal jacl_len(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_string(v)) return jaclrt_i32((int32_t)jacl_str_grapheme_len(v));
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x06 || t == 0x1B) return jaclrt_i32((int32_t)jacl_vec_count(v));  /* VECTOR / typed vec */
  if (t == 0x07) return jaclrt_i32((int32_t)jacl_map_count(v));   /* MAP    */
  if (t == 0x1A) return jaclrt_i32((int32_t)jacl_arr_count(v));   /* ARR    */
  if (t == 0x1E) return jacl_fbuf_len(v);                         /* flat scalar buffer */
  if (t == 0x16) return jacl_slice_len_v(v);                      /* [Slice T] */
  return jaclrt_error();
}
/* `[byte-length S]` — the string's length in bytes (#194), what a byte offset into it counts. */
JaclVal jacl_byte_len(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  if (!jaclrt_is_string(v)) return jaclrt_error();
  return jaclrt_i32((int32_t)jacl_str_len(v));
}
/* JaclVal-uniform wrappers over ops whose native signatures take/return raw ints —
 * the codegen's builtin-dispatch ABI is (JaclVal args…) -> JaclVal throughout. */
JaclVal jacl_vec_get_at(JaclVal v, JaclVal idx) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(idx) != 0x02) return jaclrt_error();      /* index must be i32 */
  int32_t i = jaclrt_as_i32(idx);
  if (i < 0) return jaclrt_error();
  return jacl_vec_get(v, (uint32_t)i);
}
JaclVal jacl_map_has_v(JaclVal m, JaclVal k) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_is_error(k)) return k;
  return jaclrt_bool(jacl_map_has(m, k) != 0);
}
JaclVal jacl_is_error_v(JaclVal v) { return jaclrt_bool(jaclrt_is_error(v)); }
JaclVal jacl_error_new(JaclVal v) { return jaclrt_set_error(v); }          /* [error V] */
JaclVal jacl_error_val(JaclVal v) { return v & ~JACL_FLAG_ERROR; }         /* payload, flag cleared */
/* Taint & secret producers/declassifiers/predicates (jacl_impl#124). The optional 2-arg form
 * accepts a provenance / declassification-reason value (error-propagated, otherwise reserved
 * for future audit tracking without changing call sites). */
/* ---- provenance metadata side-table (#326) ----
 * Flat fixed-size table mapping (unflagged JaclVal, kind) -> provenance label string.
 * Keys are WEAK references: GC sweep calls jacl_prov_drop_obj(o) before reusing a heap cell
 * so dead secrets are still collected and zeroized, while live labels are marked as roots. */
#define JACL_PROV_CAP 64u
typedef struct {
  JaclVal key;    /* unflagged JaclVal */
  JaclVal label;  /* provenance string */
  uint8_t kind;   /* 0 = taint, 1 = secret */
  uint8_t used;
} JaclProvEntry;
static JaclProvEntry jacl_prov_tab[JACL_PROV_CAP];
static uint32_t jacl_prov_cursor;

static inline JaclVal jacl_prov_key(JaclVal v) {
  return v & ~(JACL_FLAG_TAINTED | JACL_FLAG_SECRET | JACL_FLAG_ERROR);
}

void jacl_prov_reset(void) {
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    jacl_prov_tab[i].used = 0;
    jacl_prov_tab[i].key = 0;
    jacl_prov_tab[i].label = JACL_NIL;
  }
  jacl_prov_cursor = 0;
}

void jacl_prov_mark_roots(void) {
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    if (jacl_prov_tab[i].used) jacl_gc_mark(jacl_prov_tab[i].label);
  }
}

void jacl_prov_drop_obj(JaclObj *o) {
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    if (!jacl_prov_tab[i].used) continue;
    JaclVal k = jacl_prov_tab[i].key;
    if (jaclrt_is_heap(k) && jaclrt_as_ptr(k) == (void *)o) {
      jacl_prov_tab[i].used = 0;
      jacl_prov_tab[i].key = 0;
      jacl_prov_tab[i].label = JACL_NIL;
    }
  }
}

static void jacl_prov_clear(JaclVal v, uint8_t kind) {
  JaclVal k = jacl_prov_key(v);
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    if (jacl_prov_tab[i].used && jacl_prov_tab[i].kind == kind && jacl_prov_tab[i].key == k) {
      jacl_prov_tab[i].used = 0;
      jacl_prov_tab[i].key = 0;
      jacl_prov_tab[i].label = JACL_NIL;
    }
  }
}

static void jacl_prov_set(JaclVal v, uint8_t kind, JaclVal label) {
  if (jaclrt_is_nil(label)) { jacl_prov_clear(v, kind); return; }
  JaclVal k = jacl_prov_key(v);
  uint32_t free_idx = JACL_PROV_CAP;
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    if (jacl_prov_tab[i].used && jacl_prov_tab[i].kind == kind && jacl_prov_tab[i].key == k) {
      jacl_prov_tab[i].label = label;
      return;
    }
    if (!jacl_prov_tab[i].used && free_idx == JACL_PROV_CAP) free_idx = i;
  }
  uint32_t slot = free_idx < JACL_PROV_CAP ? free_idx : (jacl_prov_cursor++ % JACL_PROV_CAP);
  jacl_prov_tab[slot].key = k;
  jacl_prov_tab[slot].label = label;
  jacl_prov_tab[slot].kind = kind;
  jacl_prov_tab[slot].used = 1;
}

static JaclVal jacl_prov_get(JaclVal v, uint8_t kind) {
  if (jaclrt_is_error(v)) return v;
  if (kind == 0 ? !jaclrt_is_tainted(v) : !jaclrt_is_secret(v)) return JACL_NIL;
  JaclVal k = jacl_prov_key(v);
  for (uint32_t i = 0; i < JACL_PROV_CAP; i++) {
    if (jacl_prov_tab[i].used && jacl_prov_tab[i].kind == kind && jacl_prov_tab[i].key == k)
      return jacl_prov_tab[i].label;
  }
  return JACL_NIL;
}

JaclVal jacl_set_taint_v(JaclVal v) {
  return jaclrt_is_error(v) ? v : (v | JACL_FLAG_TAINTED);
}
JaclVal jacl_set_taint_v2(JaclVal v, JaclVal p) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(p)) return p;
  jacl_prov_set(v, 0, p);
  return v | JACL_FLAG_TAINTED;
}
JaclVal jacl_clear_taint_v(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  jacl_prov_clear(v, 0);
  return v & ~JACL_FLAG_TAINTED;
}
JaclVal jacl_clear_taint_v2(JaclVal v, JaclVal p) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(p)) return p;
  jacl_prov_clear(v, 0);
  return v & ~JACL_FLAG_TAINTED;
}
JaclVal jacl_is_tainted_v(JaclVal v) { return jaclrt_bool(jaclrt_is_tainted(v)); }
JaclVal jacl_taint_origin_v(JaclVal v) { return jacl_prov_get(v, 0); }
JaclVal jacl_set_secret_v(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  jacl_gc_mark_secret(v);
  return v | JACL_FLAG_SECRET;
}
JaclVal jacl_set_secret_v2(JaclVal v, JaclVal p) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(p)) return p;
  jacl_gc_mark_secret(v);
  jacl_prov_set(v, 1, p);
  return v | JACL_FLAG_SECRET;
}
JaclVal jacl_clear_secret_v(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  jacl_prov_clear(v, 1);
  return v & ~JACL_FLAG_SECRET;
}
JaclVal jacl_clear_secret_v2(JaclVal v, JaclVal p) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(p)) return p;
  jacl_prov_clear(v, 1);
  return v & ~JACL_FLAG_SECRET;
}
JaclVal jacl_is_secret_v(JaclVal v) { return jaclrt_bool(jaclrt_is_secret(v)); }
JaclVal jacl_secret_origin_v(JaclVal v) { return jacl_prov_get(v, 1); }
/* Build an error carrying the message `prefix` + decimal(n) — for runtime errors the corpus
 * surfaces with a specific message (e.g. "vec-set: negative index -1"). */
JaclVal jacl_error_msg_i(const char *prefix, int32_t n) {
  char buf[160]; uint32_t o = 0;
  for (const char *p = prefix; *p && o < sizeof buf - 1; p++) buf[o++] = *p;
  char nb[16]; int dn = 0; int neg = (n < 0);
  uint32_t un = neg ? (uint32_t)(-(int64_t)n) : (uint32_t)n;
  if (un == 0) nb[dn++] = '0';
  while (un && dn < 16) { nb[dn++] = (char)('0' + un % 10); un /= 10; }
  if (neg && o < sizeof buf - 1) buf[o++] = '-';
  for (int k = dn - 1; k >= 0 && o < sizeof buf - 1; k--) buf[o++] = nb[k];
  return jaclrt_set_error(jacl_str_new(buf, o));
}
/* Like jacl_error_msg_i but with a trailing string (a compile-time suffix), e.g.
 * "index " + 7 + " out of bounds for [Buf 4 u8]". */
JaclVal jacl_error_msg_i_s(const char *prefix, int32_t n, JaclVal suffix) {
  char buf[224]; uint32_t o = 0;
  for (const char *p = prefix; *p && o < sizeof buf - 1; p++) buf[o++] = *p;
  char nb[16]; int dn = 0; int neg = (n < 0);
  uint32_t un = neg ? (uint32_t)(-(int64_t)n) : (uint32_t)n;
  if (un == 0) nb[dn++] = '0';
  while (un && dn < 16) { nb[dn++] = (char)('0' + un % 10); un /= 10; }
  if (neg && o < sizeof buf - 1) buf[o++] = '-';
  for (int k = dn - 1; k >= 0 && o < sizeof buf - 1; k--) buf[o++] = nb[k];
  if (jaclrt_is_string(suffix)) {
    char sb[160]; uint32_t sl = jacl_str_len(suffix);
    if (sl > sizeof sb) sl = sizeof sb;
    jacl_str_bytes(suffix, sb, sizeof sb);
    for (uint32_t k = 0; k < sl && o < sizeof buf - 1; k++) buf[o++] = sb[k];
  }
  return jaclrt_set_error(jacl_str_new(buf, o));
}
/* `[buf-get $b $i]` with runtime bounds checking against the fixed length: an OOB index
 * errors `index N out of bounds for <TYPE>` (the type string is supplied by the codegen,
 * which knows the buffer's declared `[Buf N T]` shape). Unchecked access uses buf-unchecked-get. */
JaclVal jacl_buf_get_checked(JaclVal buf, JaclVal idx, JaclVal size, JaclVal typestr) {
  if (jaclrt_is_error(buf)) return buf;
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx), n = jaclrt_is_i32(size) ? jaclrt_as_i32(size) : 0;
  if (i < 0 || i >= n) return jacl_error_msg_i_s("index ", i, typestr);
  return jacl_arr_get_at(buf, idx);
}
/* A dynamic index step into a nested-buffer dimension (`$cube->$j`, `[buf-get $h->field $i]`),
 * bounds-checked against the dimension's declared size: an OOB (or negative) index errors
 * `out of bounds for dimension size N`. `dim` is the static length the codegen read from the
 * typer's stamp on the arrow node. */
JaclVal jacl_buf_offset_checked(JaclVal buf, JaclVal idx, JaclVal dim) {
  if (jaclrt_is_error(buf)) return buf;
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx), n = jaclrt_is_i32(dim) ? jaclrt_as_i32(dim) : 0;
  if (i < 0 || i >= n) return jacl_error_msg_i("out of bounds for dimension size ", n);
  return jacl_index_get(buf, idx);
}

/* ---- structs (dynamic, name-based; typed/unboxed lowering is a later pass) ----
 * A struct instance is a traced heap cell (JACL_TAG_STRUCT over JOBJ_NODE):
 *   payload JaclVals: [0] type name (string), [1] field count (i32),
 *                     [2 + 2k] field-k name (string), [3 + 2k] field-k value.
 * All slots are JaclVals, so conservative payload tracing keeps fields alive. */
JaclVal jacl_struct_new(JaclVal typename_, JaclVal nfields) {
  int32_t n = jaclrt_is_i32(nfields) ? jaclrt_as_i32(nfields) : 0;
  if (n < 0) n = 0;
  JACL_ROOTS_1(typename_);
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_NODE, (uint32_t)((2 + 2 * n) * 8));
  JaclVal *p = (JaclVal *)jacl_obj_payload(o);
  p[0] = typename_;
  p[1] = jaclrt_i32(n);
  for (int32_t k = 0; k < n; k++) { p[2 + 2 * k] = JACL_NIL; p[3 + 2 * k] = JACL_NIL; }
  JaclVal res = jaclrt_from_ptr(JACL_TAG_STRUCT, o);
  JACL_ROOTS_END();
  return res;
}
/* Initialize field slot `idx` (construction): sets name + value in place, returns s. */
JaclVal jacl_struct_init_field(JaclVal s, JaclVal idx, JaclVal name, JaclVal value) {
  if (jaclrt_is_error(s)) return s;
  JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(s));
  int32_t n = jaclrt_as_i32(p[1]), i = jaclrt_is_i32(idx) ? jaclrt_as_i32(idx) : -1;
  if (i < 0 || i >= n) return jaclrt_error();
  p[2 + 2 * i] = name;
  p[3 + 2 * i] = value;
  return s;
}
static JaclVal *struct_field_slot(JaclVal s, JaclVal name) {
  if (jaclrt_type_index(s) != 0x12) return 0;
  JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(s));
  int32_t n = jaclrt_as_i32(p[1]);
  for (int32_t k = 0; k < n; k++)
    if (jacl_str_eq(p[2 + 2 * k], name)) return &p[3 + 2 * k];
  return 0;
}
JaclVal jacl_struct_get(JaclVal s, JaclVal name) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(name)) return name;
  if (jaclrt_type_index(s) == 0x13) return jacl_fstruct_get(s, name);
  JaclVal *slot = struct_field_slot(s, name);
  return slot ? (*slot | jaclrt_data_flags(s)) : jaclrt_error();
}
JaclVal jacl_struct_put(JaclVal s, JaclVal name, JaclVal v) {   /* in-place field mutation */
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(name)) return name;
  if (jaclrt_is_error(v)) return v;
  /* `set $p->field V` through a fat pointer: deref to the pointed-to struct, then mutate
   * its field in place. The struct is shared (stored by reference in the buffer), so the
   * write is visible through the buffer without a write-back. */
  if (jaclrt_type_index(s) == 0x1D) s = jacl_ptr_deref(s);
  if (jaclrt_type_index(s) == 0x13) return jacl_fstruct_put(s, name, v);
  JaclVal *slot = struct_field_slot(s, name);
  if (!slot) return jaclrt_error();
  *slot = v;
  return v;
}

/* A by-value snapshot of a mutable aggregate: an array/buffer is deep-copied (recursively,
 * via jacl_arr_copy), a struct gets a fresh instance with each field value copied the same
 * way; everything else (scalars, strings, vectors, maps — immutable JaclVals) is shared.
 * The non-moving mark-sweep heap keeps raw payload pointers valid across the nested allocs,
 * and every in-flight JaclVal lives in a scanned stack slot, so a mid-copy GC is safe. */
/* The mutable aggregate tags `jacl_deep_copy` copies: everything else it returns as is. */
static inline int jacl_needs_deep_copy(JaclVal v) {
  uint32_t t = jaclrt_type_index(v);
  return t == 0x1A || t == 0x12 || t == 0x13 || t == 0x1E;      /* ARR / STRUCT / FSTRUCT / FLATBUF */
}
JaclVal jacl_deep_copy(JaclVal v) {
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x1A) return jacl_arr_copy(v);
  if (t == 0x13) return jacl_fstruct_copy(v);
  if (t == 0x1E) return jacl_fbuf_copy(v);
  if (t == 0x12) {
    uint64_t flags = jaclrt_data_flags(v);
    JACL_KEEP(keep, 3);
    keep[0] = v;
    JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
    keep[1] = jacl_struct_new(p[0], p[1]);
    p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
    int32_t n = jaclrt_as_i32(p[1]);
    for (int32_t k = 0; k < n; k++) {
      p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
      keep[2] = jacl_deep_copy(p[3 + 2 * k]);           /* alloc first, then store */
      p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
      JaclVal *np = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[1]));
      np[2 + 2 * k] = p[2 + 2 * k];                     /* field name (shared string) */
      np[3 + 2 * k] = keep[2];
    }
    JACL_KEEP_RETURN(keep, keep[1] | flags);
  }
  return v;
}
/* ---- box / deref / reset — a mutable single-slot ref (over the cell object) ---- */
JaclVal jacl_box_new(JaclVal v) {
  /* `box` snapshots its argument by value: a boxed struct/buffer is independent of the
   * original, so later mutation of the source does not leak into the box. Only the two
   * mutable aggregates have anything to copy — for every other value `jacl_deep_copy`
   * is the identity, so skip the call rather than pay it per `box` (#98). */
  JaclVal c = jacl_cell_new(jacl_needs_deep_copy(v) ? jacl_deep_copy(v) : v);
  return jaclrt_from_ptr(JACL_TAG_BOX, jaclrt_as_ptr(c));
}
JaclVal jacl_box_get(JaclVal b) {
  if (jaclrt_is_error(b)) return b;
  uint32_t t = jaclrt_type_index(b);
  if (t != 0x0B && t != 0x0A && t != 0x0C) return jaclrt_error();  /* box / cell / atom */
  return jacl_cell_get(jaclrt_from_ptr(JACL_TAG_CELL, jaclrt_as_ptr(b))) | jaclrt_data_flags(b);
}
JaclVal jacl_box_set(JaclVal b, JaclVal v) {
  if (jaclrt_is_error(b)) return b;
  uint32_t t = jaclrt_type_index(b);
  if (t != 0x0B && t != 0x0A && t != 0x0C) return jaclrt_error();
  (void)jacl_cell_set(jaclrt_from_ptr(JACL_TAG_CELL, jaclrt_as_ptr(b)), v);
  return v;
}
/* `[swap B F]`'s commit (jacl #152): store NV into B iff it still holds CUR — the value the caller
 * read and applied F to — and say whether it did. False means another worker committed in between,
 * and the caller retries from its value. With a plain get-then-set, concurrent swaps on one atom lost
 * updates once the pool ran on more than one thread (gc_stress_atom: 489–499 of 500). A non-box is
 * reported as committed, so the caller's loop ends (its get already yielded the error). */
JaclVal jacl_box_cas(JaclVal b, JaclVal cur, JaclVal nv) {
  if (jaclrt_is_error(b)) return JACL_TRUE;
  uint32_t t = jaclrt_type_index(b);
  if (t != 0x0B && t != 0x0A && t != 0x0C) return JACL_TRUE;
  int64_t *slot = (int64_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(b));
  int64_t expected = (int64_t)cur;
#ifdef JACL_SINGLE_THREADED
  if (*slot != expected) return JACL_FALSE;
  *slot = (int64_t)nv;
  return JACL_TRUE;
#else
  return jaclrt_bool(__atomic_compare_exchange_n(slot, &expected, (int64_t)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
#endif
}
JaclVal jacl_is_box_v(JaclVal v) { return jaclrt_bool(jaclrt_type_index(v) == 0x0B); }
/* [sleep S] — S seconds (i32 or f32): one scheduler-owned wait to the deadline (#270 slice 2),
 * woken immediately on cancel. A suspend holds the task at the job-control point after it, so the
 * sleep keeps its deadline. Off a job fiber (non-concurrent main or generator), falls back to a
 * direct __vm_wait32 on the cancel word. */
#ifndef JACL_SINGLE_THREADED
int __vm_wait32(void *p, int expected, long timeout_ns);
static int jacl_sched_wait_timer(long timeout_ns);
#endif
/* A word nothing moves, for a bare non-fiber timed wait fallback. */
static int32_t jacl_sleep_word;

/* ---- `[timeout D { body }]` — a cooperative deadline over a body's sleeping ----
 * The scheduler is single-threaded and cooperative, so a body can only block by sleeping
 * (or awaiting). `timeout` therefore bounds the body's total SLEEP time to D: `jacl_sleep`
 * clamps against the innermost active budget and, if a sleep would overrun, marks the
 * timeout fired and returns early. When the body finishes, jacl_timeout_end yields an error
 * value if the deadline fired, otherwise the body's value. A small stack supports nesting. */
#define JACL_TIMEOUT_MAX 16
static long jacl_to_budget[JACL_TIMEOUT_MAX];   /* remaining sleep budget (ns) per level */
static int  jacl_to_fired[JACL_TIMEOUT_MAX];
static int  jacl_to_depth;
static double jacl_secs(JaclVal v) {
  if (jaclrt_is_i32(v)) return (double)jaclrt_as_i32(v);
  if (jaclrt_type_index(v) == 0x03) return (double)jaclrt_as_f32(v);
  return jacl_is_f64(v) ? jacl_num_f64(v) : -1.0;
}
JaclVal jacl_timeout_begin(JaclVal secs) {
  double s = jacl_secs(secs);
  if (jacl_to_depth < JACL_TIMEOUT_MAX) {
    jacl_to_budget[jacl_to_depth] = (s < 0) ? 0 : (long)(s * 1e9);
    jacl_to_fired[jacl_to_depth] = 0;
    jacl_to_depth++;
  }
  return JACL_NIL;
}
JaclVal jacl_timeout_end(JaclVal body_val) {
  int fired = 0;
  if (jacl_to_depth > 0) { jacl_to_depth--; fired = jacl_to_fired[jacl_to_depth]; }
  if (fired) return jaclrt_set_error(jacl_str_new("timeout", 7));
  return body_val;
}
JaclVal jacl_sleep(JaclVal secs) {
  if (jaclrt_is_error(secs)) return secs;
  double s = jacl_secs(secs);
  if (s < 0) return jaclrt_error();
  long total = (long)(s * 1e9);
  if (jacl_to_depth > 0) {                     /* clamp to the innermost timeout budget */
    int lvl = jacl_to_depth - 1;
    if (total > jacl_to_budget[lvl]) { total = jacl_to_budget[lvl]; jacl_to_fired[lvl] = 1; }
    jacl_to_budget[lvl] -= total;
  }
#ifndef JACL_SINGLE_THREADED
  if (total > 0) {
    jacl_ctl_point();                            /* stopped or cancelled before it sleeps */
    if (!jacl_sched_wait_timer(total)) {
      int32_t *cancelled = jacl_cancel_word();
      if (!__vm_atomic_load32(cancelled)) (void)__vm_wait32(cancelled, 0, total);
    }
    jacl_ctl_point();                            /* ... or while it slept */
  }
#else
  (void)jacl_sleep_word;
#endif
  return JACL_NIL;
}
/* Atoms: a mutable ref like box, tagged JACL_TAG_ATOM (deref/reset accept both). Unlike a
 * box, an atom is a 2-slot object { value, watchers }: slot 0 is the value (so box-get/set,
 * which read slot 0 of the cell, work unchanged), slot 1 holds a keyed watcher list — a
 * flat vector [k0, cb0, k1, cb1, …] in registration order, nil when empty. The whole object
 * is a JOBJ_NODE, so conservative tracing keeps both the value and the watchers alive. */
JaclVal jacl_atom_new(JaclVal v) {
  JACL_ROOTS_1(v);
  JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_NODE, (uint32_t)(2 * sizeof(int64_t)));
  int64_t *p = (int64_t *)jacl_obj_payload(o);
  p[0] = (int64_t)v;
  p[1] = (int64_t)JACL_NIL;
  JaclVal res = jaclrt_from_ptr(JACL_TAG_ATOM, o);
  JACL_ROOTS_END();
  return res;
}
JaclVal jacl_is_atom_v(JaclVal v) { return jaclrt_bool(jaclrt_type_index(v) == 0x0C); }
/* The atom's watcher list (nil for a box or a watcher-free atom). */
JaclVal jacl_atom_watchers(JaclVal a) {
  if (jaclrt_type_index(a) != 0x0C) return JACL_NIL;
  return (JaclVal)((int64_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(a)))[1];
}
static void jacl_atom_set_watchers(JaclVal a, JaclVal w) {
  ((int64_t *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(a)))[1] = (int64_t)w;
}
/* `watch $atom KEY CB` — register CB under KEY (replacing an existing KEY in place, else
 * appended so firing order follows registration order). */
JaclVal jacl_watch(JaclVal a, JaclVal key, JaclVal cb) {
  if (jaclrt_type_index(a) != 0x0C) return jaclrt_error();
  JACL_KEEP(keep, 4);
  keep[0] = a; keep[1] = key; keep[2] = cb;
  keep[3] = jacl_atom_watchers(keep[0]);
  if (jaclrt_is_nil(keep[3])) keep[3] = jacl_vec_empty();
  uint32_t n = jacl_vec_count(keep[3]);
  for (uint32_t i = 0; i + 1 < n; i += 2) {
    if (jacl_val_equal(jacl_vec_get(keep[3], i), keep[1])) { /* replace in place */
      jacl_atom_set_watchers(keep[0], jacl_vec_set(keep[3], i + 1, keep[2]));
      JACL_KEEP_RETURN(keep, jaclrt_nil());
    }
  }
  keep[3] = jacl_vec_push(keep[3], keep[1]);
  keep[3] = jacl_vec_push(keep[3], keep[2]);
  jacl_atom_set_watchers(keep[0], keep[3]);
  JACL_KEEP_RETURN(keep, jaclrt_nil());
}
/* `unwatch $atom KEY` — drop KEY's watcher; subsequent commits no longer fire it. */
JaclVal jacl_unwatch(JaclVal a, JaclVal key) {
  if (jaclrt_type_index(a) != 0x0C) return jaclrt_error();
  JACL_KEEP(keep, 4);
  keep[0] = a; keep[1] = key;
  keep[2] = jacl_atom_watchers(keep[0]);
  if (jaclrt_is_nil(keep[2])) JACL_KEEP_RETURN(keep, jaclrt_nil());
  uint32_t n = jacl_vec_count(keep[2]);
  keep[3] = jacl_vec_empty();
  for (uint32_t i = 0; i + 1 < n; i += 2) {
    if (!jacl_val_equal(jacl_vec_get(keep[2], i), keep[1])) {
      keep[3] = jacl_vec_push(keep[3], jacl_vec_get(keep[2], i));
      keep[3] = jacl_vec_push(keep[3], jacl_vec_get(keep[2], i + 1));
    }
  }
  jacl_atom_set_watchers(keep[0], keep[3]);
  JACL_KEEP_RETURN(keep, jaclrt_nil());
}
/* `[future? V]` — a spawn/parallel/race future is a job carried under the STREAM tag. */
JaclVal jacl_is_future_v(JaclVal v) { return jaclrt_bool(jaclrt_type_index(v) == 0x15); }
/* Is V a map? (0x07) — the runtime dispatch for filter/transform over a map vs a vec. */
JaclVal jacl_is_map_v(JaclVal v) { return jaclrt_bool(jaclrt_type_index(v) == 0x07); }
/* Is V a closure? (0x08) — guards an indirect call so calling a non-callable errors cleanly
 * ("cannot call") instead of reading a garbage function index. */
JaclVal jacl_is_closure_v(JaclVal v) {
  uint32_t t = jaclrt_type_index(v);
  return jaclrt_bool(t == 0x08 || t == 0x17);
}
/* The `cannot call` error for a non-callable head value. */
JaclVal jacl_cannot_call(void) { return jaclrt_set_error(jacl_str_new("cannot call", 11)); }

/* ---- ambient context (`\$ctx`) — a persistent map in a runtime global ----
 * The global holds a heap value, so it is reported as a GC root from
 * jacl_sched_mark_roots (guest-memory roots are the guest's to report). */
JaclVal jacl_ctx_cur;   /* nil until first use (nil -> empty map lazily) */
JaclVal jacl_ctx_get(void) {
  if (jaclrt_is_nil(jacl_ctx_cur)) jacl_ctx_cur = jacl_map_empty();
  return jacl_ctx_cur;
}
JaclVal jacl_ctx_swap(JaclVal m) {
  JaclVal old = jacl_ctx_get();
  jacl_ctx_cur = m;
  return old;
}
JaclVal jacl_ctx_set_field(JaclVal name, JaclVal v) {
  jacl_ctx_cur = jacl_map_set_raw(jacl_ctx_get(), name, v);
  return v;
}
/* Look up an explicitly bound capability key in `$ctx` (#369).
 * Returns 0 when `$ctx` is empty or the key is absent (fall back to the vat's default host cap).
 * Returns 1 and writes `*out` when explicitly bound (nil/false = attenuated/denied; closure/map = override). */
int jacl_ctx_cap_lookup(const char *name, uint32_t len, JaclVal *out) {
  if (jaclrt_is_nil(jacl_ctx_cur)) return 0;
  JaclVal k = jacl_str_new(name, len);
  if (!jacl_map_has(jacl_ctx_cur, k)) return 0;
  *out = jacl_map_get(jacl_ctx_cur, k);
  return 1;
}

/* ---- module globals — top-level def/mut names visible from any proc/closure ----
 * A persistent map keyed by name; like $ctx, the global holds a heap value so it is a GC
 * root (jacl_globals_mark_root, called from jacl_sched_mark_roots). */
JaclVal jacl_module_globals;   /* nil -> empty map lazily */
JaclVal jacl_global_get(JaclVal name) { return jacl_map_get(jacl_root_map(jacl_root_peek(&jacl_module_globals)), name); }
JaclVal jacl_global_set(JaclVal name, JaclVal v) {
  for (;;) {   /* replaced by compare-and-swap: parallel tasks set globals too (see jacl_root_peek) */
    JaclVal seen = jacl_root_peek(&jacl_module_globals);
    if (jacl_root_replace(&jacl_module_globals, seen, jacl_map_set_raw(jacl_root_map(seen), name, v))) return v;
  }
}

/* Widen a value to a declared wide scalar kind (typed defs): 14=i64, 15=u64, 16=f64.
 *
 * `u64` no longer has a representation of its own — the `0x0F` tag is gone (jacl #119 step 3)
 * and the dynamic tower is purely signed — so what a `u64` widening *is* has narrowed to the
 * one thing it was always really doing: a **range check**. A value in `[0, UINT64_MAX]` comes
 * back in its canonical dynamic form; anything else is a domain error. */
JaclVal jacl_widen_to(JaclVal v, JaclVal kind) {
  if (jaclrt_is_error(v) || !jaclrt_is_i32(kind)) return v;
  if (jacl_is_flagged(v)) return jacl_flagged_refusal(v);
  int32_t k = jaclrt_as_i32(kind);
  if (k == 0x10) return jacl_is_f64(v) ? v : jacl_f64_new(jacl_num_f64(v));
  if (k == 0x0F) {
    /* A negative number is not a u64, and reinterpreting its bits would answer
     * 18446744073709551611 for `def u64 x [- 0 5]`. Same ruling as the narrowing crossing
     * below — a domain error, not a different number.
     *
     * The bigint case reads the *value*, not the header. The old guard
     * (`jacl_is_anyint(v) && jacl_int_val(v) < 0`) read the `JaclBig` header instead, which
     * for a negative bigint is positive, so the one case it was about was the one it let
     * through (jacl #138). Now a positive bigint in (INT64_MAX, UINT64_MAX] is *in range* and
     * is already its own canonical dynamic form, so it passes through unchanged — that is
     * #119 step 5, the conversion the old blanket refusal gave way to. */
    if (jacl_is_bigint(v)) {
      uint64_t u;
      return jacl_big_to_u64(v, &u) ? v : jaclrt_set_error(jaclrt_i32(0));
    }
    { int64_t n;
      if (jacl_int_val_checked(v, &n) && n < 0) return jaclrt_set_error(jaclrt_i32(0)); }
    if (jacl_is_anyfloat(v) && jacl_num_f64(v) < 0) return jaclrt_set_error(jaclrt_i32(0));
    return v;                  /* in range, and already canonical */
  }
  if (k == 0x0E) {
    /* A bigint fits no i64 cell: canonical form means its magnitude exceeds what an i64 holds
     * (#107). It used to reach the bare `return v` below and end up *inside* the static
     * binding (jacl #138); a domain error now. */
    if (jacl_is_bigint(v)) return jaclrt_set_error(jaclrt_i32(0));
    if (jacl_is_iwide(v)) return v;
    if (jaclrt_is_i32(v)) return jacl_wide_new(0x0E, (int64_t)jaclrt_as_i32(v));
  }
  return v;
}
/* [to T V] — the explicit crossing from `dyn` into a static width, and the one place the
 * integer model could leak. A `dyn`'s whole contract is that its width is not observable, so
 * it must not become a *different number* by being stored: a value the target cannot hold is
 * a **domain error** — the same class, and the same shape, `jacl_div` returns for a zero
 * divisor — never a truncation (jacl #116). It used to be a truncation:
 * `[to "i32" 5000000000]` quietly answered 705032704.
 *
 * Dropping a float's *fractional* part is a different operation and stays: `[to "i32" 3.9]`
 * is 3, as a float-to-int conversion means everywhere. What is refused is a float whose
 * *magnitude* the target cannot hold, and a non-finite one — both of which are undefined
 * behaviour to convert in C, not merely lossy, so the check has to happen in double
 * arithmetic before the cast rather than after it.
 *
 * `u64`'s range is the full `[0, UINT64_MAX]` (jacl #119 step 4). It used to stop at
 * `INT64_MAX`, and that cap was load-bearing while `u64` was a *tagged* type computed with
 * signed ops: it was the only thing keeping the wrong `/ % < >` answers out of reach. Now that
 * `u64` is a static raw type with its own unsigned lowering, the cap has nothing left to
 * protect, and its top half is reachable — as a bigint, which is what the whole range means in
 * a signed tower. The check below therefore runs in `uint64_t` for that one target. */
JaclVal jacl_to_cast(JaclVal v, JaclVal tname) {
  if (jaclrt_is_error(v)) return v;
  /* A tainted or secret value cannot become a statically typed one (jacl #95): the target
   * representation has no bits for the flag, so allowing the cast would launder it into a
   * plain number. */
  if (jacl_is_flagged(v)) return jacl_flagged_refusal(v);
  char tn[16];
  uint32_t tl = jacl_str_len(tname);
  if (tl > sizeof tn - 1) tl = sizeof tn - 1;
  jacl_str_bytes(tname, tn, sizeof tn);
  if (tl == 3 && !memcmp(tn, "str", 3)) return jacl_to_string(v);
  if (tl == 3 && !memcmp(tn, "f64", 3)) return jacl_f64_new(jacl_num_f64(v));
  if (tl == 3 && !memcmp(tn, "f32", 3)) return jaclrt_f32v((float)jacl_num_f64(v));

  /* `u64` is handled apart because its upper bound does not fit an `int64_t`. Everything about
   * it is the same rule — refuse what the target cannot hold — read in `uint64_t`. */
  if (tl == 3 && !memcmp(tn, "u64", 3)) {
    if (jacl_is_anyfloat(v)) {
      double d = jacl_num_f64(v);
      /* 2^64 written out, and `d < 2^64` rather than `d <= (double)UINT64_MAX`: that constant
       * rounds *up* to 2^64, so the inclusive form would admit a value one past the end. NaN
       * fails both comparisons, which is why the test is written positively. */
      if (!(d >= 0.0 && d < 18446744073709551616.0)) return jaclrt_set_error(jaclrt_i32(0));
      return jacl_u64_box((int64_t)(uint64_t)d);
    }
    { int64_t n;
      if (jacl_int_val_checked(v, &n))
        return n < 0 ? jaclrt_set_error(jaclrt_i32(0)) : jacl_u64_box(n); }
    if (jacl_is_bigint(v)) {
      /* In range now (#119 step 5) — and a bigint in (INT64_MAX, UINT64_MAX] is already its
       * own canonical dynamic form, so this is a check rather than a conversion. */
      uint64_t u;
      return jacl_big_to_u64(v, &u) ? v : jaclrt_set_error(jaclrt_i32(0));
    }
    return jaclrt_error();                 /* not a number: not a narrowing question */
  }

  int64_t  lo, hi;
  uint32_t tidx;
  if      (tl == 2 && !memcmp(tn, "i8",  2)) { lo = INT8_MIN;  hi = INT8_MAX;  tidx = 0x02; }
  else if (tl == 2 && !memcmp(tn, "u8",  2)) { lo = 0;         hi = UINT8_MAX; tidx = 0x02; }
  else if (tl == 3 && !memcmp(tn, "i16", 3)) { lo = INT16_MIN; hi = INT16_MAX; tidx = 0x02; }
  else if (tl == 3 && !memcmp(tn, "u16", 3)) { lo = 0;         hi = UINT16_MAX; tidx = 0x02; }
  else if (tl == 3 && !memcmp(tn, "i32", 3)) { lo = INT32_MIN; hi = INT32_MAX; tidx = 0x02; }
  else if (tl == 3 && !memcmp(tn, "u32", 3)) { lo = 0;         hi = UINT32_MAX; tidx = 0; }
  else if (tl == 3 && !memcmp(tn, "i64", 3)) { lo = INT64_MIN; hi = INT64_MAX; tidx = 0x0E; }
  else return jaclrt_error();

  int64_t x;
  if (jacl_is_anyfloat(v)) {
    double d = jacl_num_f64(v);
    /* `(double)hi + 1.0` rather than `d <= (double)hi`: (double)INT64_MAX rounds *up* to
     * 2^63, so the inclusive form would admit a value one past the end. NaN fails both
     * comparisons, which is why the test is written positively. */
    if (!(d >= (double)lo && d < (double)hi + 1.0))
      return jaclrt_set_error(jaclrt_i32(0));
    x = (int64_t)d;
  } else if (jacl_int_val_checked(v, &x)) {
    if (x < lo || x > hi) return jaclrt_set_error(jaclrt_i32(0));
  } else if (jacl_is_bigint(v)) {
    /* Neither `i32` nor `i64` (nor any narrower width) can hold a bigint, and canonical form is
     * what makes that a rule rather than a guess: a value an i64 could hold is never a bigint
     * (#107), so its magnitude necessarily exceeds i64's, and every narrower width's. A domain
     * error, the same answer an out-of-range i64 gets.
     *
     * This used to fall into the `is_anyint` branch above and read the bigint's header as its
     * value (#138): `[to "i64" 18446744073709551615]` answered 8589934593 instead of
     * refusing. The `i32` case did refuse, but only because that garbage happened to exceed
     * INT32_MAX — the right answer for the wrong reason.
     *
     * `u64` no longer reaches here: its whole range, bigint half included, is settled above. */
    return jaclrt_set_error(jaclrt_i32(0));
  } else {
    return jaclrt_error();                 /* not a number: not a narrowing question */
  }
  if (tidx == 0)    return jacl_int_result(x);     /* u32: inline i32 or boxed i64 (#296) */
  if (tidx == 0x02) return jaclrt_i32((int32_t)x);
  return jacl_wide_new(tidx, x);           /* explicit widening keeps the form asked for */
}

/* [lines S] — split a string on newlines into a vector of strings. Reads the string's bytes in
 * place, so a string of any length splits whole: the GC does not move them, and `s` stays a root
 * across each allocation because its bytes are looked up again after it. */
JaclVal jacl_lines(JaclVal s) {
  if (jaclrt_is_error(s)) return s;
  if (!jaclrt_is_string(s)) return jaclrt_error();
  char inl[8];
  uint32_t len = jacl_str_len(s);
  JACL_KEEP(keep, 3);
  keep[0] = s;
  keep[1] = jacl_vec_empty();
  uint32_t start = 0;
  for (uint32_t i = 0; i <= len; i++) {
    const char *buf = str_bytes_at(keep[0], inl);
    if (i == len || buf[i] == '\n') {
      uint32_t end = i;
      if (end > start && buf[end - 1] == '\r') end--;   /* strip a trailing CR (CRLF) */
      keep[2] = jacl_str_new(buf + start, end - start);
      keep[1] = jacl_vec_push(keep[1], keep[2]);
      start = i + 1;
    }
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}

/* A failed `[assert PRED]`'s value: PRED's own error if it is one, else an error carrying MSG
 * ("assertion failed: <source>"). Codegen tests PRED inline and calls this only when it fails. */
JaclVal jacl_assert_failed(JaclVal v, JaclVal msg) {
  return jaclrt_is_error(v) ? v : jacl_error_new(msg);
}
/* [panic MSG] — halt with a message. The reference emits OP_PANIC (unconditional halt);
 * the TEMEN backend surfaces it as an error value carrying the message, which the
 * statement-position auto-return then propagates out of the job. `assert` (a prelude
 * macro) expands to `[if PRED {} { panic "assertion failed: …" }]`, so panic is only
 * reached on a failed predicate — the passing corpus never exercises it. */
JaclVal jacl_panic(JaclVal msg) {
  if (jaclrt_is_error(msg)) return msg;
  return jacl_error_new(msg);
}
/* [range A B] as a value: the vector [A, B) of i32s (for `for`/transform sources). */
/* Re-tag a vector as a TYPED vector (`[Vec T]`) — same root cell, distinct tag so it prints
 * comma-style. A non-vector passes through unchanged. */
JaclVal jacl_tvec_mark(JaclVal v) {
  if (jaclrt_type_index(v) != 0x06) return v;
  return jaclrt_from_ptr(JACL_TAG_TVEC, jaclrt_as_ptr(v));
}
JaclVal jacl_range_vec(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (!jaclrt_is_i32(a) || !jaclrt_is_i32(b)) return jaclrt_error();
  int32_t lo = jaclrt_as_i32(a), hi = jaclrt_as_i32(b);
  JACL_KEEP(keep, 1);
  keep[0] = jacl_vec_empty();
  for (int32_t i = lo; i < hi; i++) keep[0] = jacl_vec_push(keep[0], jaclrt_i32(i));
  JACL_KEEP_RETURN(keep, jacl_tvec_mark(keep[0]));   /* range produces a typed [Vec i64] */
}
/* [assert-type V T] — dynamic type assertion: V when it matches the named type,
 * an error otherwise. (The old compiler proves many of these statically; the
 * dynamic check preserves the passing corpus behavior.) */
static int type_name_matches(JaclVal v, const char *tn, uint32_t tl) {
  uint32_t t = jaclrt_type_index(v);
  if (tl == 3 && !memcmp(tn, "str", 3)) return t == 0x04 || t == 0x05 || t == 0x14;
  if (tl == 3 && !memcmp(tn, "i32", 3)) return t == 0x02;
  if (tl == 3 && !memcmp(tn, "f32", 3)) return t == 0x03;
  if (tl == 3 && !memcmp(tn, "f64", 3)) return t == 0x03 || t == 0x10;
  if (tl == 3 && !memcmp(tn, "i64", 3)) return t == 0x02 || t == 0x0E;
  /* `u64` has no dynamic representation of its own any more (jacl #119 step 3), so the only
   * thing a tagged value can still be checked against is the range: a non-negative integer
   * anywhere in the signed tower, bigint half included. (A static `u64` is a compile-time fact
   * the typer settles; this is the residual runtime check — see jacl #118 on whether it should
   * exist at all.) */
  if (tl == 3 && !memcmp(tn, "u64", 3)) {
    if (t == 0x09) { uint64_t u; return jacl_big_to_u64(v, &u); }
    int64_t n;
    return jacl_int_val_checked(v, &n) && n >= 0;
  }
  if (tl == 3 && !memcmp(tn, "vec", 3)) return t == 0x06;
  if (tl == 3 && !memcmp(tn, "map", 3)) return t == 0x07;
  if (tl == 3 && !memcmp(tn, "arr", 3)) return t == 0x1A;
  if (tl == 3 && !memcmp(tn, "dyn", 3)) return 1;
  if (tl == 4 && !memcmp(tn, "bool", 4)) return t == 0x01;
  if (tl == 3 && !memcmp(tn, "nil", 3)) return t == 0x00;
  return 1;   /* unknown names (struct types, compounds): accept */
}
JaclVal jacl_assert_type(JaclVal v, JaclVal tname) {
  if (jaclrt_is_error(v)) return v;
  char tn[32];
  uint32_t tl = jacl_str_len(tname);
  if (tl > sizeof tn - 1) tl = sizeof tn - 1;
  jacl_str_bytes(tname, tn, sizeof tn);
  return type_name_matches(v, tn, tl) ? v : jaclrt_error();
}

/* `[?. V KEY]` — optional chaining: nil short-circuits to nil, a map reads the entry
 * (missing key -> nil), and any other indexable/record value falls through to the
 * dynamic dot. (Structs are a compile error in the old VM — `use -> instead`; here a
 * struct value yields an error at runtime.) */
JaclVal jacl_qdot(JaclVal v, JaclVal key) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_nil(v)) return jaclrt_nil();
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x07) return jacl_map_get(v, key);   /* map: value or nil */
  if (t == 0x12) return jaclrt_error();          /* struct: -> is required */
  return jacl_dot_dyn(v, key);
}

/* Dynamic dot: `\$v->\$k` — an i32 key indexes (buf/arr/vec), a string key reads a
 * field/entry (struct/map). */
JaclVal jacl_dot_dyn(JaclVal v, JaclVal k) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(k)) return k;
  if (jaclrt_is_i32(k)) return jacl_index_get(v, k);
  return jacl_field_get(v, k);
}
JaclVal jacl_dot_dyn_set(JaclVal v, JaclVal k, JaclVal nv) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(k)) return k;
  if (jaclrt_is_error(nv)) return nv;
  if (jaclrt_is_i32(k)) return jacl_arr_set_at(v, k, nv);
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x12) return jacl_struct_put(v, k, nv);
  if (t == 0x13) return jacl_fstruct_put(v, k, nv);
  return jaclrt_error();
}
/* Destructuring accessor: a named `{a, b}` pattern binds by FIELD on a struct/map but
 * POSITIONALLY (by index) on a vector/array, so the codegen passes both the field name
 * and the pattern position and the runtime picks by the value's type. */
JaclVal jacl_field_or_index(JaclVal v, JaclVal name, JaclVal idx) {
  if (jaclrt_is_error(v)) return v;
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x06 || t == 0x1A || t == 0x1E || t == 0x16) return jacl_index_get(v, idx);   /* vector / array / buf / slice */
  return jacl_field_get(v, name);                              /* struct / map */
}
/* Named-field access across record-like values: struct field or map entry (string key). */
JaclVal jacl_field_get(JaclVal v, JaclVal name) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(name)) return name;
  if (jaclrt_type_index(v) == 0x1D) v = jacl_ptr_deref(v);  /* `$p->field` through a fat ptr */
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x12) return jacl_struct_get(v, name);
  if (t == 0x13) return jacl_fstruct_get(v, name);
  if (t == 0x07) return jacl_map_get(v, name);
  return jaclrt_error();
}
/* `def {a, ..rest} V`'s rest (#280): of a struct or a map, a map of its fields (entries) whose
 * names are not among `names`, the ones the pattern binds itself; of a vector or an array, its
 * elements from `start` on. */
JaclVal jacl_destructure_rest(JaclVal v, JaclVal start, JaclVal names) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(v) == 0x1D) v = jacl_ptr_deref(v);
  uint32_t t = jaclrt_type_index(v);
  int32_t nn = jaclrt_as_i32(jacl_len(names));
  if (t == 0x07) {
    JACL_KEEP(keep, 2);
    keep[0] = v; keep[1] = names;
    for (int32_t i = 0; i < nn; i++) keep[0] = jacl_map_remove(keep[0], jacl_vec_get_at(keep[1], jaclrt_i32(i)));
    JACL_KEEP_RETURN(keep, keep[0]);
  }
  if (t == 0x12) {
    JACL_KEEP(keep, 3);
    keep[0] = v; keep[1] = names;
    keep[2] = jacl_map_empty();
    JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
    int32_t nf = jaclrt_as_i32(p[1]);
    for (int32_t f = 0; f < nf; f++) {
      p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(keep[0]));
      int named = 0;
      for (int32_t i = 0; i < nn && !named; i++)
        named = jacl_str_eq(jacl_vec_get_at(keep[1], jaclrt_i32(i)), p[2 + 2 * f]);
      if (!named) keep[2] = jacl_map_set(keep[2], p[2 + 2 * f], p[3 + 2 * f]);
    }
    JACL_KEEP_RETURN(keep, keep[2]);
  }
  if (t == 0x13) return jacl_fstruct_destructure_rest(v, names, nn);
  return jacl_vec_slice(v, start, jaclrt_i32(0x3fffffff));
}
JaclVal jacl_vec_set_at(JaclVal v, JaclVal idx, JaclVal elem) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_type_index(idx) != 0x02) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (i < 0) return jacl_error_msg_i("vec-set: negative index ", i);
  return jacl_vec_set(v, (uint32_t)i, elem);
}
/* `[vec-push V E]` — error-propagating push wrapper (the core jacl_vec_push is also
 * used to build literals / accumulate results, where inputs are never errors, so the
 * propagation lives here on the builtin edge). */
JaclVal jacl_vec_push_v(JaclVal v, JaclVal elem) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(elem)) return elem;
  uint32_t tv = jaclrt_type_index(v);
  if (tv != 0x06 && tv != 0x1B) return jaclrt_error();   /* dynamic or typed vec */
  return jacl_vec_push(v, elem);
}
/* `[vec-slice V START END]` — a fresh vector of V[START..END) (half-open). START/END
 * are clamped to [0, len]; START past END yields an empty vector. */
JaclVal jacl_vec_slice(JaclVal v, JaclVal start, JaclVal end) {
  if (jaclrt_is_error(v)) return v;
  if (jaclrt_is_error(start)) return start;
  if (jaclrt_is_error(end)) return end;
  { uint32_t tv = jaclrt_type_index(v);
    if ((tv != 0x06 && tv != 0x1B) || !jaclrt_is_i32(start) || !jaclrt_is_i32(end))
      return jaclrt_error(); }                             /* dynamic or typed vec */
  int32_t n = (int32_t)jacl_vec_count(v);
  int32_t s = jaclrt_as_i32(start), e = jaclrt_as_i32(end);
  if (s < 0) s = 0;
  if (e > n) e = n;
  uint64_t flags = jaclrt_data_flags(v);
  JACL_KEEP(keep, 2);
  keep[0] = v;
  keep[1] = jacl_vec_empty();
  for (int32_t i = s; i < e; i++) keep[1] = jacl_vec_push(keep[1], jacl_vec_get(keep[0], (uint32_t)i));
  JACL_KEEP_RETURN(keep, keep[1] | flags);
}
/* `[index X i]` — a string yields its i-th byte as a 1-char string; a vector/arr
 * yields element i. `[slice X a b]` — a string yields the substring, a vector the
 * sub-vector. Dispatched on X's runtime type so one head serves both. */
JaclVal jacl_index_op(JaclVal x, JaclVal idx) {
  if (jaclrt_is_error(x)) return x;
  if (jaclrt_is_string(x)) return jacl_str_index(x, idx);
  return jacl_index_get(x, idx);
}
JaclVal jacl_slice_op(JaclVal x, JaclVal a, JaclVal b) {
  if (jaclrt_is_error(x)) return x;
  if (jaclrt_is_string(x)) return jacl_str_slice(x, a, b);
  return jacl_vec_slice(x, a, b);
}
/* `[arr-push A E]` — push and return the NEW length (the old VM's arr-push value),
 * unlike the core jacl_arr_push which returns the array for internal chaining. */
JaclVal jacl_arr_push_v(JaclVal a, JaclVal e) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(e)) return e;
  JaclVal r = jacl_arr_push(a, e);
  if (jaclrt_is_error(r)) return r;
  return jaclrt_i32((int32_t)jacl_arr_count(a));
}
/* ---- buffer pointers (fat pointer over an array-backed buffer) ----
 * `addr $buf->i` yields a pointer = a small 2-slot object { base, offset }; ptr-deref
 * reads base[offset]; ptr-offset advances the offset. On the TEMEN backend buffers are
 * JaclVal arrays (not raw memory), so a pointer carries (array, index) rather than a
 * machine address — enough to walk a buffer's elements the way a C extern would. The
 * object is a 2-element vector internally (traced, so the base survives GC). */
JaclVal jacl_addr_of(JaclVal base, JaclVal idx) {
  if (jaclrt_is_error(base)) return base;
  if (jaclrt_is_error(idx)) return idx;
  if (jaclrt_type_index(base) == 0x1E) return jacl_fbuf_addr(base, idx);  /* flat buffer: real addr */
  if (jaclrt_type_index(base) == 0x1F) return jacl_fptr_offset(base, idx); /* &($p->i): stride the fptr */
  if (jaclrt_type_index(base) == 0x13) return jacl_fstruct_addr_field(base, idx);
  JACL_KEEP(keep, 2);
  keep[0] = base;
  keep[1] = jacl_vec_empty();
  keep[1] = jacl_vec_push(keep[1], keep[0]);
  keep[1] = jacl_vec_push(keep[1], jaclrt_is_i32(idx) ? idx : jaclrt_i32(0));
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_FATPTR, jaclrt_as_ptr(keep[1])));
}
/* Read a fat pointer's { base, offset } (accepts both the tagged 0x1D form and, for
 * back-compat, a bare 2-slot 0x06 vector). Returns 0 on a non-pointer input. */
int jacl_fatptr_parts(JaclVal p, JaclVal *base, JaclVal *off) {
  uint32_t t = jaclrt_type_index(p);
  if (t != 0x1D && t != 0x06) return 0;
  JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(p));
  *base = jacl_vec_get(vec, 0);
  *off = jacl_vec_get(vec, 1);
  return 1;
}
JaclVal jacl_ptr_deref(JaclVal p) {
  if (jaclrt_is_error(p)) return p;
  if (jaclrt_type_index(p) == 0x1F) return jacl_fptr_deref(p);   /* flat pointer: raw load */
  if (jaclrt_type_index(p) == 0x1E) return jacl_fbuf_get(p, jaclrt_i32(0));  /* decayed flat buf */
  /* A buffer that decayed to a pointer at a proc-param boundary arrives as the bare
   * array (0x1A) — deref reads element 0 (C-style decay: the pointer is `&buf[0]`). */
  if (jaclrt_type_index(p) == 0x1A) return jacl_arr_get(p, 0);
  JaclVal base, off;
  if (!jacl_fatptr_parts(p, &base, &off)) return jaclrt_error();
  return jacl_index_get(base, off);
}
JaclVal jacl_ptr_offset(JaclVal p, JaclVal n) {
  if (jaclrt_is_error(p)) return p;
  if (jaclrt_is_error(n)) return n;
  if (jaclrt_type_index(p) == 0x1F) return jacl_fptr_offset(p, n);   /* flat pointer: raw stride */
  if (jaclrt_type_index(p) == 0x1E) return jacl_fbuf_addr(p, n);   /* decayed flat buf: &buf[n] */
  if (!jaclrt_is_i32(n)) return jaclrt_error();
  JaclVal base, off;
  if (jaclrt_type_index(p) == 0x1A) { base = p; off = jaclrt_i32(0); }   /* decayed buffer */
  else if (!jacl_fatptr_parts(p, &base, &off)) return jaclrt_error();
  JaclVal noff = jaclrt_i32(jaclrt_as_i32(off) + jaclrt_as_i32(n));
  JACL_KEEP(keep, 2);
  keep[0] = base;
  keep[1] = jacl_vec_empty();
  keep[1] = jacl_vec_push(keep[1], keep[0]);
  keep[1] = jacl_vec_push(keep[1], noff);
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_FATPTR, jaclrt_as_ptr(keep[1])));
}
/* ---- typed pointers (ptr-cast / ptr-null) ----
 * A `[Ptr T]` produced by ptr-cast/ptr-null wraps a raw u64 address as an opaque handle
 * that round-trips through ptr-addr and prints `Ptr<T>(0xADDR)`. Unlike an addr-of fat
 * pointer (base+offset into a buffer), it is never deref'd — the address is a bare number.
 * Represented as a 2-slot vector { address, pointee-name(string) } tagged JACL_TAG_PTR so
 * print can recover both the address and the pointee type name recorded at the cast site. */
JaclVal jacl_ptr_cast(JaclVal addr, JaclVal name) {
  if (jaclrt_is_error(addr)) return addr;
  JACL_KEEP(keep, 3);
  keep[0] = addr; keep[1] = name;
  keep[2] = jacl_vec_empty();
  keep[2] = jacl_vec_push(keep[2], keep[0]);
  keep[2] = jacl_vec_push(keep[2], keep[1]);
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_PTR, jaclrt_as_ptr(keep[2])));
}
JaclVal jacl_ptr_addr(JaclVal p) {
  if (jaclrt_is_error(p)) return p;
  uint32_t t = jaclrt_type_index(p);
  if (t == 0x1F || t == 0x1E || t == 0x13 || t == 0x16) return jacl_fptr_raw(p);
  if (t != 0x1C) return p;   /* already a raw address (untyped/decayed) */
  JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(p));
  return jacl_vec_get(vec, 0);
}
/* ---- proc-signature registry (runtime introspection) ----
 * Printing a proc value / closure shows its signature (`<proc add(i64, i64) -> i64>`).
 * The signature is fully known at compile time, so the codegen registers a formatted
 * string keyed by the closure's TEMEN function index (fnref) at each creation site; print
 * looks it up by the fnref stashed in the closure. A map keyed by i32(fnref); the global
 * is a GC root (jacl_sched_mark_roots). */
JaclVal jacl_proc_sigs;
/* Called each time a proc or closure value is made — in a loop, from every worker at once (jacl
 * #167). A function's signature never changes, so a registered one is left alone: after the first,
 * registration is a read. The first goes through the root's compare-and-swap (see jacl_root_peek). */
JaclVal jacl_proc_sig_register(JaclVal fnref, JaclVal sig) {
  JaclVal key = jaclrt_i32((int32_t)(uint64_t)fnref);
  for (;;) {
    JaclVal seen = jacl_root_peek(&jacl_proc_sigs);
    JaclVal map = jacl_root_map(seen);
    if (!jaclrt_is_nil(jacl_map_get(map, key))) return jaclrt_nil();
    if (jacl_root_replace(&jacl_proc_sigs, seen, jacl_map_set(map, key, sig))) return jaclrt_nil();
  }
}
JaclVal jacl_proc_sig_get(JaclVal fnref) {
  JaclVal seen = jacl_root_peek(&jacl_proc_sigs);
  if (jaclrt_is_nil(seen)) return jaclrt_nil();
  return jacl_map_get(seen, jaclrt_i32((int32_t)(uint64_t)fnref));
}
/* #215: the REPL has freed the slot, and the function it goes to next registers its own. */
JaclVal jacl_proc_sig_forget(JaclVal fnref) {
  JaclVal key = jaclrt_i32((int32_t)(uint64_t)fnref);
  for (;;) {
    JaclVal seen = jacl_root_peek(&jacl_proc_sigs);
    JaclVal map = jacl_root_map(seen);
    if (jaclrt_is_nil(jacl_map_get(map, key))) return jaclrt_nil();
    if (jacl_root_replace(&jacl_proc_sigs, seen, jacl_map_remove(map, key))) return jaclrt_nil();
  }
}

/* ---- call-stack trace capture (for `[stack-trace]`) ----
 * A shadow call stack of (proc-name, current-line) frames, maintained ONLY when the
 * program uses `[stack-trace]` (the codegen gates the instrumentation). The codegen pushes
 * a frame at each proc entry, sets the top frame's line before each call, and `error`
 * snapshots the whole stack into jacl_last_trace, which `[stack-trace]` returns. Depth is a
 * plain counter (may exceed the cap); array writes are bounded so deep recursion truncates
 * the trace rather than corrupting memory. The name strings + snapshot are GC roots. */
#define JACL_TRACE_MAX 256
static JaclVal jacl_trace_names[JACL_TRACE_MAX];
static int32_t jacl_trace_lines[JACL_TRACE_MAX];
static int32_t jacl_trace_depth_;
JaclVal jacl_last_trace;
JaclVal jacl_trace_push(JaclVal name) {
  if (jacl_trace_depth_ >= 0 && jacl_trace_depth_ < JACL_TRACE_MAX) {
    jacl_trace_names[jacl_trace_depth_] = name;
    jacl_trace_lines[jacl_trace_depth_] = 0;
  }
  jacl_trace_depth_++;
  return jaclrt_nil();
}
JaclVal jacl_trace_line(JaclVal line) {
  int32_t d = jacl_trace_depth_ - 1;
  if (d >= 0 && d < JACL_TRACE_MAX) jacl_trace_lines[d] = jaclrt_as_i32(line);
  return jaclrt_nil();
}
JaclVal jacl_trace_snapshot(void) {
  char buf[2048]; uint32_t o = 0;
  int32_t n = jacl_trace_depth_ < JACL_TRACE_MAX ? jacl_trace_depth_ : JACL_TRACE_MAX;
  for (int32_t i = n - 1; i >= 0; i--) {                    /* innermost frame first */
    if (o && o < sizeof buf) buf[o++] = '\n';
    const char *at = "  at ";
    for (int k = 0; k < 5 && o < sizeof buf; k++) buf[o++] = at[k];
    JaclVal name = jacl_trace_names[i];
    if (jaclrt_is_string(name)) {
      char nb[256]; uint32_t nl = jacl_str_len(name);
      if (nl > sizeof nb) nl = sizeof nb;
      jacl_str_bytes(name, nb, sizeof nb);
      for (uint32_t k = 0; k < nl && o < sizeof buf; k++) buf[o++] = nb[k];
    }
    const char *ln = " (line ";
    for (int k = 0; k < 7 && o < sizeof buf; k++) buf[o++] = ln[k];
    char db[12]; int dn = 0; int32_t v = jacl_trace_lines[i];
    if (v == 0) db[dn++] = '0';
    while (v > 0 && dn < 12) { db[dn++] = (char)('0' + v % 10); v /= 10; }
    for (int k = dn - 1; k >= 0 && o < sizeof buf; k--) buf[o++] = db[k];
    if (o < sizeof buf) buf[o++] = ')';
  }
  jacl_last_trace = jacl_str_new(buf, o);
  return jaclrt_nil();
}
/* `[stack-trace]` — the most recently captured trace, or "" if no error has been raised. */
JaclVal jacl_stack_trace(void) {
  return jaclrt_is_string(jacl_last_trace) ? jacl_last_trace : jacl_str_new("", 0);
}
/* Mark the shadow stack's name strings + the last snapshot (called from mark_roots). */
void jacl_trace_mark_roots(void) {
  int32_t n = jacl_trace_depth_ < JACL_TRACE_MAX ? jacl_trace_depth_ : JACL_TRACE_MAX;
  for (int32_t i = 0; i < n; i++) jacl_gc_mark(jacl_trace_names[i]);
  jacl_gc_mark(jacl_last_trace);
}
/* `[first C]` — the first element of a vector/arr/map (nil-safe via iter accessor). */
JaclVal jacl_first(JaclVal c) {
  if (jaclrt_is_error(c)) return c;
  return jacl_iter_val_at(c, jaclrt_i32(0));
}
/* Left-fold an arithmetic operator over a collection's elements — the runtime side of
 * spreading a vector into a variadic operator call (`[+ ..$v]` -> reduce). `opid`
 * selects add/sub/mul/div/mod; an empty collection yields the additive identity for +
 * (0) and an error otherwise (matching a nullary operator). */
JaclVal jacl_vec_reduce(JaclVal c, JaclVal opid) {
  if (jaclrt_is_error(c)) return c;
  if (!jaclrt_is_i32(opid)) return jaclrt_error();
  int32_t op = jaclrt_as_i32(opid);
  uint32_t t = jaclrt_type_index(c);
  JACL_KEEP(keep, 3);
  keep[0] = c;
  int have = 0;
  if (t == 0x15) {                                       /* generator/stream: drain + fold */
    while (1) {
      keep[2] = jacl_gen_next(keep[0]);
      JaclVal d = jacl_gen_done(keep[0]);
      if (jaclrt_is_bool(d) && jaclrt_as_bool(d)) break; /* done: e is the return, not a value */
      if (!have) { keep[1] = keep[2]; have = 1; continue; }
      switch (op) {
        case 0: keep[1] = jacl_add(keep[1], keep[2]); break;
        case 1: keep[1] = jacl_sub(keep[1], keep[2]); break;
        case 2: keep[1] = jacl_mul(keep[1], keep[2]); break;
        case 3: keep[1] = jacl_div(keep[1], keep[2]); break;
        case 4: keep[1] = jacl_mod(keep[1], keep[2]); break;
        default: JACL_KEEP_RETURN(keep, jaclrt_error());
      }
      if (jaclrt_is_error(keep[1])) JACL_KEEP_RETURN(keep, keep[1]);
    }
    JACL_KEEP_RETURN(keep, have ? keep[1] : (op == 0 ? jaclrt_i32(0) : jaclrt_error()));
  }
  if (t != 0x06 && t != 0x1A) JACL_KEEP_RETURN(keep, jaclrt_error()); /* else vectors / arrays only */
  uint32_t n = t == 0x1A ? jacl_arr_count(keep[0]) : jacl_vec_count(keep[0]);
  if (n == 0) JACL_KEEP_RETURN(keep, op == 0 ? jaclrt_i32(0) : jaclrt_error());
  keep[1] = jacl_iter_val_at(keep[0], jaclrt_i32(0));
  for (uint32_t i = 1; i < n; i++) {
    keep[2] = jacl_iter_val_at(keep[0], jaclrt_i32((int32_t)i));
    switch (op) {
      case 0: keep[1] = jacl_add(keep[1], keep[2]); break;
      case 1: keep[1] = jacl_sub(keep[1], keep[2]); break;
      case 2: keep[1] = jacl_mul(keep[1], keep[2]); break;
      case 3: keep[1] = jacl_div(keep[1], keep[2]); break;
      case 4: keep[1] = jacl_mod(keep[1], keep[2]); break;
      default: JACL_KEEP_RETURN(keep, jaclrt_error());
    }
    if (jaclrt_is_error(keep[1])) JACL_KEEP_RETURN(keep, keep[1]);
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}
/* for-over-collection accessors: the i-th VALUE and KEY of any iterable. A vector/arr
 * yields (index -> element) with the index itself as the key; a map yields its i-th
 * (key, value) entry in deterministic HAMT order (stable across the two calls, so a
 * two-name `for $m k v` binds a consistent pair). */
JaclVal jacl_iter_val_at(JaclVal c, JaclVal idx) {
  if (jaclrt_is_error(c)) return c;
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (jaclrt_type_index(c) == 0x07) {                    /* MAP: i-th value */
    JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
    uint32_t n = jacl_map_entries(c, ks, vs, JACL_EQ_MAP_CAP);
    if (i < 0 || (uint32_t)i >= n) return jaclrt_error();
    return vs[i];
  }
  return jacl_index_get(c, idx);                          /* vec / arr element */
}
JaclVal jacl_iter_key_at(JaclVal c, JaclVal idx) {
  if (jaclrt_is_error(c)) return c;
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (jaclrt_type_index(c) == 0x07) {                    /* MAP: i-th key */
    JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
    uint32_t n = jacl_map_entries(c, ks, vs, JACL_EQ_MAP_CAP);
    if (i < 0 || (uint32_t)i >= n) return jaclrt_error();
    return ks[i];
  }
  return idx;                                             /* vec / arr: key is the index */
}
/* `[range-inclusive A B]` — [A, B] as a vector (the closed-interval sibling of range). */
JaclVal jacl_range_inclusive(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  if (!jaclrt_is_i32(a) || !jaclrt_is_i32(b)) return jaclrt_error();
  int32_t lo = jaclrt_as_i32(a), hi = jaclrt_as_i32(b);
  JACL_KEEP(keep, 1);
  keep[0] = jacl_vec_empty();
  for (int32_t i = lo; i <= hi; i++) keep[0] = jacl_vec_push(keep[0], jaclrt_i32(i));
  JACL_KEEP_RETURN(keep, jacl_tvec_mark(keep[0]));   /* range-inclusive produces a typed [Vec i64] */
}
JaclVal jacl_map_keys_v(JaclVal m) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  uint64_t flags = jaclrt_data_flags(m);
  JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
  JACL_KEEP(keep, 2);
  keep[0] = m;
  uint32_t n = jacl_map_entries(keep[0], ks, vs, JACL_EQ_MAP_CAP);
  keep[1] = jacl_vec_empty();
  for (uint32_t i = 0; i < n; i++) keep[1] = jacl_vec_push(keep[1], ks[i]);
  JACL_KEEP_RETURN(keep, keep[1] | flags);
}
JaclVal jacl_map_vals_v(JaclVal m) {
  if (jaclrt_is_error(m)) return m;
  if (jaclrt_type_index(m) != 0x07) return jaclrt_error();
  uint64_t flags = jaclrt_data_flags(m);
  JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
  JACL_KEEP(keep, 2);
  keep[0] = m;
  uint32_t n = jacl_map_entries(keep[0], ks, vs, JACL_EQ_MAP_CAP);
  keep[1] = jacl_vec_empty();
  for (uint32_t i = 0; i < n; i++) keep[1] = jacl_vec_push(keep[1], vs[i]);
  JACL_KEEP_RETURN(keep, keep[1] | flags);
}
/* Recursive text form (constructor syntax for collections, matching the old VM's
 * print: `[vec 1 2 3]`, `[map "a" 1]` — strings QUOTED inside collections, raw at
 * top level). Renders into a bounded buffer (truncates past cap; corpus-scale
 * values are small). */
typedef struct { char *p; uint32_t n, cap; uint64_t flags; } JaclRepr;
static void repr_put(JaclRepr *rb, const char *s, uint32_t n) {
  for (uint32_t i = 0; i < n && rb->n < rb->cap; i++) rb->p[rb->n++] = s[i];
}
/* Six fractional digits, trailing zeros stripped; an integral value prints without a
 * decimal point (the old VM's display). Takes a double so f32 and f64 share it without the
 * f64 side being narrowed — it used to be f32-only, and an f64 was cast down to reach it.
 *
 * Three magnitude bands, because one fixed-point scale cannot span the range:
 *   < 1e13   scale by 1e6 — integral and fractional digits, exact in a u64
 *   < 1.8e19 integral digits only (the scaled form would overflow a u64, and a float this
 *            large has no fractional precision left anyway)
 *   above    exponent form — ~7 significant digits for an f32, so printing 39 of them
 *            would be noise
 * `inf` is now reserved for an actual infinity. It used to be printed for anything above
 * INT32_MAX, so a correct 1e10 rendered as `inf` (#108). */
static void repr_fmt_fp(JaclRepr *rb, double v) {
  if (v != v) { repr_put(rb, "nan", 3); return; }
  if (v < 0) { repr_put(rb, "-", 1); v = -v; }
  if (v > 0.0 && v * 0.5 == v) { repr_put(rb, "inf", 3); return; }  /* only ±inf does this */
  char tmp[32]; int j = 0;
  if (v < 1.0e13) {
    uint64_t scaled = (uint64_t)(v * 1000000.0 + 0.5);
    uint64_t ip = scaled / 1000000u, fp = scaled % 1000000u;
    if (ip == 0) tmp[j++] = '0';
    while (ip) { tmp[j++] = (char)('0' + (ip % 10)); ip /= 10; }
    while (j) { j--; repr_put(rb, &tmp[j], 1); }
    if (fp) {
      char fd[6];
      for (int k = 5; k >= 0; k--) { fd[k] = (char)('0' + (fp % 10)); fp /= 10; }
      int last = 5;
      while (last >= 0 && fd[last] == '0') last--;
      repr_put(rb, ".", 1);
      for (int k = 0; k <= last; k++) repr_put(rb, &fd[k], 1);
    }
    return;
  }
  if (v < 1.8e19) {                                  /* integral digits, exact in a u64 */
    uint64_t ip = (uint64_t)v;
    while (ip) { tmp[j++] = (char)('0' + (ip % 10)); ip /= 10; }
    while (j) { j--; repr_put(rb, &tmp[j], 1); }
    return;
  }
  {                                                  /* m.mmmmmm e+XX */
    int exp10 = 0;
    while (v >= 10.0) { v /= 10.0; exp10++; }
    uint64_t m = (uint64_t)(v * 1000000.0 + 0.5);
    if (m >= 10000000u) { m /= 10; exp10++; }        /* rounding carried a decade */
    uint64_t mi = m / 1000000u, mf = m % 1000000u;
    char d = (char)('0' + (mi % 10));
    repr_put(rb, &d, 1);
    if (mf) {
      char fd[6];
      for (int k = 5; k >= 0; k--) { fd[k] = (char)('0' + (mf % 10)); mf /= 10; }
      int last = 5;
      while (last >= 0 && fd[last] == '0') last--;
      repr_put(rb, ".", 1);
      for (int k = 0; k <= last; k++) repr_put(rb, &fd[k], 1);
    }
    repr_put(rb, "e+", 2);
    if (exp10 >= 100) { char h = (char)('0' + exp10 / 100); repr_put(rb, &h, 1); }
    if (exp10 >= 10)  { char t = (char)('0' + (exp10 / 10) % 10); repr_put(rb, &t, 1); }
    { char o = (char)('0' + exp10 % 10); repr_put(rb, &o, 1); }
  }
}
static void repr_f32(JaclRepr *rb, float fv) { repr_fmt_fp(rb, (double)fv); }
static void repr_i32(JaclRepr *rb, int32_t x) {
  char tmp[16]; int j = 0;
  int neg = x < 0;
  uint32_t u = neg ? (uint32_t)(-(int64_t)x) : (uint32_t)x;
  if (u == 0) tmp[j++] = '0';
  while (u) { tmp[j++] = (char)('0' + (u % 10)); u /= 10; }
  if (neg) repr_put(rb, "-", 1);
  while (j) { j--; repr_put(rb, &tmp[j], 1); }
}
static void repr_val(JaclRepr *rb, JaclVal v, int quote_strings, int redact_secrets) {
  rb->flags |= (v & JACL_FLAG_TAINTED);
  if (redact_secrets && jaclrt_is_secret(v)) {
    repr_put(rb, "[secret]", 8);
    return;
  }
  if (jaclrt_is_string(v)) {
    char sb[1024];
    uint32_t len = jacl_str_len(v);
    if (len > sizeof sb - 1) len = sizeof sb - 1;
    jacl_str_bytes(v, sb, sizeof sb);
    if (quote_strings) repr_put(rb, "\"", 1);
    repr_put(rb, sb, len);
    if (quote_strings) repr_put(rb, "\"", 1);
    return;
  }
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x00) { repr_put(rb, "nil", 3); return; }
  if (t == 0x01) { if (jaclrt_as_bool(v)) repr_put(rb, "true", 4); else repr_put(rb, "false", 5); return; }
  if (t == 0x02) { repr_i32(rb, jaclrt_as_i32(v)); return; }
  if (t == 0x03) { repr_f32(rb, jaclrt_as_f32(v)); return; }
  if (t == 0x0E) {                                       /* wide ints: 64-bit itoa */
    int64_t x = jacl_wide_bits(v);
    char tmp[24]; int j = 0;
    int neg = x < 0;   /* the tower is signed; there is no unsigned wide cell (jacl #119) */
    uint64_t u = neg ? (uint64_t)(-x) : (uint64_t)x;
    if (u == 0) tmp[j++] = '0';
    while (u) { tmp[j++] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) repr_put(rb, "-", 1);
    while (j) { j--; repr_put(rb, &tmp[j], 1); }
    return;
  }
  if (t == 0x09) {                                       /* bigint: exact decimal */
    char big[JACL_BIG_DECIMAL_MAX];
    uint32_t n = jacl_big_to_decimal(v, big, sizeof big);
    if (n) repr_put(rb, big, n); else repr_put(rb, "<bigint>", 8);
    return;
  }
  if (t == 0x10) { repr_fmt_fp(rb, jacl_num_f64(v)); return; }        /* f64: full precision */
  if (t == 0x18) {                                       /* Decimal64/128: exact fixed-point */
    char db[64];
    uint32_t dn = jacl_dec_format(v, db, sizeof db);
    repr_put(rb, db, dn);
    return;
  }
  if (t == 0x06) {                                       /* VECTOR: [vec e0 e1 …] */
    repr_put(rb, "[vec", 4);
    uint32_t n = jacl_vec_count(v);
    for (uint32_t i = 0; i < n; i++) {
      repr_put(rb, " ", 1);
      repr_val(rb, jacl_vec_get(v, i), 1, 1);
    }
    repr_put(rb, "]", 1);
    return;
  }
  if (t == 0x1B) {                                       /* TYPED VECTOR: [e0, e1, …] */
    repr_put(rb, "[", 1);
    uint32_t n = jacl_vec_count(v);
    for (uint32_t i = 0; i < n; i++) {
      if (i) repr_put(rb, ", ", 2);
      repr_val(rb, jacl_vec_get(v, i), 1, 1);
    }
    repr_put(rb, "]", 1);
    return;
  }
  if (t == 0x08) {                                       /* CLOSURE / proc value */
    JaclVal sig = jacl_proc_sig_get(jacl_closure_fn(v));
    if (jaclrt_is_string(sig)) { repr_val(rb, sig, 0, redact_secrets); return; }
    repr_put(rb, "<closure>", 9);
    return;
  }
  if (t == 0x11) {                                       /* CAP: #<service store> etc. */
    JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(v));
    int32_t kind = jaclrt_as_i32(jacl_vec_get(vec, 0));
    JaclVal label = jacl_vec_get(vec, 2);
    const char *kname = kind == JACL_CAP_SERVICE ? "service"
                      : kind == JACL_CAP_SCHEMA ? "schema"
                      : kind == JACL_CAP_TRANSCRIPT ? "transcript"
                      : kind == JACL_CAP_MUX ? "mux"
                      : kind == JACL_CAP_STREAM_FS ? "stream-fs"
                      : kind == JACL_CAP_DD_SCOPE ? "dd-scope"
                      : "cap";
    uint32_t klen = 0;
    while (kname[klen]) klen++;
    repr_put(rb, "#<", 2);
    repr_put(rb, kname, klen);
    if (jaclrt_is_string(label) && jacl_str_len(label) > 0) {
      repr_put(rb, " ", 1);
      repr_val(rb, label, 0, 1);
    }
    repr_put(rb, ">", 1);
    return;
  }
  if (t == 0x1C) {                                       /* TYPED PTR: Ptr<name>(0xADDR) */
    JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(v));
    JaclVal addr = jacl_vec_get(vec, 0);
    JaclVal name = jacl_vec_get(vec, 1);
    repr_put(rb, "Ptr<", 4);
    repr_val(rb, name, 0, 1);                             /* pointee type name, unquoted */
    repr_put(rb, ">(0x", 4);
    uint64_t u = (uint64_t)jacl_int_val(addr);
    char tmp[16]; int j = 0;
    if (u == 0) tmp[j++] = '0';
    while (u) { int d = (int)(u & 0xF); tmp[j++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u >>= 4; }
    while (j) { j--; repr_put(rb, &tmp[j], 1); }
    repr_put(rb, ")", 1);
    return;
  }
  if (t == 0x07) {                                       /* MAP: [map k0 v0 …] */
    repr_put(rb, "[map", 4);
    uint64_t mf = jaclrt_data_flags(v);
    JaclVal ks[JACL_EQ_MAP_CAP], vs[JACL_EQ_MAP_CAP];
    uint32_t m = jacl_map_entries(v, ks, vs, JACL_EQ_MAP_CAP);
    for (uint32_t i = 0; i < m; i++) {
      repr_put(rb, " ", 1);
      repr_val(rb, ks[i] | mf, 1, 1);
      repr_put(rb, " ", 1);
      repr_val(rb, vs[i] | mf, 1, 1);
    }
    repr_put(rb, "]", 1);
    return;
  }
  if (t == 0x1A || t == 0x1E) {                          /* ARR / flat buffer: [arr e0 e1 …] */
    repr_put(rb, "[arr", 4);
    uint32_t n = (uint32_t)jaclrt_as_i32(jacl_len(v));
    for (uint32_t i = 0; i < n; i++) {
      repr_put(rb, " ", 1);
      repr_val(rb, jacl_arr_get_at(v, jaclrt_i32((int32_t)i)), 1, 1);
    }
    repr_put(rb, "]", 1);
    return;
  }
  if (t == 0x12) {                                       /* STRUCT: [Type f0 v0 …] */
    uint64_t sf = jaclrt_data_flags(v);
    JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(v));
    repr_put(rb, "[", 1);
    repr_val(rb, p[0], 0, 1);                             /* type name, unquoted */
    int32_t n = jaclrt_as_i32(p[1]);
    for (int32_t k = 0; k < n; k++) {
      repr_put(rb, " ", 1);
      repr_val(rb, p[2 + 2 * k], 0, 1);                   /* field name, unquoted */
      repr_put(rb, " ", 1);
      repr_val(rb, p[3 + 2 * k] | sf, 1, 1);
    }
    repr_put(rb, "]", 1);
    return;
  }
  if (t == 0x13) { jacl_fstruct_repr(rb, v); return; }    /* FLAT STRUCT */
  if (t == 0x16) { jacl_slice_repr(rb, v); return; }      /* SLICE */
  if (t == 0x17) { repr_put(rb, "<fnptr>", 7); return; }  /* FNPTR */
  if (t == 0x0B) {                                       /* BOX: <box: CONTENTS> */
    repr_put(rb, "<box: ", 6);
    repr_val(rb, jacl_box_get(v), 1, 1);
    repr_put(rb, ">", 1);
    return;
  }
  if (t == 0x0C) {                                       /* ATOM: <atom: CONTENTS> */
    repr_put(rb, "<atom: ", 7);
    repr_val(rb, jacl_box_get(v), 1, 1);
    repr_put(rb, ">", 1);
    return;
  }
  repr_put(rb, "?", 1);
}
JaclVal jacl_to_string(JaclVal v) {
  if (jaclrt_is_string(v)) return v;
  uint32_t t = jaclrt_type_index(v);
  if (t != 0x00 && t != 0x01 && t != 0x02 && t != 0x03 && t != 0x06 && t != 0x07 && t != 0x11 && t != 0x12 && t != 0x13 && t != 0x16 && t != 0x17 && t != 0x18 && t != 0x1A && t != 0x1B && t != 0x1C && t != 0x1E && t != 0x09 && t != 0x0E && t != 0x10 && t != 0x0B && t != 0x0C && t != 0x08) return jaclrt_error();
  char buf[2048];
  JaclRepr rb = {buf, 0, sizeof buf, jaclrt_data_flags(v)};
  repr_val(&rb, v, 1, 0);
  return jacl_str_new(buf, rb.n) | rb.flags;
}

/* ----- Capability namespace reflection via Temen CAP_SELF LIST/LABEL (jacl_impl#304) ----- */
extern int __vm_cap_list(void *buf, long cap);
extern int __vm_cap_label(int handle, char *buf, long cap);

static JaclVal jacl_caps_collect(int bins_only) {
  uint8_t buf[8192];
  int total = __vm_cap_list(buf, (long)sizeof buf);
  if (total <= 0) return jacl_map_empty();
  uint32_t limit = (uint32_t)total;
  if (limit > (uint32_t)sizeof buf) limit = (uint32_t)sizeof buf;

  JACL_KEEP(keep, 4);
  keep[0] = jacl_map_empty();
  uint32_t off = 0;
  while (off + 12u <= limit) {
    int32_t handle = 0;
    uint32_t type_id = 0, name_len = 0;
    memcpy(&handle, buf + off, 4);
    memcpy(&type_id, buf + off + 4, 4);
    memcpy(&name_len, buf + off + 8, 4);
    off += 12u;
    if (name_len > limit - off) break;
    const char *name = (const char *)(buf + off);
    off += name_len;

    const char *key = name;
    uint32_t klen = name_len;
    if (bins_only) {
      if (name_len <= 4u) continue;
      int is_bin = name[0] == 'b' && name[1] == 'i' && name[2] == 'n' && (name[3] == '.' || name[3] == '/');
      int is_tui = name[0] == 't' && name[1] == 'u' && name[2] == 'i' && (name[3] == '.' || name[3] == '/');
      if (!is_bin && !is_tui) continue;
      key = name + 4;
      klen = name_len - 4u;
    }

    keep[1] = jacl_map_empty();
    keep[2] = jacl_str_new("__cap", 5);
    keep[1] = jacl_map_set(keep[1], keep[2], JACL_TRUE);
    keep[2] = jacl_str_new("handle", 6);
    keep[3] = jacl_int_result((int64_t)handle);
    keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
    keep[2] = jacl_str_new("type_id", 7);
    keep[3] = jacl_int_result((int64_t)type_id);
    keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);

    keep[2] = jacl_str_new(key, klen);
    keep[0] = jacl_map_set(keep[0], keep[2], keep[1]);
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}

JaclVal jacl_caps(void) { return jacl_caps_collect(0); }
JaclVal jacl_bins(void) {
  JaclVal ov;
  if (jacl_ctx_cap_lookup("bin", 3, &ov)) {
    if (jaclrt_is_error(ov)) return ov;
    if (jaclrt_is_nil(ov) || (jaclrt_is_bool(ov) && !jaclrt_as_bool(ov))) return jacl_map_empty();
    if (jaclrt_type_index(ov) == 0x07) return ov;
  }
  return jacl_caps_collect(1);
}

JaclVal jacl_cap_label(JaclVal cap) {
  if (jaclrt_is_cap(cap) && !jaclrt_is_error(cap)) {
    JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(cap));
    return jacl_vec_get(vec, 2);
  }
  int32_t handle = -1;
  if (jaclrt_is_i32(cap)) {
    handle = jaclrt_as_i32(cap);
  } else if (jaclrt_type_index(cap) == 0x07 && !jaclrt_is_error(cap)) {
    JaclVal hv = jacl_map_get(cap, jacl_str_new("handle", 6));
    if (jaclrt_is_i32(hv)) handle = jaclrt_as_i32(hv);
    else if (jaclrt_type_index(hv) == 0x0E) handle = (int32_t)jacl_wide_bits(hv);
  }
  if (handle < 0) return JACL_NIL;
  char buf[256];
  int n = __vm_cap_label((int)handle, buf, (long)sizeof buf);
  if (n <= 0) return JACL_NIL;
  if ((uint32_t)n > (uint32_t)sizeof buf) n = (int)sizeof buf;
  return jacl_str_new(buf, (uint32_t)n);
}

/* First-class Unir capability handle (JACL_TAG_CAP = 0x11, #370):
 * 3-slot traced vector { kind(i32), slot(i32), label(string) }. */
JaclVal jacl_cap_new(int32_t kind, int32_t slot, const char *label, uint32_t len) {
  JACL_KEEP(keep, 2);
  keep[0] = (label && len > 0) ? jacl_str_new(label, len) : jacl_str_new("", 0);
  keep[1] = jacl_vec_empty();
  keep[1] = jacl_vec_push(keep[1], jaclrt_i32(kind));
  keep[1] = jacl_vec_push(keep[1], jaclrt_i32(slot));
  keep[1] = jacl_vec_push(keep[1], keep[0]);
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_CAP, jaclrt_as_ptr(keep[1])));
}

int32_t jacl_cap_kind(JaclVal v) {
  if (!jaclrt_is_cap(v) || jaclrt_is_error(v)) return 0;
  JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(v));
  return jaclrt_as_i32(jacl_vec_get(vec, 0));
}

int32_t jacl_cap_slot(JaclVal v, int32_t expected_kind) {
  if (!jaclrt_is_cap(v) || jaclrt_is_error(v)) return -1;
  JaclVal vec = jaclrt_from_ptr(JACL_TAG_VECTOR, jaclrt_as_ptr(v));
  if (jaclrt_as_i32(jacl_vec_get(vec, 0)) != expected_kind) return -1;
  return jaclrt_as_i32(jacl_vec_get(vec, 1));
}

JaclVal jacl_cap_p(JaclVal v) {
  if (jaclrt_is_error(v)) return v;
  return jaclrt_bool(jaclrt_is_cap(v));
}

