/* codegen.c — JACL AST → TEMEN-IR (P2.2–P2.4 scaffold). See codegen.h. */
#include "codegen.h"

#include "../src/jacl.h"   /* AstNode, AstNodeType, HeadId, JaclType */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* JaclVal encodings (see runtime/jaclrt.h). */
#define JACL_TAG_I32_SHIFTED ((uint64_t)0x02 << 56)
#define JACLVAL_FALSE        ((int64_t)((uint64_t)0x01 << 56))   /* JACL_FALSE */
#define JACLVAL_TRUE         ((int64_t)(((uint64_t)0x01 << 56) | 1)) /* JACL_TRUE */
#define JACLVAL_NIL          ((int64_t)0)                        /* JACL_NIL   */
#define JACLVAL_FLAG_ERROR   ((int64_t)((uint64_t)1 << 61))       /* JACL_FLAG_ERROR */
#define JACLVAL_FLAG_SECRET  ((int64_t)((uint64_t)1 << 62))       /* JACL_FLAG_SECRET */
#define JACLVAL_FLAG_TAINTED ((int64_t)((uint64_t)1 << 63))       /* JACL_FLAG_TAINTED */
/* The three flags a raw, untagged word has nowhere to put. Tested as one mask at every
 * dyn -> static crossing (jacl #95, INVARIANTS.md V3). */
#define JACLVAL_FLAGS_ALL    (JACLVAL_FLAG_ERROR | JACLVAL_FLAG_SECRET | JACLVAL_FLAG_TAINTED)
#define JACL_TAG_MASK_SHIFTED ((int64_t)((uint64_t)0xFF << 56))   /* type index + flag bits */
static int64_t jaclval_i32(int32_t x) {
  return (int64_t)(JACL_TAG_I32_SHIFTED | (uint64_t)(uint32_t)x);
}

/* Runtime function for a binary operator head, or NULL. Arithmetic folds for >2
 * args; comparisons are used binary (in conditions). */
static const char *binary_runtime_fn(uint16_t head_id) {
  switch (head_id) {
    case HEAD_PLUS:    return "jacl_add";
    case HEAD_PLUS_PCT:  return "jacl_wrap_add";
    case HEAD_MINUS_PCT: return "jacl_wrap_sub";
    case HEAD_STAR_PCT:  return "jacl_wrap_mul";
    case HEAD_MINUS:   return "jacl_sub";
    case HEAD_STAR:    return "jacl_mul";
    case HEAD_SLASH:   return "jacl_div";
    case HEAD_PERCENT: return "jacl_mod";
    case HEAD_LT:      return "jacl_lt";
    case HEAD_LE:      return "jacl_le";
    case HEAD_GT:      return "jacl_gt";
    case HEAD_GE:      return "jacl_ge";
    case HEAD_EQ_EQ:   return "jacl_eq";
    case HEAD_BANG_EQ: return "jacl_ne";
    default:           return NULL;
  }
}

/* ---- compile context: current block + lexical environment ----
 *
 * TEMEN is block-local SSA, so any value used in a block must be one of its params or
 * defined in it. Across control-flow edges we therefore thread a *frame* — the data-
 * stack pointer `sp` plus every live local — as block params: a branch passes the
 * current frame, and the target block rebinds `sp`/locals to its params. A `set`
 * inside a branch updates a local's SSA id in that block, so the merge block's param
 * for it naturally becomes the phi of the two edges. */
#define IRB_MAX_FRAME 256
#define CG_MAX_PARAMS 64
/* A closure's shape bit: its last parameter collects the rest (runtime/jaclrt.h JACL_CLOSURE_REST) */
#define CLOSURE_REST 0x8000
/* Top-level names a program, or a REPL session's lines together, may bind (the global map's). */
#define CG_MAX_GLOBALS 1024

/* How a binding's value is represented in its frame slot. A `dyn` binding holds a tagged
 * JaclVal; one the typer proved is `i64` holds an untagged 64-bit word — a C variable, no
 * tag, no spare bits (#106). Reading always goes through `env_value`, which coerces a raw
 * binding back to a tagged JaclVal, so a site that has not been taught about raw values
 * gets a correct (if slower) value instead of reading a raw word as a tag. A missed
 * coercion would be silent garbage, so the default has to be the safe one. */
typedef enum { REP_TAGGED = 0, REP_I32, REP_I64, REP_U32, REP_U64, REP_F32, REP_F64 } BindRep;

/* How an `extern`'s param or result crosses the C ABI (#290). A scalar crosses as the raw word of
 * its declared width, the representation a raw binding of that type holds: `i64` and `u64` as all
 * 64 bits, `u32` zero-extended, and `i32`, the narrower integers, `bool` and an untyped param as a
 * native i32, as C passes them. A pointer param decays to a raw i64 address. */
typedef enum {
  EXTERN_I32 = REP_I32, EXTERN_I64 = REP_I64, EXTERN_U32 = REP_U32, EXTERN_U64 = REP_U64,
  EXTERN_PTR = 10
} ExternKind;

/* The frame is all-i64, so a raw 32-bit binding lives in the low half of its slot. The
 * invariant, stamped at every store and relied on by every read:
 *
 *     a REP_I32 slot holds the **sign-extended** value,
 *     a REP_U32 slot holds the **zero-extended** value.
 *
 * Either way the slot reads as the same *number* at 64 bits, which is what makes a stray
 * 64-bit compare on it right instead of subtly wrong — and for the unsigned width that means
 * zero-extension, since a u32 above `INT32_MAX` sign-extended would read as negative. (Pins
 * are a different thing and stay zero-extended whatever the rep: a pin round-trips bits, not
 * a value.) */

typedef struct {
  const char *name;
  uint32_t    len;
  uint32_t    scope_mark; /* #271 item 6: macro hygiene scope mark (0 = unmarked) */
  IrVal       value;   /* SSA value, or (when is_cell) the cell pointer */
  int         is_mut;
  int         is_cell; /* a captured `mut`: backed by a heap cell, shared on capture */
  /* static annotation carried from a typed [Arr T]/[Buf N T] def (compile-time checks) */
  const char *elem_type; uint32_t elem_type_len;   /* declared element type, or NULL */
  int32_t     buf_size;                            /* fixed Buf length, or -1 */
  BindRep     rep;                                 /* tagged JaclVal, or a raw machine word */
  int         struct_sdef_idx;                     /* index into cx->sdefs when typed struct, else -1 */
} Binding;

/* A top-level proc: name -> its TEMEN function + arity. Registered before any body is
 * compiled, so (mutual) recursion resolves. */
typedef struct {
  const char *name;
  uint32_t    len;
  IrFunc     *func;
  int         arity;
  int         is_generator; /* body contains `yield` → a fiber generator (sp, arg) */
  int         returns_stream; /* return annotation is `[Stream T]` → a typed stream */
  int         variadic;     /* last param is `..rest`: extra call args pack into a vec */
  int         fixed_arity;  /* count of fixed params before the rest (variadic only) */
  AstNode    *def; /* the proc AST_COMMAND, recompiled in pass 2 */
  IrFunc     *wrapper; /* lazily-created closure-ABI adapter for `$proc` value refs */
  /* ---- raw-convention entry (#94 slice 2a) ----
   *
   * A proc with at least one `i32`/`i64` param gets a *second* function whose typed params
   * arrive as raw, untagged words instead of tagged JaclVals — so a direct call that can
   * prove the argument types skips the box at the call site and the unbox in the callee.
   *
   * Two entry points rather than one changed convention, deliberately. Making the single
   * entry raw would oblige *every* caller to agree, and one that did not — a closure value,
   * a module export, an indirect call — would hand a tagged JaclVal to code reading a raw
   * word. That is silent garbage, the one failure mode INVARIANTS.md V7 forbids, and proving
   * "this proc is never referenced as a value" across a whole program is exactly the kind of
   * analysis that is easy to get subtly wrong. With two entries the boxed one stays correct
   * for every caller that cannot prove anything, and the proof obligation is local to a call
   * site that already has the types in hand.
   *
   * The body is compiled into `rawfunc`; `func` becomes a thin adapter that unboxes and
   * forwards.
   *
   * ---- raw returns (#94 slice 2b) ----
   *
   * When the return annotation is a raw-able width, `rawfunc` returns **two** i64s:
   * `(value, error)`. A raw word has no bit for the error flag (V6), so the flag becomes a
   * second result rather than a branch out of the callee — the callee stays a leaf and the
   * decision lands at the call site, which is the only place that knows whether the value
   * is wanted raw or boxed. `error` is 0 on the normal path and a flagged JaclVal otherwise;
   * when it is non-zero `value` is 0, so a caller that forgets to look cannot read a
   * plausible number (V7). */
  IrFunc     *rawfunc;              /* NULL when no param and no return is a raw-able width */
  uint8_t     prep[CG_MAX_PARAMS];  /* BindRep per param; REP_TAGGED where not proved */
  uint8_t     rawret;               /* BindRep of the return; REP_TAGGED = boxed as before */
} Proc;

/* A closure literal whose body is compiled after its creation site (a worklist, so
 * nested closures are handled). The closure function is `(i64 sp, i64 self, args…)`;
 * its body reads captures back from `self`. Names point into the (arena-lived) AST. */
typedef struct {
  IrFunc     *func;
  AstNode    *body;
  const char *pnames[CG_MAX_PARAMS]; uint32_t plens[CG_MAX_PARAMS]; int nparams;
  int rest;   /* the last parameter collects the rest: the function takes (sp, self, args) */
  const char *cnames[CG_MAX_PARAMS]; uint32_t clens[CG_MAX_PARAMS]; uint32_t cmarks[CG_MAX_PARAMS]; int ccell[CG_MAX_PARAMS]; int ncaps;
} Pending;

typedef struct {
  char  *err;
  size_t errcap;
  int    failed;

  IrModule *m;  /* the module under construction (closures append functions) */
  IrFunc *f;
  IrBlock cur;  /* block currently being emitted into */
  IrVal   sp;   /* current value-id of the data-stack pointer in `cur` */

  Binding *locals; int nlocals, cap_locals; /* flat env (most-recent wins) */
  int     *marks;  int nmarks,  cap_marks;  /* scope start indices into locals */

  Proc *procs; int nprocs, cap_procs;       /* top-level proc table (persists) */
  Pending *pending; int npending, cap_pending; /* closure bodies to compile */

  /* Names captured by some closure in the function currently being compiled — a `mut`
   * among them is boxed in a heap cell so mutations are shared with the closure. */
  const char *capset[CG_MAX_PARAMS]; uint32_t capsetlen[CG_MAX_PARAMS]; int ncapset;

  /* innermost enclosing loop (break/continue targets); width = frame at loop entry */
  IrBlock loop_continue, loop_break; int loop_width; int in_loop;
  int loop_brk_ok;  /* innermost loop carries a `break V` result slot (BRK_SENTINEL) */
  /* innermost enclosing try (statement errors branch to the handler, not return) */
  IrBlock try_target; int try_width; int in_try;
  int cur_is_generator; /* the proc currently being compiled contains `yield` */
  /* BindRep of the function currently being compiled INTO. REP_TAGGED for every boxed
   * entry, closure and top-level; otherwise this is a raw entry whose every `return` — the
   * tail value, the statement-error branch, an overflow branch — hands back the
   * `(value, error)` pair. Set beside `cx->f`, never independently. */
  uint8_t ret_raw;

  /* May the expression being compiled move the emission point to a new block?
   * `move_ok` is set by a parent immediately before compiling a child and applies to
   * that child only (compile_expr snapshots it into `move_ok_here` and clears it), so
   * a construct that emits a block diamond for an expression — the monomorphic binop
   * guard — is only reached from a position whose consumer tolerates the move. */
  int move_ok, move_ok_here;

  /* struct declarations: flat LP64 LE C-ABI records (Type System v2, #340), with legacy
   * dynamic fallback when data_free (in-guest macro staging) or non-static fields. */
  struct SDef {
    const char *name; uint32_t len;
    const char *fn[CG_MAX_PARAMS]; uint32_t fl[CG_MAX_PARAMS];
    const char *ft[CG_MAX_PARAMS]; uint32_t ftl[CG_MAX_PARAMS];   /* field type name/len */
    int nf;
    uint32_t tidx;   /* the typer's index for it, which its declaration carries; UINT32_MAX for
                      * one an earlier REPL line declared (this line's typer never saw it) */
    struct {
      uint32_t offset;
      uint32_t size;
      uint32_t align;
      uint16_t type_code; /* 0..9 scalar, 10 bool, 11 ptr, 12 slice, 13 fnptr, 14 struct, 15 buf */
      uint64_t aux;       /* slice: elem_code; buf: ((uint64_t)elem_code << 32) | count */
      int      child_sdef_idx; /* nested flat struct index into cx->sdefs, else -1 */
    } flay[CG_MAX_PARAMS];
    uint32_t byte_size;
    uint32_t byte_align;
    uint32_t type_id;
    uint64_t desc_data_off;
    int      layout_ready;   /* 0=uncomputed, 1=visiting, 2=done */
    int      is_flat;        /* 1 if all fields are static flat LP64 LE types */
    int      desc_emitted;   /* 1 once JaclFlatDesc has been added to cx->m data */
  } *sdefs;
  int nsdefs, cap_sdefs;

  /* extern (FFI) declarations: name -> C-ABI signature. Each param and the result cross in their
   * declared C width (an `ExternKind`); a pointer param ([Ptr T]/[Buf N T]) decays to a raw i64
   * address. See docs/TEMEN_BUFFERS.md. */
  struct EDef {
    char name[64]; uint32_t len;   /* NUL-terminated (the import symbol passed to the linker) */
    int arity;
    uint8_t pkind[CG_MAX_PARAMS];  /* ExternKind of each param */
    uint8_t rkind;                 /* ExternKind of the result, never EXTERN_PTR */
  } edefs[64];
  int nedefs;

  /* module globals — names bound at top level, visible from any proc/closure via the
   * runtime global map (jacl_global_get/set). Populated by a pre-scan of the top-level forms. */
  const char **globals; uint32_t *globalslen; int nglobals, cap_globals;
  /* A top-level `mut` that some proc reads or sets (jacl #168): it lives in the global map only —
   * no top-level local or cell — so top-level code, its closures and every proc see one value. */
  uint8_t *global_shared;
  const TemenReplEnv *repl_env;   /* earlier REPL lines' globals & structs (#260) */
  int at_top_level;   /* compiling the top-level forms → def/mut also mirror into the global map */
  int wants_trace;    /* program uses `[stack-trace]` → emit call-stack instrumentation */
  const char *cur_proc; uint32_t cur_proc_len;  /* name of the proc being compiled (for traces) */
  int module_mode;   /* compiling a multi-module program: top-level `mut` globals are boxed so a
                      * cross-module import shares one cell (deref/reset), matching the reference. */
  int staged_macro;  /* compiling a staged-macro body (temen_codegen_staged_macro): a `[gensym]`
                      * inside syntax-quote lowers to a runtime name-mint (synrt_gensym). In the
                      * normal path macros are pre-expanded, so compile_synquote never sees it. */
  int data_free;     /* in-guest staging (temen_codegen_staged_macro in_guest): string literals must
                      * NOT emit a `data` segment (the §22 `Jit` cap rejects them), so they build
                      * incrementally from immediate bytes via synrt_str_* — see compile_string_literal. */
  int repl;          /* compiling a REPL line (temen_codegen_repl): a global may hold a closure an
                      * earlier line defined, so a command headed by one calls it. */
  int in_repl_proc;  /* inside a non-generator REPL proc body: balance jacl_repl_call_enter/leave */
  SchemaRegistry schema_reg; /* unified schema declarations (#371) */
} Cx;
typedef struct SDef SDef;

static void cx_fail(Cx *cx, const char *msg); /* fwd */

static uint32_t cg_fnv1a(const char *s, uint32_t l) {
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < l; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
  return h;
}

static int repl_env_has_global(const TemenReplEnv *env, const char *s, uint32_t l) {
  if (!env || env->nglobals == 0) return 0;
  if (env->global_ht && env->global_ht_mask) {
    uint32_t idx = cg_fnv1a(s, l) & env->global_ht_mask;
    for (;;) {
      uint32_t slot = env->global_ht[idx];
      if (!slot) return 0;
      uint32_t gi = slot - 1;
      if (env->global_lens[gi] == l && memcmp(env->globals[gi], s, l) == 0) return 1;
      idx = (idx + 1) & env->global_ht_mask;
    }
  }
  for (uint32_t i = 0; i < env->nglobals; i++)
    if (env->global_lens[i] == l && memcmp(env->globals[i], s, l) == 0) return 1;
  return 0;
}

static int is_global_name(Cx *cx, const char *s, uint32_t l) {
  for (int i = 0; i < cx->nglobals; i++)
    if (cx->globalslen[i] == l && memcmp(cx->globals[i], s, l) == 0) return 1;
  return repl_env_has_global(cx->repl_env, s, l);
}
static void global_add(Cx *cx, const char *s, uint32_t l) {
  if (is_global_name(cx, s, l)) return;
  if (cx->nglobals == cx->cap_globals) {
    int cap = cx->cap_globals ? cx->cap_globals * 2 : 32;
    const char **g = realloc(cx->globals, (size_t)cap * sizeof *g);
    uint32_t *gl = realloc(cx->globalslen, (size_t)cap * sizeof *gl);
    uint8_t *gs = realloc(cx->global_shared, (size_t)cap * sizeof *gs);
    if (!g || !gl || !gs) {
      if (g) cx->globals = g;
      if (gl) cx->globalslen = gl;
      if (gs) cx->global_shared = gs;
      cx_fail(cx, "out of memory");
      return;
    }
    cx->globals = g; cx->globalslen = gl; cx->global_shared = gs;
    cx->cap_globals = cap;
  }
  cx->globals[cx->nglobals] = s; cx->globalslen[cx->nglobals] = l; cx->global_shared[cx->nglobals] = 0;
  cx->nglobals++;
}
static int is_shared_global(Cx *cx, const char *s, uint32_t l) {
  if (cx->repl) return is_global_name(cx, s, l);
  for (int i = 0; i < cx->nglobals; i++)
    if (cx->globalslen[i] == l && memcmp(cx->globals[i], s, l) == 0) return cx->global_shared[i];
  return 0;
}

static void cx_free(Cx *cx) {
  free(cx->locals);
  free(cx->marks);
  free(cx->procs);
  free(cx->pending);
  free(cx->sdefs);
  free(cx->globals);
  free(cx->globalslen);
  free(cx->global_shared);
}

typedef struct EDef EDef;

static EDef *edef_lookup(Cx *cx, const char *name, uint32_t len) {
  for (int i = 0; i < cx->nedefs; i++)
    if (cx->edefs[i].len == len && memcmp(cx->edefs[i].name, name, len) == 0) return &cx->edefs[i];
  return NULL;
}

static SDef *sdef_push(Cx *cx, AstNode *node, uint32_t tidx) {
  if (cx->nsdefs == cx->cap_sdefs) {
    int cap = cx->cap_sdefs ? cx->cap_sdefs * 2 : 32;
    SDef *p = realloc(cx->sdefs, (size_t)cap * sizeof *p);
    if (!p) { cx_fail(cx, "out of memory"); return NULL; }
    cx->sdefs = p;
    cx->cap_sdefs = cap;
  }
  SDef *sd = &cx->sdefs[cx->nsdefs++];
  memset(sd, 0, sizeof *sd);
  int is_schema = (node->type == AST_DEFSCHEMA);
  sd->name = is_schema ? node->data.defschema.name : node->data.defstruct.name;
  sd->len  = is_schema ? node->data.defschema.name_len : node->data.defstruct.name_len;
  sd->tidx = tidx;
  sd->nf = 0;
  uint32_t fc = is_schema ? node->data.defschema.entry_count : node->data.defstruct.field_count;
  const char **fnames = is_schema ? node->data.defschema.entry_names : node->data.defstruct.field_names;
  uint32_t    *fnlens = is_schema ? node->data.defschema.entry_name_lens : node->data.defstruct.field_name_lens;
  const char **ftypes = is_schema ? node->data.defschema.entry_types : node->data.defstruct.field_types;
  uint32_t    *ftlens = is_schema ? node->data.defschema.entry_type_lens : node->data.defstruct.field_type_lens;
  for (uint32_t k = 0; k < fc && sd->nf < CG_MAX_PARAMS; k++) {
    sd->fn[sd->nf] = fnames[k];
    sd->fl[sd->nf] = fnlens[k];
    sd->ft[sd->nf] = ftypes ? ftypes[k] : NULL;
    sd->ftl[sd->nf] = ftlens ? ftlens[k] : 0;
    sd->flay[sd->nf].child_sdef_idx = -1;
    sd->nf++;
  }
  return sd;
}
static int sdef_index(Cx *cx, const char *name, uint32_t len) {
  for (int i = 0; i < cx->nsdefs; i++)
    if (cx->sdefs[i].len == len && memcmp(cx->sdefs[i].name, name, len) == 0) return i;
  if (cx->repl_env) {
    for (uint32_t i = cx->repl_env->nstructs; i > 0; i--) {
      AstNode *n = cx->repl_env->structs[i - 1];
      const char *nn = (n->type == AST_DEFSCHEMA) ? n->data.defschema.name : n->data.defstruct.name;
      uint32_t nl = (n->type == AST_DEFSCHEMA) ? n->data.defschema.name_len : n->data.defstruct.name_len;
      if (n->type == AST_DEFSCHEMA && !n->data.defschema.is_flat) continue;
      if (nl == len && memcmp(nn, name, len) == 0) {
        if (sdef_push(cx, n, UINT32_MAX)) return cx->nsdefs - 1;
        return -1;
      }
    }
  }
  return -1;
}
static SDef *sdef_lookup(Cx *cx, const char *name, uint32_t len) {
  int idx = sdef_index(cx, name, len);
  return idx >= 0 ? &cx->sdefs[idx] : NULL;
}
static void sdef_register(Cx *cx, AstNode *node, uint32_t tidx) {
  const char *nn = (node->type == AST_DEFSCHEMA) ? node->data.defschema.name : node->data.defstruct.name;
  uint32_t nl = (node->type == AST_DEFSCHEMA) ? node->data.defschema.name_len : node->data.defstruct.name_len;
  for (int i = 0; i < cx->nsdefs; i++)
    if (cx->sdefs[i].len == nl && memcmp(cx->sdefs[i].name, nn, nl) == 0)
      return;
  (void)sdef_push(cx, node, tidx);
}

static void cx_fail(Cx *cx, const char *msg) {
  if (!cx->failed && cx->err && cx->errcap) snprintf(cx->err, cx->errcap, "codegen: %s", msg);
  cx->failed = 1;
}
static void cx_failf(Cx *cx, const char *fmt, const char *name, uint32_t len) {
  if (!cx->failed && cx->err && cx->errcap) snprintf(cx->err, cx->errcap, fmt, (int)len, name);
  cx->failed = 1;
}

static int name_eq(const Binding *bd, const char *name, uint32_t len) {
  if (!len) return 0;   /* pins are unnamed frame slots; they never resolve by name */
  return bd->len == len && memcmp(bd->name, name, len) == 0;
}

static void scope_enter(Cx *cx) {
  if (cx->nmarks == cx->cap_marks) {
    cx->cap_marks = cx->cap_marks ? cx->cap_marks * 2 : 8;
    cx->marks = realloc(cx->marks, (size_t)cx->cap_marks * sizeof(int));
    if (!cx->marks) { fprintf(stderr, "codegen: oom\n"); abort(); }
  }
  cx->marks[cx->nmarks++] = cx->nlocals;
}
static void scope_exit(Cx *cx) {
  cx->nlocals = cx->marks[--cx->nmarks];
}

static Binding *env_lookup_exact(Cx *cx, const char *name, uint32_t len, uint32_t scope_mark) {
  for (int i = cx->nlocals - 1; i >= 0; i--)
    if (name_eq(&cx->locals[i], name, len) && cx->locals[i].scope_mark == scope_mark)
      return &cx->locals[i];
  return NULL;
}

static Binding *env_lookup_marked(Cx *cx, const char *name, uint32_t len, uint32_t scope_mark) {
  Binding *exact = env_lookup_exact(cx, name, len, scope_mark);
  if (exact) return exact;
  /* Fallback: a macro-introduced reference (scope_mark != 0) may resolve to an unmarked outer
   * binding (scope_mark == 0), while an unmarked caller reference (scope_mark == 0) must never
   * capture a macro-introduced binding (scope_mark != 0). Matches typer__scope_resolve. */
  if (scope_mark != 0) {
    return env_lookup_exact(cx, name, len, 0);
  }
  return NULL;
}

static Binding *env_lookup(Cx *cx, const char *name, uint32_t len) {
  return env_lookup_marked(cx, name, len, 0);
}

static void locals_push(Cx *cx, Binding b) {
  if (cx->nlocals == cx->cap_locals) {
    cx->cap_locals = cx->cap_locals ? cx->cap_locals * 2 : 8;
    cx->locals = realloc(cx->locals, (size_t)cx->cap_locals * sizeof(Binding));
    if (!cx->locals) { fprintf(stderr, "codegen: oom\n"); abort(); }
  }
  cx->locals[cx->nlocals++] = b;
}

/* Read a binding as a tagged JaclVal — the safe default. A raw i64 binding is boxed here,
 * and the box canonicalizes (#107), so a typed i64 holding 37 reaches dynamic code as the
 * inline 37 every other spelling produces. */
static IrVal emit_rt_call(Cx *cx, const char *fn, const IrVal *args, int nargs);   /* fwd */
static IrVal box_i32(Cx *cx, IrVal v);                                            /* fwd */
static IrVal unbox_i32(Cx *cx, IrVal boxed);                                      /* fwd */

/* The four raw reps are two independent dimensions — width and signedness — so the sites that
 * only care about one ask these rather than switching on all four. */
static int rep_unsigned(uint8_t rep) { return rep == REP_U32 || rep == REP_U64; }
static int rep_float(uint8_t rep) { return rep == REP_F32 || rep == REP_F64; }
static uint8_t type_for_rep(uint8_t rep) {
  return rep == REP_I32 ? TYPE_I32 : rep == REP_I64 ? TYPE_I64
       : rep == REP_U32 ? TYPE_U32 : rep == REP_U64 ? TYPE_U64
       : rep == REP_F32 ? TYPE_F32 : rep == REP_F64 ? TYPE_F64 : TYPE_DYN;
}
/* The runtime's raw->tagged direction for a rep. The unsigned widths box into the **signed**
 * tower (`docs/TEMEN_NUMERICS.md`: `dyn` has no unsigned form), so a u64 past `INT64_MAX`
 * becomes a bigint — `jacl_u64_box` makes that choice. A u32 can never reach it, so the
 * cheaper signed box is exact there. */
static const char *rep_box_fn(uint8_t rep) {
  return rep == REP_U64 ? "jacl_u64_box"
       : rep == REP_F64 ? "jacl_f64_box"
       : rep == REP_F32 ? "jacl_f32_box"
       : "jacl_i64_box";
}
static IrVal box_f32_bits(Cx *cx, IrVal zext_bits) {
  IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)((uint64_t)0x03 << 56));
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, zext_bits, tag);
}
static IrVal env_value(Cx *cx, Binding *bd) {
  if (bd->is_cell) { IrVal a[] = {cx->sp, bd->value}; return emit_rt_call(cx, "jacl_cell_get", a, 2); }
  if (bd->rep == REP_I64 || bd->rep == REP_U32 || bd->rep == REP_U64 || bd->rep == REP_F64) {
    IrVal a[] = {cx->sp, bd->value};
    return emit_rt_call(cx, rep_box_fn(bd->rep), a, 2);
  }
  if (bd->rep == REP_F32) return box_f32_bits(cx, bd->value);
  /* i32 needs no runtime help either way: the inline tagged form *is* the payload with a tag
   * above it, so re-tagging is a narrow and an OR. No allocation, so nothing to canonicalize
   * — an i32 is already the narrowest representation of its value. */
  if (bd->rep == REP_I32) return box_i32(cx, unbox_i32(cx, bd->value));
  return bd->value;
}
/* Read a binding as a raw 64-bit word, for the typed-i64 arithmetic path. A tagged binding
 * is unwrapped through the runtime, which is the slow direction — the typed path is meant
 * to be reading raw bindings. */
static IrVal env_raw_i64(Cx *cx, Binding *bd) {
  if (bd->rep == REP_I64 && !bd->is_cell) return bd->value;
  IrVal a[] = {cx->sp, env_value(cx, bd)};
  return emit_rt_call(cx, "jacl_i64_unbox", a, 2);
}
/* Read a binding as a native i32. Both representations keep the payload in the low 32 bits —
 * a REP_I32 slot holds the sign-extended value, a tagged i32 holds the tag above it — so the
 * narrow is the whole conversion either way, and this costs nothing over the tagged read it
 * replaces. A cell still has to be loaded first. */
static IrVal env_raw_i32(Cx *cx, Binding *bd) {
  if (bd->rep == REP_I32 && !bd->is_cell) return unbox_i32(cx, bd->value);
  return unbox_i32(cx, env_value(cx, bd));
}
/* Read a binding as a raw **unsigned** word of `bits` width. A matching raw slot is the word
 * itself; anything else goes through `jacl_u64_unbox`, which — unlike the i32 read above —
 * cannot be a bare narrow, because a u32 above `INT32_MAX` is boxed as a *wide cell* and
 * narrowing that would take the low half of its pointer. */
static IrVal env_raw_uint(Cx *cx, Binding *bd, int bits) {
  uint8_t want = bits == 32 ? REP_U32 : REP_U64;
  IrVal w;
  if (bd->rep == want && !bd->is_cell) w = bd->value;
  else { IrVal a[] = {cx->sp, env_value(cx, bd)}; w = emit_rt_call(cx, "jacl_u64_unbox", a, 2); }
  return bits == 32 ? unbox_i32(cx, w) : w;
}
/* Read a binding as a native f32 or f64 SSA value (#94). */
static IrVal env_raw_f32(Cx *cx, Binding *bd) {
  IrVal bits;
  if (bd->rep == REP_F32 && !bd->is_cell) bits = unbox_i32(cx, bd->value);
  else {
    IrVal a[] = {cx->sp, env_value(cx, bd)};
    bits = unbox_i32(cx, emit_rt_call(cx, "jacl_f32_unbox", a, 2));
  }
  return irb_cast(cx->f, cx->cur, IRB_REINTERP_I32_F32, bits);
}
static IrVal env_raw_f64(Cx *cx, Binding *bd) {
  IrVal bits;
  if (bd->rep == REP_F64 && !bd->is_cell) bits = bd->value;
  else {
    IrVal a[] = {cx->sp, env_value(cx, bd)};
    bits = emit_rt_call(cx, "jacl_f64_unbox", a, 2);
  }
  return irb_cast(cx->f, cx->cur, IRB_REINTERP_I64_F64, bits);
}

/* ---- value-level representation conversions (#94 item 2) ----
 *
 * `env_value` / `env_raw_*` above convert when READING a binding. These are the same two
 * directions on a loose value, for the sites that WRITE one: a `set`, and a `mut`
 * re-declaration. They exist because a slot's representation is fixed at its first
 * declaration while the value assigned to it later need not match — `mut` is
 * function-scoped and re-declarable, so `mut i64 n 1` followed by a bare `mut n 2` in an
 * if-branch re-binds the same slot from an unannotated (tagged) value. */

/* A raw word of representation `rep` as a tagged JaclVal. Mirrors `env_value`'s raw arm,
 * including its canonicalization (#107): a raw i64 holding 37 boxes to the inline 37. */
static IrVal raw_to_tagged(Cx *cx, IrVal raw, uint8_t rep) {
  if (rep == REP_TAGGED) return raw;
  if (rep == REP_I32) return box_i32(cx, unbox_i32(cx, raw));
  if (rep == REP_F32) return box_f32_bits(cx, raw);
  IrVal a[] = {cx->sp, raw};
  return emit_rt_call(cx, rep_box_fn(rep), a, 2);
}
/* A tagged JaclVal as a raw word of representation `rep` — the slot invariants apply, so a
 * REP_I32 word is sign-extended and a REP_U32 word zero-extended. Mirrors `env_raw_*`'s
 * fallback arm and makes the same trade it does: the `jacl_*_unbox` crossings type-check,
 * the i32 narrow does not (the representation's documented hazard, #114), which is why a
 * raw i32 slot is only ever created where the typer proved the value. */
static IrVal tagged_to_raw(Cx *cx, IrVal v, uint8_t rep) {
  if (rep == REP_TAGGED) return v;
  if (rep == REP_I32)
    return irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, unbox_i32(cx, v));
  IrVal a[] = {cx->sp, v};
  if (rep == REP_I64) return emit_rt_call(cx, "jacl_i64_unbox", a, 2);
  if (rep == REP_F32) return emit_rt_call(cx, "jacl_f32_unbox", a, 2);
  if (rep == REP_F64) return emit_rt_call(cx, "jacl_f64_unbox", a, 2);
  IrVal w = emit_rt_call(cx, "jacl_u64_unbox", a, 2);
  if (rep == REP_U64) return w;
  return irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, unbox_i32(cx, w));
}
/* Write `val` — which is in representation `from` — into `bd`, converting if the binding's
 * representation differs. A cell always stores a JaclVal. Two raw representations that
 * disagree go the long way round through the tagged form: #115 refuses that assignment in
 * the typer, so this is the unreachable-but-not-garbage arm rather than a path worth
 * making fast. */
static void bind_store(Cx *cx, Binding *bd, IrVal val, uint8_t from) {
  if (bd->is_cell) {
    IrVal a[] = {cx->sp, bd->value, raw_to_tagged(cx, val, from)};
    (void)emit_rt_call(cx, "jacl_cell_set", a, 3);
    return;
  }
  if (from != bd->rep) val = tagged_to_raw(cx, raw_to_tagged(cx, val, from), bd->rep);
  bd->value = val;
}

/* Does this AST_LIT_INT fit the i32 the rest of the compiler assumes? An integer literal
 * reaches INT64_MAX (#106), so the paths that can only carry an i32 have to ask. */
static int lit_fits_i32(AstNode *n) {
  if (n->data.lit_int.big) return 0;   /* a bigint literal fits no machine width */
  return n->data.lit_int.value >= INT32_MIN && n->data.lit_int.value <= INT32_MAX;
}
/* A JaclVal for an integer literal. Anything that fits i32 is the inline constant the rest
 * of the compiler expects. A wider literal has no inline form — a dynamic wide int lives on
 * the heap — so it is built at runtime through the same canonicalizing box a typed i64 uses
 * when it crosses to dyn (#106/#107). The call cannot end a block, so a literal still
 * "stays put" for the pinning rules below. */
static IrVal lit_int_val(Cx *cx, int64_t v) {
  if (v >= INT32_MIN && v <= INT32_MAX)
    return irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)v));
  IrVal a[] = {cx->sp, irb_const_i64(cx->f, cx->cur, v)};
  return emit_rt_call(cx, "jacl_i64_box", a, 2);
}
/* A literal past INT64_MAX has no constant form at all — not inline, not a 64-bit cell — so
 * it is built at run time from its own digits. The digit string goes through the ordinary
 * string-literal path, which also gets the in-guest (data-segment-free) staging build for
 * free. */
static IrVal compile_string_literal(Cx *cx, const char *s, uint32_t len);  /* fwd */
static IrVal lit_big_val(Cx *cx, AstNode *n) {
  IrVal sv = compile_string_literal(cx, n->data.lit_int.big, n->data.lit_int.big_len);
  IrVal a[] = {cx->sp, sv};
  return emit_rt_call(cx, "jacl_big_from_decimal", a, 2);
}
static IrVal lit_int_node(Cx *cx, AstNode *n) {
  return n->data.lit_int.big ? lit_big_val(cx, n) : lit_int_val(cx, n->data.lit_int.value);
}

static void env_define_marked(Cx *cx, const char *name, uint32_t len, uint32_t scope_mark,
                              IrVal value, int is_mut, int is_cell) {
  int mark = cx->nmarks ? cx->marks[cx->nmarks - 1] : 0;
  /* Re-binding is allowed for the throwaway `_`, and at the outermost module scope where a
   * top-level `def` is reassignment (the old VM permits `def y 10` then `def y 42`). Inside
   * any nested block/proc scope, same-scope shadowing of an immutable binding with the same
   * hygiene scope_mark is an error. */
  int module_scope = cx->at_top_level && cx->nmarks <= 1;
  if (!module_scope && !(len == 1 && name[0] == '_'))
  for (int i = mark; i < cx->nlocals; i++)
    if (name_eq(&cx->locals[i], name, len) && cx->locals[i].scope_mark == scope_mark && !cx->locals[i].is_mut) {
      cx_failf(cx, "codegen: variable '%.*s' already defined in this scope", name, len);
      return;
    }
  locals_push(cx, (Binding){name, len, scope_mark, value, is_mut, is_cell, NULL, 0, -1, REP_TAGGED, -1});
}

static void env_define(Cx *cx, const char *name, uint32_t len, IrVal value, int is_mut, int is_cell) {
  env_define_marked(cx, name, len, 0, value, is_mut, is_cell);
}

/* ---- operand pins ----
 *
 * A subexpression may move the emission point to a new block (an `[if …]`, and — with the
 * monomorphic guard below — a dynamic binop). Block-local SSA then makes any value computed
 * *before* that move unnameable: it belongs to the old block. Such a value has to ride the
 * frame like a local, so park it as an unnamed local — every frame edge already threads
 * `sp` + locals and `enter_frame_block` rebinds them — and read it back afterwards at its
 * current SSA id. Pins are LIFO and live only within one expression. */
static int pin_push(Cx *cx, IrVal v) {
  int slot = cx->nlocals;
  locals_push(cx, (Binding){"", 0, 0, v, /*is_mut=*/0, /*is_cell=*/0, NULL, 0, -1, REP_TAGGED, -1});
  return slot;
}
static IrVal pin_get(Cx *cx, int slot) { return cx->locals[slot].value; }
static int  pin_mark(Cx *cx) { return cx->nlocals; }
/* Release the `n` pins sitting above `mark` — but only when nothing else was appended on
 * top of them. An operand expression can bind a real local (`def a [+ 1 [def x 2]]`), and
 * truncating past it would unbind the name; in that case the pins simply ride along until
 * the enclosing scope exits. */
static void pin_release(Cx *cx, int mark, int n) {
  if (cx->nlocals == mark + n) cx->nlocals = mark;
}
static void pin_drop(Cx *cx, int slot) { pin_release(cx, slot, 1); }

/* Compile one element of an accumulator fold — `[vec …]`, `[map …]`, a rest vector, the
 * shell argv — pinning the accumulator across the element's compilation and writing it back
 * at its new SSA id. Same reason as `compile_operands`: the element may move blocks. */
static IrVal compile_elem_pinned(Cx *cx, AstNode *elem, IrVal *acc);

/* Compile `n` sibling operands into `out[0..n)`, pinning each across the next one's
 * compilation. Any operand may move the emission point to a new block (an `[if …]`, a
 * guarded binop), which would otherwise strand every value computed before it — block-local
 * SSA cannot name it there. The values written to `out` are valid in the block that is
 * current on return. 0 on failure.
 *
 * Every site that computes two or more values before using them needs this discipline, and
 * that includes values that did not come from `compile_expr`: a literal's `i64.const`, or a
 * string literal's `jacl_str_new`, is just as block-local. Pin those with `pin_push`. */
static IrVal compile_expr(Cx *cx, AstNode *node);   /* fwd */
static IrVal compile_early_return(Cx *cx, AstNode *rv);   /* fwd: a nested `return` (#192) */
static int compile_operands(Cx *cx, AstNode **args, uint32_t n, IrVal *out) {
  int mark = pin_mark(cx);
  int mv = cx->move_ok_here;   /* pinned siblings ⇒ the operands may move blocks too */
  for (uint32_t i = 0; i < n; i++) {
    cx->move_ok = mv;
    (void)pin_push(cx, compile_expr(cx, args[i]));
    if (cx->failed) { pin_release(cx, mark, (int)i + 1); return 0; }
  }
  for (uint32_t i = 0; i < n; i++) out[i] = pin_get(cx, mark + (int)i);
  pin_release(cx, mark, (int)n);
  return 1;
}
static IrVal compile_elem_pinned(Cx *cx, AstNode *elem, IrVal *acc) {
  int pin = pin_push(cx, *acc);
  cx->move_ok = cx->move_ok_here;   /* the accumulator is pinned: the element may move */
  IrVal e = compile_expr(cx, elem);
  *acc = pin_get(cx, pin);
  pin_drop(cx, pin);
  return e;
}

/* ---- top-level procs ---- */

/* Mirror of src/ast.c's type_keyword_table (kept local to avoid linking a static
 * frontend helper). Used only to skip type tokens when reading proc param names. */
static int cg_is_type_kw(const char *s, uint32_t n) {
  static const struct { const char *k; uint32_t n; } T[] = {
    {"i8", 2}, {"u8", 2}, {"i16", 3}, {"u16", 3}, {"i32", 3}, {"i64", 3},
    {"u32", 3}, {"u64", 3}, {"f32", 3}, {"f64", 3}, {"str", 3}, {"vec", 3},
    {"map", 3}, {"dyn", 3}, {"bool", 4}, {"stream", 6}};
  for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++)
    if (T[i].n == n && memcmp(T[i].k, s, n) == 0) return 1;
  return 0;
}
/* A scalar type prefix in a `<type> <name>` param: a builtin type keyword or a
 * Capitalized identifier (a struct/type name, e.g. `Point p`). Distinguishes a typed
 * param's type token from the name that follows it (param names are lowercase). */
static int cg_is_type_prefix(const char *s, uint32_t n) {
  return cg_is_type_kw(s, n) || (n > 0 && s[0] >= 'A' && s[0] <= 'Z');
}
/* An integer scalar type keyword — a `[Arr <int>]` back-fills OOB grows with 0, not nil. */
static int cg_is_int_scalar(const char *s, uint32_t n) {
  static const struct { const char *k; uint32_t n; } T[] = {
    {"i8", 2}, {"u8", 2}, {"i16", 3}, {"u16", 3}, {"i32", 3}, {"i64", 3}, {"u32", 3}, {"u64", 3}};
  for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++)
    if (T[i].n == n && memcmp(T[i].k, s, n) == 0) return 1;
  return 0;
}

/* Pre-scan the top-level forms for `def`/`mut` NAME bindings; those names become module
 * globals visible from any proc/closure. Runs before proc bodies compile so a proc that
 * references a top-level binding resolves it to the global map instead of erroring. */
static void scan_top_globals(Cx *cx, AstNode **nodes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    AstNode *n = nodes[i];
    if (n->type != AST_COMMAND) continue;
    uint16_t hid = n->data.command.head_id;
    if (hid != HEAD_DEF && hid != HEAD_MUT) continue;
    AstNode **a = n->data.command.args; uint32_t ac = n->data.command.arg_count;
    if (ac < 2) continue;
    uint32_t ni = 0;   /* skip a leading type annotation: `def i64 x V` / `def [Vec T] xs V` */
    if (ac >= 3 && a[1]->type == AST_LIT_STRING &&
        (a[0]->type == AST_COMMAND ||
         (a[0]->type == AST_LIT_STRING &&
          cg_is_type_prefix(a[0]->data.lit_string.value, a[0]->data.lit_string.length))))
      ni = 1;
    if (a[ni]->type == AST_LIT_STRING)
      global_add(cx, a[ni]->data.lit_string.value, a[ni]->data.lit_string.length);
  }
}

/* Read a proc's param NAMES from its params command (args[1]). Params are flattened
 * into the command's head + args; typed params interleave a type token before each
 * name (`{i32 x, i32 y}` -> i32 x i32 y), untyped are bare (`{x, y}` -> x y), and a
 * single empty-string token means zero params (`{}`). Returns the count, or -1 on
 * error. Types are skipped (codegen treats every value as an i64 JaclVal). */
static int extract_param_names_v(Cx *cx, AstNode *plist, const char **names, uint32_t *lens,
                                 int *variadic_out) {
  if (variadic_out) *variadic_out = 0;
  if (!plist || plist->type != AST_COMMAND) { cx_fail(cx, "proc params must be a { list }"); return -1; }
  AstNode *toks[CG_MAX_PARAMS * 2 + 2];
  int nt = 0;
  AstNode *h = plist->data.command.head;
  if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 0 &&
      plist->data.command.arg_count == 0)
    return 0; /* {} */
  if (h) toks[nt++] = h;
  for (uint32_t i = 0; i < plist->data.command.arg_count && nt < CG_MAX_PARAMS * 2; i++)
    toks[nt++] = plist->data.command.args[i];

  int np = 0, i = 0;
  while (i < nt) {
    /* `..rest` — the trailing rest param collects extra call args into a vector. The
     * `..` arrives as its own bare token before the name; mark variadic and skip it. */
    if (toks[i]->type == AST_LIT_STRING && toks[i]->data.lit_string.length == 2 &&
        memcmp(toks[i]->data.lit_string.value, "..", 2) == 0) {
      if (variadic_out) *variadic_out = 1;
      i += 1;
      if (i >= nt) { cx_fail(cx, "proc `..` needs a rest-param name"); return -1; }
    }
    /* A compound type annotation (`[Vec T] xs`, `[Map K V] m`, `[Proc …] f`) arrives
     * as a COMMAND token before the name — skip it like a scalar type keyword. */
    if (toks[i]->type == AST_COMMAND && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 1;
    if (toks[i]->type != AST_LIT_STRING) { cx_fail(cx, "proc param must be a name"); return -1; }
    const char *s = toks[i]->data.lit_string.value;
    uint32_t n = toks[i]->data.lit_string.length;
    AstNode *name_tok = toks[i];
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) {
      name_tok = toks[i + 1]; i += 2; /* `<type> <name>` (incl. `Point p`) */
    } else {
      i += 1;
    }
    if (np >= CG_MAX_PARAMS) { cx_fail(cx, "proc has too many params"); return -1; }
    names[np] = name_tok->data.lit_string.value;
    lens[np] = name_tok->data.lit_string.length;
    np++;
  }
  return np;
}
/* Back-compat wrapper for callers that don't care about the variadic flag. */
static int extract_param_names(Cx *cx, AstNode *plist, const char **names, uint32_t *lens) {
  return extract_param_names_v(cx, plist, names, lens, NULL);
}

/* Declared type token for each param (`i64 a` -> "i64", `Point p` -> "Point", bare `a` ->
 * NULL). Mirrors extract_param_names_v's token walk but captures the type, not the name;
 * used to format a proc/closure signature for runtime introspection. Returns the count. */
static int extract_param_types(AstNode *plist, const char **types, uint32_t *tlens) {
  if (!plist || plist->type != AST_COMMAND) return 0;
  AstNode *toks[CG_MAX_PARAMS * 2 + 2];
  int nt = 0;
  AstNode *h = plist->data.command.head;
  if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 0 &&
      plist->data.command.arg_count == 0)
    return 0; /* {} */
  if (h) toks[nt++] = h;
  for (uint32_t i = 0; i < plist->data.command.arg_count && nt < CG_MAX_PARAMS * 2; i++)
    toks[nt++] = plist->data.command.args[i];
  int np = 0, i = 0;
  while (i < nt && np < CG_MAX_PARAMS) {
    if (toks[i]->type == AST_LIT_STRING && toks[i]->data.lit_string.length == 2 &&
        memcmp(toks[i]->data.lit_string.value, "..", 2) == 0) {
      i += 1;
      if (i >= nt) break;
    }
    if (toks[i]->type == AST_COMMAND) {   /* compound type token (`[Buf N T] b`) */
      types[np] = NULL; tlens[np] = 0; np++;
      if (i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 2; else i += 1;
      continue;
    }
    if (toks[i]->type != AST_LIT_STRING) { i += 1; continue; }
    const char *s = toks[i]->data.lit_string.value;
    uint32_t n = toks[i]->data.lit_string.length;
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) {
      types[np] = s; tlens[np] = n; np++; i += 2;   /* `<type> <name>` */
    } else {
      types[np] = NULL; tlens[np] = 0; np++; i += 1; /* untyped `<name>` */
    }
  }
  return np;
}

/* The ExternKind a scalar of declared type `s` crosses the C ABI as, or REP_TAGGED for a type no
 * C-ABI integer holds (`f64`, `str`, a struct by value …), which an extern refuses rather than
 * pass as something else. */
static uint8_t extern_scalar_kind(const char *s, uint32_t n) {
  if (n == 3 && memcmp(s, "i64", 3) == 0) return EXTERN_I64;
  if (n == 3 && memcmp(s, "u64", 3) == 0) return EXTERN_U64;
  if (n == 3 && memcmp(s, "u32", 3) == 0) return EXTERN_U32;
  if (cg_is_int_scalar(s, n) || (n == 4 && memcmp(s, "bool", 4) == 0)) return EXTERN_I32;
  return REP_TAGGED;
}
/* Does a value of this kind cross as a 64-bit word? */
static int extern_wide(uint8_t k) { return k == EXTERN_I64 || k == EXTERN_U64 || k == EXTERN_PTR; }

/* Classify an extern's params for the C-ABI: a compound type token (`[Ptr T]` / `[Buf N T]`)
 * decays to a raw address, and a typed scalar crosses in its declared width (extern_scalar_kind).
 * Mirrors extract_param_types' token walk. Returns the arity; or -1 with `*bad` the type token
 * when a param's type is one no C-ABI scalar holds, or -2 with `*bad` the name of an untyped
 * param. An untyped param is a `dyn`, which no C integer holds either (INVARIANTS.md V1): the
 * typer lets any value through it, so the crossing would truncate a tagged word, a string's
 * pointer included, into a plausible integer (V7). */
static int extract_extern_kinds(AstNode *plist, uint8_t *kind, AstNode **bad) {
  if (!plist || plist->type != AST_COMMAND) return 0;
  AstNode *toks[CG_MAX_PARAMS * 2 + 2];
  int nt = 0;
  AstNode *h = plist->data.command.head;
  if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 0 &&
      plist->data.command.arg_count == 0)
    return 0; /* {} */
  if (h) toks[nt++] = h;
  for (uint32_t i = 0; i < plist->data.command.arg_count && nt < CG_MAX_PARAMS * 2; i++)
    toks[nt++] = plist->data.command.args[i];
  int np = 0, i = 0;
  while (i < nt && np < CG_MAX_PARAMS) {
    if (toks[i]->type == AST_COMMAND) {   /* compound type ([Ptr T]/[Buf N T]) -> pointer */
      kind[np++] = EXTERN_PTR;
      if (i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 2; else i += 1;
      continue;
    }
    if (toks[i]->type != AST_LIT_STRING) { i += 1; continue; }
    const char *s = toks[i]->data.lit_string.value;
    uint32_t n = toks[i]->data.lit_string.length;
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) {
      uint8_t k = extern_scalar_kind(s, n);
      if (k == REP_TAGGED) { *bad = toks[i]; return -1; }
      kind[np++] = k;
      i += 2;
    } else {
      *bad = toks[i];
      return -2;
    }
  }
  return np;
}

/* Format a proc/closure signature into buf, returning its length. A typed subject (has a
 * return annotation or any typed param) reads `<proc name(t0, t1) -> ret>` — or `<closure
 * (…) -> ret>` when anonymous; an untyped one is just `<proc name>` / `<closure>`. */
static size_t format_proc_sig(char *buf, size_t cap, const char *name, uint32_t namelen,
                              int is_closure, AstNode *params, AstNode *ret) {
  const char *types[CG_MAX_PARAMS]; uint32_t tlens[CG_MAX_PARAMS];
  int np = extract_param_types(params, types, tlens);
  int ret_typed = ret && ret->type == AST_LIT_STRING;
  int any_typed = ret_typed;
  for (int k = 0; k < np; k++) if (types[k]) any_typed = 1;
  size_t o = 0;
#define SIG_PUT(str, n) do { for (uint32_t _i = 0; _i < (uint32_t)(n) && o < cap - 1; _i++) buf[o++] = (str)[_i]; } while (0)
  SIG_PUT("<", 1);
  if (is_closure) SIG_PUT("closure", 7);
  else { SIG_PUT("proc ", 5); SIG_PUT(name, namelen); }
  if (!any_typed) { SIG_PUT(">", 1); buf[o] = 0; return o; }
  SIG_PUT("(", 1);
  for (int k = 0; k < np; k++) {
    if (k) SIG_PUT(", ", 2);
    if (types[k]) SIG_PUT(types[k], tlens[k]); else SIG_PUT("dyn", 3);
  }
  SIG_PUT(")", 1);
  SIG_PUT(" -> ", 4);
  if (ret_typed) SIG_PUT(ret->data.lit_string.value, ret->data.lit_string.length);
  else SIG_PUT("dyn", 3);
  SIG_PUT(">", 1);
  buf[o] = 0;
#undef SIG_PUT
  return o;
}

static Proc *proc_lookup(Cx *cx, const char *name, uint32_t len) {
  for (int i = 0; i < cx->nprocs; i++)
    if (cx->procs[i].len == len && memcmp(cx->procs[i].name, name, len) == 0) return &cx->procs[i];
  return NULL;
}

/* ---- frame threading helpers ---- */

static int frame_width(Cx *cx) { return 1 + cx->nlocals; } /* sp + locals */

/* Current carried value-ids: out[0]=sp, out[1..]=locals. */
static void fill_frame(Cx *cx, IrVal *out) {
  out[0] = cx->sp;
  for (int i = 0; i < cx->nlocals; i++) out[i + 1] = cx->locals[i].value;
}

/* A new block with `nparams` i64 params. */
static IrBlock new_i64_block(Cx *cx, int nparams) {
  IrType t[IRB_MAX_FRAME + 2];
  for (int i = 0; i < nparams; i++) t[i] = IRB_I64;
  return irb_block(cx->f, t, nparams);
}

/* Make `blk` current and rebind sp + locals to its first frame_width params. */
static void enter_frame_block(Cx *cx, IrBlock blk) {
  cx->cur = blk;
  cx->sp = 0;
  for (int i = 0; i < cx->nlocals; i++) cx->locals[i].value = (IrVal)(i + 1);
}

/* ---- expression / statement lowering ---- */

static IrVal compile_expr(Cx *cx, AstNode *node);
static IrVal compile_synquote(Cx *cx, AstNode *t);   /* syntax-quote -> plain-data syntax vec */

/* Emit a `call.import` to a runtime function with all-i64 args (args[0] is sp) and a
 * single i64 result. */
static IrVal emit_rt_call(Cx *cx, const char *fn, const IrVal *args, int nargs) {
  IrType sig[2 + CG_MAX_PARAMS];
  for (int i = 0; i < nargs; i++) sig[i] = IRB_I64;
  IrType r1[] = {IRB_I64};
  IrVal handle = irb_const_i32(cx->f, cx->cur, 0);
  return irb_call_import(cx->f, cx->cur, fn, sig, nargs, r1, 1, handle, args, nargs);
}

/* Emit `fn(sp, lhs, rhs)` — a binary runtime call returning an i64 JaclVal. */
static IrVal emit_binop_call(Cx *cx, const char *fn, IrVal lhs, IrVal rhs) {
  IrVal args[] = {cx->sp, lhs, rhs};
  return emit_rt_call(cx, fn, args, 3);
}

/* Emit a `void`-returning runtime call `fn(sp)` (e.g. an init routine). */
static void emit_void_call_sp(Cx *cx, IrVal sp, const char *fn) {
  IrType sig[] = {IRB_I64};
  IrVal h = irb_const_i32(cx->f, cx->cur, 0);
  IrVal args[] = {sp};
  (void)irb_call_import(cx->f, cx->cur, fn, sig, 1, NULL, 0, h, args, 1);
}

static void emit_void_call(Cx *cx, const char *fn) {
  emit_void_call_sp(cx, cx->sp, fn);
}

/* #215 — in a REPL unit's closure function (entry block: v0 sp, v1 self), keep the closure live to
 * here, its return: then a frame of the unit's code always lies above one holding a closure of the
 * unit, or above the line's entry, and the REPL frees a unit's slots only once no closure of it is
 * live and its line has returned (codegen/selfhost/repl/repl_guest.c). */
static void emit_keep_self(Cx *cx) {
  IrType sig[] = {IRB_I64, IRB_I64};
  IrVal h = irb_const_i32(cx->f, cx->cur, 0);
  IrVal args[] = {0, 1};
  (void)irb_call_import(cx->f, cx->cur, "jacl_closure_keep", sig, 2, NULL, 0, h, args, 2);
}

/* #218 — enter a loop's header. In a REPL line it is a job-control point too, once a slice
 * (`jacl_loop_point`), so a line that loops without reaching another (an await, a sleep, a
 * pipeline's read) still yields to the shell, and can be cancelled or stopped. A program's loops
 * have none: a program runs in a vat of its own, which `kill` ends wherever it is. */
static void enter_loop_header(Cx *cx, IrBlock header) {
  enter_frame_block(cx, header);
  if (cx->repl) emit_void_call(cx, "jacl_loop_point");
}

static IrVal compile_string_literal(Cx *cx, const char *s, uint32_t len);  /* fwd */
static IrVal emit_extern_call(Cx *cx, EDef *e, AstNode *node);              /* fwd */

/* Does the AST contain a `[stack-trace]`? When it does, the codegen instruments proc
 * entries and call sites to maintain a shadow call stack; otherwise that overhead (and its
 * regression surface) is skipped entirely. */
static int contains_stack_trace(AstNode *n) {
  if (!n) return 0;
  if (n->type == AST_COMMAND) {
    if (n->data.command.head_id == HEAD_STACK_TRACE) return 1;
    if (n->data.command.head && contains_stack_trace(n->data.command.head)) return 1;
    for (uint32_t i = 0; i < n->data.command.arg_count; i++)
      if (contains_stack_trace(n->data.command.args[i])) return 1;
    return 0;
  }
  if (n->type == AST_BLOCK) {
    for (uint32_t i = 0; i < n->data.block.count; i++)
      if (contains_stack_trace(n->data.block.commands[i])) return 1;
    return 0;
  }
  if (n->type == AST_RETURN)
    return n->data.return_stmt.value ? contains_stack_trace(n->data.return_stmt.value) : 0;
  return 0;
}
/* Push a call-stack frame for the proc/entry being entered (only when tracing). */
static void emit_trace_push(Cx *cx, const char *name, uint32_t len) {
  if (!cx->wants_trace) return;
  IrVal nm = compile_string_literal(cx, name, len);
  IrVal a[] = {cx->sp, nm};
  (void)emit_rt_call(cx, "jacl_trace_push", a, 2);
}
/* Record the current line on the top frame before a call / at an error (only when tracing). */
static void emit_trace_line(Cx *cx, uint32_t line) {
  if (!cx->wants_trace) return;
  IrVal lv = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)line));
  IrVal a[] = {cx->sp, lv};
  (void)emit_rt_call(cx, "jacl_trace_line", a, 2);
}

static void emit_stmt_error_check(Cx *cx, IrVal v);   /* defined in cg_control.c */
/* Defined in cg_types.c (flat LP64 LE structs & Type System v2 layout helpers). */
static int   sdef_ensure_flat(Cx *cx, int sidx);
static IrVal sdef_emit_desc(Cx *cx, int sidx);
static int   sdef_find_field(const SDef *sd, const char *name, uint32_t len);
static int   expr_flat_sdef(Cx *cx, AstNode *n);
static int   peel_flat_field_chain(Cx *cx, AstNode *dot, AstNode **out_root,
                                   int *out_leaf_sidx, int *out_leaf_fi, uint32_t *out_total_off);
static IrVal emit_fstruct_load_raw(Cx *cx, IrVal sv, uint32_t byte_off, uint16_t type_code, int want_raw_rep);
static IrVal emit_fstruct_load_field_at(Cx *cx, IrVal sv, int sidx, int fi, uint32_t total_off);
static IrVal emit_fstruct_store_field_at(Cx *cx, IrVal sv, int sidx, int fi, uint32_t total_off, AstNode *val_node);
static int   cg_sizeof_alignof_node(Cx *cx, AstNode *node, uint32_t *out_val);

#include "cg_arith.c"
#include "cg_control.c"
#include "cg_cmds.c"
#include "cg_types.c"

/* `move_ok` is granted to one node at a time: `compile_expr` snapshots it into
 * `move_ok_here` for the duration of that node and clears it, so an unaudited parent never
 * leaks the permission down to its children. The snapshot is saved and restored around the
 * node, so it still reads as *this* node's permission after a nested compile — which is what
 * `compile_operands` consults to decide whether its operands may move blocks too. */
static IrVal compile_expr_node(Cx *cx, AstNode *node);
static IrVal compile_expr(Cx *cx, AstNode *node) {
  if (cx->failed) return 0;
  int saved = cx->move_ok_here;
  cx->move_ok_here = cx->move_ok;
  cx->move_ok = 0;
  IrVal v = compile_expr_node(cx, node);
  cx->move_ok_here = saved;
  return v;
}
static IrVal compile_expr_node(Cx *cx, AstNode *node) {
  switch (node->type) {
    case AST_SYNTAX_QUOTE:
      return compile_synquote(cx, node->data.syntax_quote.child);
    case AST_LIT_INT:
      return lit_int_node(cx, node);

    case AST_LIT_FLOAT: {
      /* inline f32 JaclVal: tag 0x03 over the float's bit pattern */
      union { float f; uint32_t u; } fb;
      fb.f = (float)node->data.lit_float.value;
      return irb_const_i64(cx->f, cx->cur, (int64_t)(((uint64_t)0x03 << 56) | fb.u));
    }

    case AST_VAR_REF: {
      Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
      if (!bd) {
        const char *nm = node->data.var_ref.name; uint32_t nl = node->data.var_ref.length;
        /* Bare constant words: true / false / nil. */
        if (nl == 4 && memcmp(nm, "true", 4) == 0)  return irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
        if (nl == 5 && memcmp(nm, "false", 5) == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
        if (nl == 3 && memcmp(nm, "nil", 3) == 0)   return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
        if (nl == 3 && memcmp(nm, "ctx", 3) == 0) {   /* the ambient context map */
          IrVal a[] = {cx->sp};
          return emit_rt_call(cx, "jacl_ctx_get", a, 1);
        }
        /* A top-level proc as a value (`$cb`). */
        Proc *pv = proc_lookup(cx, nm, nl);
        if (pv && !pv->is_generator) return proc_value(cx, pv);
        /* A top-level (module-global) binding, read from anywhere via the global map. */
        if (is_global_name(cx, nm, nl)) {
          IrVal key = compile_string_literal(cx, nm, nl);
          IrVal a[] = {cx->sp, key};
          return emit_rt_call(cx, "jacl_global_get", a, 2);
        }
        if (nl == 3 && memcmp(nm, "env", 3) == 0) {   /* this vat's environment (docs/CTX_ENV.md) */
          IrVal a[] = {cx->sp};
          return emit_rt_call(cx, "jacl_env", a, 1);
        }
        cx_failf(cx, "codegen: undefined variable '%.*s'", nm, nl);
        return 0;
      }
      return env_value(cx, bd);
    }

    case AST_BREAK:
    case AST_CONTINUE: {
      if (!cx->in_loop) { cx_fail(cx, "break/continue outside a loop"); return 0; }
      /* `break V` — write the loop's hidden result slot before branching (only when the
       * innermost loop carries one; the value is captured into the exit-edge frame). */
      if (node->type == AST_BREAK && node->data.break_stmt.value && cx->loop_brk_ok) {
        IrVal bv = compile_expr(cx, node->data.break_stmt.value);
        if (cx->failed) return 0;
        Binding *bb = env_lookup(cx, BRK_SENTINEL, BRK_SENTINEL_LEN);
        if (bb) bb->value = bv;
      }
      IrVal frame[IRB_MAX_FRAME + 2];
      fill_frame(cx, frame);   /* first loop_width slots align with the loop's frame */
      irb_br(cx->f, cx->cur, node->type == AST_BREAK ? cx->loop_break : cx->loop_continue,
             frame, cx->loop_width);
      /* Continue emitting into an unreachable continuation block with the current
       * frame shape, so an enclosing if/loop join can still terminate normally. */
      IrBlock dead = new_i64_block(cx, frame_width(cx));
      enter_frame_block(cx, dead);
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    }

    case AST_CTX_DECL: {
      /* `ctx [mut] TYPE name DEFAULT` — install the field into the ambient context. */
      IrVal dv = node->data.ctx_decl.default_expr
                     ? compile_expr(cx, node->data.ctx_decl.default_expr)
                     : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      if (cx->failed) return 0;
      IrVal fname = compile_string_literal(cx, node->data.ctx_decl.field_name,
                                           node->data.ctx_decl.field_name_len);
      IrVal a[] = {cx->sp, fname, dv};
      return emit_rt_call(cx, "jacl_ctx_set_field", a, 3);
    }

    case AST_DEFSTRUCT:   /* a nested declaration: the typer indexes only top-level ones */
      sdef_register(cx, node, UINT32_MAX);
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);

    case AST_DEFSCHEMA:
      schema_reg_add(&cx->schema_reg, node);
      if (node->data.defschema.is_flat) sdef_register(cx, node, node->inferred_struct_idx);
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);

    case AST_DEFMACRO:
      /* A compile-time macro definition — already consumed by the expansion pass
       * (ast_expand_macros). It emits no runtime code; the node lingers in the form
       * list, so evaluate it to nil. */
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);

    case AST_RETURN:
      /* A return compile_tail did not take: one nested in an if, a loop or an expression.
       * It returns from the proc here (#192). */
      return compile_early_return(cx, node->data.return_stmt.value);

    case AST_LIT_STRING:
      return compile_string_literal(cx, node->data.lit_string.value, node->data.lit_string.length);

    case AST_INTERP_STRING: {
      uint32_t n = node->data.interp_string.count;
      if (n == 0) return compile_string_literal(cx, "", 0);
      IrVal acc = compile_str_segment(cx, node->data.interp_string.segments[0]);
      for (uint32_t i = 1; i < n; i++) {
        int pin = pin_push(cx, acc);
        IrVal s = compile_str_segment(cx, node->data.interp_string.segments[i]);
        acc = pin_get(cx, pin);
        pin_drop(cx, pin);
        if (cx->failed) return 0;
        acc = emit_binop_call(cx, "jacl_str_concat", acc, s);
      }
      return acc;
    }

    case AST_BLOCK: {
      uint32_t bn = node->data.block.count;
      scope_enter(cx);
      IrVal last = (bn == 0) ? irb_const_i64(cx->f, cx->cur, jaclval_i32(0)) : 0;
      for (uint32_t i = 0; i < bn; i++) {
        AstNode *stmt = node->data.block.commands[i];
        cx->move_ok = 1;   /* statement position: nothing outlives the statement */
        last = compile_expr(cx, stmt);
        if (cx->failed) break;
        /* Error auto-return, but not for a binding, as in a proc's body (compile_tail's block):
         * `def v [await $f]` in a loop or a branch can be inspected with error?/error-val too. */
        if (i + 1 < bn && !stmt_is_binding(stmt)) emit_stmt_error_check(cx, last);
        if (cx->failed) break;
      }
      scope_exit(cx);
      return last;
    }

    case AST_COMMAND: {
      uint16_t hid = node->data.command.head_id;

      /* Pipe `[| LHS RHS]` threads the LHS result as the first argument of the RHS command
       * (`[| L [f a]]` → `[f L a]`; `[| L val]` → `[val L]`) — so `!cmd | write-file path`
       * becomes `write-file <cmd-output> path`. Matches the reference's synthetic-command
       * lowering (compiler__compile_pipe_op). */
      { int handled_; IrVal v_ = compile_cmd_control_forms(cx, node, hid, &handled_); if (handled_) return v_; }
      { int handled_; IrVal v_ = compile_cmd_binding_forms(cx, node, hid, &handled_); if (handled_) return v_; }
      { int handled_; IrVal v_ = compile_cmd_call_forms(cx, node, hid, &handled_); if (handled_) return v_; }
      { int handled_; IrVal v_ = compile_cmd_struct_forms(cx, node, hid, &handled_); if (handled_) return v_; }
      if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING)
        cx_failf(cx, "codegen: unsupported command head '%.*s'",
                 node->data.command.head->data.lit_string.value,
                 node->data.command.head->data.lit_string.length);
      else
        cx_fail(cx, "unsupported command head (non-name head)");
      return 0;
    }

    case AST_USE: {
      /* Content-addressed `#blake3:<hex>` or pinned `@petname/path#blake3:<hex>` (#374):
       * resolved strictly through `$$resolver` + independent BLAKE3 verification at runtime. */
      if (node->data.use_decl.path && node->data.use_decl.path_len > 0 &&
          (node->data.use_decl.path[0] == '#' || node->data.use_decl.path[0] == '@')) {
        IrVal spec = compile_string_literal(cx, node->data.use_decl.path,
                                            node->data.use_decl.path_len);
        int pin_s = pin_push(cx, spec);
        IrVal ea[] = {cx->sp};
        IrVal syms = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
        int pin_v = pin_push(cx, syms);
        for (uint32_t i = 0; i < node->data.use_decl.name_count; i++) {
          IrVal nm = compile_string_literal(cx, node->data.use_decl.names[i],
                                            node->data.use_decl.name_lens[i]);
          syms = pin_get(cx, pin_v);
          IrVal pa[] = {cx->sp, syms, nm};
          syms = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          pin_drop(cx, pin_v);
          pin_v = pin_push(cx, syms);
        }
        syms = pin_get(cx, pin_v);
        pin_drop(cx, pin_v);
        spec = pin_get(cx, pin_s);
        pin_drop(cx, pin_s);
        IrVal ua[] = {cx->sp, spec, syms};
        IrVal res = emit_rt_call(cx, "jacl_use_eval", ua, 3);
        if (node->data.use_decl.is_module_binding && node->data.use_decl.binding_name_len > 0) {
          env_define_marked(cx, node->data.use_decl.binding_name,
                            node->data.use_decl.binding_name_len,
                            node->scope_mark, res, /*is_mut=*/0, /*is_cell=*/0);
        }
        return res;
      }
      /* Whole-module binding `use "path" name`: bind `name` to a runtime map of the module's
       * exports — procs as zero-capture closures, values via the global map — so `$name->member`
       * is a map lookup (jacl_field_get) that also works when the binding is passed as a value
       * (module_binding_runtime). The export names are attached to the node by `combine_modules`
       * (the reference resolves them at compile time; we materialize the map). Destructuring
       * imports never reach here — they are dropped during concatenation. */
      if (!node->data.use_decl.is_module_binding) return irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
      IrVal empty[] = {cx->sp};
      IrVal map = emit_rt_call(cx, "jacl_map_empty", empty, 1);
      for (uint32_t i = 0; i < node->data.use_decl.name_count; i++) {
        const char *en = node->data.use_decl.names[i];
        uint32_t el = node->data.use_decl.name_lens[i];
        IrVal key = compile_string_literal(cx, en, el);
        IrVal val;
        Proc *pv = proc_lookup(cx, en, el);
        if (pv && !pv->is_generator) {
          IrFunc *w = proc_value_wrapper(cx, pv);
          IrVal fnref = irb_ref_func(cx->f, cx->cur, w);
          IrVal fnref64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, fnref);
          IrVal nupv = irb_const_i64(cx->f, cx->cur, 0);
          IrVal na[] = {cx->sp, fnref64, nupv, irb_const_i64(cx->f, cx->cur, proc_value_shape(pv))};
          val = emit_rt_call(cx, "jacl_closure_new_shape", na, 4);
        } else {
          IrVal gk = compile_string_literal(cx, en, el);
          IrVal ga[] = {cx->sp, gk};
          val = emit_rt_call(cx, "jacl_global_get", ga, 2);
        }
        IrVal sa[] = {cx->sp, map, key, val};
        map = emit_rt_call(cx, "jacl_map_set", sa, 4);
      }
      env_define_marked(cx, node->data.use_decl.binding_name, node->data.use_decl.binding_name_len,
                        node->scope_mark, map, /*is_mut=*/0, /*is_cell=*/0);
      return map;
    }

    case AST_SHELL_CMD:
      /* `!cmd args...` — a one-stage pipeline. */
      return compile_shell_chain(cx, node);

    default:
      {
        char msg[96];
        snprintf(msg, sizeof msg, "unsupported AST node (type %d) at line %u", (int)node->type, node->start.line);
        cx_fail(cx, msg);
      }
      return 0;
  }
}

/* ---- tail-position compilation (proc bodies) ----
 *
 * Compiling a proc body in tail position lets a call that produces the body's value
 * become a `return_call` (a real tail call), and an `if` in tail position return from
 * each branch directly (no join). Anything else falls back to "compute a value, then
 * return it". */
static void compile_tail(Cx *cx, AstNode *node);

/* Return from a raw entry: the value word and the error word, in that order (#94 slice 2b).
 * `err` is 0 on the normal path; when it is non-zero `raw` must be 0, so a caller that does
 * not look at the error cannot read a plausible number out of a failed call (V7). */
static void emit_return_pair(Cx *cx, IrVal raw, IrVal err) {
  if (cx->in_repl_proc) emit_void_call(cx, "jacl_repl_call_leave");
  IrVal r[] = {raw, err};
  irb_return(cx->f, cx->cur, r, 2);
}

/* Return a *tagged* value from whichever entry we are compiling. In a boxed entry that is
 * the whole story. In a raw entry the tagged word has to be split into the pair, which is
 * the slow half of the convention — the fast half is compile_tail's typed path below, which
 * never builds the tagged word at all. Branchless: a select via a 0/~0 mask, because the
 * flagged case is rare and a branch here would end the block for no gain. */
static void emit_return_value(Cx *cx, IrVal v);

/* A `return` out of the middle of the proc (#192): one nested in an if, a loop or an
 * expression, which compile_tail never sees. Returns `rv` (nil if none) from the proc there,
 * then goes on emitting into an unreachable block of the current frame's shape, as
 * break/continue do, so an enclosing if/loop join still terminates normally. */
static IrVal compile_early_return(Cx *cx, AstNode *rv) {
  cx->move_ok = 1;   /* consumed right here by the return */
  IrVal v = rv ? compile_expr(cx, rv) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  if (cx->failed) return 0;
  emit_return_value(cx, v);
  IrBlock dead = new_i64_block(cx, frame_width(cx));
  enter_frame_block(cx, dead);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}

static void emit_return_value(Cx *cx, IrVal v) {
  if (cx->ret_raw == REP_TAGGED) {
    if (cx->in_repl_proc) emit_void_call(cx, "jacl_repl_call_leave");
    IrVal r[] = {v};
    irb_return(cx->f, cx->cur, r, 1);
    return;
  }
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal bad = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, emit_has_any_flag(cx, v));
  IrVal mask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, zero, bad);        /* 0 or ~0 */
  IrVal keep = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, mask,
                          irb_const_i64(cx->f, cx->cur, -1));                  /* ~mask */
  IrVal flagged = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, v,
                             irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR));
  IrVal err = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, flagged, mask);
  IrVal raw = emit_unbox_to_rep(cx, cx->ret_raw, cx->sp, v);
  raw = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, raw, keep);
  emit_return_pair(cx, raw, err);
}

static void compile_if_tail(Cx *cx, AstNode **args, uint32_t argc, uint32_t start) {
  if (start + 1 >= argc || args[start + 1]->type != AST_BLOCK) { cx_fail(cx, "if/elif needs a condition and a { then-block }"); return; }
  if (!frame_guard(cx)) return;
  cx->move_ok = 1;   /* consumed right here, so a block move is fine */
  IrVal cond = compile_expr(cx, args[start]);
  if (cx->failed) return;
  IrVal truth = emit_truthy(cx, cond);

  int w = frame_width(cx);
  IrBlock then_blk = new_i64_block(cx, w);
  IrBlock else_blk = new_i64_block(cx, w);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, then_blk, frame, w, else_blk, frame, w);

  enter_frame_block(cx, then_blk);
  compile_tail(cx, args[start + 1]);
  if (cx->failed) return;

  enter_frame_block(cx, else_blk);
  uint32_t next = start + 2;
  if (next >= argc) {
    emit_return_value(cx, irb_const_i64(cx->f, cx->cur, JACLVAL_NIL));
  } else if (kw_is(args[next], "elif", 4)) {
    compile_if_tail(cx, args, argc, next + 1);
  } else if (kw_is(args[next], "else", 4)) {
    if (next + 1 >= argc || args[next + 1]->type != AST_BLOCK) { cx_fail(cx, "else needs a { block }"); return; }
    compile_tail(cx, args[next + 1]);
  } else if (args[next]->type == AST_BLOCK) {
    compile_tail(cx, args[next]);
  } else {
    cx_fail(cx, "malformed if (expected elif/else or an else block)");
  }
}

static void compile_tail(Cx *cx, AstNode *node) {
  if (cx->failed) return;

  if (node->type == AST_RETURN) {
    if (node->data.return_stmt.value) compile_tail(cx, node->data.return_stmt.value);
    else emit_return_value(cx, irb_const_i64(cx->f, cx->cur, JACLVAL_NIL));
    return;
  }

  /* bracket-form `[return]` / `[return V]` in tail position (mirrors AST_RETURN). */
  if (node->type == AST_COMMAND && node->data.command.head_id == HEAD_RETURN) {
    AstNode *rv = node->data.command.arg_count >= 1 ? node->data.command.args[0] : NULL;
    if (cx->cur_is_generator && rv) {
      cx_fail(cx, "cannot return a value from a generator (proc contains `yield`)");
      return;
    }
    if (rv) compile_tail(cx, rv);
    else emit_return_value(cx, irb_const_i64(cx->f, cx->cur, JACLVAL_NIL));
    return;
  }

  if (node->type == AST_BLOCK) {
    uint32_t bn = node->data.block.count;
    if (bn == 0) { emit_return_value(cx, irb_const_i64(cx->f, cx->cur, jaclval_i32(0))); return; }
    scope_enter(cx);
    for (uint32_t i = 0; i + 1 < bn && !cx->failed; i++) {
      AstNode *stmt = node->data.block.commands[i];
      /* A top-level early `return` terminates the body here — emit the real return
       * (which, in a generator, ends the fiber, exhausting the stream) and drop the
       * rest of the block as unreachable. Early returns nested inside a loop/if are
       * still unsupported; only a direct block statement is handled. */
      if (stmt->type == AST_RETURN ||
          (stmt->type == AST_COMMAND && stmt->data.command.head_id == HEAD_RETURN)) {
        compile_tail(cx, stmt); scope_exit(cx); return;
      }
      cx->move_ok = 1;   /* statement position: nothing outlives the statement */
      IrVal sv = compile_expr(cx, stmt);
      if (!cx->failed && !stmt_is_binding(stmt)) emit_stmt_error_check(cx, sv);  /* error auto-return */
    }
    if (!cx->failed) compile_tail(cx, node->data.block.commands[bn - 1]);
    scope_exit(cx);
    return;
  }

  if (node->type == AST_COMMAND) {
    uint16_t hid = node->data.command.head_id;
    if (hid == HEAD_IF) { compile_if_tail(cx, node->data.command.args, node->data.command.arg_count, 0); return; }
    /* A tail-position proc call becomes a real tail call. A user proc name may
     * collide with a builtin head id (e.g. `count`), so match by the proc table, not
     * head_id; non-procs fall through to the value+return fallback. */
    if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING) {
      AstNode *head = node->data.command.head;
      Proc *p = proc_lookup(cx, head->data.lit_string.value, head->data.lit_string.length);
      /* Variadic procs pack a rest vector at the call site (handled in compile_expr);
       * skip the fixed-arity tail-call fast path and use the value+return fallback.
       * A raw entry cannot tail-call the boxed entry either: `return_call` requires the two
       * functions to share a result signature, and a raw entry returns the (value, error)
       * pair (#94 slice 2b). The fallback below is correct for it, just not a tail call. */
      if (p && !p->variadic && cx->ret_raw == REP_TAGGED) {
        uint32_t argc = node->data.command.arg_count;
        if ((int)argc != p->arity) {
          cx_failf(cx, "codegen: proc '%.*s' arity mismatch",
                   head->data.lit_string.value, head->data.lit_string.length);
          return;
        }
        if (!check_buf_arg_sizes(cx, p, node)) return;   /* by-value buffer size mismatch */
        IrVal args[1 + CG_MAX_PARAMS];
        cx->move_ok_here = 1;   /* tail position: nothing outlives the call */
        if (argc && !compile_operands(cx, node->data.command.args, argc, args + 1)) return;
        args[0] = cx->sp;
        emit_trace_line(cx, node->start.line);  /* tail call: record site on caller frame */
        if (cx->in_repl_proc) emit_void_call(cx, "jacl_repl_call_leave");
        irb_return_call(cx->f, cx->cur, p->func, args, (int)argc + 1);
        return;
      }
    }
  }

  /* A raw entry returning a tree the typer already proved at the return's own width: compile
   * it straight to a raw word and hand back `(value, 0)`. This is the point of the slice —
   * no box at the return, no unbox at the call site. Overflow inside the tree has already
   * become a branch to the error block, which returns the pair (V6). */
  if (cx->ret_raw == REP_I32 && node->inferred_type == TYPE_I32) {
    IrVal raw = compile_i32_tree_raw(cx, node);
    if (!cx->failed) emit_return_pair(cx, raw, irb_const_i64(cx->f, cx->cur, 0));
    return;
  }
  if (cx->ret_raw == REP_I64 && node->inferred_type == TYPE_I64) {
    IrVal raw = compile_i64_tree(cx, node);
    if (!cx->failed) emit_return_pair(cx, raw, irb_const_i64(cx->f, cx->cur, 0));
    return;
  }
  if (rep_unsigned(cx->ret_raw) && node->inferred_type == type_for_rep(cx->ret_raw)) {
    IrVal raw = compile_uint_tree_raw(cx, node, cx->ret_raw == REP_U32 ? 32 : 64);
    if (!cx->failed) emit_return_pair(cx, raw, irb_const_i64(cx->f, cx->cur, 0));
    return;
  }
  if (rep_float(cx->ret_raw) && node->inferred_type == type_for_rep(cx->ret_raw)) {
    IrVal raw = compile_float_tree_raw(cx, node, cx->ret_raw == REP_F64);
    if (!cx->failed) emit_return_pair(cx, raw, irb_const_i64(cx->f, cx->cur, 0));
    return;
  }

  /* Fallback: compute the value normally and return it. */
  cx->move_ok = 1;   /* consumed right here, so a block move is fine */
  IrVal v = compile_expr(cx, node);
  if (!cx->failed) emit_return_value(cx, v);
}

/* Does `node` contain a `yield` (making its proc a generator)? Does not descend into
 * nested procs/closures — their yields make *them* generators. */
static int contains_yield(AstNode *node) {
  if (!node) return 0;
  if (node->type == AST_COMMAND) {
    uint16_t hid = node->data.command.head_id;
    if (hid == HEAD_YIELD) return 1;
    if (hid == HEAD_PROC) return 0;
    AstNode *h = node->data.command.head;
    if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 1 && h->data.lit_string.value[0] == '\\') return 0;
    for (uint32_t i = 0; i < node->data.command.arg_count; i++)
      if (contains_yield(node->data.command.args[i])) return 1;
    return 0;
  }
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++)
      if (contains_yield(node->data.block.commands[i])) return 1;
    return 0;
  }
  if (node->type == AST_RETURN)
    return node->data.return_stmt.value ? contains_yield(node->data.return_stmt.value) : 0;
  return 0;
}

static int is_proc_def(AstNode *n) {
  return n->type == AST_COMMAND && n->data.command.head_id == HEAD_PROC;
}

/* Does `node` reach an op that requires the fiber scheduler — the enum's "Concurrency /
 * suspension" group (spawn/await/parallel/race/yield/sleep)? Unlike contains_yield this
 * descends into everything, including nested procs: a proc that awaits still needs the
 * enclosing execution to run on a scheduler fiber, so the whole program does. Used only to
 * pick the in-guest `interpret` entry ABI (inline vs scheduler); see temen_program_uses_concurrency. */
static int node_uses_concurrency(AstNode *node) {
  if (!node) return 0;
  if (node->type == AST_COMMAND) {
    uint16_t hid = node->data.command.head_id;
    if (hid == HEAD_SPAWN || hid == HEAD_AWAIT || hid == HEAD_PARALLEL ||
        hid == HEAD_RACE || hid == HEAD_YIELD || hid == HEAD_SLEEP ||
        hid == HEAD_CANCEL || hid == HEAD_SUSPEND || hid == HEAD_RESUME ||
        hid == HEAD_DONE_Q || hid == HEAD_PIPE || hid == HEAD_CHANNEL ||
        hid == HEAD_MUX || hid == HEAD_STREAM_FS || hid == HEAD_STREAM_FS_CALL ||
        hid == HEAD_MOUNT_STAT || hid == HEAD_MOUNT_LIST || hid == HEAD_MOUNT_READ ||
        hid == HEAD_CONN_CONNECT || hid == HEAD_CONN_SERVE || hid == HEAD_CONN_SEND ||
        hid == HEAD_CONN_RECV || hid == HEAD_CONN_CLOSE ||
        hid == HEAD_RPC_CONNECT || hid == HEAD_RPC_SERVE || hid == HEAD_RPC_SEND ||
        hid == HEAD_RPC_RECV || hid == HEAD_RPC_CALL || hid == HEAD_RPC_QUEUED ||
        hid == HEAD_RPC_CLOSE || hid == HEAD_DD_INPUT_SUMMARY ||
        hid == HEAD_REPL_EVAL)
      return 1;
    if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING) {
      const char *s = node->data.command.head->data.lit_string.value;
      uint32_t l = node->data.command.head->data.lit_string.length;
      if (l == 7 && memcmp(s, "timeout", 7) == 0) return 1;
    }
    if (node_uses_concurrency(node->data.command.head)) return 1;
    for (uint32_t i = 0; i < node->data.command.arg_count; i++)
      if (node_uses_concurrency(node->data.command.args[i])) return 1;
    return 0;
  }
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++)
      if (node_uses_concurrency(node->data.block.commands[i])) return 1;
    return 0;
  }
  if (node->type == AST_INTERP_STRING) {
    for (uint32_t i = 0; i < node->data.interp_string.count; i++)
      if (node_uses_concurrency(node->data.interp_string.segments[i])) return 1;
    return 0;
  }
  if (node->type == AST_SPREAD)
    return node_uses_concurrency(node->data.spread.expr);
  if (node->type == AST_RETURN)
    return node->data.return_stmt.value ? node_uses_concurrency(node->data.return_stmt.value) : 0;
  return 0;
}

/* Whole-program predicate: does any top-level form reach a concurrency/suspension op? Used to
 * run non-concurrent programs inline in __jacl_entry (zero root fiber / cont.suspend, #96) and
 * to pick the in-guest `interpret` entry ABI (inline vs scheduler). */
int temen_program_uses_concurrency(AstNode **nodes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++)
    if (node_uses_concurrency(nodes[i])) return 1;
  return 0;
}

/* A `[Stream T]` type annotation: a bracket command whose head word is "Stream". */
static int node_is_stream_type(AstNode *n) {
  if (!n || n->type != AST_COMMAND) return 0;
  AstNode *h = n->data.command.head;
  return h && h->type == AST_LIT_STRING && h->data.lit_string.length == 6 &&
         memcmp(h->data.lit_string.value, "Stream", 6) == 0;
}

/* Pass 0b: record each top-level `extern name {params} ret` so call sites resolve to a
 * C-ABI `call.import name`. The catalog implementations are linked as a separate module
 * (the parity harness supplies them); an unresolved extern surfaces as a link error. */
static void register_externs(Cx *cx, AstNode **nodes, uint32_t count) {
  for (uint32_t i = 0; i < count && !cx->failed; i++) {
    AstNode *n = nodes[i];
    if (n->type != AST_COMMAND || n->data.command.head_id != HEAD_EXTERN) continue;
    if (n->data.command.arg_count < 2 || n->data.command.args[0]->type != AST_LIT_STRING) {
      cx_fail(cx, "malformed extern (expected `extern name {params}`)"); return;
    }
    const char *nm = n->data.command.args[0]->data.lit_string.value;
    uint32_t nl = n->data.command.args[0]->data.lit_string.length;
    if (edef_lookup(cx, nm, nl)) { cx_failf(cx, "codegen: extern '%.*s' already declared", nm, nl); return; }
    if (cx->nedefs >= 64) { cx_fail(cx, "too many extern declarations"); return; }
    if (nl >= sizeof cx->edefs[0].name) { cx_fail(cx, "extern name too long"); return; }
    EDef *e = &cx->edefs[cx->nedefs];
    memcpy(e->name, nm, nl); e->name[nl] = 0; e->len = nl;   /* NUL-terminated import symbol */
    AstNode *bad = NULL;
    e->arity = extract_extern_kinds(n->data.command.args[1], e->pkind, &bad);
    /* `extern name {params} T`: the result's declared width, an i32 when there is none. */
    AstNode *rt = n->data.command.arg_count >= 3 ? n->data.command.args[2] : NULL;
    e->rkind = EXTERN_I32;
    if (rt && rt->type == AST_LIT_STRING) {
      e->rkind = extern_scalar_kind(rt->data.lit_string.value, rt->data.lit_string.length);
      if (e->rkind == REP_TAGGED && !bad) bad = rt;   /* a param's refusal is named first */
    } else if (rt) {
      cx_failf(cx, "codegen: extern '%.*s' returns a pointer; return its address as an i64", nm, nl);
      return;
    }
    if (bad) {
      char msg[192];
      snprintf(msg, sizeof msg,
               e->arity == -2 ? "codegen: extern '%.*s': param '%.*s' needs the C type it crosses as"
                              : "codegen: extern '%.*s': a %.*s can't cross the C ABI",
               (int)nl, nm, (int)bad->data.lit_string.length, bad->data.lit_string.value);
      cx_fail(cx, msg);
      return;
    }
    cx->nedefs++;
  }
}

/* Emit a C-ABI call to an extern. A pointer arg ([Ptr T]/[Buf N T]) decays to a raw i64 address
 * (jacl_raw_ptr); a scalar arg crosses as the raw word of its declared width, as a raw binding of
 * that type holds it; and the result is boxed back from its declared width, so an i64 or u64 keeps
 * all 64 bits (#290). */
static IrVal emit_extern_call(Cx *cx, EDef *e, AstNode *node) {
  uint32_t argc = node->data.command.arg_count;
  if ((int)argc != e->arity) {
    char msg[160];
    snprintf(msg, sizeof msg, "extern '%.*s' expects %d arguments but got %u",
             (int)e->len, e->name, e->arity, argc);
    cx_fail(cx, msg);
    return 0;
  }
  /* temen-llvm gives every translated C function an implicit leading data-SP param, so the
   * catalog's `t_*` are `(i64 sp, args…)` at the IR level — thread sp as arg 0. */
  IrType sig[1 + CG_MAX_PARAMS];
  IrVal cargs[1 + CG_MAX_PARAMS];
  sig[0] = IRB_I64;
  /* Pin each argument across the next one's compilation (#100): an argument may move the
   * emission point, which would strand the ones already computed.
   *
   * A scalar argument is the word a raw binding of its declared type holds, compiled as that
   * binding's tree is (compile_i32_tree_raw, compile_i64_tree, compile_uint_tree_raw), so its
   * arithmetic errors on overflow as the binding's would (INVARIANTS.md V5). The typer has
   * already refused a dyn argument that no `[to T $v]` brought to the type. An i32 or a u32
   * crosses as the low half of its word. */
  int epm = pin_mark(cx);
  for (int i = 0; i < e->arity; i++) {
    AstNode *arg = node->data.command.args[i];
    uint8_t k = e->pkind[i];
    IrVal v;
    if (k == EXTERN_PTR) {                               /* pointer: decay to a raw address */
      IrVal p = compile_expr(cx, arg);
      if (cx->failed) return 0;
      IrVal ra[] = {cx->sp, p};
      v = emit_rt_call(cx, "jacl_raw_ptr", ra, 2);       /* i64 machine address */
    } else if (k == EXTERN_I32) {
      v = compile_i32_tree_raw(cx, arg);
    } else if (k == EXTERN_I64) {
      v = compile_i64_tree(cx, arg);
    } else {
      v = compile_uint_tree_raw(cx, arg, k == EXTERN_U32 ? 32 : 64);
    }
    if (cx->failed) return 0;
    (void)pin_push(cx, v);
    sig[1 + i] = extern_wide(k) ? IRB_I64 : IRB_I32;
  }
  for (int i = 0; i < e->arity; i++)
    cargs[1 + i] = extern_wide(e->pkind[i]) ? pin_get(cx, epm + i) : pin_i32_get(cx, epm + i);
  cargs[0] = cx->sp;
  pin_release(cx, epm, e->arity);
  emit_trace_line(cx, node->start.line);
  IrType r1[] = {extern_wide(e->rkind) ? IRB_I64 : IRB_I32};
  IrVal handle = irb_const_i32(cx->f, cx->cur, 0);
  IrVal ret = irb_call_import(cx->f, cx->cur, e->name, sig, e->arity + 1, r1, 1, handle, cargs, e->arity + 1);
  if (e->rkind == EXTERN_I32) return box_i32(cx, ret);
  if (e->rkind == EXTERN_U32) ret = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, ret);
  return raw_to_tagged(cx, ret, e->rkind);   /* a u64 past INT64_MAX boxes as a bigint */
}

/* Pass 1: create an TEMEN function (data-SP ABI: `func (i64 sp, i64 a0…) -> i64`) for
 * each top-level proc and register name -> {func, arity}, so calls (incl. recursion)
 * resolve before any body is compiled. */
static void register_procs(Cx *cx, IrModule *m, AstNode **nodes, uint32_t count) {
  IrType ptypes[1 + CG_MAX_PARAMS];
  IrType r1[] = {IRB_I64};
  for (uint32_t i = 0; i < count && !cx->failed; i++) {
    if (!is_proc_def(nodes[i])) continue;
    AstNode *def = nodes[i];
    uint32_t argc = def->data.command.arg_count;
    if (argc < 3 || def->data.command.args[0]->type != AST_LIT_STRING ||
        def->data.command.args[argc - 1]->type != AST_BLOCK) {
      cx_fail(cx, "malformed proc (expected `proc name {params} {body}`)"); return;
    }
    const char *pname = def->data.command.args[0]->data.lit_string.value;
    uint32_t plen = def->data.command.args[0]->data.lit_string.length;
    if (proc_lookup(cx, pname, plen)) { cx_failf(cx, "codegen: proc '%.*s' already defined", pname, plen); return; }

    const char *names[CG_MAX_PARAMS]; uint32_t lens[CG_MAX_PARAMS];
    int variadic = 0;
    int arity = extract_param_names_v(cx, def->data.command.args[1], names, lens, &variadic);
    if (arity < 0) return;

    /* A generator (body has `yield`) is a fiber function `(i64 sp, i64 arg) -> i64`:
     * the single declared param binds to the resume arg. Otherwise a plain proc
     * `(i64 sp, i64 a0…)`. A variadic proc's declared params already count the rest
     * slot (its last name), which the TEMEN function receives as the packed vector. */
    int gen = contains_yield(def->data.command.args[argc - 1]);
    /* Return annotation (between params and body) of the form `[Stream T]` marks a typed
     * stream: its collected/transformed/filtered results are typed vectors (comma print). */
    int returns_stream = (argc >= 4) && node_is_stream_type(def->data.command.args[argc - 2]);
    if (gen && variadic) { cx_failf(cx, "codegen: variadic generator '%.*s' unsupported", pname, plen); return; }
    int nparams = gen ? 1 : arity;
    ptypes[0] = IRB_I64; /* sp */
    for (int k = 0; k < nparams; k++) ptypes[k + 1] = IRB_I64;
    IrFunc *func = irb_func_new(m, ptypes, nparams + 1, r1, 1);

    /* A raw-convention twin, when at least one param is a width a raw word can hold. The
     * slots stay i64 — a raw i32 rides sign-extended, the same arrangement the frame uses —
     * so only the *meaning* of the slot differs, not the IR signature. */
    uint8_t prep[CG_MAX_PARAMS];
    IrFunc *rawfunc = NULL;
    uint8_t rawret = REP_TAGGED;
    for (int k = 0; k < CG_MAX_PARAMS; k++) prep[k] = REP_TAGGED;
    if (!gen && !variadic) {
      const char *ptypes_tok[CG_MAX_PARAMS]; uint32_t ptlens[CG_MAX_PARAMS];
      int nt = extract_param_types(def->data.command.args[1], ptypes_tok, ptlens);
      int any = 0;
      for (int k = 0; k < nt && k < nparams; k++) {
        if (!ptypes_tok[k] || ptlens[k] != 3) continue;
        if (!memcmp(ptypes_tok[k], "i32", 3)) { prep[k] = REP_I32; any = 1; }
        else if (!memcmp(ptypes_tok[k], "i64", 3)) { prep[k] = REP_I64; any = 1; }
        else if (!memcmp(ptypes_tok[k], "u32", 3)) { prep[k] = REP_U32; any = 1; }
        else if (!memcmp(ptypes_tok[k], "u64", 3)) { prep[k] = REP_U64; any = 1; }
        else if (!memcmp(ptypes_tok[k], "f32", 3)) { prep[k] = REP_F32; any = 1; }
        else if (!memcmp(ptypes_tok[k], "f64", 3)) { prep[k] = REP_F64; any = 1; }
      }
      /* Return annotation (#94 slice 2b): a raw-able width makes the raw entry two-result,
       * `(value, error)`. A stream return is a vector, never a raw word. */
      if (argc >= 4 && !returns_stream) {
        AstNode *rt = def->data.command.args[argc - 2];
        if (rt && rt->type == AST_LIT_STRING && rt->data.lit_string.length == 3) {
          const char *t = rt->data.lit_string.value;
          if (!memcmp(t, "i32", 3)) rawret = REP_I32;
          else if (!memcmp(t, "i64", 3)) rawret = REP_I64;
          else if (!memcmp(t, "u32", 3)) rawret = REP_U32;
          else if (!memcmp(t, "u64", 3)) rawret = REP_U64;
          else if (!memcmp(t, "f32", 3)) rawret = REP_F32;
          else if (!memcmp(t, "f64", 3)) rawret = REP_F64;
        }
      }
      if (any || rawret != REP_TAGGED) {
        IrType r2[] = {IRB_I64, IRB_I64};
        rawfunc = irb_func_new(m, ptypes, nparams + 1,
                               rawret != REP_TAGGED ? r2 : r1,
                               rawret != REP_TAGGED ? 2 : 1);
      }
    }

    if (cx->nprocs == cx->cap_procs) {
      cx->cap_procs = cx->cap_procs ? cx->cap_procs * 2 : 8;
      cx->procs = realloc(cx->procs, (size_t)cx->cap_procs * sizeof(Proc));
      if (!cx->procs) { fprintf(stderr, "codegen: oom\n"); abort(); }
    }
    cx->procs[cx->nprocs++] =
        (Proc){pname, plen, func, arity, gen, returns_stream, variadic, variadic ? arity - 1 : arity,
               def, NULL, rawfunc, {0}, rawret};
    for (int k = 0; k < CG_MAX_PARAMS; k++) cx->procs[cx->nprocs - 1].prep[k] = prep[k];
  }
}

/* Reset the per-function lexical environment (the proc table persists). */
static void env_reset(Cx *cx) { cx->nlocals = 0; cx->nmarks = 0; }

/* Pass 2: compile each registered proc's body into its function. */
static void compile_procs(Cx *cx) {
  for (int i = 0; i < cx->nprocs && !cx->failed; i++) {
    Proc *p = &cx->procs[i];
    AstNode *def = p->def;
    uint32_t argc = def->data.command.arg_count;
    AstNode *body = def->data.command.args[argc - 1];

    const char *names[CG_MAX_PARAMS]; uint32_t lens[CG_MAX_PARAMS];
    int arity = extract_param_names(cx, def->data.command.args[1], names, lens);
    if (arity < 0) return;

    /* A generator function is (sp, arg); its single declared param binds to arg. */
    int nparams = p->is_generator ? 1 : arity;
    IrType ptypes[1 + CG_MAX_PARAMS];
    for (int k = 0; k <= nparams; k++) ptypes[k] = IRB_I64;
    /* The body goes into the raw entry when there is one; `func` becomes the adapter below. */
    IrFunc *bodyfn = p->rawfunc ? p->rawfunc : p->func;
    cx->f = bodyfn;
    cx->ret_raw = p->rawfunc ? p->rawret : (uint8_t)REP_TAGGED;
    cx->cur = irb_block(bodyfn, ptypes, nparams + 1);
    cx->sp = 0; /* param 0 */
    cx->cur_is_generator = p->is_generator;
    env_reset(cx);
    capset_reset(cx); capset_scan(cx, body); /* which muts a nested closure captures */
    scope_enter(cx);
    /* params bind to fn params 1..; a generator's single fiber arg (param 1) carries either the
     * lone declared param, or — for a multi-param generator — a packed vector the caller built,
     * which we unpack here into the declared params. */
    if (p->is_generator && arity > 1) {
      for (int k = 0; k < arity; k++) {
        IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32(k));
        IrVal ga[] = {cx->sp, (IrVal)1, idx};
        IrVal v = emit_rt_call(cx, "jacl_vec_get_at", ga, 3);
        env_define(cx, names[k], lens[k], v, /*is_mut=*/0, /*is_cell=*/0);
      }
    } else {
      const char *ptoks[CG_MAX_PARAMS]; uint32_t plens[CG_MAX_PARAMS];
      int npt = extract_param_types(def->data.command.args[1], ptoks, plens);
      for (int k = 0; k < arity; k++) {
        IrVal slot = (IrVal)(k + 1);
        BindRep rep = p->rawfunc ? (BindRep)p->prep[k] : REP_TAGGED;
        /* A captured param is read by a *closure* body, which knows nothing of this entry's
         * convention and would read a raw word as a tag. So the raw slot is boxed once here
         * and the name binds tagged: the calling convention is unchanged, only what the
         * callee does with the word on arrival. (Slice 1a's `def i64` dodged this by
         * refusing the raw representation for captured names outright; a param cannot, since
         * the convention is fixed before the body is seen.) */
        if (rep != REP_TAGGED && is_captured_name(cx, names[k], lens[k])) {
          slot = emit_box_raw(cx, rep, slot);
          rep = REP_TAGGED;
        }
        env_define(cx, names[k], lens[k], slot, /*is_mut=*/0, /*is_cell=*/0);
        Binding *b = env_lookup(cx, names[k], lens[k]);
        /* In the raw entry a typed param's slot holds an untagged word, so the binding says
         * so and every read goes through `env_value`/`env_raw_*` as it does for a `def`. */
        if (b && rep != REP_TAGGED) b->rep = rep;
        if (b && k < npt && ptoks[k]) {
          int sidx = sdef_index(cx, ptoks[k], plens[k]);
          if (sidx >= 0) b->struct_sdef_idx = sidx;
        }
      }
    }

    /* By-value `[Buf N T]` params: copy the caller's array into a fresh one so callee
     * mutations don't escape (BUFFER_DESIGN.md Tier 2). Non-array args pass through. */
    if (!p->is_generator) {
      int bufp[CG_MAX_PARAMS];
      scan_buf_params(def->data.command.args[1], bufp, arity);
      for (int k = 0; k < arity; k++) {
        if (!bufp[k]) continue;
        IrVal ca[] = {cx->sp, (IrVal)(k + 1)};
        IrVal copy = emit_rt_call(cx, "jacl_arr_copy", ca, 2);
        Binding *b = env_lookup(cx, names[k], lens[k]);
        if (b) b->value = copy;
      }
    }

    cx->cur_proc = p->name; cx->cur_proc_len = p->len;
    if (!p->is_generator) emit_trace_push(cx, p->name, p->len);  /* call-stack frame (tracing) */
    cx->in_repl_proc = (cx->repl && !p->is_generator);
    if (cx->in_repl_proc) emit_void_call(cx, "jacl_repl_call_enter");
    compile_tail(cx, body); /* emits the proc's return / return_call (done) */
    cx->in_repl_proc = 0;
    scope_exit(cx);
    if (cx->failed) return;

    /* The boxed entry: unbox each typed param and forward. Every caller that cannot prove
     * the argument types — a closure value, a module export, an indirect call — lands here
     * and is correct without knowing the raw entry exists. */
    if (p->rawfunc) {
      cx->f = p->func;
      cx->ret_raw = REP_TAGGED;         /* the boxed entry returns one tagged word */
      cx->cur = irb_block(p->func, ptypes, nparams + 1);
      cx->sp = 0;
      env_reset(cx);
      IrVal fwd[1 + CG_MAX_PARAMS];
      fwd[0] = (IrVal)0;
      for (int k = 0; k < nparams; k++) {
        IrVal a = (IrVal)(k + 1);
        /* extended to the slot invariant the raw entry reads */
        fwd[k + 1] = p->prep[k] == REP_TAGGED ? a
                   : emit_unbox_to_rep(cx, p->prep[k], (IrVal)0, a);
      }
      if (p->rawret == REP_TAGGED) {
        irb_return_call(cx->f, cx->cur, p->rawfunc, fwd, nparams + 1);
      } else {
        /* A two-result raw entry cannot be tail-called from a one-result adapter, so the
         * adapter calls it and re-boxes: the error word when there is one, else the value. */
        IrVal got[2];
        irb_call_multi(cx->f, cx->cur, p->rawfunc, fwd, nparams + 1, got);
        IrVal boxed = emit_box_raw(cx, p->rawret, got[0]);
        IrVal r[] = {emit_select_nonzero(cx, got[1], got[1], boxed)};
        irb_return(cx->f, cx->cur, r, 1);
      }
    }
  }
}

/* Compile the bodies of closures enqueued during compilation (a worklist — nested
 * closures enqueue more). Each closure function is `(i64 sp, i64 self, params…)`; its
 * params bind to its args and its captures are read back from `self`. */
static void compile_pending_closures(Cx *cx) {
  for (int i = 0; i < cx->npending && !cx->failed; i++) {
    Pending p = cx->pending[i]; /* copy: the worklist may realloc as bodies enqueue */
    int nfp = p.rest ? 1 : p.nparams;   /* (sp, self, args) when the last collects the rest */
    IrType ptypes[2 + CG_MAX_PARAMS];
    for (int k = 0; k < 2 + nfp; k++) ptypes[k] = IRB_I64;
    cx->f = p.func;
    cx->ret_raw = REP_TAGGED;           /* a closure body is always the boxed convention */
    cx->cur = irb_block(p.func, ptypes, 2 + nfp);
    if (cx->repl) {
      /* The closure's function calls its body, then keeps the closure live (emit_keep_self),
       * however the body returns: a tail call out of it included. Also bracket with REPL
       * depth + fuel guards so recursive closures never overflow the shell's stack (#216, #217). */
      IrType r1[] = {IRB_I64};
      IrFunc *body = irb_func_new(cx->m, ptypes, 2 + nfp, r1, 1);
      IrVal args[2 + CG_MAX_PARAMS];
      for (int k = 0; k < 2 + nfp; k++) args[k] = (IrVal)k;
      emit_void_call_sp(cx, (IrVal)0, "jacl_repl_call_enter");
      IrVal r = irb_call(p.func, cx->cur, body, args, 2 + nfp);
      emit_void_call_sp(cx, (IrVal)0, "jacl_repl_call_leave");
      emit_keep_self(cx);
      irb_return(p.func, cx->cur, &r, 1);
      cx->f = body;
      cx->cur = irb_block(body, ptypes, 2 + nfp);
    }
    cx->sp = 0; /* param 0; self is param 1 */
    cx->cur_is_generator = 0;
    env_reset(cx);
    capset_reset(cx); capset_scan(cx, p.body); /* muts captured by this closure's own nested closures */
    scope_enter(cx);
    if (p.rest) {
      /* The fixed parameters are the first arguments, and the last parameter the others. */
      for (int k = 0; k < p.nparams - 1; k++) {
        IrVal ga[] = {cx->sp, (IrVal)2, irb_const_i64(cx->f, cx->cur, jaclval_i32(k))};
        env_define(cx, p.pnames[k], p.plens[k], emit_rt_call(cx, "jacl_vec_get_at", ga, 3), 0, 0);
      }
      IrVal sa[] = {cx->sp, (IrVal)2, irb_const_i64(cx->f, cx->cur, jaclval_i32(p.nparams - 1)),
                    irb_const_i64(cx->f, cx->cur, jaclval_i32(0x3fffffff))};
      env_define(cx, p.pnames[p.nparams - 1], p.plens[p.nparams - 1],
                 emit_rt_call(cx, "jacl_vec_slice", sa, 4), 0, 0);
    } else {
      for (int k = 0; k < p.nparams; k++) env_define(cx, p.pnames[k], p.plens[k], (IrVal)(2 + k), /*is_mut=*/0, /*is_cell=*/0);
    }
    for (int j = 0; j < p.ncaps; j++) {
      IrVal idx = irb_const_i64(cx->f, cx->cur, j);
      IrVal uargs[] = {cx->sp, /*self=*/1, idx};
      IrVal uv = emit_rt_call(cx, "jacl_closure_upval", uargs, 3);
      /* a captured cell stays a cell (mutable + shared); a by-value capture is immutable */
      env_define_marked(cx, p.cnames[j], p.clens[j], p.cmarks[j], uv, /*is_mut=*/p.ccell[j], /*is_cell=*/p.ccell[j]);
    }
    compile_tail(cx, p.body);
    scope_exit(cx);
  }
}

IrModule *temen_codegen_program(AstNode **nodes, uint32_t count, int module_mode, int in_guest,
                              char *err, size_t errcap) {
  Cx cx;
  memset(&cx, 0, sizeof cx);
  cx.module_mode = module_mode;
  cx.data_free = (in_guest != 0);   /* any in-guest mode (Jit cap): string literals data-segment-free (§3b) */
  cx.err = err; cx.errcap = errcap;

  IrModule *m = irb_module_new();
  cx.m = m;

  /* Native: func 0 = entry `(sp)` inits the runtime and runs func 1 = __jacl_main(sp, arg) as the
   * ROOT TASK on a scheduler fiber (program-as-a-job; roots live on a scannable fiber stack, GC-safe).
   *
   * in_guest (`[interpret …]` run on the Jit cap, docs/TEMEN_GUEST_JIT_STAGING.md §5):
   *   1 = guest-**inline**: the program runs inline in the arity-2 entry `(sp, _)` — init the
   *       runtime, run the top-level forms, return the last value. No scheduler/`suspend`; for
   *       **non-concurrent** source (the §22 `Jit` cap hosts fibers only when the grant opts in).
   *   2 = guest-**scheduler**: like native (func 1 = __jacl_main run as the scheduler root fiber via
   *       `jacl_sched_run_main`), but the arity-2 entry `(sp, _)` matches `__vm_jit_invoke2` — for
   *       **concurrent** source (spawn/await), which needs the fiber scheduler. Requires a
   *       fiber-hosting `Jit` grant (`cont.*` in the scheduler); else `compile_linked` fails closed. */
  IrType i64_1[] = {IRB_I64};
  IrType i64_2[] = {IRB_I64, IRB_I64};
  IrType r1[] = {IRB_I64};
  int entry_nparams = in_guest ? 2 : 1;
  IrType *entry_params = in_guest ? i64_2 : i64_1;
  IrFunc *entry = irb_func_new(m, entry_params, entry_nparams, r1, 1);
  IrBlock entry_block = irb_block(entry, entry_params, entry_nparams);
  /* The object names its entry, so an application's linker binds the `__jacl_entry` its own code
   * imports to it, as it binds a C library's functions (#290). */
  irb_export(m, "__jacl_entry", entry);
  /* Inline (in_guest==1) runs the body directly in the entry; non-concurrent native programs
   * (jacl_impl#96) run __jacl_main directly via a normal function call from __jacl_entry (zero
   * root fiber / cont.suspend — GC roots use the #304 in-window shadow stack, and calling mainf
   * directly guarantees every early error return passes through jacl_main_finish); concurrent
   * programs (native or guest-scheduler in_guest==2) run __jacl_main on the scheduler root fiber. */
  int inline_guest = (in_guest == 1);
  int direct_main = (!in_guest && !temen_program_uses_concurrency(nodes, count));
  IrFunc *mainf = inline_guest ? entry : irb_func_new(m, direct_main ? i64_1 : i64_2, direct_main ? 1 : 2, r1, 1);
  IrBlock main_block = inline_guest ? entry_block : irb_block(mainf, direct_main ? i64_1 : i64_2, direct_main ? 1 : 2);

  schema_reg_init(&cx.schema_reg);
  schema_reg_collect(&cx.schema_reg, nodes, count);
  for (uint32_t i = 0; i < count; i++) {              /* pass 0: struct & flat schema declarations */
    if (nodes[i]->type == AST_DEFSTRUCT) sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
    else if (nodes[i]->type == AST_DEFSCHEMA && schema_is_flat_struct(&cx.schema_reg, nodes[i])) {
      nodes[i]->data.defschema.is_flat = 1;
      sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
    }
  }
  register_externs(&cx, nodes, count);  /* pass 0b: extern (FFI) declarations */
  scan_top_globals(&cx, nodes, count); /* top-level def/mut names → module globals */
  for (uint32_t i = 0; i < count; i++) mark_proc_global_refs(&cx, nodes[i]); /* …the ones procs touch */
  for (uint32_t i = 0; i < count && !cx.wants_trace; i++)   /* gate: instrument only if used */
    if (contains_stack_trace(nodes[i])) cx.wants_trace = 1;
  register_procs(&cx, m, nodes, count); /* pass 1 */
  if (!cx.failed) compile_procs(&cx);   /* pass 2: proc bodies */

  /* The program body — the non-proc top-level forms, in order; value = last. */
  if (!cx.failed) {
    cx.f = mainf; cx.cur = main_block; cx.sp = 0;
    if (inline_guest) {
      /* Bring up the runtime here (no scheduler): heap, interns, map registry. */
      emit_void_call(&cx, "jacl_heap_init");
      emit_void_call(&cx, "jacl_intern_init");
      emit_void_call(&cx, "jacl_map_init");
    } else if (!direct_main) {
      /* Prime the root fiber: one entry-block `suspend(-1)` forces a full round-trip through
       * the scheduler loop before the body runs, so a later `await` in a non-entry block
       * resumes in place instead of replaying the fiber from the top (see worker_loop). */
      (void)irb_suspend(cx.f, cx.cur, irb_const_i64(cx.f, cx.cur, -1));
    }
    env_reset(&cx);
    capset_reset(&cx);
    cx.cur_proc = "<main>"; cx.cur_proc_len = 6;
    emit_trace_push(&cx, "<main>", 6);   /* root frame for top-level code (only when tracing) */
    cx.at_top_level = 1;   /* top-level def/mut mirror into the module-global map */
    for (uint32_t i = 0; i < count; i++) if (!is_proc_def(nodes[i])) capset_scan(&cx, nodes[i]);
    scope_enter(&cx);
    cx.ret_raw = REP_TAGGED;   /* the body returns one tagged word */
    uint32_t last_form = count;   /* the form whose value is the program's (count: none) */
    for (uint32_t i = 0; i < count; i++) if (!is_proc_def(nodes[i])) last_form = i;
    IrVal last = 0;
    for (uint32_t i = 0; i < count && !cx.failed; i++) {
      if (is_proc_def(nodes[i])) continue;
      cx.move_ok = 1;   /* statement position: nothing outlives the statement */
      last = compile_expr(&cx, nodes[i]);
      /* As in a block: a failing statement ends the program, its error the result. */
      if (i != last_form && !stmt_is_binding(nodes[i])) emit_stmt_error_check(&cx, last);
    }
    if (last_form == count && !cx.failed) last = irb_const_i64(cx.f, cx.cur, jaclval_i32(0));
    scope_exit(&cx);
    cx.at_top_level = 0;
    if (!cx.failed) { IrVal ret[] = {last}; irb_return(cx.f, cx.cur, ret, 1); }
  }

  /* Entry wrapper (native func 0, or guest-scheduler in_guest==2): init the runtime, then either
   * call __jacl_main directly (non-concurrent native, zero fiber) or run it on the scheduler root
   * fiber via jacl_sched_run_main (concurrent programs). */
  if (!inline_guest && !cx.failed) {
    cx.f = entry; cx.cur = entry_block; cx.sp = 0;
    emit_void_call(&cx, "jacl_heap_init");
    emit_void_call(&cx, "jacl_intern_init");
    emit_void_call(&cx, "jacl_map_init");
    if (direct_main) {
      emit_void_call(&cx, "jacl_main_begin");
      IrVal ma[] = {cx.sp};
      IrVal v = irb_call(entry, entry_block, mainf, ma, 1);
      IrVal fa[] = {cx.sp, v};
      v = emit_rt_call(&cx, "jacl_main_finish", fa, 2);
      if (!cx.failed) { IrVal ret[] = {v}; irb_return(cx.f, cx.cur, ret, 1); }
    } else {
      IrVal fnref = irb_ref_func(entry, entry_block, mainf);
      IrVal fnref64 = irb_convert(entry, entry_block, IRB_EXTEND_I32U, fnref); /* funcref i32 -> i64 (JaclVal) */
      IrVal a[] = {cx.sp, fnref64};
      IrVal v = emit_rt_call(&cx, "jacl_sched_run_main", a, 2);
      if (!cx.failed) { IrVal ret[] = {v}; irb_return(cx.f, cx.cur, ret, 1); }
    }
  }

  if (!cx.failed) compile_pending_closures(&cx); /* closure bodies (incl. nested) */

  int failed = cx.failed;
  cx_free(&cx);
  if (failed) { irb_module_free(m); return NULL; }
  irb_instrument_roots(m);
  return m;
}

/* A REPL line (jacl_impl#204; declared in codegen.h). Its unit is installed and called from the
 * shell's own code, so func 0 has the guest ABI `(sp, unit) -> i64` and runs on the shell's fiber,
 * where a line may await, spawn and park as the shell does. Lines share one environment, the
 * runtime's global map: every top-level binding lives there, as a `mut` some proc reads does
 * (jacl #168), and so does each proc of the line, as a closure value. */
IrModule *temen_codegen_repl(AstNode **nodes, uint32_t count, const TemenReplEnv *env,
                             char *err, size_t errcap) {
  Cx cx;
  memset(&cx, 0, sizeof cx);
  cx.repl = 1;
  cx.repl_env = env;
  cx.data_free = 1;   /* a unit carries no data segment (temen §22) */
  cx.err = err; cx.errcap = errcap;

  IrModule *m = irb_module_new();
  cx.m = m;
  IrType i64_2[] = {IRB_I64, IRB_I64};
  IrType r1[] = {IRB_I64};
  IrFunc *entry = irb_func_new(m, i64_2, 2, r1, 1);
  IrBlock entry_block = irb_block(entry, i64_2, 2);
  /* #215: the entry first calls `reg` with its second argument, the REPL's record of the unit. Once
   * the unit is compiled, `reg` hands that record the slot of each of the unit's functions, if the
   * unit names one of them (a slot each, temen §22 unit-own funcrefs); in a leaf it does nothing. */
  IrFunc *reg = irb_func_new(m, i64_2, 2, r1, 1);

  schema_reg_init(&cx.schema_reg);
  if (env && env->nstructs) schema_reg_collect(&cx.schema_reg, env->structs, env->nstructs);
  schema_reg_collect(&cx.schema_reg, nodes, count);
  for (uint32_t i = 0; i < count; i++) {
    if (nodes[i]->type == AST_DEFSTRUCT) sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
    else if (nodes[i]->type == AST_DEFSCHEMA && schema_is_flat_struct(&cx.schema_reg, nodes[i])) {
      nodes[i]->data.defschema.is_flat = 1;
      sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
    }
  }
  if (env && env->nexterns) register_externs(&cx, env->externs, env->nexterns);
  register_externs(&cx, nodes, count);
  scan_top_globals(&cx, nodes, count);
  for (int i = 0; i < cx.nglobals; i++) cx.global_shared[i] = 1;
  for (uint32_t i = 0; i < count && !cx.wants_trace; i++)
    if (contains_stack_trace(nodes[i])) cx.wants_trace = 1;
  register_procs(&cx, m, nodes, count);
  if (!cx.failed) compile_procs(&cx);

  if (!cx.failed) {
    cx.f = entry; cx.cur = entry_block; cx.sp = 0;
    IrVal ra[] = {0, 1};
    (void)irb_call(entry, entry_block, reg, ra, 2);
    env_reset(&cx);
    capset_reset(&cx);
    cx.cur_proc = "<repl>"; cx.cur_proc_len = 6;
    /* The line's procs first, so its forms and the lines after it reach them by name. */
    for (int i = 0; i < cx.nprocs && !cx.failed; i++) {
      Proc *p = &cx.procs[i];
      if (p->is_generator) continue;
      IrVal v = proc_value(&cx, p);
      IrVal key = compile_string_literal(&cx, p->name, p->len);
      IrVal ga[] = {cx.sp, key, v};
      (void)emit_rt_call(&cx, "jacl_global_set", ga, 3);
    }
    cx.at_top_level = 1;
    for (uint32_t i = 0; i < count; i++) if (!is_proc_def(nodes[i])) capset_scan(&cx, nodes[i]);
    scope_enter(&cx);
    cx.ret_raw = REP_TAGGED;   /* the line returns one tagged word */
    uint32_t last_form = count;   /* the form whose value is the line's (count: none) */
    for (uint32_t i = 0; i < count; i++) if (!is_proc_def(nodes[i])) last_form = i;
    IrVal last = 0;
    for (uint32_t i = 0; i < count && !cx.failed; i++) {
      if (is_proc_def(nodes[i])) continue;
      cx.move_ok = 1;
      last = compile_expr(&cx, nodes[i]);
      /* As in a block: a failing statement ends the line, its error the line's value. */
      if (i != last_form && !stmt_is_binding(nodes[i])) emit_stmt_error_check(&cx, last);
    }
    if (last_form == count && !cx.failed) last = irb_const_i64(cx.f, cx.cur, JACLVAL_NIL);
    scope_exit(&cx);
    cx.at_top_level = 0;
    if (!cx.failed) { IrVal ret[] = {last}; irb_return(cx.f, cx.cur, ret, 1); }
  }
  if (!cx.failed) compile_pending_closures(&cx);
  if (!cx.failed) {
    IrBlock rb = irb_block(reg, i64_2, 2);
    cx.f = reg; cx.cur = rb; cx.sp = 0;
    if (!irb_module_is_leaf(m))
      for (int i = 0; i < irb_module_nfuncs(m); i++) {
        IrVal fr = irb_ref_func(reg, rb, irb_module_func(m, i));
        IrVal a[] = {0, 1, irb_convert(reg, rb, IRB_EXTEND_I32U, fr)};
        (void)emit_rt_call(&cx, "jacl_repl_unit_slot", a, 3);
      }
    IrVal z = irb_const_i64(reg, rb, 0);
    irb_return(reg, rb, &z, 1);
  }

  int failed = cx.failed;
  cx_free(&cx);
  if (failed) { irb_module_free(m); return NULL; }
  irb_instrument_roots(m);
  return m;
}

/* Compile a single macro body to a module with ONE function
 *   __jacl_macro(sp, arg0, arg1, …) -> syntax-vec
 * whose params bind the macro's parameters and whose body is lowered normally — a
 * `syntax-quote` template becomes plain-data vec construction (compile_synquote), with
 * `~unquote` holes reading the corresponding param (an incoming syntax value). This is
 * the codegen half of staged macro evaluation (docs/TEMEN_MACRO_STAGING_PLAN.md, Phase 3):
 * a host wrapper decodes the argument syntax values, calls this function, and encodes the
 * returned syntax value. No entry/scheduler here — the wrapper module provides `_start`;
 * `__jacl_macro` is resolved by name at link time (like the runtime's exports). Returns
 * the func's index via `*out_func_idx` for the link step. */
IrModule *temen_codegen_macro_body(const char **names, const uint32_t *lens, uint32_t nparams,
                                 AstNode *body, uint32_t *out_func_idx,
                                 char *err, size_t errcap) {
  Cx cx;
  memset(&cx, 0, sizeof cx);
  cx.err = err; cx.errcap = errcap;

  IrModule *m = irb_module_new();
  cx.m = m;

  IrType ptypes[1 + CG_MAX_PARAMS];
  uint32_t np = nparams < CG_MAX_PARAMS ? nparams : CG_MAX_PARAMS;
  for (uint32_t k = 0; k < 1 + np; k++) ptypes[k] = IRB_I64;   /* sp + params, all i64 */
  IrType r1[] = {IRB_I64};
  IrFunc *f = irb_func_new(m, ptypes, (int)(1 + np), r1, 1);
  if (out_func_idx) *out_func_idx = (uint32_t)irb_func_index(m, f);

  cx.f = f;
  cx.cur = irb_block(f, ptypes, (int)(1 + np));
  cx.sp = 0;                                   /* param 0 */
  env_reset(&cx);
  capset_reset(&cx); capset_scan(&cx, body);
  scope_enter(&cx);
  for (uint32_t k = 0; k < np; k++)
    env_define(&cx, names[k], lens[k], (IrVal)(k + 1), /*is_mut=*/0, /*is_cell=*/0);
  IrVal v = compile_expr(&cx, body);
  scope_exit(&cx);
  if (!cx.failed) { IrVal ret[] = {v}; irb_return(cx.f, cx.cur, ret, 1); }
  if (!cx.failed) compile_pending_closures(&cx);   /* if the body defines closures */

  int failed = cx.failed;
  cx_free(&cx);
  if (failed) { irb_module_free(m); return NULL; }
  irb_instrument_roots(m);
  return m;
}

/* Compile a macro into a complete, runnable **staged-macro program**: a module whose
 * scheduler-root body reads the argument syntax value from stdin, runs the macro body with
 * the parameter bound to it, and writes the result syntax value to stdout — evaluating the
 * macro on the TEMEN engine (docs/TEMEN_MACRO_STAGING_PLAN.md, "final link", corrected design).
 * Unlike `temen_codegen_macro_body`, the entry is codegen'd (so `synrt_read_arg` /
 * `synrt_write_result` / `jacl_*` are `call.sym` imports, resolved against the staging-
 * extended runtime) — temen-llvm C cannot emit those cross-unit imports. Links like any JACL
 * program. Any arity: the argument wire carries the N parameter syntax values back-to-back,
 * and the entry reads them in order (stateful `synrt_read_arg`). NULL on an unsupported
 * construct (message in `err`). `in_guest`: 0 native; 1 in a guest whose staging runtime the entry
 * brings up for each run (the compiler card's); 2 in a guest whose runtime is already up and live,
 * which the entry must not reset (the shell's REPL, jacl_impl#214). */
IrModule *temen_codegen_staged_macro(const char **names, const uint32_t *lens, uint32_t nparams,
                                   int variadic, AstNode *body, int in_guest,
                                   char *err, size_t errcap) {
  Cx cx;
  memset(&cx, 0, sizeof cx);
  cx.err = err; cx.errcap = errcap;
  cx.staged_macro = 1;   /* enables the `[gensym]` -> synrt_gensym lowering in compile_synquote */
  cx.data_free = in_guest;   /* in-guest: string literals build data-segment-free (Jit §3b) */

  IrModule *m = irb_module_new();
  cx.m = m;

  IrType i64_1[] = {IRB_I64};
  IrType i64_2[] = {IRB_I64, IRB_I64};
  IrType r1[] = {IRB_I64};
  /* func 0 = entry. Native/powerbox: arity-1 `(sp)` (synth_manifest_start wraps it). Guest-JIT:
   * arity-2 `(sp, _)` so `__vm_jit_invoke2`'s two-param call matches (the 2nd param is unused).
   * Either way cx.sp is param 0 (v0). */
  int entry_nparams = in_guest ? 2 : 1;
  IrType *entry_params = in_guest ? i64_2 : i64_1;
  IrFunc *entry = irb_func_new(m, entry_params, entry_nparams, r1, 1);
  IrBlock entry_block = irb_block(entry, entry_params, entry_nparams);
  /* The macro body runs on the scheduler root fiber (native) or directly in the entry (guest-JIT).
   * The §22 `Jit` capability forbids §12 concurrency ops (single-threaded MVP), so the guest path
   * must NOT use the fiber scheduler (`suspend` / `jacl_sched_run_main`) — it inits the runtime and
   * runs the body inline in func 0. The native path keeps the fiber root for GC-as-usual. */
  IrFunc *mainf = in_guest ? entry : irb_func_new(m, i64_2, 2, r1, 1);
  IrBlock main_block = in_guest ? entry_block : irb_block(mainf, i64_2, 2);

  cx.f = mainf; cx.cur = main_block; cx.sp = 0;
  if (in_guest == 1) {
    /* Bring up the runtime here (no scheduler): heap, interns, map registry. */
    emit_void_call(&cx, "jacl_heap_init");
    emit_void_call(&cx, "jacl_intern_init");
    emit_void_call(&cx, "jacl_map_init");
  } else if (!in_guest) {
    (void)irb_suspend(cx.f, cx.cur, irb_const_i64(cx.f, cx.cur, -1));   /* root-fiber prime */
  }
  /* Read the argument syntax values (one per fixed macro param, in order; the trailing rest param,
   * if variadic, is a vec of the remaining values), run the body on them, and write the result.
   * `synrt_read_arg` / `synrt_read_rest` are stateful — successive calls consume the one argument
   * wire in order. The body is a function of its parameters, so every way out of it — its end, a
   * `return`, or an error a statement raised (a `syntax-error` inside a loop returns from the
   * function at once) — comes back here, where the result is written. */
  if (nparams > CG_MAX_PARAMS) cx_fail(&cx, "a staged macro takes at most 64 parameters");
  IrType bt[1 + CG_MAX_PARAMS];
  for (uint32_t k = 0; k < 1 + CG_MAX_PARAMS; k++) bt[k] = IRB_I64;   /* sp + params, all i64 */
  int bodyn = cx.failed ? 1 : (int)(1 + nparams);
  IrFunc *bodyf = irb_func_new(m, bt, bodyn, r1, 1);
  uint32_t nfixed = (variadic && nparams > 0) ? nparams - 1 : nparams;
  IrVal cargs[1 + CG_MAX_PARAMS];
  cargs[0] = cx.sp;
  for (uint32_t k = 0; k < nfixed && !cx.failed; k++) {
    IrVal ra[] = {cx.sp};
    cargs[1 + k] = emit_rt_call(&cx, "synrt_read_arg", ra, 1);
  }
  if (variadic && nparams > 0 && !cx.failed) {
    IrVal ra[] = {cx.sp};
    cargs[nparams] = emit_rt_call(&cx, "synrt_read_rest", ra, 1);   /* -> vec of syntax values */
  }
  if (!cx.failed) {
    IrVal res = irb_call(cx.f, cx.cur, bodyf, cargs, bodyn);
    IrVal wa[] = {cx.sp, res};
    (void)emit_rt_call(&cx, "synrt_write_result", wa, 2);   /* returns v; ignored */
    if (!cx.failed) { IrVal ret[] = {res}; irb_return(cx.f, cx.cur, ret, 1); }
  }
  /* The body, its parameters bound to the function's (v1 … vN; v0 is sp). */
  if (!cx.failed) {
    IrFunc *callerf = cx.f;
    IrBlock callerb = cx.cur;
    cx.f = bodyf;
    cx.cur = irb_block(bodyf, bt, bodyn);
    cx.sp = 0;
    env_reset(&cx);
    capset_reset(&cx); capset_scan(&cx, body);
    scope_enter(&cx);
    for (uint32_t k = 0; k < nparams; k++)
      env_define(&cx, names[k], lens[k], (IrVal)(k + 1), /*is_mut=*/0, /*is_cell=*/0);
    IrVal v = compile_expr(&cx, body);
    scope_exit(&cx);
    if (!cx.failed) { IrVal ret[] = {v}; irb_return(cx.f, cx.cur, ret, 1); }
    cx.f = callerf;
    cx.cur = callerb;
  }

  /* Native func 0 = entry: init the runtime, run func 1 as the scheduler root, return its result.
   * (Guest-JIT already did all of this inline in the entry above.) */
  if (!in_guest && !cx.failed) {
    cx.f = entry; cx.cur = entry_block; cx.sp = 0;
    emit_void_call(&cx, "jacl_heap_init");
    emit_void_call(&cx, "jacl_intern_init");
    emit_void_call(&cx, "jacl_map_init");
    IrVal fnref = irb_ref_func(entry, entry_block, mainf);
    IrVal fnref64 = irb_convert(entry, entry_block, IRB_EXTEND_I32U, fnref);
    IrVal a[] = {cx.sp, fnref64};
    IrVal v = emit_rt_call(&cx, "jacl_sched_run_main", a, 2);
    if (!cx.failed) { IrVal ret[] = {v}; irb_return(cx.f, cx.cur, ret, 1); }
  }
  if (!cx.failed) compile_pending_closures(&cx);

  int failed = cx.failed;
  cx_free(&cx);
  if (failed) { irb_module_free(m); return NULL; }
  irb_instrument_roots(m);
  return m;
}
