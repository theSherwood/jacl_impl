/* Staged-macro I/O glue for the **in-guest** staging path (guest-JIT, docs/TEMEN_GUEST_JIT_STAGING.md
 * item 3/4). The difference from stage_glue.c (the native/separate-module path):
 *
 *   - No malloc/free/realloc override. This TU is linked INTO the compiler `.temen`, which already
 *     has an allocator (the on-ramp's + emit_shim.c); redefining malloc here would clobber it.
 *   - synrt_read_arg / synrt_read_rest read the argument wire from an in-window **buffer** the
 *     staging hook sets (`synrt_set_arg_wire`), not from stdin — a JITed unit invoked via
 *     `__vm_jit_invoke2(code, sp, _)` has no stdin.
 *   - synrt_write_result appends the result wire to an in-window **buffer** the hook drains
 *     (`synrt_take_result`), not stdout.
 *
 * These synrt_* run in the *compiler's* domain (the JITed macro entry reaches them through the
 * shared call_indirect table by slot — see the symtab the hook builds), so the buffers are plain
 * compiler globals: set the arg wire, invoke, drain the result. The jacl_vec_* / jacl_str_* the
 * glue calls are the compiler's own linked runtime copies. */
#include <stddef.h>
#include <string.h>
#include <stdlib.h>   /* malloc/realloc/free — the compiler's allocator */

#include "syn_rt.c"

JaclVal synrt_gensym(JaclVal prefix);          /* defined below; referenced by the symtab helper */
JaclVal synrt_str_empty(void);                 /* data-free string literal build (see below) */
JaclVal synrt_str_push_byte(JaclVal s, long b);   /* b is i64 to match the codegen's call sig */

/* The staged macro's data stack (the `sp` invoke2 passes to the entry). temen-llvm gives every
 * translated runtime function an implicit `sp` first param and grows the data stack **up** from it
 * (frame N+1 = sp + frame_size), so `sp` is the low end and this static region is its headroom. A
 * static array coexists with the compiler's window like jaclrt's heap — the linker places it. */
static __attribute__((aligned(16))) unsigned char g_macro_dstack[1u << 20];   /* 1 MiB */
unsigned long synrt_macro_dstack_base(void) { return (unsigned long)(void *)g_macro_dstack; }

/* The compiler guest's window size_log2, which the staged-macro object must declare to satisfy the
 * `Jit` memory-match precondition (temen-run: object.memory.size_log2 must equal the parent window).
 * Left unset (0) by default so `synrt_resolve_window_log2` probes the instantiated window once at
 * first JIT compile; a caller that already knows the window (e.g. `repl_guest.c`) can set it via
 * `synrt_set_window_log2`. See docs/TEMEN_GUEST_JIT_STAGING.md §3d. */
static unsigned char g_window_log2 = 0;
void synrt_set_window_log2(unsigned char n) { if (n) g_window_log2 = n; }
unsigned char synrt_window_log2(void) { return g_window_log2; }

/* ---- argument wire (hook -> macro), read by synrt_read_arg/read_rest ---- */

static const unsigned char *g_arg_buf;
static size_t g_arg_len, g_arg_pos;

/* Install the argument wire for the next staged run: read past the shared version byte and the
 * header (a bad/empty wire parks the cursor at end, so reads yield nil). Called by the staging
 * hook before `__vm_jit_invoke2`. */
void synrt_set_arg_wire(const unsigned char *buf, size_t len) {
  g_arg_buf = buf;
  g_arg_len = len;
  g_arg_pos = (len >= 1 && buf[0] == (unsigned char)synrt_wire_version()) ? 1 : len;
  if (g_arg_pos < len) synrt_read_header(buf, len, &g_arg_pos);
}
/* syn_rt's hook for `syntax-pos`: the hook installed the wire, header and all, before the run. */
void synrt_load_args(void) {}

JaclVal synrt_read_arg(void) {
  return synrt_decode_node(g_arg_buf, g_arg_len, &g_arg_pos);
}

/* Read a variadic rest parameter: a u32 count then that many syntax values, into a jaclrt vec. */
JaclVal synrt_read_rest(void) {
  uint32_t count = 0;
  if (g_arg_pos + 4 <= g_arg_len) { memcpy(&count, g_arg_buf + g_arg_pos, 4); g_arg_pos += 4; }
  JaclVal vec = jacl_vec_empty();
  for (uint32_t i = 0; i < count; i++)
    vec = jacl_vec_push(vec, synrt_decode_node(g_arg_buf, g_arg_len, &g_arg_pos));
  return vec;
}

/* ---- result wire (macro -> hook), written by synrt_write_result, drained by synrt_take_result ---- */

static unsigned char *g_res_buf;
static size_t g_res_len;

/* Encode `v` (the expansion, or the error the macro returned) to the result wire and stash it
 * for the hook to drain. Returns `v` (a codegen
 * `call.sym` expects one i64 result; the caller ignores it). A macro writes its result once. */
JaclVal synrt_write_result(JaclVal v) {
  size_t n; unsigned char *out = synrt_encode_result(v, &n);
  if (out) { free(g_res_buf); g_res_buf = out; g_res_len = n; }
  return v;
}

/* Hand the staging hook the last result wire (ownership transfers — the hook frees it) and clear
 * the slot so a subsequent run starts empty. NULL with `*len == 0` if the macro wrote nothing. */
unsigned char *synrt_take_result(size_t *len) {
  unsigned char *out = g_res_buf;
  *len = g_res_len;
  g_res_buf = NULL;
  g_res_len = 0;
  return out;
}

/* ---- compile_linked symbol table (name -> table slot) ---- */

/* The staging hook hands this to `__vm_jit_compile_linked`: it binds each runtime symbol a staged
 * macro body may import (`call.sym "jacl_vec_push"`, …) to that function's **call_indirect slot**.
 * A module function's funcref index *is* its slot, and temen-llvm lowers `&fn` to that index, so a
 * slot is just `(unsigned long)(void *)&fn`. Wire form (temen-run::decode_symbol_table): uleb count,
 * then per entry uleb namelen + name bytes + kind byte 0 (Slot) + uleb slot. The compile_linked
 * resolver uses only the names the unit actually imports, so a superset is fine; a *missing* name
 * fails closed. The `#define` renames in jaclrt_staging_guest.c are transparent here — `SYM(name)`
 * stringizes the canonical import name but takes `&name`, which expands to the (possibly `jrtg_`-
 * renamed) definition. The list now spans the whole codegen-emitted runtime surface (so in-guest
 * `[interpret …]` covers the full language, not just the macro subset); keep it in sync with
 * codegen.c's emit_rt_call/emit_void_call targets as the runtime grows. */

static void symtab_uleb(unsigned char *out, size_t cap, size_t *pos, unsigned long v) {
  for (;;) {
    unsigned char b = (unsigned char)(v & 0x7f);
    v >>= 7;
    if (*pos < cap) out[*pos] = v ? (b | 0x80) : b;
    (*pos)++;
    if (!v) break;
  }
}
static void symtab_entry(unsigned char *out, size_t cap, size_t *pos, const char *name,
                         unsigned long slot) {
  size_t nl = 0;
  while (name[nl]) nl++;
  symtab_uleb(out, cap, pos, (unsigned long)nl);
  for (size_t i = 0; i < nl; i++) { if (*pos < cap) out[*pos] = (unsigned char)name[i]; (*pos)++; }
  if (*pos < cap) out[*pos] = 0; /* kind 0 = Slot */
  (*pos)++;
  symtab_uleb(out, cap, pos, slot);
}

/* Emit the symtab into `out` (up to `cap` bytes) and return its true length; if the return value
 * exceeds `cap`, `out` was too small (call again with a bigger buffer). `#SYM(f)` = one entry
 * binding the import name "f" to `Slot(&f)`. */
size_t synrt_build_symtab(unsigned char *out, size_t cap) {
  static const unsigned long COUNT_PLACEHOLDER = 0;
  (void)COUNT_PLACEHOLDER;
  /* Count entries first (so the leading uleb count is exact) by running the body twice. */
  size_t n = 0, pos = 0;
#define SYM(f) do { \
    if (counting) n++; \
    else symtab_entry(out, cap, &pos, #f, (unsigned long)(void *)&f); \
  } while (0)
#define SYMLIST \
    /* the entry's runtime bring-up + scheduler root (temen_codegen_staged_macro func 0) */ \
    SYM(jacl_heap_init); SYM(jacl_intern_init); SYM(jacl_map_init); SYM(jacl_main_begin); SYM(jacl_main_finish); SYM(jacl_sched_run_main); \
    /* GC shadow-root frame push/pop emitted by irb_instrument_roots */ \
    SYM(jacl_root_enter); SYM(jacl_root_leave); \
    /* the staged-macro I/O glue */ \
    SYM(synrt_read_arg); SYM(synrt_read_rest); SYM(synrt_write_result); SYM(synrt_gensym); \
    /* the syntax builtins a staged body's syntax-* / make-syntax calls lower to */ \
    SYM(synrt_syntax_kind); SYM(synrt_syntax_datum); SYM(synrt_syntax_head); \
    SYM(synrt_syntax_args); SYM(synrt_syntax_commands); SYM(synrt_syntax_pos); \
    SYM(synrt_syntax_str); SYM(synrt_make_syntax2); SYM(synrt_make_syntax3); \
    SYM(synrt_syntax_error1); SYM(synrt_syntax_error2); \
    /* data-free string-literal construction (in-guest §3b) */ \
    SYM(synrt_str_empty); SYM(synrt_str_push_byte); \
    /* vectors / arrays (the plain-data syntax representation) */ \
    SYM(jacl_vec_empty); SYM(jacl_vec_push); SYM(jacl_vec_push_v); SYM(jacl_vec_get); \
    SYM(jacl_vec_get_at); SYM(jacl_vec_set_at); SYM(jacl_vec_concat); SYM(jacl_vec_slice); \
    SYM(jacl_arr_new); SYM(jacl_arr_push); SYM(jacl_arr_get_at); \
    /* strings */ \
    SYM(jacl_str_new); SYM(jacl_str_concat); SYM(jacl_str_concat_one); SYM(jacl_str_concat_n); \
    SYM(jacl_str_find); SYM(jacl_str_find_from); SYM(jacl_str_split); SYM(jacl_str_replace); \
    SYM(jacl_str_starts_with); SYM(jacl_str_ends_with); SYM(jacl_to_string); \
    /* scalars / misc used when a macro body computes */ \
    SYM(jacl_len); SYM(jacl_eq); SYM(jacl_add); SYM(jacl_sub); SYM(jacl_mul); \
    SYM(jacl_first); SYM(jacl_index_get); \
    /* closures (spawn/parallel/race compile each { block } to a 0-param closure) */ \
    SYM(jacl_closure_new); SYM(jacl_closure_new_shape); SYM(jacl_closure_set); SYM(jacl_closure_fn); \
    SYM(jacl_closure_fn_for); SYM(jacl_closure_arity_error); SYM(jacl_is_closure_v); \
    SYM(jacl_proc_sig_register); \
    /* top-level `def` bindings become runtime globals (jacl_global_get/set) */ \
    SYM(jacl_global_get); SYM(jacl_global_set); \
    /* concurrency runtime for in-guest interpret of concurrent source (in_guest=2 scheduler entry): \
     * the program body runs on the scheduler root fiber (jacl_sched_run_main, above); spawn/await/… \
     * reach these. `await`/`yield` lower to an inline `cont.suspend` (no import). */ \
    SYM(jacl_spawn); SYM(jacl_parallel); SYM(jacl_race); SYM(jacl_sleep); \
    /* --- the remaining codegen-emitted runtime surface, so in-guest `[interpret …]` covers the \
     * whole language, not just the macro/arithmetic subset (each name is inert unless the unit \
     * actually imports it). Kept in sync with codegen.c's emit_rt_call/emit_void_call targets. --- */ \
    /* maps + type predicates */ \
    SYM(jacl_map_empty); SYM(jacl_map_set); SYM(jacl_map_get); SYM(jacl_map_has_v); \
    SYM(jacl_map_remove); SYM(jacl_map_keys_v); SYM(jacl_map_vals_v); \
    SYM(jacl_is_map_v); SYM(jacl_is_error_v); SYM(jacl_not); \
    /* boxes / cells / atoms */ \
    SYM(jacl_box_new); SYM(jacl_box_get); SYM(jacl_box_set); \
    SYM(jacl_cell_new); SYM(jacl_cell_get); SYM(jacl_cell_set); SYM(jacl_atom_watchers); \
    SYM(jacl_closure_upval); \
    /* structs + field/dot access + Type System v2 */ \
    SYM(jacl_struct_new); SYM(jacl_struct_put); SYM(jacl_struct_init_field); \
    SYM(jacl_fstruct_new); SYM(jacl_fstruct_copy); SYM(jacl_fstruct_get); SYM(jacl_fstruct_put); \
    SYM(jacl_fstruct_addr_field); SYM(jacl_fbuf_subview_blob); SYM(jacl_fstruct_to_bytes); \
    SYM(jacl_unbox_fstruct); SYM(jacl_unbox_scalar); SYM(jacl_frame_view); \
    SYM(jacl_slice_from); SYM(jacl_slice_len_v); SYM(jacl_slice_get); SYM(jacl_slice_set); \
    SYM(jacl_f32_box); SYM(jacl_f32_unbox); SYM(jacl_f64_box); SYM(jacl_f64_unbox); \
    SYM(jacl_field_get); SYM(jacl_field_or_index); SYM(jacl_destructure_rest); SYM(jacl_dot_dyn); SYM(jacl_dot_dyn_set); SYM(jacl_qdot); \
    /* mutable arrays + buffers (Arr / Buf / flatbuf) */ \
    SYM(jacl_arr_copy); SYM(jacl_arr_set_at); SYM(jacl_arr_set_at_zero); \
    SYM(jacl_buf_get_checked); SYM(jacl_buf_offset_checked); \
    SYM(jacl_fbuf_new); SYM(jacl_fbuf_new_nd); SYM(jacl_fbuf_get); SYM(jacl_fbuf_set); SYM(jacl_tvec_mark); \
    /* typed pointers */ \
    SYM(jacl_ptr_cast); SYM(jacl_ptr_addr); SYM(jacl_addr_of); SYM(jacl_raw_ptr); \
    /* coercions */ \
    SYM(jacl_to_cast); SYM(jacl_widen_to); \
    /* generators + iteration (yield-based procs) */ \
    SYM(jacl_gen_new); SYM(jacl_gen_next); SYM(jacl_gen_done); \
    SYM(jacl_iter_key_at); SYM(jacl_iter_val_at); SYM(jacl_vec_reduce); \
    /* with-ctx dynamic scope */ \
    SYM(jacl_ctx_get); SYM(jacl_ctx_set_field); SYM(jacl_ctx_swap); \
    /* timeout (cooperative deadline over sleeping) */ \
    SYM(jacl_timeout_begin); SYM(jacl_timeout_end); \
    /* diagnostics / errors / traces */ \
    SYM(jacl_panic); SYM(jacl_assert_failed); SYM(jacl_cannot_call); \
    SYM(jacl_stack_trace); SYM(jacl_trace_push); SYM(jacl_trace_line); SYM(jacl_trace_snapshot); \
    /* comparisons + remaining arithmetic (the operator lowering table) */ \
    SYM(jacl_div); SYM(jacl_mod); SYM(jacl_lt); SYM(jacl_gt); SYM(jacl_le); SYM(jacl_ge); SYM(jacl_ne); \
    /* errors + taint/secret flags */ \
    SYM(jacl_error_new); SYM(jacl_error_val); \
    SYM(jacl_set_taint_v); SYM(jacl_set_taint_v2); SYM(jacl_clear_taint_v); SYM(jacl_clear_taint_v2); SYM(jacl_is_tainted_v); SYM(jacl_taint_origin_v); \
    SYM(jacl_set_secret_v); SYM(jacl_set_secret_v2); SYM(jacl_clear_secret_v); SYM(jacl_clear_secret_v2); SYM(jacl_is_secret_v); SYM(jacl_secret_origin_v); \
    /* more predicates + atoms + watchers */ \
    SYM(jacl_is_atom_v); SYM(jacl_is_box_v); SYM(jacl_is_future_v); \
    SYM(jacl_atom_new); SYM(jacl_watch); SYM(jacl_unwatch); \
    /* ranges, indexing, slicing, arr push/pop */ \
    SYM(jacl_range_vec); SYM(jacl_range_inclusive); SYM(jacl_index_op); SYM(jacl_slice_op); \
    SYM(jacl_arr_pop); SYM(jacl_arr_push_v); SYM(jacl_assert_type); \
    /* typed-pointer deref/offset */ \
    SYM(jacl_ptr_deref); SYM(jacl_ptr_offset); \
    /* streams + the interpret-prelude materializer */ \
    SYM(jacl_lines); SYM(jacl_interpret_prelude); \
    /* file-system capability surface */ \
    SYM(jacl_read_file); SYM(jacl_write_file); SYM(jacl_append_file); \
    SYM(jacl_delete_file); SYM(jacl_file_exists); SYM(jacl_list_dir); SYM(jacl_file_info); \
    /* builtins reaching capabilities / nested interpret */ \
    SYM(jacl_print); SYM(jacl_exec_capture); SYM(jacl_interpret1); SYM(jacl_interpret2)
  int counting = 1;
  SYMLIST;
  /* Rewind and emit for real, prefixed by the count. */
  counting = 0;
  pos = 0;
  symtab_uleb(out, cap, &pos, (unsigned long)n);
  SYMLIST;
#undef SYM
#undef SYMLIST
  return pos;
}

/* `[gensym]` / `[gensym "prefix"]`: mint a fresh name `prefix__N` as a plain-data var-ref syntax
 * value. The host renames each for the expansion that made it when the result comes back
 * (syn_wire.c), so N only has to be unique within a run. */
JaclVal synrt_gensym(JaclVal prefix) {
  static uint32_t g_gensym_ctr;
  return synrt_gensym_node(prefix, g_gensym_ctr++);
}

/* Data-free string-literal construction for in-guest staged macros (§3b). The macro object emits
 * `synrt_str_empty()` then one `synrt_str_push_byte(s, b)` per literal byte, so it carries no `data`
 * segment (the §22 `Jit` cap forbids them). The pointer-based `jacl_str_new` runs HERE, in the
 * compiler, over a C local — not in the macro object — so no data segment appears on the wire. */
JaclVal synrt_str_empty(void) { return jacl_str_new("", 0); }
JaclVal synrt_str_push_byte(JaclVal s, long b) {
  char c = (char)b;
  return jacl_str_concat(s, jacl_str_new(&c, 1));
}
