/* entropycap.c — the "entropy" named-capability adapter for `[entropy]` (#300).
 *
 * temen has no randomness of its own, so a program's is the host's, granted by name as the clock
 * is (unir spec §11: no ambient authority). Op 0 is 64 random bits: in unir, what a program draws
 * its store's source (§9.3) and its own ids from (unir decision #549.1). Ungranted, `[entropy]` is
 * a catchable error. A sibling of clockcap.c. */
#include <stdint.h>

extern int  __vm_cap_resolve(const char *name, long len);
extern long __vm_host_call(int h, int op, long a, long b, long c, long d);

/* Probe once, cache the handle. -2 = unprobed; negative = not granted; >=0 = the handle. */
static int jacl_entropy_handle = -2;

/* `[entropy]` — 64 random bits, as an integer. */
JaclVal jacl_entropy(void) {
  if (jacl_entropy_handle == -2) jacl_entropy_handle = __vm_cap_resolve("entropy", 7);
  if (jacl_entropy_handle < 0)
    return jacl_error_new(jacl_str_new("entropy: no entropy granted", 27));
  return jacl_i64_box(__vm_host_call(jacl_entropy_handle, 0, 0, 0, 0, 0));
}
