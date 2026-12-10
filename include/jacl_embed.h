/*
 * JACL Host-Embedding C ABI (`jacl_embed.h`, theSherwood/jacl_impl#309)
 *
 * Self-contained C/Nim header for embedding JACL on TEMEN as a reusable, confined
 * scripting / Lens engine without handing over `main`.
 *
 * Values cross the host <-> JACL boundary as canonical Unir `value.usc` frames
 * (`runtime/unir/value.usc`: LP64, little-endian, 16-byte root `Value` head +
 * 8-byte aligned pre-order tail segments, zero padding, fail-closed verification).
 */

#ifndef JACL_EMBED_H
#define JACL_EMBED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Opaque reusable VM handle --- */

typedef struct JaclEmbedVm JaclEmbedVm;

/* --- Status codes (never aborts/crashes the host) --- */

typedef enum {
  JACL_EMBED_OK            =  0,
  JACL_EMBED_ERR_INVALID   = -1, /* invalid handle, argument, or malformed value.usc frame */
  JACL_EMBED_ERR_COMPILE   = -2, /* JACL lex/parse/type/codegen/link failure */
  JACL_EMBED_ERR_DENIED    = -3, /* disallowed ambient capability in pure/confined mode */
  JACL_EMBED_ERR_NOT_FOUND = -4, /* named proc not exported by loaded module */
  JACL_EMBED_ERR_FUEL      = -5, /* deterministic fuel_budget exhausted */
  JACL_EMBED_ERR_TRAP      = -6, /* runtime trap or JACL error value returned */
  JACL_EMBED_ERR_TOO_SMALL = -7, /* output buffer too small (*out_len holds required size) */
  JACL_EMBED_ERR_OOM       = -8  /* host allocation failed */
} JaclEmbedStatus;

/* --- VM and module flags --- */

/* Pure/confined mode: zero ambient capabilities (fs/exec/clock/entropy/interp/services denied
 * unless explicitly whitelisted in `allowed_caps`). */
#define JACL_EMBED_PURE     (1u << 0)

/* Share host heap (`--app-heap` / `JACL_UNIR_APP_HEAP`, #301) when linking the JACL runtime. */
#define JACL_EMBED_APP_HEAP (1u << 1)

/* Canonical `value.usc` variant tags (`runtime/unir/value.usc`). */
typedef enum {
  JACL_VAL_NIL   = 0,
  JACL_VAL_BOOL  = 1,
  JACL_VAL_I32   = 2,
  JACL_VAL_I64   = 3,
  JACL_VAL_U32   = 4,
  JACL_VAL_U64   = 5,
  JACL_VAL_F32   = 6,
  JACL_VAL_F64   = 7,
  JACL_VAL_TEXT  = 8,
  JACL_VAL_BYTES = 9,
  JACL_VAL_VEC   = 10,
  JACL_VAL_MAP   = 11,
  JACL_VAL_ERROR = 12,
  JACL_VAL_CAP   = 13
} JaclValueTag;

/* --- Host callback signature ---
 *
 * Registered via `jacl_vm_register_host_fn` and invoked from JACL via `[host-call "name" $args]`.
 * `args_value_usc` is the canonical `value.usc` frame for `$args`. The callback writes its
 * canonical `value.usc` reply into `out_value_usc[0..out_cap)`, sets `*out_len`, and returns
 * `JACL_EMBED_OK` (0) on success or a negative `JaclEmbedStatus` on failure. */
typedef int32_t (*JaclEmbedHostFn)(
    void *user_data,
    const uint8_t *args_value_usc,
    size_t args_len,
    uint8_t *out_value_usc,
    size_t out_cap,
    size_t *out_len);

/* --- VM lifecycle --- */

/* Initialize a reusable JACL embedding VM instance without taking over `main`.
 * Returns NULL on OOM. */
JaclEmbedVm *jacl_vm_init(uint32_t flags);

/* Destroy a VM instance and release its compiled module and host bindings. */
void jacl_vm_destroy(JaclEmbedVm *vm);

/* Register (or replace) a named host function callable from loaded JACL modules via
 * `[host-call "name" $args]`. Safe to call before or after `jacl_vm_load_module`. */
int32_t jacl_vm_register_host_fn(
    JaclEmbedVm *vm,
    const char *name,
    JaclEmbedHostFn fn,
    void *user_data);

/* Compile and load a JACL source module into `vm` (replacing any previously loaded module).
 *
 * - `flags`: bitmask of `JACL_EMBED_*` (OR'd with the VM's init flags).
 * - `allowed_caps` / `ncaps`: optional capability whitelist when `JACL_EMBED_PURE` is set
 *   (pass NULL, 0 for strictly pure evaluation with zero ambient capabilities).
 * - `err_buf` / `err_cap`: optional buffer receiving a NUL-terminated error message on failure.
 *
 * Returns `JACL_EMBED_OK` on success, `JACL_EMBED_ERR_DENIED` if pure confinement rejects an
 * ambient capability, or `JACL_EMBED_ERR_COMPILE` on syntax/type/codegen error. */
int32_t jacl_vm_load_module(
    JaclEmbedVm *vm,
    const char *source,
    size_t source_len,
    uint32_t flags,
    const char *const *allowed_caps,
    size_t ncaps,
    char *err_buf,
    size_t err_cap);

/* Invoke a top-level `proc` named `proc_name` in the loaded module.
 *
 * - `args_value_usc` / `args_len`: canonical `value.usc` `Vec` frame containing positional
 *   arguments (pass NULL, 0 for zero arguments).
 * - `fuel_budget`: deterministic TEMEN instruction fuel limit for this call (0 = default
 *   bounded budget). Exhausting fuel returns `JACL_EMBED_ERR_FUEL` cleanly without crashing
 *   the host, leaving `vm` healthy for subsequent calls.
 * - `out_value_usc` / `out_cap` / `out_len`: receives the canonical `value.usc` reply frame.
 *   If `out_cap` is too small, `*out_len` is set to the required size and
 *   `JACL_EMBED_ERR_TOO_SMALL` is returned.
 * - `err_buf` / `err_cap`: optional NUL-terminated error message on non-OK return. */
int32_t jacl_vm_call(
    JaclEmbedVm *vm,
    const char *proc_name,
    const uint8_t *args_value_usc,
    size_t args_len,
    uint64_t fuel_budget,
    uint8_t *out_value_usc,
    size_t out_cap,
    size_t *out_len,
    char *err_buf,
    size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* JACL_EMBED_H */
