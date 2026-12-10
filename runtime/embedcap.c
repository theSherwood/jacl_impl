/* embedcap.c — the "embed" named-capability adapter for host-embedded JACL (#309).
 *
 * Backs `include/jacl_embed.h` with three runtime builtins over the canonical `value.usc`
 * codec in `runtime/value.c` (included via `chan.c` when `JACL_UNIR` is defined):
 *   - `[embed-req]`           -> decoded `[proc_name, args_vec]` from the host
 *   - `[embed-reply VAL]`     -> encodes `VAL` (including JACL Error values) as `value.usc`
 *                                and hands it back to the host
 *   - `[host-call NAME ARGS]` -> encodes `[NAME, ARGS]` as `value.usc`, calls a registered
 *                                host callback, and returns the decoded `value.usc` reply
 *
 * When the `"embed"` capability is not granted (ordinary standalone programs), all three fail
 * closed as catchable errors with zero ambient authority. */
#include <stdint.h>

#ifdef JACL_UNIR

#define JEMBED_OP_REQ       0
#define JEMBED_OP_REPLY     1
#define JEMBED_OP_HOST_CALL 2

#define JEMBED_BUF_CAP 65536u

static uint8_t jacl_embed_req_buf[JEMBED_BUF_CAP];
static uint8_t jacl_embed_rep_buf[JEMBED_BUF_CAP];

__attribute__((noinline)) static long jacl_embed_pti(const void *p) { return (long)(uintptr_t)p; }

/* Distinct noinline wrappers with literal ops for temen-llvm `__vm_host_call` lowering. */
__attribute__((noinline)) static long jacl_embed_call_req(int h, long buf, long cap) {
  return __vm_host_call(h, JEMBED_OP_REQ, buf, cap, 0, 0);
}
__attribute__((noinline)) static long jacl_embed_call_reply(int h, long buf, long len) {
  return __vm_host_call(h, JEMBED_OP_REPLY, buf, len, 0, 0);
}
__attribute__((noinline)) static long jacl_embed_call_host(int h, long req, long req_len,
                                                           long rep, long rep_cap) {
  return __vm_host_call(h, JEMBED_OP_HOST_CALL, req, req_len, rep, rep_cap);
}

static int jacl_embed_handle = -2;
static int jacl_embed_h(void) {
  if (jacl_embed_handle == -2) jacl_embed_handle = __vm_cap_resolve("embed", 5);
  return jacl_embed_handle;
}

/* `[embed-req]` -> `[proc_name, args_vec]` decoded from the host's canonical `value.usc` frame. */
JaclVal jacl_embed_req(void) {
  int h = jacl_embed_h();
  if (h < 0) return jacl_error_new(jacl_str_new("embed: capability not granted", 29));
  long n = jacl_embed_call_req(h, jacl_embed_pti(jacl_embed_req_buf), (long)JEMBED_BUF_CAP);
  if (n <= 0 || (uint64_t)n > JEMBED_BUF_CAP)
    return jacl_error_new(jacl_str_new("embed: request read failed", 26));
  return jv_decode(jacl_embed_req_buf, (uint64_t)n);
}

/* `[embed-reply VAL]` -> encodes `VAL` (including JACL error values!) to canonical `value.usc`
 * and delivers it to the host. */
JaclVal jacl_embed_reply(JaclVal v) {
  int h = jacl_embed_h();
  if (h < 0) return jacl_error_new(jacl_str_new("embed: capability not granted", 29));
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into(v, jacl_embed_rep_buf, JEMBED_BUF_CAP, &err);
  if (!n) {
    /* If encoding failed (e.g. closure/tainted value), encode the error itself so the host
     * receives a structured Error frame rather than silence. */
    JaclVal fallback_err = JACL_NIL;
    n = jv_encode_into(err, jacl_embed_rep_buf, JEMBED_BUF_CAP, &fallback_err);
    if (!n) return err;
  }
  long rc = jacl_embed_call_reply(h, jacl_embed_pti(jacl_embed_rep_buf), (long)n);
  if (rc < 0) return jacl_error_new(jacl_str_new("embed: reply write failed", 25));
  return JACL_NIL;
}

/* `[host-call NAME ARGS]` -> invokes a host function registered with `jacl_vm_register_host_fn`,
 * passing canonical `value.usc` `[NAME, ARGS]` and returning the decoded `value.usc` reply. */
JaclVal jacl_host_call(JaclVal name, JaclVal args) {
  if (jaclrt_is_error(name)) return name;
  if (jaclrt_is_error(args)) return args;
  if (!jaclrt_is_string(name))
    return jacl_error_new(jacl_str_new("host-call: name must be a string", 32));
  int h = jacl_embed_h();
  if (h < 0) return jacl_error_new(jacl_str_new("host-call: embed capability not granted", 39));
  JACL_KEEP(keep, 3);
  keep[0] = name;
  keep[1] = args;
  keep[2] = jacl_vec_empty();
  keep[2] = jacl_vec_push(keep[2], keep[0]);
  keep[2] = jacl_vec_push(keep[2], keep[1]);
  JaclVal err = JACL_NIL;
  uint64_t req_len = jv_encode_into(keep[2], jacl_embed_req_buf, JEMBED_BUF_CAP, &err);
  if (!req_len) JACL_KEEP_RETURN(keep, err);
  long rep_len = jacl_embed_call_host(h, jacl_embed_pti(jacl_embed_req_buf), (long)req_len,
                                      jacl_embed_pti(jacl_embed_rep_buf), (long)JEMBED_BUF_CAP);
  if (rep_len <= 0 || (uint64_t)rep_len > JEMBED_BUF_CAP)
    JACL_KEEP_RETURN(keep, jacl_error_new(jacl_str_new("host-call: host callback failed", 31)));
  JaclVal out = jv_decode(jacl_embed_rep_buf, (uint64_t)rep_len);
  JACL_KEEP_RETURN(keep, out);
}

#else

JaclVal jacl_embed_req(void) { return jaclrt_error(); }
JaclVal jacl_embed_reply(JaclVal v) { (void)v; return jaclrt_error(); }
JaclVal jacl_host_call(JaclVal name, JaclVal args) { (void)name; (void)args; return jaclrt_error(); }

#endif
