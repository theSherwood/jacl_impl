/* execcap.c — the "exec" named-capability adapter (docs/TEMEN_EXEC_ASK.md).
 *
 * Shell-out (`!cmd args`) resolves the "exec" capability by name and runs the command to
 * completion, returning its stdout as a string. Ungranted, it is a *catchable error*: a
 * subprocess is pure host authority, so — unlike the filesystem's guest VFS — there is no
 * in-guest fallback to emulate it. The embedder grants either the real `host_exec(allowlist)`
 * backend or a deterministic `scripted_exec` table (temen-run's `exec` cap; wire protocol in
 * crates/temen-exec). Structurally a mirror of fscap.c.
 *
 * `__vm_cap_resolve` / `__vm_host_call` are temen-llvm intrinsics lowered at translate time. */
#include <stdint.h>
#include <string.h>

extern int  __vm_cap_resolve(const char *name, long len);
extern long __vm_host_call(int h, int op, long a, long b, long c, long d);

/* exec wire ops (crates/temen-exec/src/lib.rs). */
#define JEXEC_RUN       0   /* run(argv_ptr, argv_len, stdin_ptr, stdin_len) -> job | -errno */
#define JEXEC_READ_OUT  1   /* read_out(job, buf, cap) -> n | 0 = EOF | -errno */
#define JEXEC_STATUS    3   /* status(job) -> exit code | -errno */
#define JEXEC_CLOSE     4   /* close(job) -> 0 | -errno */

/* Pointer→long across the noinline seam (matches fscap.c; keeps the address opaque to the
 * optimizer so the confinement mask on the host-call argument survives). */
__attribute__((noinline)) static long jacl_exec_pti(const void *p) { return (long)(uintptr_t)p; }

/* Probe once, cache the handle. -2 = unprobed; negative = not granted; >=0 = the handle. */
static int jacl_exec_handle = -2;
static int jacl_exec_h(void) {
  if (jacl_exec_handle == -2) jacl_exec_handle = __vm_cap_resolve("exec", 4);
  return jacl_exec_handle;
}
int jacl_exec_granted(void) { return jacl_exec_h() >= 0; }

static JaclVal jacl_exec_flag_refusal(JaclVal v) {
  static const char msg[] = "exec: tainted or secret argument refused";
  return jaclrt_set_error(jacl_str_new(msg, (uint32_t)(sizeof(msg) - 1))) | jaclrt_data_flags(v);
}

/* `!cmd args...` — run the command and capture its stdout as a string. `argv` is a JACL vector
 * [name, arg1, ...] of strings (name = argv[0]). Ungranted, or a spawn/permission failure, is a
 * catchable error value. Tainted or secret arguments are refused before invoking the host exec
 * capability (#324). v1 semantics: run to completion, then return the whole stdout. */
JaclVal jacl_exec_capture(JaclVal argv) {
  if (jaclrt_is_error(argv)) return argv;
  if (jacl_is_flagged(argv)) return jacl_exec_flag_refusal(argv);

  /* Marshal argv into NUL-separated bytes: name\0arg1\0arg2\0...
   * Inspect every argument for taint/secret flags before probing or calling `exec`. */
  char ab[4096];
  uint32_t alen = 0;
  int32_t n = jaclrt_as_i32(jacl_len(argv));
  for (int32_t i = 0; i < n; i++) {
    JaclVal e = jacl_vec_get_at(argv, jaclrt_i32(i));
    if (jaclrt_is_error(e)) return e;
    if (jacl_is_flagged(e)) return jacl_exec_flag_refusal(e);
    if (!jaclrt_is_string(e)) e = jacl_to_string(e);   /* an argument is its text, as "$x" is */
    if (jaclrt_is_error(e)) return e;
    if (jacl_is_flagged(e)) return jacl_exec_flag_refusal(e);
    if (!jaclrt_is_string(e)) return jaclrt_error();
    uint32_t el = jacl_str_len(e);
    if (alen + el + 1 > sizeof ab) return jaclrt_error();
    jacl_str_bytes(e, ab + alen, (uint32_t)(sizeof ab - alen));
    alen += el;
    ab[alen++] = 0;
  }

  JaclVal ov;
  if (jacl_ctx_cap_lookup("exec", 4, &ov)) {
    if (jaclrt_is_error(ov)) return ov;
    if (jaclrt_is_nil(ov) || (jaclrt_is_bool(ov) && !jaclrt_as_bool(ov))) {
      return jacl_error_new(jacl_str_new("exec: denied by $ctx", 20));
    }
    if (jaclrt_type_index(ov) == 0x08) {
      return jacl_closure_invoke(ov, 1, &argv);
    }
    return jacl_error_new(jacl_str_new("exec: $ctx->exec must be a proc/closure or nil", 46));
  }

  int h = jacl_exec_h();
  if (h < 0) return jaclrt_error();

  long job = __vm_host_call(h, JEXEC_RUN, jacl_exec_pti(ab), (long)alen, 0, 0);
  if (job < 0) return jaclrt_error();

  /* Drain stdout in chunks until EOF (0). */
  static char out[1 << 16];
  uint32_t got = 0;
  for (;;) {
    long r = __vm_host_call(h, JEXEC_READ_OUT, job, jacl_exec_pti(out + got),
                            (long)(sizeof out - got), 0);
    if (r <= 0) break;
    got += (uint32_t)r;
    if (got >= sizeof out) break;
  }
  (void)__vm_host_call(h, JEXEC_STATUS, job, 0, 0, 0);
  (void)__vm_host_call(h, JEXEC_CLOSE, job, 0, 0, 0);
  return jacl_str_new(out, got);
}
