/* codegen.h — JACL AST → TEMEN-IR code generation (P2.2 scaffold).
 *
 * The Phase-2 codegen walk: consumes the JACL AST (post-parse, optionally typed)
 * and emits an TEMEN-IR module via the IR builder (irbuilder.h). The scaffold lowers
 * integer literals and arithmetic operator calls (+ - * / %) into the runtime's
 * dynamic value ops (jacl_add, …) via call.import, threading the data-stack pointer
 * per the §3d ABI, and returns the last top-level expression's value (a JaclVal).
 *
 * Later slices extend the walk (bindings, control flow, procs, closures, type-driven
 * unboxing); the entry point and module shape stay stable.
 */
#ifndef JACL_CODEGEN_H
#define JACL_CODEGEN_H

#include <stdint.h>
#include <stddef.h>

#include "irbuilder.h"

struct AstNode;

/* Compile an array of top-level AST nodes into an TEMEN-IR module with a single entry
 * function `func (i64 sp) -> (i64)` that evaluates each form in order and returns the
 * last one's JaclVal. The program is meant to be linked against the runtime artifact
 * (see runtime/harness) and run on interp + JIT.
 *
 * Returns the module (caller frees with irb_module_free), or NULL on an unsupported
 * construct — in which case a message is written to `err` (when `errcap > 0`). */
/* `in_guest` selects the entry ABI (docs/TEMEN_GUEST_JIT_STAGING.md §5):
 *   0 (native / powerbox): func 0 = arity-1 `(sp)` entry that inits the runtime and runs the program
 *     body (func 1) as the scheduler root fiber.
 *   1 (guest-JIT inline): func 0 = arity-2 `(sp, _)` entry that inits the runtime and runs the
 *     top-level forms **inline** (no fiber scheduler), returning the last value as a live JaclVal —
 *     for `[interpret …]` of **non-concurrent** source.
 *   2 (guest-JIT scheduler): like 0 (func 1 run via `jacl_sched_run_main`) but an arity-2 `(sp, _)`
 *     entry for `__vm_jit_invoke2` — for `[interpret …]` of **concurrent** source (spawn/await).
 *     Needs a fiber-hosting `Jit` grant (the scheduler uses `cont.*`). */
IrModule *temen_codegen_program(struct AstNode **nodes, uint32_t count, int module_mode, int in_guest,
                               char *err, size_t errcap);

/* What a REPL's earlier lines defined (jacl_impl#204): the top-level names they bound, which live
 * in the runtime's global map, and their struct declarations. */
typedef struct TemenReplEnv {
  const char **globals; const uint32_t *global_lens; uint32_t nglobals;
  struct AstNode **structs; uint32_t nstructs;
  /* Optional O(1) FNV-1a open-addressing index over `globals` (1-based indices, 0 = empty;
   * NULL/0 falls back to linear scan so existing brace initializers stay valid). */
  const uint32_t *global_ht; uint32_t global_ht_mask;
  /* Prior `extern` declarations persisted across REPL lines (#291). */
  struct AstNode **externs; uint32_t nexterns;
} TemenReplEnv;

/* Compile one REPL line to a unit the shell installs (temen §22 `install`) and calls on its own
 * fiber: func 0 = `(sp, unit) -> i64`, the line's forms run in order, returning the last value.
 * `unit` is the REPL's record of the unit, which the entry first hands its functions' slots
 * (`jacl_repl_unit_slot`, #215). The runtime is already up, so there is no bring-up. Every top-level binding of the line, and each of
 * its procs as a closure value, goes into the runtime's global map, where a later line finds it by
 * name (`env`). NULL on an unsupported construct (message in `err`). */
IrModule *temen_codegen_repl(struct AstNode **nodes, uint32_t count, const TemenReplEnv *env,
                             char *err, size_t errcap);

/* Does the program reach any concurrency/suspension op (spawn/await/parallel/race/yield/sleep)?
 * The in-guest `interpret` bridge uses this to pick `in_guest` = 1 (inline) vs 2 (scheduler). */
int temen_program_uses_concurrency(struct AstNode **nodes, uint32_t count);

/* Compile one macro body to a module with a single `__jacl_macro(sp, args…) -> syntax-vec`
 * function — the codegen half of staged macro evaluation (docs/TEMEN_MACRO_STAGING_PLAN.md,
 * Phase 3). `names`/`lens` are the macro's parameter names; `body` is its AST. The func's
 * index is written to `*out_func_idx` (for the link step, since codegen output carries no
 * named exports in the IR text). NULL on an unsupported construct (message in `err`). */
IrModule *temen_codegen_macro_body(const char **names, const uint32_t *lens, uint32_t nparams,
                                 struct AstNode *body, uint32_t *out_func_idx,
                                 char *err, size_t errcap);

/* Compile a macro into a complete, runnable staged-macro program (entry reads the argument
 * syntax values, runs the body, writes the result). Links against the staging-extended runtime
 * like any JACL program. Any arity; when `variadic` is set the last of the `nparams` parameters
 * is the rest parameter (bound to a vec of the trailing syntax values). NULL on an unsupported
 * construct (message in `err`). See docs/TEMEN_MACRO_STAGING_PLAN.md "final link".
 *
 * `in_guest` selects the entry (func 0) ABI. 0 (native / powerbox): arity-1 `(sp) -> i64`, which
 * `synth_manifest_start` wraps in `_start`. 1 (guest-JIT, docs/TEMEN_GUEST_JIT_STAGING.md §3d):
 * arity-2 `(sp, _) -> i64`, called directly by `__vm_jit_invoke2(code, sp, 0)` (which passes
 * exactly two params); the extra param is ignored, and the entry brings up its staging runtime
 * first. 2: as 1, over a runtime already up and live (the shell's REPL, jacl_impl#214), which the
 * entry leaves as it is. Otherwise identical. */
IrModule *temen_codegen_staged_macro(const char **names, const uint32_t *lens, uint32_t nparams,
                                   int variadic, struct AstNode *body, int in_guest,
                                   char *err, size_t errcap);

#endif /* JACL_CODEGEN_H */
