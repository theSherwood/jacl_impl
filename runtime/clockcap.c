/* clockcap.c — the "clock" named-capability adapter for `[clock]`.
 *
 * temen's own clock is deterministic, so a time that means anything outside the guest is the
 * host's, granted by name as `exec` is (unir spec §11: no ambient authority). Op 0 is nanoseconds
 * since the host's epoch: in unir's session, the clock the host stamps its keys and frames with,
 * so a job can say when it wrote what a frame shows (unir's session benchmark, #141). Ungranted,
 * `[clock]` is a catchable error. Structurally a sibling of execcap.c. */
#include <stdint.h>

extern int  __vm_cap_resolve(const char *name, long len);
extern long __vm_host_call(int h, int op, long a, long b, long c, long d);

/* Probe once, cache the handle. -2 = unprobed; negative = not granted; >=0 = the handle. */
static int jacl_clock_handle = -2;

/* Monotonic host time in nanoseconds when the "clock" capability is granted, else -1.
 * Used by sched.c for exact multi-timer deadlines without ambient authority (#270 Option A). */
static int64_t jacl_clock_now_ns(void) {
#ifdef JACL_NATIVE_SHIM
  return -1;
#else
  if (jacl_clock_handle == -2) jacl_clock_handle = __vm_cap_resolve("clock", 5);
  if (jacl_clock_handle < 0) return -1;
  return (int64_t)__vm_host_call(jacl_clock_handle, 0, 0, 0, 0, 0);
#endif
}

/* `[clock]` — nanoseconds since the host's epoch (overridable/attenuable via `$ctx->clock`, #369). */
JaclVal jacl_clock(void) {
  JaclVal ov;
  if (jacl_ctx_cap_lookup("clock", 5, &ov)) {
    if (jaclrt_is_error(ov)) return ov;
    if (jaclrt_is_nil(ov) || (jaclrt_is_bool(ov) && !jaclrt_as_bool(ov))) {
      return jacl_error_new(jacl_str_new("clock: denied by $ctx", 21));
    }
    if (jaclrt_type_index(ov) == 0x08) {
      return jacl_closure_invoke(ov, 0, NULL);
    }
    return ov;
  }
  int64_t ns = jacl_clock_now_ns();
  if (ns < 0) return jacl_error_new(jacl_str_new("clock: no clock granted", 23));
  return jacl_i64_box(ns);
}
