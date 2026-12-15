/* string.c — JACL runtime strings (P1.4): inline / heap / interned.
 *
 * - Inline strings (<=7 bytes) are pure values (jaclrt.h); equal inline strings
 *   have identical bits, so they are canonical by construction.
 * - Heap strings are GC objects (JOBJ_STR): { u32 len; bytes[]; NUL }. No outgoing
 *   pointers, so the GC never traces them (only marks/sweeps).
 * - Interning canonicalises heap strings via a fixed open-addressing table so equal
 *   strings share one object (pointer equality). The table holds STRONG references:
 *   interned strings are runtime roots (jacl_mark_runtime_roots), so they survive
 *   GC even when unreferenced on the stack. (Weak interning — collect when only the
 *   table refers — is a later refinement.)
 */
#include "jaclrt.h"
#include "../lib/unicode/unicode.h"
#include <stdint.h>
#include <string.h>

/* temen-llvm provides memcpy/memset but not bcmp/memcmp; hand-roll the compare. */
static int rt_bytes_eq(const char *a, const char *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
  return 1;
}

typedef struct { uint32_t len; /* bytes follow, NUL-terminated */ } JaclStr;

static inline JaclStr* str_obj(JaclVal v) {
  return (JaclStr*)jacl_obj_payload((JaclObj*)jaclrt_as_ptr(v));
}
static inline const char* str_data(JaclVal v) { return (const char*)(str_obj(v) + 1); }

JaclVal jacl_str_new(const char *s, uint32_t len) {
  if (len <= 7) return jaclrt_inline_string(s, len);
  JaclObj *o = (JaclObj*)jacl_alloc(JOBJ_STR, (uint32_t)sizeof(JaclStr) + len + 1);
  JaclStr *st = (JaclStr*)jacl_obj_payload(o);
  st->len = len;
  memcpy((char*)(st + 1), s, len);
  ((char*)(st + 1))[len] = '\0';
  return jaclrt_from_ptr(JACL_TAG_STRING, o);
}

uint32_t jacl_str_len(JaclVal v) {
  if (jaclrt_is_inline_string(v)) return jaclrt_inline_len(v);
  return str_obj(v)->len;
}

void jacl_str_bytes(JaclVal v, char *buf, uint32_t buflen) {
  if (jaclrt_is_inline_string(v)) { jaclrt_inline_get(v, buf, buflen); return; }
  uint32_t n = str_obj(v)->len;
  const char *d = str_data(v);
  uint32_t i = 0;
  for (; i < n && i + 1 < buflen; i++) buf[i] = d[i];
  if (buflen) buf[i] = '\0';
}

bool jacl_str_eq(JaclVal a, JaclVal b) {
  if (a == b) return true;                              /* inline or same object */
  uint32_t la = jacl_str_len(a), lb = jacl_str_len(b);
  if (la != lb) return false;
  char ba[256], bb[256];
  if (la + 1 > sizeof(ba)) {                            /* long: compare heap data directly */
    if (jaclrt_is_inline_string(a) || jaclrt_is_inline_string(b)) return false;
    return rt_bytes_eq(str_data(a), str_data(b), la);
  }
  jacl_str_bytes(a, ba, sizeof ba);
  jacl_str_bytes(b, bb, sizeof bb);
  return rt_bytes_eq(ba, bb, la);
}

/* ----- intern table: fixed open-addressing over interned heap strings ----- */
#define INTERN_CAP 4096                                  /* power of two */
static JaclVal intern_tab[INTERN_CAP];                   /* 0 (JACL_NIL) = empty slot */
static uint32_t intern_count;

void jacl_intern_init(void) {
  for (uint32_t i = 0; i < INTERN_CAP; i++) intern_tab[i] = JACL_NIL;
  intern_count = 0;
}

static uint32_t str_hash(const char *s, uint32_t len) {
  uint32_t h = 2166136261u;                              /* FNV-1a */
  for (uint32_t i = 0; i < len; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
  return h;
}

JaclVal jacl_str_intern(const char *s, uint32_t len) {
  if (len <= 7) return jaclrt_inline_string(s, len);     /* inline strings are already canonical */
  uint32_t mask = INTERN_CAP - 1;
  uint32_t i = str_hash(s, len) & mask;
  for (uint32_t probe = 0; probe < INTERN_CAP; probe++) {
    JaclVal e = intern_tab[i];
    if (jaclrt_is_nil(e)) {                              /* empty -> insert */
      JaclVal v = jacl_str_new(s, len);
      intern_tab[i] = v;
      intern_count++;
      return v;
    }
    /* entries are always heap strings (len>7) — compare directly, avoiding a
       second tag check (which lets clang merge into an i64 switch temen-llvm
       can't lower; runtime tag dispatch should switch on the i32 type index). */
    JaclStr *es = str_obj(e);
    if (es->len == len && rt_bytes_eq((const char*)(es + 1), s, len)) return e;
    i = (i + 1) & mask;
  }
  return jacl_str_new(s, len);                            /* table full (shouldn't happen in P1) */
}

/* The bytes of string `v`: an inline one's copied into `buf`, a heap one's in place. */
static const char *str_bytes_at(JaclVal v, char buf[8]) {
  if (!jaclrt_is_inline_string(v)) return str_data(v);
  jaclrt_inline_get(v, buf, 8);
  return buf;
}
/* True when every byte is < 0x80 and not '\r': under UAX #29, CR×LF is the only ASCII
 * non-break rule, so a string satisfying this has 1 byte == 1 grapheme cluster. */
static int str_is_plain_ascii(const uint8_t *p, uint32_t n) {
  uint8_t hi = 0;
  for (uint32_t i = 0; i < n; i++) {
    uint8_t b = p[i];
    if (b == '\r') return 0;
    hi |= b;
  }
  return (hi & 0x80u) == 0;
}
uint32_t jacl_str_grapheme_len(JaclVal v) {
  uint32_t n = jacl_str_len(v);
  if (n == 0) return 0;
  char buf[8];
  const uint8_t *p = (const uint8_t *)str_bytes_at(v, buf);
  if (str_is_plain_ascii(p, n)) return n;
  return (uint32_t)unicode_grapheme_count(p, n);
}
/* `[index STR i]` on a string — the i-th UAX #29 grapheme cluster (#199). */
JaclVal jacl_str_index(JaclVal s, JaclVal idx) {
  if (jaclrt_is_error(s)) return s;
  if (!jaclrt_is_i32(idx)) return jaclrt_error();
  int32_t i = jaclrt_as_i32(idx);
  if (i < 0) return jaclrt_error();
  uint32_t n = jacl_str_len(s);
  char buf[8];
  const uint8_t *p = (const uint8_t *)str_bytes_at(s, buf);
  size_t start, end;
  if (str_is_plain_ascii(p, n)) {
    if ((uint32_t)i >= n) return jaclrt_error();
    start = (size_t)i;
    end = start + 1;
  } else {
    size_t pos = 0;
    for (int32_t k = 0; k < i && pos < n; k++)
      pos = unicode_grapheme_next(p, n, pos);
    if (pos >= n) return jaclrt_error();
    start = pos;
    end = unicode_grapheme_next(p, n, pos);
  }
  JACL_ROOTS_1(s);
  JaclVal res = jacl_str_new(str_bytes_at(s, buf) + start, (uint32_t)(end - start)) | jaclrt_data_flags(s);
  if (jaclrt_is_secret(res)) jacl_gc_mark_secret(res);
  JACL_ROOTS_END();
  return res;
}
/* `[slice STR a b]` on a string — grapheme clusters [a, b) clamped to the string (#199). */
JaclVal jacl_str_slice(JaclVal s, JaclVal a, JaclVal b) {
  if (jaclrt_is_error(s)) return s;
  if (!jaclrt_is_i32(a) || !jaclrt_is_i32(b)) return jaclrt_error();
  uint64_t flags = jaclrt_data_flags(s);
  int32_t lo = jaclrt_as_i32(a), hi = jaclrt_as_i32(b);
  if (lo < 0) lo = 0;
  if (lo >= hi) return jacl_str_new("", 0) | flags;
  uint32_t n = jacl_str_len(s);
  char buf[8];
  const uint8_t *p = (const uint8_t *)str_bytes_at(s, buf);
  size_t start, end;
  if (str_is_plain_ascii(p, n)) {
    if (hi > (int32_t)n) hi = (int32_t)n;
    if (lo >= hi) return jacl_str_new("", 0) | flags;
    start = (size_t)lo;
    end = (size_t)hi;
  } else {
    size_t pos = 0;
    int32_t k = 0;
    while (k < lo && pos < n) { pos = unicode_grapheme_next(p, n, pos); k++; }
    start = pos;
    while (k < hi && pos < n) { pos = unicode_grapheme_next(p, n, pos); k++; }
    end = pos;
    if (start >= end) return jacl_str_new("", 0) | flags;
  }
  JACL_ROOTS_1(s);
  JaclVal res = jacl_str_new(str_bytes_at(s, buf) + start, (uint32_t)(end - start)) | flags;
  if (jaclrt_is_secret(res)) jacl_gc_mark_secret(res);
  JACL_ROOTS_END();
  return res;
}
JaclVal jacl_str_concat(JaclVal a, JaclVal b) {
  if (jaclrt_is_error(a)) return a;
  if (jaclrt_is_error(b)) return b;
  /* A non-string is concatenated as its string form, as interpolation does: read as a
   * string, a number's bits were a pointer, and the copy faulted or ran off (#193). */
  struct { JaclRootFrame hdr; volatile int64_t slots[2]; } rf;
  rf.slots[0] = (int64_t)a; rf.slots[1] = (int64_t)b;
  jacl_root_enter(&rf.hdr); rf.hdr.count = 2;
  if (!jaclrt_is_string(a)) { a = jacl_to_string(a); rf.slots[0] = (int64_t)a; if (jaclrt_is_error(a)) { jacl_root_leave(&rf.hdr); return a; } }
  if (!jaclrt_is_string(b)) { b = jacl_to_string(b); rf.slots[1] = (int64_t)b; if (jaclrt_is_error(b)) { jacl_root_leave(&rf.hdr); return b; } }
  uint64_t flags = jaclrt_data_flags(a) | jaclrt_data_flags(b);
  uint32_t la = jacl_str_len(a), lb = jacl_str_len(b), n = la + lb;
  if (n <= 7) {
    char tmp[8];
    jacl_str_bytes(a, tmp, la + 1);
    jacl_str_bytes(b, tmp + la, lb + 1);
    jacl_root_leave(&rf.hdr);
    return jaclrt_inline_string(tmp, n) | flags;
  }
  JaclObj *o = (JaclObj*)jacl_alloc(JOBJ_STR, (uint32_t)sizeof(JaclStr) + n + 1);
  if (flags & JACL_FLAG_SECRET) o->mark |= JOBJ_SECRET;
  JaclStr *st = (JaclStr*)jacl_obj_payload(o);
  st->len = n;
  char *d = (char*)(st + 1);
  jacl_str_bytes(a, d, la + 1);          /* la bytes + NUL at d[la] */
  jacl_str_bytes(b, d + la, lb + 1);     /* lb bytes + NUL at d[n]  */
  d[n] = '\0';
  jacl_root_leave(&rf.hdr);
  return jaclrt_from_ptr(JACL_TAG_STRING, o) | flags;
}

JaclVal jacl_str_concat_one(JaclVal a) {
  if (jaclrt_is_error(a) || jaclrt_is_string(a)) return a;
  return jacl_to_string(a);
}

/* Single-allocation variadic concat over a caller-allocated JaclRootFrame (`frame + 1` holds
 * `count` JaclVal slots). Stringifies non-string arguments in place so every intermediate heap
 * string is shadow-rooted across allocations (#336). */
JaclVal jacl_str_concat_n(JaclRootFrame *frame, uint64_t count) {
  if (count == 0) return jaclrt_inline_string("", 0);
  jacl_root_enter(frame);
  frame->count = count;
  JaclVal *parts = (JaclVal *)(frame + 1);
  uint64_t total = 0;
  uint64_t flags = 0;
  for (uint64_t i = 0; i < count; i++) {
    JaclVal v = parts[i];
    if (jaclrt_is_error(v)) { jacl_root_leave(frame); return v; }
    if (!jaclrt_is_string(v)) {
      v = jacl_to_string(v);
      parts[i] = v;
      if (jaclrt_is_error(v)) { jacl_root_leave(frame); return v; }
    }
    flags |= jaclrt_data_flags(v);
    total += (uint64_t)jacl_str_len(v);
    if (total > 0x7fffffffu) {
      jacl_root_leave(frame);
      return jacl_error_new(jacl_str_new("concat: result too large", 24));
    }
  }
  uint32_t n = (uint32_t)total;
  if (n <= 7) {
    char tmp[8];
    uint32_t off = 0;
    for (uint64_t i = 0; i < count; i++) {
      uint32_t li = jacl_str_len(parts[i]);
      if (li) { jacl_str_bytes(parts[i], tmp + off, li + 1); off += li; }
    }
    jacl_root_leave(frame);
    return jaclrt_inline_string(tmp, n) | flags;
  }
  JaclObj *o = (JaclObj*)jacl_alloc(JOBJ_STR, (uint32_t)sizeof(JaclStr) + n + 1);
  if (flags & JACL_FLAG_SECRET) o->mark |= JOBJ_SECRET;
  JaclStr *st = (JaclStr*)jacl_obj_payload(o);
  st->len = n;
  char *d = (char*)(st + 1);
  uint32_t off = 0;
  for (uint64_t i = 0; i < count; i++) {
    uint32_t li = jacl_str_len(parts[i]);
    if (li) { jacl_str_bytes(parts[i], d + off, li + 1); off += li; }
  }
  d[n] = '\0';
  jacl_root_leave(frame);
  return jaclrt_from_ptr(JACL_TAG_STRING, o) | flags;
}

/* True if byte offset `target` is a UAX #29 grapheme boundary in `p[0..n)` starting from a
 * known boundary `start` <= `target`. */
static int is_grapheme_boundary_from(const uint8_t *p, uint32_t n, size_t start, size_t target) {
  size_t pos = start;
  while (pos < target && pos < n) pos = unicode_grapheme_next(p, n, pos);
  return pos == target;
}

/* Find byte offset of next grapheme-aligned match of `pn[0..nn)` in `ps[0..ns)` at or after
 * byte offset `start_byte` (which must itself be a grapheme boundary). Returns `ns + 1` if not
 * found. `ascii` is `str_is_plain_ascii((const uint8_t *)ps, ns)`. */
static uint32_t str_find_byte(const char *ps, uint32_t ns, const char *pn, uint32_t nn,
                              uint32_t start_byte, int ascii) {
  if (nn == 0) return start_byte <= ns ? start_byte : ns + 1;
  if (start_byte + nn > ns) return ns + 1;
  if (ascii) {
    char c0 = pn[0];
    for (uint32_t i = start_byte; i + nn <= ns; i++) {
      if (ps[i] == c0 && rt_bytes_eq(ps + i, pn, nn)) return i;
    }
    return ns + 1;
  }
  const uint8_t *up = (const uint8_t *)ps;
  size_t pos = start_byte;
  while (pos + nn <= ns) {
    if (ps[pos] == pn[0] && rt_bytes_eq(ps + pos, pn, nn) &&
        (pos + nn == ns || is_grapheme_boundary_from(up, ns, pos, pos + nn))) {
      return (uint32_t)pos;
    }
    pos = unicode_grapheme_next(up, ns, pos);
  }
  return ns + 1;
}

/* `[find S NEEDLE FROM]` — UAX #29 grapheme cluster index of `needle` in `s` starting at
 * grapheme index `from`, or `nil` if not found (#261, #199). */
JaclVal jacl_str_find_from(JaclVal s, JaclVal needle, JaclVal from_v) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(needle)) return needle;
  if (jaclrt_is_error(from_v)) return from_v;
  if (!jaclrt_is_string(s) || !jaclrt_is_string(needle))
    return jacl_error_new(jacl_str_new("find: expected strings", 22));
  if (!jaclrt_is_i32(from_v))
    return jacl_error_new(jacl_str_new("find: offset must be an integer", 31));
  int32_t from = jaclrt_as_i32(from_v);
  if (from < 0)
    return jacl_error_new(jacl_str_new("find: negative offset", 21));
  uint64_t flags = jaclrt_data_flags(s) | jaclrt_data_flags(needle);
  uint32_t ns = jacl_str_len(s), nn = jacl_str_len(needle);
  char bs[8], bn[8];
  const char *ps = str_bytes_at(s, bs);
  const char *pn = str_bytes_at(needle, bn);
  if (str_is_plain_ascii((const uint8_t *)ps, ns)) {
    if ((uint32_t)from > ns) return JACL_NIL | flags;
    if (nn == 0) return jaclrt_i32(from) | flags;
    uint32_t hit = str_find_byte(ps, ns, pn, nn, (uint32_t)from, 1);
    return hit <= ns ? (jaclrt_i32((int32_t)hit) | flags) : (JACL_NIL | flags);
  }
  const uint8_t *up = (const uint8_t *)ps;
  size_t bpos = 0;
  int32_t gi = 0;
  while (gi < from && bpos < ns) {
    bpos = unicode_grapheme_next(up, ns, bpos);
    gi++;
  }
  if (gi < from) return JACL_NIL | flags;
  if (nn == 0) return jaclrt_i32(gi) | flags;
  while (bpos + nn <= ns) {
    if (ps[bpos] == pn[0] && rt_bytes_eq(ps + bpos, pn, nn) &&
        (bpos + nn == ns || is_grapheme_boundary_from(up, ns, bpos, bpos + nn))) {
      return jaclrt_i32(gi) | flags;
    }
    bpos = unicode_grapheme_next(up, ns, bpos);
    gi++;
  }
  return JACL_NIL | flags;
}

JaclVal jacl_str_find(JaclVal s, JaclVal needle) {
  return jacl_str_find_from(s, needle, jaclrt_i32(0));
}

/* `[starts-with? S PREFIX]` — true iff `s` begins with `prefix` on a grapheme boundary (#261). */
JaclVal jacl_str_starts_with(JaclVal s, JaclVal prefix) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(prefix)) return prefix;
  if (!jaclrt_is_string(s) || !jaclrt_is_string(prefix))
    return jacl_error_new(jacl_str_new("starts-with?: expected strings", 30));
  uint64_t flags = jaclrt_data_flags(s) | jaclrt_data_flags(prefix);
  uint32_t ns = jacl_str_len(s), np = jacl_str_len(prefix);
  if (np == 0) return JACL_TRUE | flags;
  if (np > ns) return JACL_FALSE | flags;
  char bs[8], bp[8];
  const char *ps = str_bytes_at(s, bs);
  const char *pp = str_bytes_at(prefix, bp);
  if (!rt_bytes_eq(ps, pp, np)) return JACL_FALSE | flags;
  if (np == ns || str_is_plain_ascii((const uint8_t *)ps, ns) ||
      is_grapheme_boundary_from((const uint8_t *)ps, ns, 0, np))
    return JACL_TRUE | flags;
  return JACL_FALSE | flags;
}

/* `[ends-with? S SUFFIX]` — true iff `s` ends with `suffix` on a grapheme boundary (#261). */
JaclVal jacl_str_ends_with(JaclVal s, JaclVal suffix) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(suffix)) return suffix;
  if (!jaclrt_is_string(s) || !jaclrt_is_string(suffix))
    return jacl_error_new(jacl_str_new("ends-with?: expected strings", 28));
  uint64_t flags = jaclrt_data_flags(s) | jaclrt_data_flags(suffix);
  uint32_t ns = jacl_str_len(s), nq = jacl_str_len(suffix);
  if (nq == 0) return JACL_TRUE | flags;
  if (nq > ns) return JACL_FALSE | flags;
  char bs[8], bq[8];
  const char *ps = str_bytes_at(s, bs);
  const char *pq = str_bytes_at(suffix, bq);
  uint32_t off = ns - nq;
  if (!rt_bytes_eq(ps + off, pq, nq)) return JACL_FALSE | flags;
  if (off == 0 || str_is_plain_ascii((const uint8_t *)ps, ns) ||
      is_grapheme_boundary_from((const uint8_t *)ps, ns, 0, off))
    return JACL_TRUE | flags;
  return JACL_FALSE | flags;
}

/* `[split S SEP]` — split `s` on every occurrence of non-empty `sep`, returning a vector (#261). */
JaclVal jacl_str_split(JaclVal s, JaclVal sep) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(sep)) return sep;
  if (!jaclrt_is_string(s) || !jaclrt_is_string(sep))
    return jacl_error_new(jacl_str_new("split: expected strings", 23));
  uint32_t nsep = jacl_str_len(sep);
  if (nsep == 0)
    return jacl_error_new(jacl_str_new("split: empty separator", 22));
  uint64_t flags = jaclrt_data_flags(s);
  JACL_KEEP(keep, 3);
  keep[0] = s;
  keep[1] = sep;
  keep[2] = jacl_vec_empty();
  uint32_t ns = jacl_str_len(keep[0]);
  char bs[8], bp[8];
  int ascii = str_is_plain_ascii((const uint8_t *)str_bytes_at(keep[0], bs), ns);
  uint32_t pos = 0;
  for (;;) {
    const char *ps = str_bytes_at(keep[0], bs);
    const char *pp = str_bytes_at(keep[1], bp);
    uint32_t hit = str_find_byte(ps, ns, pp, nsep, pos, ascii);
    uint32_t seg_end = hit <= ns ? hit : ns;
    JaclVal part = jacl_str_new(ps + pos, seg_end - pos) | flags;
    if (flags & JACL_FLAG_SECRET) jacl_gc_mark_secret(part);
    keep[2] = jacl_vec_push(keep[2], part);
    if (hit > ns) break;
    pos = hit + nsep;
  }
  JACL_KEEP_RETURN(keep, keep[2]);
}

/* `[replace S FROM TO]` — replace every non-overlapping occurrence of `from` in `s` with `to` (#261). */
JaclVal jacl_str_replace(JaclVal s, JaclVal from, JaclVal to) {
  if (jaclrt_is_error(s)) return s;
  if (jaclrt_is_error(from)) return from;
  if (jaclrt_is_error(to)) return to;
  if (!jaclrt_is_string(s) || !jaclrt_is_string(from) || !jaclrt_is_string(to))
    return jacl_error_new(jacl_str_new("replace: expected strings", 25));
  uint32_t nfrom = jacl_str_len(from);
  if (nfrom == 0)
    return jacl_error_new(jacl_str_new("replace: empty pattern", 22));
  uint64_t flags = jaclrt_data_flags(s) | jaclrt_data_flags(to);
  JACL_KEEP(keep, 3);
  keep[0] = s;
  keep[1] = from;
  keep[2] = to;
  uint32_t ns = jacl_str_len(keep[0]), nto = jacl_str_len(keep[2]);
  char bs[8], bf[8], bt[8];
  const char *ps = str_bytes_at(keep[0], bs);
  const char *pf = str_bytes_at(keep[1], bf);
  int ascii = str_is_plain_ascii((const uint8_t *)ps, ns);
  uint64_t matches = 0;
  uint32_t pos = 0;
  while (pos <= ns) {
    uint32_t hit = str_find_byte(ps, ns, pf, nfrom, pos, ascii);
    if (hit > ns) break;
    matches++;
    pos = hit + nfrom;
  }
  if (matches == 0) {
    JaclVal res = keep[0] | flags;
    if (flags & JACL_FLAG_SECRET) jacl_gc_mark_secret(res);
    JACL_KEEP_RETURN(keep, res);
  }
  uint64_t out_len64 = (uint64_t)ns - matches * (uint64_t)nfrom + matches * (uint64_t)nto;
  if (out_len64 > 0x7fffffffu)
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new("replace: result too large", 25)));
  uint32_t out_len = (uint32_t)out_len64;
  if (out_len <= 7) {
    char tmp[8];
    const char *pt = str_bytes_at(keep[2], bt);
    uint32_t w = 0;
    pos = 0;
    for (;;) {
      uint32_t hit = str_find_byte(ps, ns, pf, nfrom, pos, ascii);
      uint32_t seg = (hit <= ns ? hit : ns) - pos;
      if (seg) { memcpy(tmp + w, ps + pos, seg); w += seg; }
      if (hit > ns) break;
      if (nto) { memcpy(tmp + w, pt, nto); w += nto; }
      pos = hit + nfrom;
    }
    JACL_KEEP_RETURN(keep, jaclrt_inline_string(tmp, out_len) | flags);
  }
  JaclObj *o = (JaclObj*)jacl_alloc(JOBJ_STR, (uint32_t)sizeof(JaclStr) + out_len + 1);
  if (flags & JACL_FLAG_SECRET) o->mark |= JOBJ_SECRET;
  JaclStr *st = (JaclStr*)jacl_obj_payload(o);
  st->len = out_len;
  char *d = (char*)(st + 1);
  /* Re-read pointers after allocation. */
  ps = str_bytes_at(keep[0], bs);
  pf = str_bytes_at(keep[1], bf);
  const char *pt = str_bytes_at(keep[2], bt);
  uint32_t w = 0;
  pos = 0;
  for (;;) {
    uint32_t hit = str_find_byte(ps, ns, pf, nfrom, pos, ascii);
    uint32_t seg = (hit <= ns ? hit : ns) - pos;
    if (seg) { memcpy(d + w, ps + pos, seg); w += seg; }
    if (hit > ns) break;
    if (nto) { memcpy(d + w, pt, nto); w += nto; }
    pos = hit + nfrom;
  }
  d[out_len] = '\0';
  JACL_KEEP_RETURN(keep, jaclrt_from_ptr(JACL_TAG_STRING, o) | flags);
}

/* Hash of a string's bytes (inline or heap) — shared by interning and map keys. */
uint32_t jacl_str_hash(JaclVal v) {
  if (jaclrt_is_inline_string(v)) {
    char b[8]; jaclrt_inline_get(v, b, sizeof b);
    return str_hash(b, jaclrt_inline_len(v));
  }
  JaclStr *st = str_obj(v);
  return str_hash((const char*)(st + 1), st->len);
}

/* GC: interned strings and provenance metadata labels are strong roots. */
void jacl_mark_runtime_roots(void) {
  for (uint32_t i = 0; i < INTERN_CAP; i++) {
    if (!jaclrt_is_nil(intern_tab[i])) jacl_gc_mark(intern_tab[i]);
  }
  jacl_prov_mark_roots();
}
