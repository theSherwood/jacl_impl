/* interpcap.c — the "interp" named-capability adapter for `[interpret …]` / `[interpret-prelude]`.
 *
 * `interpret` is metacircular eval: it compiles and runs JACL source in a sandboxed child VM at
 * runtime. The TEMEN backend is ahead-of-time — the guest is temen bytecode with no JACL compiler or
 * VM inside it — so unlike a pure-runtime builtin this resolves a host capability by name ("interp")
 * and ships the source (plus, for the 2-arg sandbox form, the set of allowed prelude names) to the
 * embedder, which runs a JACL evaluator on the host and marshals a scalar/error result back.
 * Structurally a sibling of execcap.c / fscap.c. Ungranted, `interpret` is a catchable error (a
 * compiler is pure host authority; there is no in-guest fallback).
 *
 * `interpret-prelude` needs no host round-trip: it just materializes, guest-side, the map of the
 * default permissive prelude (every non-core / capability-sensitive builtin name → a placeholder),
 * so a program can derive a restricted subset with map-remove / map-set and hand it back to
 * `interpret`. The name list MUST stay in sync with src/compiler.c's jacl_non_core_builtins.
 *
 * `__vm_cap_resolve` / `__vm_host_call` are temen-llvm intrinsics lowered at translate time. */
#include <stdint.h>
#include <string.h>

extern int  __vm_cap_resolve(const char *name, long len);
extern long __vm_host_call(int h, int op, long a, long b, long c, long d);

/* interp wire ops. run(req_ptr, src_len, names_len, out_ptr): the request buffer holds the source
 * bytes [0, src_len) followed by the NUL-separated allowed-name list [src_len, src_len+names_len);
 * the host writes an 8-byte tag + 8-byte value into the 16-byte out buffer. */
#define JINTERP_DEFAULT 0   /* [interpret SRC]          — default prelude (allow all) */
#define JINTERP_SANDBOX 1   /* [interpret PRELUDE SRC]  — closed-world to the shipped names */

/* Result tags the host writes to out[0]. */
#define JINTERP_TAG_ERROR 0
#define JINTERP_TAG_INT   1

/* The default permissive prelude: every non-core builtin name. Kept identical to
 * src/compiler.c's jacl_non_core_builtins (the reference OP_INTERPRET_PRELUDE source). */
static const char *const jacl_interp_prelude_names[] = {
  "print", "interpret", "interpret-prelude",
  "spawn", "await", "parallel", "race", "yield",
  "make-syntax", "syntax-error",
  "box", "atom", "deref", "reset", "swap",
  "watch", "unwatch",
  "lines", "stream_next",
  "exec", "signal", "cancel",
  "read-file", "write-file", "append-file",
  "delete-file", "file-exists?", "list-dir", "file-info",
  0
};

__attribute__((noinline)) static long jacl_interp_pti(const void *p) { return (long)(uintptr_t)p; }

/* temen-llvm requires a *constant* `op` on __vm_host_call. A single call site branching on a
 * variable op gets tail-merged back into one variable-op call, so each form gets its own noinline
 * wrapper — two distinct bodies clang cannot merge, each carrying a literal op. */
__attribute__((noinline)) static long jacl_interp_call_default(int h, long req, long sl, long nl, long out) {
  return __vm_host_call(h, JINTERP_DEFAULT, req, sl, nl, out);
}
__attribute__((noinline)) static long jacl_interp_call_sandbox(int h, long req, long sl, long nl, long out) {
  return __vm_host_call(h, JINTERP_SANDBOX, req, sl, nl, out);
}

/* Probe once, cache the handle. -2 = unprobed; negative = not granted; >=0 = the handle. */
static int jacl_interp_handle = -2;
static int jacl_interp_h(void) {
  if (jacl_interp_handle == -2) jacl_interp_handle = __vm_cap_resolve("interp", 6);
  return jacl_interp_handle;
}
int jacl_interp_granted(void) { return jacl_interp_h() >= 0; }

/* `[interpret-prelude]` — the default prelude as a map {name: nil}. Pure guest-side; the values
 * are placeholders (interpret keys on the map's names, not its values). */
JaclVal jacl_interpret_prelude(void) {
  JaclVal m = jacl_map_empty();
  for (int i = 0; jacl_interp_prelude_names[i]; i++) {
    const char *nm = jacl_interp_prelude_names[i];
    m = jacl_map_set(m, jacl_str_new(nm, (uint32_t)strlen(nm)), JACL_NIL);
  }
  return m;
}

/* Shared marshal + host round-trip. `names` is NULL for the default form; otherwise a NUL-separated
 * blob of allowed names of length `names_len`. Returns the interpreted result as a JaclVal. */
static JaclVal jacl_interp_run(int op, JaclVal src, const char *names, uint32_t names_len) {
  if (jaclrt_is_error(src)) return src;
  if (!jaclrt_is_string(src)) return jaclrt_error();
  int h = jacl_interp_h();
  if (h < 0) return jaclrt_error();

  static char req[1 << 16];
  uint32_t src_len = jacl_str_len(src);
  if ((uint64_t)src_len + names_len > sizeof req) return jaclrt_error();
  jacl_str_bytes(src, req, sizeof req);
  if (names_len) memcpy(req + src_len, names, names_len);

  int64_t out[2] = {0, 0};
  long r = (op == JINTERP_SANDBOX)
             ? jacl_interp_call_sandbox(h, jacl_interp_pti(req), (long)src_len,
                                        (long)names_len, jacl_interp_pti(out))
             : jacl_interp_call_default(h, jacl_interp_pti(req), (long)src_len,
                                        (long)names_len, jacl_interp_pti(out));
  if (r < 0) return jaclrt_error();
  if (out[0] == JINTERP_TAG_INT) return jaclrt_i32((int32_t)out[1]);
  return jaclrt_error();
}

/* In-guest `interpret` hook (docs/TEMEN_GUEST_JIT_STAGING.md §5, model B). When a codegen-linked
 * program installs one (`jacl_install_temen_interpret_hook`, interpret_bridge_guest.c), `[interpret SRC]`
 * compiles + runs SRC on the §22 Jit capability in this same window and returns a live JaclVal —
 * no host round-trip, no reference VM. NULL (the default) keeps the host `interp` cap path below, so
 * an ordinary AOT program is unchanged. */
JaclVal (*jacl_interpret_hook)(JaclVal src);

/* `[interpret SRC]` — run SRC with the default prelude: in-guest via the Jit cap when a hook is
 * installed, else the host `interp` capability. */
JaclVal jacl_interpret1(JaclVal src) {
  if (jacl_interpret_hook) return jacl_interpret_hook(src);
  return jacl_interp_run(JINTERP_DEFAULT, src, 0, 0);
}

/* `[interpret PRELUDE SRC]` — run SRC closed-world to PRELUDE's keys (the allowed names). */
JaclVal jacl_interpret2(JaclVal prelude, JaclVal src) {
  if (jaclrt_is_error(prelude)) return prelude;
  if (jaclrt_is_error(src)) return src;
  if (!jaclrt_is_string(src)) return jaclrt_error();

  /* Marshal the prelude map's keys into a NUL-separated blob. */
  static char names[1 << 12];
  uint32_t nlen = 0;
  JaclVal keys = jacl_map_keys_v(prelude);
  if (jaclrt_is_error(keys)) return keys;
  int32_t nk = jaclrt_as_i32(jacl_len(keys));
  for (int32_t i = 0; i < nk; i++) {
    JaclVal k = jacl_vec_get_at(keys, jaclrt_i32(i));
    if (!jaclrt_is_string(k)) continue;
    uint32_t kl = jacl_str_len(k);
    if (nlen + kl + 1 > sizeof names) return jaclrt_error();
    jacl_str_bytes(k, names + nlen, (uint32_t)(sizeof names - nlen));
    nlen += kl;
    names[nlen++] = 0;
  }
  return jacl_interp_run(JINTERP_SANDBOX, src, names, nlen);
}

/* `[repl-eval SRC]` (jacl_impl#204): SRC compiled as one line of the shell's REPL, installed into this
 * domain on the §22 Jit capability and run on the calling fiber, returning its value. Only an image
 * the shell's compiler is linked into has one (JACL_REPL, codegen/selfhost/repl/); elsewhere it is
 * an error, since a program has no compiler of its own. */
#ifdef JACL_REPL
JaclVal jacl_repl_eval_budget_impl(JaclVal src, int64_t fuel, int64_t mem);
uint32_t jacl_repl_analyze_raw(const char *src, uint32_t slen, uint32_t *spans_out,
                               uint32_t max_spans, int *is_open);
uint32_t jacl_repl_ctx_refs_raw(const char *src, uint32_t slen, char *out, uint32_t cap);
uint32_t jacl_repl_analyze_diag_raw(const char *src, uint32_t slen, char *diag_out,
                                    uint32_t diag_cap, uint32_t *dspan_out, uint32_t max_dspans);
int32_t jacl_analyze_caps_raw(const char *src, uint32_t slen, char *out, uint32_t cap);
uint32_t jacl_repl_env_raw(char *buf, uint32_t cap);

static int repl_parse_budget(JaclVal v, int64_t *out) {
  if (jaclrt_is_nil(v)) { *out = -1; return 1; }
  if (jaclrt_is_i32(v)) { int64_t n = (int64_t)jaclrt_as_i32(v); *out = n <= 0 ? -1 : n; return 1; }
  if (jacl_is_iwide(v)) { int64_t n = jacl_wide_bits(v); *out = n <= 0 ? -1 : n; return 1; }
  return 0;
}

JaclVal jacl_repl_eval_budget(JaclVal src, JaclVal fuel, JaclVal mem) {
  if (jaclrt_is_error(src)) return src;
  if (jaclrt_is_error(fuel)) return fuel;
  if (jaclrt_is_error(mem)) return mem;
  if (!jaclrt_is_string(src)) {
    static const char msg[] = "repl-eval: SRC is not a string";
    return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
  }
  int64_t f = -1, m = -1;
  if (!repl_parse_budget(fuel, &f)) {
    static const char msg[] = "repl-eval: FUEL is not an integer";
    return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
  }
  if (!repl_parse_budget(mem, &m)) {
    static const char msg[] = "repl-eval: MEM is not an integer";
    return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
  }
  return jacl_repl_eval_budget_impl(src, f, m);
}

JaclVal jacl_repl_eval_fuel(JaclVal src, JaclVal fuel) {
  return jacl_repl_eval_budget(src, fuel, JACL_NIL);
}

JaclVal jacl_repl_eval(JaclVal src) {
  return jacl_repl_eval_budget(src, JACL_NIL, JACL_NIL);
}

/* [repl-analyze SRC]: runs the shell's lexer + macro-free error-recovering analyzer on SRC
 * (#231, #372, #373), returning
 * [map "open" <bool> "styles" [vec ...] "warnings" [vec ...] "diag" <str> "diag-spans" [vec ...]]. */
JaclVal jacl_repl_analyze(JaclVal src) {
  if (jaclrt_is_error(src)) return src;
  if (!jaclrt_is_string(src)) {
    static const char msg[] = "repl-analyze: SRC is not a string";
    return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
  }
  JACL_KEEP(keep, 5);
  keep[0] = src;
  uint32_t slen = jacl_str_len(keep[0]);
  int32_t cap = (int32_t)slen + 1;
  keep[1] = fb_alloc_nd(1, 1, &cap);
  char *sbuf = (char *)fb_data(keep[1]);
  jacl_str_bytes(keep[0], sbuf, (uint32_t)cap);

  static uint32_t spans[256 * 5];
  static uint32_t dspans[32 * 5];
  static char refs_buf[2048];
  static char diag_buf[256];
  int is_open = 0;
  uint32_t n = jacl_repl_analyze_raw(sbuf, slen, spans, 256, &is_open);
  uint32_t rlen = jacl_repl_ctx_refs_raw(sbuf, slen, refs_buf, sizeof refs_buf);
  uint32_t nd = jacl_repl_analyze_diag_raw(sbuf, slen, diag_buf, sizeof diag_buf, dspans, 32);

  keep[1] = jacl_vec_empty();
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t k = 0; k < 5; k++)
      keep[1] = jacl_vec_push(keep[1], jaclrt_i32((int32_t)spans[i * 5 + k]));
  }
  keep[4] = jacl_vec_empty();
  for (uint32_t i = 0; i < nd; i++) {
    for (uint32_t k = 0; k < 5; k++) {
      JaclVal v = jaclrt_i32((int32_t)dspans[i * 5 + k]);
      keep[4] = jacl_vec_push(keep[4], v);
      if (n + i < 256) keep[1] = jacl_vec_push(keep[1], v);
    }
  }
  /* Warn on any `$$cap` that is explicitly nil/false in `$ctx`, or absent for non-builtin caps (#373). */
  keep[3] = jacl_vec_empty();
  uint32_t pos = 0;
  while (pos < rlen) {
    uint32_t end = pos;
    while (end < rlen && refs_buf[end] != '\n') end++;
    uint32_t nl = end - pos;
    if (nl > 0) {
      JaclVal cv;
      int bound = jacl_ctx_cap_lookup(refs_buf + pos, nl, &cv);
      int is_host_default =
          (nl == 5 && memcmp(refs_buf + pos, "clock", 5) == 0) ||
          (nl == 7 && memcmp(refs_buf + pos, "entropy", 7) == 0) ||
          (nl == 2 && memcmp(refs_buf + pos, "fs", 2) == 0) ||
          (nl == 4 && memcmp(refs_buf + pos, "exec", 4) == 0) ||
          (nl == 3 && memcmp(refs_buf + pos, "bin", 3) == 0) ||
          (nl == 3 && memcmp(refs_buf + pos, "env", 3) == 0) ||
          (nl == 3 && memcmp(refs_buf + pos, "pwd", 3) == 0);
      int ungranted = bound
                          ? (jaclrt_is_nil(cv) || (jaclrt_is_bool(cv) && !jaclrt_as_bool(cv)))
                          : !is_host_default;
      if (ungranted) {
        char wbuf[128];
        uint32_t wl = 0;
        static const char pre[] = "ungranted $$";
        memcpy(wbuf + wl, pre, sizeof pre - 1); wl += sizeof pre - 1;
        uint32_t copy_n = nl < 64 ? nl : 64;
        memcpy(wbuf + wl, refs_buf + pos, copy_n); wl += copy_n;
        keep[3] = jacl_vec_push(keep[3], jacl_str_new(wbuf, wl));
        if (diag_buf[0] == '\0') {
          uint32_t dl = wl < sizeof diag_buf - 1 ? wl : (uint32_t)(sizeof diag_buf - 1);
          memcpy(diag_buf, wbuf, dl);
          diag_buf[dl] = '\0';
        }
      }
    }
    pos = end + 1;
  }

  keep[2] = jacl_map_empty();
  keep[2] = jacl_map_set(keep[2], jacl_str_new("open", 4), jaclrt_bool(is_open != 0));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("styles", 6), keep[1]);
  keep[2] = jacl_map_set(keep[2], jacl_str_new("warnings", 8), keep[3]);
  keep[2] = jacl_map_set(keep[2], jacl_str_new("diag", 4),
                         jacl_str_new(diag_buf, (uint32_t)strlen(diag_buf)));
  keep[2] = jacl_map_set(keep[2], jacl_str_new("diag-spans", 10), keep[4]);
  JACL_KEEP_RETURN(keep, keep[2]);
}

/* [analyze-caps SRC]: runs the static capability footprint pass & `# caps:` check (#373),
 * returning a JSON string describing the footprint or an error on parse/`# caps:` failure. */
JaclVal jacl_analyze_caps(JaclVal src) {
  if (jaclrt_is_error(src)) return src;
  if (!jaclrt_is_string(src)) {
    static const char msg[] = "analyze-caps: SRC is not a string";
    return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
  }
  JACL_KEEP(keep, 2);
  keep[0] = src;
  uint32_t slen = jacl_str_len(keep[0]);
  int32_t cap = (int32_t)slen + 1;
  keep[1] = fb_alloc_nd(1, 1, &cap);
  char *sbuf = (char *)fb_data(keep[1]);
  jacl_str_bytes(keep[0], sbuf, (uint32_t)cap);

  static char jbuf[4096];
  int32_t res = jacl_analyze_caps_raw(sbuf, slen, jbuf, sizeof jbuf);
  if (res < 0) {
    uint32_t elen = (uint32_t)(-res - 1);
    if (elen >= sizeof jbuf) elen = sizeof jbuf - 1;
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new(jbuf, elen)));
  }
  JACL_KEEP_RETURN(keep, jacl_str_new(jbuf, (uint32_t)res));
}

/* [repl-env]: returns a vector of maps {"name", "kind", "detail"} for every symbol defined in
 * the REPL environment (#232). */
JaclVal jacl_repl_env(void) {
  static char ebuf[32768];
  uint32_t len = jacl_repl_env_raw(ebuf, sizeof ebuf);
  JACL_KEEP(keep, 3);
  keep[0] = jacl_vec_empty();
  uint32_t pos = 0;
  while (pos < len) {
    uint32_t line_end = pos;
    while (line_end < len && ebuf[line_end] != '\n') line_end++;
    uint32_t t1 = pos;
    while (t1 < line_end && ebuf[t1] != '\t') t1++;
    uint32_t t2 = (t1 < line_end) ? t1 + 1 : line_end;
    while (t2 < line_end && ebuf[t2] != '\t') t2++;
    if (t1 > pos && t2 > t1 + 1) {
      keep[1] = jacl_map_empty();
      keep[2] = jacl_str_new(ebuf + pos, t1 - pos);
      keep[1] = jacl_map_set(keep[1], jacl_str_new("name", 4), keep[2]);
      keep[2] = jacl_str_new(ebuf + t1 + 1, t2 - (t1 + 1));
      keep[1] = jacl_map_set(keep[1], jacl_str_new("kind", 4), keep[2]);
      uint32_t dstart = (t2 < line_end) ? t2 + 1 : line_end;
      keep[2] = jacl_str_new(ebuf + dstart, line_end - dstart);
      keep[1] = jacl_map_set(keep[1], jacl_str_new("detail", 6), keep[2]);
      keep[0] = jacl_vec_push(keep[0], keep[1]);
    }
    pos = line_end + 1;
  }
  JACL_KEEP_RETURN(keep, keep[0]);
}
#else
JaclVal jacl_repl_eval(JaclVal src) {
  (void)src;
  static const char msg[] = "repl-eval: no compiler in this image";
  return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
}
JaclVal jacl_repl_eval_fuel(JaclVal src, JaclVal fuel) {
  (void)fuel;
  return jacl_repl_eval(src);
}
JaclVal jacl_repl_eval_budget(JaclVal src, JaclVal fuel, JaclVal mem) {
  (void)fuel; (void)mem;
  return jacl_repl_eval(src);
}
JaclVal jacl_repl_analyze(JaclVal src) {
  (void)src;
  static const char msg[] = "repl-analyze: no compiler in this image";
  return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
}
JaclVal jacl_analyze_caps(JaclVal src) {
  (void)src;
  static const char msg[] = "analyze-caps: no compiler in this image";
  return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
}
JaclVal jacl_repl_env(void) {
  static const char msg[] = "repl-env: no compiler in this image";
  return jacl_error_new(jacl_str_new(msg, sizeof msg - 1));
}
#endif

