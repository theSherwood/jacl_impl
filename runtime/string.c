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
