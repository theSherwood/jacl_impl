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
static const char *binary_runtime_fn(uint8_t head_id) {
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
typedef enum { REP_TAGGED = 0, REP_I32, REP_I64, REP_U32, REP_U64 } BindRep;

/* How an `extern`'s param or result crosses the C ABI (#290). A scalar crosses as the raw word of
 * its declared width, the representation a raw binding of that type holds: `i64` and `u64` as all
 * 64 bits, `u32` zero-extended, and `i32`, the narrower integers, `bool` and an untyped param as a
 * native i32, as C passes them. A pointer param decays to a raw i64 address. */
typedef enum {
  EXTERN_I32 = REP_I32, EXTERN_I64 = REP_I64, EXTERN_U32 = REP_U32, EXTERN_U64 = REP_U64,
  EXTERN_PTR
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

  /* struct declarations (dynamic name-based records): name -> ordered field names + types */
  struct SDef {
    const char *name; uint32_t len;
    const char *fn[CG_MAX_PARAMS]; uint32_t fl[CG_MAX_PARAMS];
    const char *ft[CG_MAX_PARAMS]; uint32_t ftl[CG_MAX_PARAMS];   /* field type name/len */
    int nf;
    uint32_t tidx;   /* the typer's index for it, which its declaration carries; UINT32_MAX for
                      * one an earlier REPL line declared (this line's typer never saw it) */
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
  sd->name = node->data.defstruct.name;
  sd->len = node->data.defstruct.name_len;
  sd->tidx = tidx;
  sd->nf = 0;
  for (uint32_t k = 0; k < node->data.defstruct.field_count && sd->nf < CG_MAX_PARAMS; k++) {
    sd->fn[sd->nf] = node->data.defstruct.field_names[k];
    sd->fl[sd->nf] = node->data.defstruct.field_name_lens[k];
    sd->ft[sd->nf] = node->data.defstruct.field_types ? node->data.defstruct.field_types[k] : NULL;
    sd->ftl[sd->nf] = node->data.defstruct.field_type_lens ? node->data.defstruct.field_type_lens[k] : 0;
    sd->nf++;
  }
  return sd;
}
static SDef *sdef_lookup(Cx *cx, const char *name, uint32_t len) {
  for (int i = 0; i < cx->nsdefs; i++)
    if (cx->sdefs[i].len == len && memcmp(cx->sdefs[i].name, name, len) == 0) return &cx->sdefs[i];
  if (cx->repl_env) {
    for (uint32_t i = cx->repl_env->nstructs; i > 0; i--) {
      AstNode *n = cx->repl_env->structs[i - 1];
      if (n->data.defstruct.name_len == len && memcmp(n->data.defstruct.name, name, len) == 0)
        return sdef_push(cx, n, UINT32_MAX);
    }
  }
  return NULL;
}
static void sdef_register(Cx *cx, AstNode *node, uint32_t tidx) {
  for (int i = 0; i < cx->nsdefs; i++)
    if (cx->sdefs[i].len == node->data.defstruct.name_len &&
        memcmp(cx->sdefs[i].name, node->data.defstruct.name, node->data.defstruct.name_len) == 0)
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
static uint8_t rep_for_type(uint8_t t) {
  return t == TYPE_I32 ? REP_I32 : t == TYPE_I64 ? REP_I64
       : t == TYPE_U32 ? REP_U32 : t == TYPE_U64 ? REP_U64 : REP_TAGGED;
}
static uint8_t type_for_rep(uint8_t rep) {
  return rep == REP_I32 ? TYPE_I32 : rep == REP_I64 ? TYPE_I64
       : rep == REP_U32 ? TYPE_U32 : rep == REP_U64 ? TYPE_U64 : TYPE_DYN;
}
/* The runtime's raw->tagged direction for a rep. The unsigned widths box into the **signed**
 * tower (`docs/TEMEN_NUMERICS.md`: `dyn` has no unsigned form), so a u64 past `INT64_MAX`
 * becomes a bigint — `jacl_u64_box` makes that choice. A u32 can never reach it, so the
 * cheaper signed box is exact there. */
static const char *rep_box_fn(uint8_t rep) {
  return rep == REP_U64 ? "jacl_u64_box" : "jacl_i64_box";
}
static IrVal env_value(Cx *cx, Binding *bd) {
  if (bd->is_cell) { IrVal a[] = {cx->sp, bd->value}; return emit_rt_call(cx, "jacl_cell_get", a, 2); }
  if (bd->rep == REP_I64 || bd->rep == REP_U32 || bd->rep == REP_U64) {
    IrVal a[] = {cx->sp, bd->value};
    return emit_rt_call(cx, rep_box_fn(bd->rep), a, 2);
  }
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
  locals_push(cx, (Binding){name, len, scope_mark, value, is_mut, is_cell, NULL, 0, -1, REP_TAGGED});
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
  locals_push(cx, (Binding){"", 0, 0, v, /*is_mut=*/0, /*is_cell=*/0, NULL, 0, -1, REP_TAGGED});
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
    uint8_t hid = n->data.command.head_id;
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

/* ---- type-driven (unboxed) i32 arithmetic ----
 *
 * Where the typer proved an arithmetic expression is i32, compute it with native i32
 * ops instead of dynamic `jacl_*` calls. Values still flow as boxed JaclVals across
 * locals/calls/blocks; unboxing happens only *within* a typed arithmetic tree, with a
 * single box at the root — so the env/frame stay all-i64 and no rep tracking leaks out.
 * (Taint/secret never reach the unboxed path: a flagged value cannot become a statically
 * typed one — jacl #95, INVARIANTS.md — so the crossings refuse it rather than dropping it.)
 *
 * Overflow (#102): the dynamic rules cannot apply here. Promotion is out — a declared i32
 * that overflowed into an i64 is no longer an i32, so an `i32`-annotated proc would return
 * something its own signature forbids — and silently wrapping would mean adding an
 * annotation changes a program's answers, which also makes widening the typer's reach
 * (#94 item 3) a semantic change rather than a speed one. So each op carries a sticky
 * "left i32 range" bit, and the tree's root turns it into the error flag: an overflowing
 * typed computation yields a catchable error, exactly like division by zero. `+% -% *%`
 * opt out — they are *defined* to wrap, so they skip the check entirely.
 *
 * The bit rides the frame in a pin, not a native value, so it survives an operand that
 * moves the emission point; the accumulator is pinned the same way (widened to i64 and
 * narrowed back), since the frame is all-i64 and a native i32 cannot ride it directly. */
static IrVal box_i32(Cx *cx, IrVal v) {
  IrVal ext = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v);
  IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_I32_SHIFTED);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, ext, tag);
}
static IrVal unbox_i32(Cx *cx, IrVal boxed) {
  return irb_convert(cx->f, cx->cur, IRB_WRAP_I64, boxed);
}
/* Box a typed i32 result, folding the sticky overflow bit into the error flag. Branchless:
 * an error-flagged i32 is a perfectly good JaclVal (it is what `jacl_div` returns for a zero
 * divisor), so the flag is just another OR. */
static IrVal box_i32_checked(Cx *cx, IrVal v, int ovf_slot) {
  IrVal boxed = box_i32(cx, v);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);   /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf_slot), sh);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, boxed, bit);
}
/* Pin a native i32 across something that may move the emission point. */
static int pin_i32_push(Cx *cx, IrVal v) {
  return pin_push(cx, irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v));
}
static IrVal pin_i32_get(Cx *cx, int slot) {
  return irb_convert(cx->f, cx->cur, IRB_WRAP_I64, pin_get(cx, slot));
}
/* OR a fresh "this op failed" bit (i32 0/1) into the sticky pin. Overflow is the common
 * source; a zero divisor uses the same bit, since both end as the tree's error flag. */
static void ovf_mark(Cx *cx, int ovf_slot, IrVal bad) {
  IrVal wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);
  cx->locals[ovf_slot].value =
      irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), wide);
}

/* True when `[op …]` can be lowered to native i32 arithmetic (typer proved i32). */
static int i32_arith(AstNode *node) {
  if (node->type != AST_COMMAND || node->inferred_type != TYPE_I32) return 0;
  uint8_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
/* Division and remainder need the domain cases handled *before* the native op runs: a zero
 * divisor, and `INT32_MIN / -1` whose true quotient is not an i32. Both would trap the host,
 * so neither can simply be computed and checked afterwards. */
static int i32_divrem(uint8_t hid) { return hid == HEAD_SLASH || hid == HEAD_PERCENT; }
/* Does this typed head wrap by definition (`+% -% *%`)? Then no overflow check. */
static int i32_arith_wraps(uint8_t hid) {
  return hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT;
}
/* Can lowering `node` leave the current block? Literals and variable reads cannot (a read is
 * a frame value, a global get, or a cell load — no block ever ends), and a typed arithmetic
 * node can only move if one of its operands does. Everything else is assumed to move, so the
 * accumulator gets pinned across it. Keeping the common `[+ $n 1]` shape pin-free is worth
 * the check: a pin costs a widen and a narrow around every operand. */
static int i32_operand_stays_put(AstNode *n) {
  switch (n->type) {
    case AST_LIT_INT: case AST_LIT_FLOAT: case AST_VAR_REF: return 1;
    case AST_COMMAND:
      if (!i32_arith(n)) return 0;
      for (uint32_t i = 0; i < n->data.command.arg_count; i++)
        if (!i32_operand_stays_put(n->data.command.args[i])) return 0;
      return 1;
    default: return 0;
  }
}

/* `a / b` or `a % b` on native i32s, branchless.
 *
 * Two inputs must never reach the machine instruction: a zero divisor (a trap) and
 * `INT32_MIN / -1`, whose true quotient is not an i32 (also a trap). Neither can be computed
 * and checked afterwards, so both are steered around by substituting a divisor of 1.
 *
 * They are then *reported* differently, because only one of them is an overflow:
 *   - a zero divisor is a domain error: the payload is masked to 0 and the sticky bit set, so
 *     `[/ $a 0]` in a typed tree gives the same error-flagged 0 the runtime does.
 *   - `INT32_MIN / -1` is an **overflow** — the answer exists (2^31), it just does not fit the
 *     declared width — so V5's "a declared width errors on overflow" applies and the sticky bit
 *     is set for it too. This used to report nothing and return the substituted `INT32_MIN / 1`,
 *     which made a typed `[/ INT32_MIN -1]` wrap silently while the typed `[* INT32_MIN -1]`
 *     beside it errored (jacl #94 item 1). The old comment justified that by agreement with
 *     `jacl_div` — but `jacl_div` was wrong here too, and is fixed alongside this.
 *   - `INT32_MIN % -1` is exactly 0 and fits, so remainder reports nothing for it, and the
 *     substituted divisor produces that 0 for free.
 *
 * No branch, so it composes with the rest of the tree rather than moving the emission point. */
static IrVal emit_i32_divrem(Cx *cx, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrVal zero = irb_const_i32(cx->f, cx->cur, 0);
  IrVal one  = irb_const_i32(cx->f, cx->cur, 1);
  IrVal mone = irb_const_i32(cx->f, cx->cur, -1);
  IrVal imin = irb_const_i32(cx->f, cx->cur, INT32_MIN);

  IrVal is_zero = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, b, zero);
  IrVal a_min   = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, a, imin);
  IrVal b_mone  = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, b, mone);
  IrVal is_ovf  = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, a_min, b_mone);
  IrVal bad     = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR, is_zero, is_ovf);

  /* bsafe = bad ? 1 : b, as a mask so there is no branch */
  IrVal bmask = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_SUB, zero, bad);   /* 0 or ~0 */
  IrVal keepb = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_XOR, bmask, mone); /* ~bmask */
  IrVal bsafe = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR,
                           irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, b, keepb),
                           irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, one, bmask));

  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I32, op, a, bsafe);
  /* a zero divisor yields 0, whatever the substituted divide produced: mask by 0 - (b != 0) */
  IrVal notzero = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_XOR, is_zero, one);
  IrVal zmask   = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_SUB, zero, notzero);  /* 0 or ~0 */
  r = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, r, zmask);
  /* divide reports both steered inputs; remainder only the zero one (see above) */
  ovf_mark(cx, ovf_slot, op == IRB_DIV_S ? bad : is_zero);
  return r;
}

/* Lower `node` to a native i32 value, ORing each op's overflow into `ovf_slot`. Typed
 * `+ - *` (and `+% -% *%`) stay unboxed recursively; literals are i32 constants; anything
 * else is computed boxed then unboxed. */
static IrVal emit_has_any_flag(Cx *cx, IrVal v);                     /* fwd */
static int emit_raw_call(Cx *cx, AstNode *node, Proc *p, IrVal out[2]);  /* fwd */
static Proc *tail_call_proc(Cx *cx, AstNode *node);                      /* fwd */
static int check_buf_arg_sizes(Cx *cx, Proc *p, AstNode *node);          /* fwd */
static IrVal compile_i32(Cx *cx, AstNode *node, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    if (!lit_fits_i32(node)) { cx_fail(cx, "integer literal out of range for i32"); return 0; }
    return irb_const_i32(cx->f, cx->cur, (int32_t)node->data.lit_int.value);
  }
  /* A raw i32 binding is read straight out of its slot. Only REP_I32 takes this path — a
   * tagged binding keeps the fallback below, so nothing changes for it. */
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd && bd->rep == REP_I32 && !bd->is_cell) return env_raw_i32(cx, bd);
  }
  if (i32_arith(node)) {
    uint8_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_S
               : (hid == HEAD_PERCENT) ? IRB_REM_S : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_i32(cx, node->data.command.args[0], ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = i32_operand_stays_put(arg) ? -1 : pin_i32_push(cx, acc);
      IrVal r = compile_i32(cx, arg, ovf_slot);
      if (pa >= 0) { acc = pin_i32_get(cx, pa); pin_drop(cx, pa); }
      if (cx->failed) return 0;
      if (divrem) { acc = emit_i32_divrem(cx, op, acc, r, ovf_slot); continue; }
      if (wraps) {                       /* defined to wrap: the bare i32 op is the answer */
        acc = irb_intbin(cx->f, cx->cur, IRB_I32, op, acc, r);
        continue;
      }
      /* Compute in 64 bits on the sign-extended operands so the i32 overflow is
       * observable, then narrow. Both operands are i32-ranged, so the i64 op cannot
       * itself overflow (|a*b| < 2^62). */
      IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, acc);
      IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, r);
      IrVal r64 = irb_intbin(cx->f, cx->cur, IRB_I64, op, ea, eb);
      IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r64);
      IrVal back = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, narrow);
      ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, back, r64));
      acc = narrow;
    }
    return acc;
  }
  /* A call to a proc whose return is a raw i32 (#94 slice 2b): take the value word straight
   * into this tree. The callee's error word folds into the sticky overflow bit — the same
   * channel an overflow inside this tree uses — so no box, no unbox, and no new mechanism. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == REP_I32) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, pr[1], zero));
        return unbox_i32(cx, pr[0]);   /* the slot is sign-extended; wrap back to i32 */
      }
      if (cx->failed) return 0;
    }
  }
  /* A dyn value crossing into a raw i32. `unbox_i32` is a truncation, so every one of the
   * three flags is about to be thrown away; under jacl #95 a flagged value must not become a
   * static one at all. The i32 tier already has a channel for exactly this — the sticky
   * overflow bit — so the flag test just ORs into it, and the tree root turns it into an
   * error flag (`box_i32_checked`) or a branch (`compile_i32_tree_raw`) like any overflow.
   * Branchless, and no new mechanism. */
  IrVal boxed = compile_expr(cx, node);            /* var-refs, calls, dyn ops, … */
  if (cx->failed) return 0;
  ovf_mark(cx, ovf_slot, emit_has_any_flag(cx, boxed));
  return unbox_i32(cx, boxed);
}
/* ---- typed i64: a raw, untagged 64-bit word (#106) ----
 *
 * Where the typer proved `i64`, the value is a machine word in a frame slot — no tag, and
 * therefore no spare bits to carry an error flag the way an i32 tree's result does. So an
 * overflowing op cannot return an error *value*: it branches out through the enclosing
 * `[try …]` handler or the function's error return, which is the same observable rule
 * ("a declared width errors on overflow, catchably") reached by a different mechanism.
 *
 * The branch is emitted once, at the tree's root, off a sticky bit the ops OR into — so the
 * ops themselves stay straight-line and an operand's block moves cannot strand the
 * accumulator (the sticky bit and the accumulator both ride the frame as pins). */
static void emit_error_branch_if(Cx *cx, IrVal truth, IrVal errv);   /* fwd */
static IrVal emit_is_error_bit(Cx *cx, IrVal v);                     /* fwd */
static int i64_arith(AstNode *node) {
  if (node->type != AST_COMMAND || node->inferred_type != TYPE_I64) return 0;
  uint8_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
static IrVal compile_raw_i64(Cx *cx, AstNode *node, int ovf_slot);

/* `a op b` on raw words, ORing "this overflowed" into the sticky pin. There is no wider
 * machine type to compute in, so the overflow is derived from the operands and the result:
 *   add  — the operands agreed in sign and the result disagrees with them
 *   sub  — the operands differed in sign and the result disagrees with the left one
 *   mul  — dividing back does not recover the left operand (guarding the zero case) */
/* `a / b` or `a % b` on raw i64 words, branchless — the 64-bit sibling of `emit_i32_divrem`,
 * with the same two steered inputs (a zero divisor; `INT64_MIN / -1`, whose true quotient 2^63
 * is not an i64) and the same split in what they report. It is a *separate* function rather
 * than a width parameter because the constants and the sticky-bit extension differ, and the
 * i32 version computes its mask in i32 where this one cannot.
 *
 * The dynamic tower answers `INT64_MIN / -1` by promoting to bigint (#104) — which is right
 * for `dyn`, and is exactly why the raw tier has to refuse it: the value does not fit the
 * declared width, so it takes the overflow branch. Before this, a typed i64 `/` was not
 * lowered at all and went through `jacl_div`; the promoted bigint then crossed back into the
 * raw slot through `jacl_i64_unbox`, which has no error channel and returned **0**. So the
 * native lowering fixes a wrong answer as well as removing a call (jacl #94 item 1). */
static IrVal emit_i64_divrem(Cx *cx, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal one  = irb_const_i64(cx->f, cx->cur, 1);
  IrVal mone = irb_const_i64(cx->f, cx->cur, -1);
  IrVal imin = irb_const_i64(cx->f, cx->cur, INT64_MIN);

  IrVal is_zero = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, b, zero);   /* i32 0/1 */
  IrVal a_min   = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, a, imin);
  IrVal b_mone  = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, b, mone);
  IrVal is_ovf  = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, a_min, b_mone);
  IrVal bad     = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR, is_zero, is_ovf);
  IrVal bad64   = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);

  /* bsafe = bad ? 1 : b, as a mask so there is no branch */
  IrVal bmask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, zero, bad64);  /* 0 or ~0 */
  IrVal keepb = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, bmask, mone);  /* ~bmask */
  IrVal bsafe = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR,
                           irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, b, keepb),
                           irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, one, bmask));

  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, bsafe);
  /* a zero divisor yields 0, whatever the substituted divide produced */
  IrVal z64   = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, is_zero);
  IrVal zmask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, z64, one);    /* 0 -> ~0, 1 -> 0 */
  r = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, r, zmask);
  /* divide reports both steered inputs; `INT64_MIN % -1` is exactly 0 and fits, so remainder
   * reports only the zero divisor. */
  ovf_mark(cx, ovf_slot, op == IRB_DIV_S ? bad : is_zero);
  return r;
}

static IrVal emit_i64_op(Cx *cx, IrBinOp op, IrVal a, IrVal b, int wraps, int ovf_slot) {
  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, b);
  if (wraps) return r;
  IrVal wide;
  if (op == IRB_MUL) {
    /* No sign trick for multiply, and "divide back and compare" traps on INT64_MIN / -1,
     * so the runtime answers this one. Add and subtract stay inline. */
    IrVal ma[] = {cx->sp, a, b};
    wide = emit_rt_call(cx, "jacl_i64_mul_ovf", ma, 3);
  } else {
    IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
    IrVal ab = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, a, b);
    IrVal ar = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, a, r);
    /* add overflows when the operands agreed in sign (a^b >= 0) and the result disagrees
     * with them (a^r < 0); subtract, when they differed (a^b < 0) and a^r < 0 */
    IrVal same_sign = irb_intcmp(cx->f, cx->cur, IRB_I64, op == IRB_ADD ? IRB_GE_S : IRB_LT_S,
                                 ab, zero);
    IrVal flipped = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_S, ar, zero);
    IrVal bad = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, same_sign, flipped);
    wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);
  }
  cx->locals[ovf_slot].value =
      irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), wide);
  return r;
}

static IrVal compile_raw_i64(Cx *cx, AstNode *node, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    if (node->data.lit_int.big) { cx_fail(cx, "integer literal out of range for i64"); return 0; }
    return irb_const_i64(cx->f, cx->cur, (int64_t)node->data.lit_int.value);
  }
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd) return env_raw_i64(cx, bd);
  }
  if (i64_arith(node)) {
    uint8_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_S
               : (hid == HEAD_PERCENT) ? IRB_REM_S : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_raw_i64(cx, node->data.command.args[0], ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = i32_operand_stays_put(arg) ? -1 : pin_push(cx, acc);   /* raw words ride as is */
      IrVal r = compile_raw_i64(cx, arg, ovf_slot);
      if (pa >= 0) { acc = pin_get(cx, pa); pin_drop(cx, pa); }
      if (cx->failed) return 0;
      acc = divrem ? emit_i64_divrem(cx, op, acc, r, ovf_slot)
                   : emit_i64_op(cx, op, acc, r, wraps, ovf_slot);
    }
    return acc;
  }
  /* A call to a proc whose return is a raw i64 (#94 slice 2b): the value word is already the
   * word this tier wants, and the error word leaves by the branch an overflow takes. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == REP_I64) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        int pv = pin_push(cx, pr[0]);
        int pe = pin_push(cx, pr[1]);
        IrVal e = pin_get(cx, pe);
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        IrVal truth = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, e, zero);
        emit_error_branch_if(cx, truth, pin_get(cx, pe));
        IrVal val = pin_get(cx, pv);
        pin_release(cx, pv, 2);
        return val;
      }
      if (cx->failed) return 0;
    }
  }
  { /* A dyn value crossing into the raw world. The word has no spare bits, so *none* of the
     * three flags can survive the crossing — and under jacl #95 a flagged value must not
     * become a static one at all. All three leave by the branch an overflow takes, with the
     * error bit forced on so a merely tainted value arrives as an error rather than as a
     * plain number that quietly lost its flag. (An already-error value is unchanged by the
     * OR, so error propagation keeps its old behaviour exactly.) */
    IrVal v = compile_expr(cx, node);
    if (cx->failed) return 0;
    int pv = pin_push(cx, v);
    IrVal flagged = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, v,
                               irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR));
    emit_error_branch_if(cx, emit_has_any_flag(cx, v), flagged);
    v = pin_get(cx, pv);
    pin_drop(cx, pv);
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_i64_unbox", a, 2); }
}

/* Finish a raw tree: branch out through the error path when its sticky bit is set. `clear` is
 * the constant the bit started as, in block `start`. A tree none of whose ops could set the bit (a
 * literal, a raw binding read) still holds that constant there, so it gets no branch, since there
 * is nothing to check. A value id names a value only within its block, so the block is compared
 * too: a tree that moved the emission point gets the branch. */
static void emit_sticky_branch(Cx *cx, int ovf, IrBlock start, IrVal clear) {
  IrVal bit = pin_get(cx, ovf);
  if (cx->cur == start && bit == clear) return;
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal truth = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, bit, zero);
  IrVal errv = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR | (int64_t)JACL_TAG_I32_SHIFTED);
  emit_error_branch_if(cx, truth, errv);
}

/* Compile a typed i64 tree to a raw word, branching out on overflow at the root. */
static IrVal compile_i64_tree(Cx *cx, AstNode *node) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_raw_i64(cx, node, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, v);
  emit_sticky_branch(cx, ovf, start, clear);
  v = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return v;
}

/* ---- typed u32 / u64: raw *unsigned* words (#119) ----
 *
 * `docs/TEMEN_NUMERICS.md` § "The integer model" puts signedness on the **static** side only:
 * `u32`/`u64` are C-like exact-width types, and `dyn` is signed always. Before this the static
 * unsigned types had no lowering at all — every `u32`/`u64` operation went through the dynamic
 * tower on tagged values, which reads every operand as an `int64_t` and uses the *signed* op.
 * For `u32` that happens to give the right answer (every u32 value fits a signed i64, so the
 * promotion makes the signed op exact), so this is a speed change there. For `u64` above
 * `INT64_MAX` it does not: `/`, `%` and every comparison answered wrongly, and the only reason
 * no program saw it is the range caps in `typer__int_range` / `jacl_to_cast` that keep those
 * values unreachable from source.
 *
 * `+ - *` are bit-identical to the signed ops. Everything that differs is here:
 *   - `/` and `%` use `IRB_DIV_U` / `IRB_REM_U`, and have **one** domain case rather than two.
 *     There is no unsigned analogue of `INT_MIN / -1`, so the signed version's substituted-
 *     divisor mask collapses to `b | (b == 0)`.
 *   - comparisons use `IRB_LT_U` / `IRB_LE_U` / `IRB_GT_U` / `IRB_GE_U` (`typed_cmp_op`).
 *   - overflow is a **carry-out**, not a sign flip, so `emit_i64_op`'s operand-sign trick does
 *     not transfer: `a + b` carries exactly when `r <u a`, `a - b` borrows exactly when
 *     `a <u b`, and multiply has no such trick so it asks `jacl_u64_mul_ovf`. At 32 bits the
 *     i32 shape still works, with the operands **zero**-extended instead of sign-extended.
 *
 * One pair of functions covers both widths, since the shapes are identical apart from those
 * three points and the pin: a native i32 cannot ride the all-i64 frame, so a 32-bit
 * accumulator is zero-extended across a move and narrowed back (`pin_i32_push`), while a
 * 64-bit one rides as is. */
static int uint_arith(AstNode *node, int bits) {
  if (node->type != AST_COMMAND) return 0;
  if (node->inferred_type != (bits == 32 ? TYPE_U32 : TYPE_U64)) return 0;
  uint8_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
/* The unsigned width the typer proved for `node`, or 0. */
static int uint_width(AstNode *n) {
  return n->inferred_type == TYPE_U32 ? 32 : n->inferred_type == TYPE_U64 ? 64 : 0;
}
/* Can lowering `node` leave the current block? Same reasoning as `i32_operand_stays_put`. */
static int uint_operand_stays_put(AstNode *n, int bits) {
  switch (n->type) {
    case AST_LIT_INT: case AST_VAR_REF: return 1;
    case AST_COMMAND:
      if (!uint_arith(n, bits)) return 0;
      for (uint32_t i = 0; i < n->data.command.arg_count; i++)
        if (!uint_operand_stays_put(n->data.command.args[i], bits)) return 0;
      return 1;
    default: return 0;
  }
}

/* `a / b` or `a % b` on raw unsigned words, branchless, matching what the tower *should*
 * answer for these types. Only a zero divisor can reach the machine instruction and trap, and
 * `b | (b == 0)` substitutes a divisor of 1 for it with no mask arithmetic. The payload is
 * then masked to 0 and the sticky error bit set, so `[/ $a 0]` inside a typed tree produces
 * the same error-flagged 0 the runtime does. */
static IrVal emit_uint_divrem(Cx *cx, int bits, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrType ty = bits == 32 ? IRB_I32 : IRB_I64;
  IrVal zero = bits == 32 ? irb_const_i32(cx->f, cx->cur, 0) : irb_const_i64(cx->f, cx->cur, 0);
  IrVal one  = bits == 32 ? irb_const_i32(cx->f, cx->cur, 1) : irb_const_i64(cx->f, cx->cur, 1);
  IrVal is0  = irb_intcmp(cx->f, cx->cur, ty, IRB_EQ, b, zero);          /* i32 0/1 */
  IrVal is0t = bits == 32 ? is0 : irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, is0);
  IrVal bsafe = irb_intbin(cx->f, cx->cur, ty, IRB_OR, b, is0t);         /* 0 -> 1, else b */
  IrVal r = irb_intbin(cx->f, cx->cur, ty, op, a, bsafe);
  IrVal mask = irb_intbin(cx->f, cx->cur, ty, IRB_SUB, is0t, one);       /* 0 -> ~0, 1 -> 0 */
  r = irb_intbin(cx->f, cx->cur, ty, IRB_AND, r, mask);
  ovf_mark(cx, ovf_slot, is0);
  return r;
}

/* `a op b` on raw unsigned words, ORing the carry-out into the sticky pin. */
static IrVal emit_uint_op(Cx *cx, int bits, IrBinOp op, IrVal a, IrVal b, int wraps, int ovf_slot) {
  if (wraps) return irb_intbin(cx->f, cx->cur, bits == 32 ? IRB_I32 : IRB_I64, op, a, b);
  if (bits == 32) {
    /* Compute in 64 bits on the **zero**-extended operands so the carry out of 32 is
     * observable, then narrow. `(2^32-1)^2` does not fit a *signed* i64, but the comparison
     * below is bitwise (`IRB_NE`), so the product only has to be exact modulo 2^64 — and it
     * is, since the true product is below 2^64. */
    IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, a);
    IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, b);
    IrVal r64 = irb_intbin(cx->f, cx->cur, IRB_I64, op, ea, eb);
    IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r64);
    IrVal back = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, narrow);
    ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, back, r64));
    return narrow;
  }
  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, b);
  if (op == IRB_MUL) {
    /* No carry trick for multiply, and "divide back and compare" costs a second division, so
     * the runtime answers this one — the unsigned sibling of `jacl_i64_mul_ovf`. */
    IrVal ma[] = {cx->sp, a, b};
    IrVal w = emit_rt_call(cx, "jacl_u64_mul_ovf", ma, 3);
    cx->locals[ovf_slot].value =
        irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), w);
    return r;
  }
  /* add carries exactly when the sum wrapped below the left operand; subtract borrows exactly
   * when the left operand was the smaller one. Two unsigned compares, no sign reasoning. */
  IrVal bad = op == IRB_ADD ? irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_U, r, a)
                            : irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_U, a, b);
  ovf_mark(cx, ovf_slot, bad);
  return r;
}

/* Lower `node` to a raw unsigned word of `bits` width, ORing each op's carry-out into
 * `ovf_slot`. The shape mirrors `compile_i32` / `compile_raw_i64`: typed arithmetic stays
 * unboxed recursively, literals are constants, a raw slot is read straight, a raw-return call
 * hands its pair over, and anything else is computed boxed and then crossed. */
/* A literal past `INT64_MAX` arrives as its **digit span** rather than a value (the lexer's
 * `is_big`). `u64` is the one static width that can hold one, so it is the one width that has
 * to read the digits — the typer checks the same thing with the same shape
 * (`typer__big_lit_u64`); this is the backstop that turns the checked literal into a word. */
static int lit_big_u64(AstNode *n, uint64_t *out) {
  const char *d = n->data.lit_int.big;
  uint32_t len = n->data.lit_int.big_len;
  if (!d || len == 0 || len > 20) return 0;        /* UINT64_MAX is 20 digits */
  uint64_t u = 0;
  for (uint32_t i = 0; i < len; i++) {
    if (d[i] < '0' || d[i] > '9') return 0;
    uint64_t t = u * 10u + (uint64_t)(d[i] - '0');
    if (t / 10u != u) return 0;                    /* overflowed 64 bits */
    u = t;
  }
  *out = u;
  return 1;
}
static IrVal compile_uint(Cx *cx, AstNode *node, int bits, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    /* An out-of-range literal is the typer's to refuse (#112); this is the backstop. */
    if (node->data.lit_int.big) {
      uint64_t u;
      if (bits == 64 && lit_big_u64(node, &u))
        return irb_const_i64(cx->f, cx->cur, (int64_t)u);
      cx_fail(cx, bits == 32 ? "integer literal out of range for u32"
                             : "integer literal out of range for u64");
      return 0;
    }
    int64_t v = node->data.lit_int.value;
    if (v < 0 || (bits == 32 && v > (int64_t)UINT32_MAX)) {
      cx_fail(cx, bits == 32 ? "integer literal out of range for u32"
                             : "integer literal out of range for u64");
      return 0;
    }
    return bits == 32 ? irb_const_i32(cx->f, cx->cur, (int32_t)(uint32_t)v)
                      : irb_const_i64(cx->f, cx->cur, v);
  }
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd && bd->rep == (bits == 32 ? REP_U32 : REP_U64) && !bd->is_cell)
      return env_raw_uint(cx, bd, bits);
  }
  if (uint_arith(node, bits)) {
    uint8_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_U
               : (hid == HEAD_PERCENT) ? IRB_REM_U : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_uint(cx, node->data.command.args[0], bits, ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = uint_operand_stays_put(arg, bits) ? -1
             : (bits == 32 ? pin_i32_push(cx, acc) : pin_push(cx, acc));
      IrVal r = compile_uint(cx, arg, bits, ovf_slot);
      if (pa >= 0) {
        acc = bits == 32 ? pin_i32_get(cx, pa) : pin_get(cx, pa);
        pin_drop(cx, pa);
      }
      if (cx->failed) return 0;
      acc = divrem ? emit_uint_divrem(cx, bits, op, acc, r, ovf_slot)
                   : emit_uint_op(cx, bits, op, acc, r, wraps, ovf_slot);
    }
    return acc;
  }
  /* A call to a proc whose raw return is this very width (#94 slice 2b): take the value word
   * straight in, and fold the callee's error word into the sticky bit this tree already has
   * for a carry-out. No box, no unbox, no new mechanism. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == (bits == 32 ? REP_U32 : REP_U64)) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, pr[1], zero));
        return bits == 32 ? unbox_i32(cx, pr[0]) : pr[0];
      }
      if (cx->failed) return 0;
    }
  }
  /* A tagged value crossing into a raw unsigned word. Under jacl #95 a flagged value must not
   * become a static one at all, and the word has no spare bit to carry the flag, so all three
   * flags OR into the sticky bit — the same channel a carry-out uses. The unbox is a runtime
   * call rather than a narrow because a u32 above `INT32_MAX` is boxed as a wide cell. */
  IrVal boxed = compile_expr(cx, node);
  if (cx->failed) return 0;
  ovf_mark(cx, ovf_slot, emit_has_any_flag(cx, boxed));
  IrVal ua[] = {cx->sp, boxed};
  IrVal w = emit_rt_call(cx, "jacl_u64_unbox", ua, 2);
  return bits == 32 ? unbox_i32(cx, w) : w;
}

/* Box a typed unsigned result, folding the sticky carry-out bit into the error flag — the
 * unsigned `box_i32_checked`. Unlike that one this needs a call: the canonical dynamic form of
 * a value past `INT32_MAX` is a wide cell (and past `INT64_MAX`, a bigint), which is an
 * allocation, not an OR. */
static IrVal box_uint_checked(Cx *cx, int bits, IrVal v, int ovf_slot) {
  IrVal w = bits == 32 ? irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v) : v;
  IrVal ba[] = {cx->sp, w};
  IrVal boxed = emit_rt_call(cx, rep_box_fn(bits == 32 ? REP_U32 : REP_U64), ba, 2);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);   /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf_slot), sh);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, boxed, bit);
}

/* Compile a whole typed unsigned tree to a boxed JaclVal, error-flagged on any carry-out. */
static IrVal compile_uint_tree(Cx *cx, AstNode *node, int bits) {
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));
  IrVal v = compile_uint(cx, node, bits, ovf);
  IrVal res = cx->failed ? 0 : box_uint_checked(cx, bits, v, ovf);
  pin_release(cx, ovf, 1);
  return res;
}

/* Compile a typed unsigned tree to a raw word for a REP_U32/REP_U64 slot, branching out on a
 * carry-out at the root. Same trade as `compile_i32_tree_raw` and for the same reason: a raw
 * word has no spare bit to hold the error, so the sticky bit becomes control flow. The 32-bit
 * form **zero**-extends, which is that slot's invariant. */
static IrVal compile_uint_tree_raw(Cx *cx, AstNode *node, int bits) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_uint(cx, node, bits, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, bits == 32 ? irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v) : v);
  emit_sticky_branch(cx, ovf, start, clear);
  IrVal out = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return out;
}

/* Compile a typed i32 tree to a raw, sign-extended word for a REP_I32 slot, branching out on
 * overflow at the root.
 *
 * The boxed sibling below can fold the sticky overflow bit into the result's error flag,
 * because a tagged i32 has a spare bit to put it in. A raw word does not, so the same bit has
 * to become control flow — through the enclosing `[try …]` or the function's error return.
 * Identical trade to `compile_i64_tree`, forced by the same fact about the representation. */
static IrVal compile_i32_tree_raw(Cx *cx, AstNode *node) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_i32(cx, node, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, v));  /* the invariant */
  emit_sticky_branch(cx, ovf, start, clear);
  IrVal out = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return out;
}

/* Emit a direct call through a proc's raw entry, when this call site can prove every raw
 * param — "mostly proved" is not a thing a calling convention can be, so one unproved
 * argument sends the whole call to the boxed entry.
 *
 * Returns 0 when the call is not eligible (the caller falls back to the boxed entry),
 * 1 when it emitted a single *tagged* result into out[0] (raw params, boxed return), and
 * 2 when it emitted the raw `(value, error)` pair into out[0]/out[1] (#94 slice 2b). Kind 2
 * is what lets a typed consumer skip the box entirely: the value word goes straight into the
 * arithmetic and the error word into whatever channel that consumer already has for an
 * overflow. */
static int emit_raw_call(Cx *cx, AstNode *node, Proc *p, IrVal out[2]) {
  if (!p->rawfunc || p->is_generator || p->variadic) return 0;
  uint32_t argc = node->data.command.arg_count;
  if ((int)argc != p->arity) return 0;
  /* compile_expr checks this before it gets here, but compile_i32 / compile_raw_i64 call in
   * directly — and a proc can have a by-value `[Buf N T]` param (which stays tagged) beside a
   * raw return, so the size check cannot be assumed to have run. */
  if (!check_buf_arg_sizes(cx, p, node)) return 0;
  for (int i = 0; i < (int)argc; i++) {
    if (p->prep[i] == REP_TAGGED) continue;
    if (node->data.command.args[i]->inferred_type != type_for_rep(p->prep[i])) return 0;
  }
  /* Each raw argument is compiled straight to a word, so nothing is boxed here and nothing
   * is unboxed on the other side. The tagged ones go through the usual path. */
  IrVal args[1 + CG_MAX_PARAMS];
  for (int i = 0; i < (int)argc; i++) {
    int pm = pin_mark(cx);
    for (int j = 0; j < i; j++) (void)pin_push(cx, args[1 + j]);
    IrVal v;
    if (p->prep[i] == REP_I32) {
      v = compile_i32_tree_raw(cx, node->data.command.args[i]);  /* sign-extended to 64 bits */
    } else if (p->prep[i] == REP_I64) {
      v = compile_i64_tree(cx, node->data.command.args[i]);
    } else if (p->prep[i] == REP_U32 || p->prep[i] == REP_U64) {
      v = compile_uint_tree_raw(cx, node->data.command.args[i],  /* zero-extended at 32 bits */
                                p->prep[i] == REP_U32 ? 32 : 64);
    } else {
      v = compile_expr(cx, node->data.command.args[i]);
    }
    if (cx->failed) return 0;
    for (int j = 0; j < i; j++) args[1 + j] = pin_get(cx, pm + j);
    pin_release(cx, pm, i);
    args[1 + i] = v;
  }
  args[0] = cx->sp;
  emit_trace_line(cx, node->start.line);
  if (p->rawret == REP_TAGGED) {
    out[0] = irb_call(cx->f, cx->cur, p->rawfunc, args, (int)argc + 1);
    out[1] = 0;
    return 1;
  }
  irb_call_multi(cx->f, cx->cur, p->rawfunc, args, (int)argc + 1, out);
  return 2;
}

/* The proc a direct call names, or NULL. Mirrors compile_expr's head resolution. */
static Proc *tail_call_proc(Cx *cx, AstNode *node) {
  if (node->type != AST_COMMAND) return NULL;
  AstNode *head = node->data.command.head;
  if (!head || head->type != AST_LIT_STRING) return NULL;
  return proc_lookup(cx, head->data.lit_string.value, head->data.lit_string.length);
}

/* ---- typed comparisons (#94) ----
 *
 * The #98 monomorphic guard already lowers a comparison to a native op — but it pays a
 * runtime tag test and a diamond (two blocks joining on the frame) to find out it may. Where
 * the typer *proved* both operands, neither is needed: the comparison is straight-line code
 * with no branch and no block move, which also means it composes inside another expression
 * without the caller having to grant move permission.
 *
 * This is the sieve half of #94's measurement. `fib` gained 3.2x from typing because its hot
 * ops are `+` and `-`; `sieve` gained only 1.6x because its inner loop is `<=`, `%` and `==`.
 *
 * Returns 0 (not a comparison to lower) or the operand width in bits, setting `*uns` when the
 * proved type is one of the unsigned widths — the ordering comparisons are the place where
 * signedness actually changes the answer, so it has to reach the opcode (#119). Mixed widths
 * are a type error (#115), so an unequal pair is left to the dynamic path rather than silently
 * widened. */
static int typed_cmp_width(AstNode *node, int *uns) {
  *uns = 0;
  if (node->type != AST_COMMAND || node->data.command.arg_count != 2) return 0;
  uint8_t hid = node->data.command.head_id;
  if (hid != HEAD_LT && hid != HEAD_LE && hid != HEAD_GT && hid != HEAD_GE &&
      hid != HEAD_EQ_EQ && hid != HEAD_BANG_EQ) return 0;
  uint8_t a = node->data.command.args[0]->inferred_type;
  uint8_t b = node->data.command.args[1]->inferred_type;
  if (a != b) return 0;
  *uns = (a == TYPE_U32 || a == TYPE_U64);
  return (a == TYPE_I32 || a == TYPE_U32) ? 32 : (a == TYPE_I64 || a == TYPE_U64) ? 64 : 0;
}

/* `==` and `!=` are bitwise, so they are the same op either way; only the four orderings
 * split. */
static IrCmpOp typed_cmp_op(uint8_t hid, int uns) {
  switch (hid) {
    case HEAD_LT: return uns ? IRB_LT_U : IRB_LT_S;
    case HEAD_LE: return uns ? IRB_LE_U : IRB_LE_S;
    case HEAD_GT: return uns ? IRB_GT_U : IRB_GT_S;
    case HEAD_GE: return uns ? IRB_GE_U : IRB_GE_S;
    case HEAD_EQ_EQ: return IRB_EQ;
    default: return IRB_NE;                      /* HEAD_BANG_EQ */
  }
}

/* The operands may still fail — an overflowing `[< [* $a $b] $c]` must not compare a wrapped
 * value — so the tree's sticky bit rides along and folds into the bool's error flag at the
 * root, exactly as `box_i32_checked` does for an arithmetic tree. A bool has a spare bit for
 * it; the flag is orthogonal to the tag. */
static IrVal compile_typed_cmp(Cx *cx, AstNode *node, int bits, int uns) {
  AstNode **args = node->data.command.args;
  IrCmpOp cop = typed_cmp_op(node->data.command.head_id, uns);
  int wide = (bits == 64);
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));

  IrVal a = uns ? compile_uint(cx, args[0], bits, ovf)
          : wide ? compile_raw_i64(cx, args[0], ovf) : compile_i32(cx, args[0], ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pa = (uns ? uint_operand_stays_put(args[1], bits) : i32_operand_stays_put(args[1])) ? -1
         : (wide ? pin_push(cx, a) : pin_i32_push(cx, a));
  IrVal b = uns ? compile_uint(cx, args[1], bits, ovf)
          : wide ? compile_raw_i64(cx, args[1], ovf) : compile_i32(cx, args[1], ovf);
  if (pa >= 0) { a = wide ? pin_get(cx, pa) : pin_i32_get(cx, pa); pin_drop(cx, pa); }
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }

  IrVal c = irb_intcmp(cx->f, cx->cur, wide ? IRB_I64 : IRB_I32, cop, a, b);
  IrVal cz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, c);
  IrVal bt = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);   /* bool tag; payload 0/1 */
  IrVal res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, cz, bt);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);              /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf), sh);
  res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, res, bit);
  pin_release(cx, ovf, 1);
  return res;
}

/* Compile a whole typed i32 tree to a boxed JaclVal, error-flagged if any op overflowed. */
static IrVal compile_i32_tree(Cx *cx, AstNode *node) {
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));
  IrVal v = compile_i32(cx, node, ovf);
  IrVal res = cx->failed ? 0 : box_i32_checked(cx, v, ovf);
  pin_release(cx, ovf, 1);
  return res;
}

/* ---- strings & collections (P2.8) ---- */

/* Build a heap string from a literal: its bytes go in a data segment, and
 * jacl_str_new(ptr, len) copies them. `ptr` is a relocated data address; `len` is i32.
 *
 * In-guest staging (`cx->data_free`, §3b): a `data` segment is forbidden — the §22 `Jit`
 * capability rejects any submitted blob that carries one. So build the string incrementally
 * from **immediate byte constants**: `synrt_str_empty()` then one `synrt_str_push_byte(s, b)`
 * per byte (the glue helpers do the pointer-based construction internally, in the compiler, so
 * the macro object itself has no data). Macro symbol/keyword literals are short, so the O(n)
 * appends are cheap. */
static IrVal compile_string_literal(Cx *cx, const char *s, uint32_t len) {
  if (cx->data_free) {
    IrType i64_1[] = {IRB_I64};
    IrType i64_3[] = {IRB_I64, IRB_I64, IRB_I64};
    IrType r1[] = {IRB_I64};
    IrVal h = irb_const_i32(cx->f, cx->cur, 0);
    IrVal e[] = {cx->sp};
    IrVal str = irb_call_import(cx->f, cx->cur, "synrt_str_empty", i64_1, 1, r1, 1, h, e, 1);
    for (uint32_t i = 0; i < len; i++) {
      IrVal b = irb_const_i64(cx->f, cx->cur, (int64_t)(unsigned char)s[i]);
      IrVal a[] = {cx->sp, str, b};
      IrVal h2 = irb_const_i32(cx->f, cx->cur, 0);
      str = irb_call_import(cx->f, cx->cur, "synrt_str_push_byte", i64_3, 3, r1, 1, h2, a, 3);
    }
    return str;
  }
  uint64_t off = irb_add_data(cx->m, s, len);
  IrVal addr = irb_data_addr(cx->f, cx->cur, off);
  IrVal lv = irb_const_i32(cx->f, cx->cur, (int32_t)len);
  IrType sig[] = {IRB_I64, IRB_I64, IRB_I32};
  IrType r1[] = {IRB_I64};
  IrVal h = irb_const_i32(cx->f, cx->cur, 0);
  IrVal args[] = {cx->sp, addr, lv};
  return irb_call_import(cx->f, cx->cur, "jacl_str_new", sig, 3, r1, 1, h, args, 3);
}

/* ---- struct field defaults ----
 * A struct field left unset by the constructor takes its TYPE's zero: numeric -> 0,
 * bool -> false, str -> "", a struct type -> a recursively zero-initialized struct,
 * everything else -> nil. Mirrors the old VM's `[Type]` (all-defaults) semantics. */
static IrVal emit_struct_zero(Cx *cx, SDef *sd, int depth);
static IrVal emit_field_default(Cx *cx, const char *tn, uint32_t tl, int depth) {
  if (!tn || tl == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  /* A struct field of type `[Buf N T]` is stored by the parser as "Buf{N,T}"; zero-init
   * it as a fresh N-element buffer (recursively defaulting each element). */
  if (tl > 4 && memcmp(tn, "Buf{", 4) == 0 && depth < 8) {
    int32_t n = 0; uint32_t i = 4;
    while (i < tl && tn[i] >= '0' && tn[i] <= '9') { n = n * 10 + (tn[i] - '0'); i++; }
    if (i < tl && tn[i] == ',') i++;
    const char *et = tn + i; uint32_t etl = 0;
    while (i + etl < tl && tn[i + etl] != '}') etl++;
    IrVal ea[] = {cx->sp};
    IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);
    for (int32_t k = 0; k < n; k++) {
      IrVal e = emit_field_default(cx, et, etl, depth + 1);
      IrVal pa[] = {cx->sp, av, e};
      (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
    }
    return av;
  }
  if (cg_is_type_kw(tn, tl)) {
    if (tl == 4 && memcmp(tn, "bool", 4) == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
    if (tl == 3 && memcmp(tn, "str", 3) == 0) return compile_string_literal(cx, "", 0);
    if ((tl == 3 && (memcmp(tn, "vec", 3) == 0 || memcmp(tn, "map", 3) == 0 ||
                     memcmp(tn, "dyn", 3) == 0)) ||
        (tl == 6 && memcmp(tn, "stream", 6) == 0))
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    return irb_const_i64(cx->f, cx->cur, jaclval_i32(0));   /* numeric scalar zero */
  }
  SDef *inner = sdef_lookup(cx, tn, tl);
  if (inner && depth < 8) return emit_struct_zero(cx, inner, depth + 1);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}
static IrVal emit_struct_zero(Cx *cx, SDef *sd, int depth) {
  IrVal tn = compile_string_literal(cx, sd->name, sd->len);
  IrVal nf = irb_const_i64(cx->f, cx->cur, jaclval_i32(sd->nf));
  IrVal na[] = {cx->sp, tn, nf};
  IrVal sv = emit_rt_call(cx, "jacl_struct_new", na, 3);
  for (int k = 0; k < sd->nf; k++) {
    IrVal fname = compile_string_literal(cx, sd->fn[k], sd->fl[k]);
    IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32(k));
    IrVal dv = emit_field_default(cx, sd->ft[k], sd->ftl[k], depth);
    IrVal ia[] = {cx->sp, sv, idx, fname, dv};
    sv = emit_rt_call(cx, "jacl_struct_init_field", ia, 5);
  }
  return sv;
}

/* One segment of an interpolated string: a literal → a string; an expression →
 * jacl_to_string of its value. */
static IrVal compile_str_segment(Cx *cx, AstNode *seg) {
  if (seg->type == AST_LIT_STRING)
    return compile_string_literal(cx, seg->data.lit_string.value, seg->data.lit_string.length);
  IrVal v = compile_expr(cx, seg);
  IrVal a[] = {cx->sp, v};
  return emit_rt_call(cx, "jacl_to_string", a, 2);
}

/* Reduce a JaclVal condition to an i32 truth (1/0): truthy unless nil or false. */
static IrVal emit_truthy(Cx *cx, IrVal cond) {
  IrVal cfalse = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
  IrVal cnil = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  IrVal ne_false = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, cond, cfalse);
  IrVal ne_nil = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, cond, cnil);
  return irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ne_false, ne_nil);
}

/* The error flag as an i32 0/1: `(v & JACL_FLAG_ERROR) != 0`, emitted inline. The runtime's
 * `jacl_is_error_v` is exactly this one test, so calling it — once per statement, on the
 * hottest path there is — cost a call for two instructions (#98). */
static IrVal emit_is_error_bit(Cx *cx, IrVal v) {
  IrVal bit = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR);
  IrVal masked = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, v, bit);
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  return irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, masked, zero);
}
/* Any of error / taint / secret. Used only where a dyn value crosses into a *static*
 * representation: a raw word has no bits for any of the three, so all three have to leave by
 * the same branch, and the rule that a flagged value cannot become a static one (jacl #95,
 * INVARIANTS.md V3) is what makes dropping them sound rather than a silent hole. Costs
 * exactly what the error-only test cost — a wider mask constant, the same two instructions. */
static IrVal emit_has_any_flag(Cx *cx, IrVal v) {
  IrVal bits = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAGS_ALL);
  IrVal masked = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, v, bits);
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  return irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, masked, zero);
}

/* `sel ? when_nz : when_z`, branchless, on i64s. Used to recombine a raw entry's
 * `(value, error)` pair back into one tagged word (#94 slice 2b): the error case is rare, so
 * a real branch would split the block on every call for nothing. Five instructions, no
 * control flow, and both operands are already computed. */
static IrVal emit_select_nonzero(Cx *cx, IrVal sel, IrVal when_nz, IrVal when_z) {
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal nz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U,
                         irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, sel, zero));
  IrVal mask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, zero, nz);   /* 0 or ~0 */
  IrVal keep = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, mask,
                          irb_const_i64(cx->f, cx->cur, -1));            /* ~mask */
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR,
                    irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, when_nz, mask),
                    irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, when_z, keep));
}

/* Box a raw entry's value word back into a tagged JaclVal, per the return's BindRep. */
static IrVal emit_box_raw(Cx *cx, uint8_t rep, IrVal raw) {
  if (rep == REP_I32) return box_i32(cx, unbox_i32(cx, raw));
  IrVal ba[] = {cx->sp, raw};
  return emit_rt_call(cx, rep_box_fn(rep), ba, 2);
}
/* The other direction: a tagged value into the raw word a `rep` slot holds. The narrow-then-
 * extend on the 32-bit widths is the slot invariant (sign-extended for i32, zero-extended for
 * u32), not a range check. `sp` is a parameter because the boxed adapter entry runs with its
 * own stack pointer in slot 0 rather than `cx->sp`. */
static IrVal emit_unbox_to_rep(Cx *cx, uint8_t rep, IrVal sp, IrVal v) {
  if (rep == REP_I32) return irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, unbox_i32(cx, v));
  IrVal ua[] = {sp, v};
  IrVal w = emit_rt_call(cx, rep_unsigned(rep) ? "jacl_u64_unbox" : "jacl_i64_unbox", ua, 2);
  if (rep == REP_U32) w = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, unbox_i32(cx, w));
  return w;
}

static int frame_guard(Cx *cx) {
  if (frame_width(cx) > IRB_MAX_FRAME) { cx_fail(cx, "too many live locals for control flow"); return 0; }
  return 1;
}

/* ---- inline monomorphic i32 guard (#98) ----
 *
 * A dynamic binop on two plain i32s is a handful of machine instructions, but codegen would
 * emit an unconditional call into the runtime's numeric tower for it. Emit the common case
 * inline instead, with the call as the out-of-line slow path:
 *
 *     tag(a) == I32 && tag(b) == I32  ->  native i32 op, re-tagged
 *     otherwise                       ->  call jacl_<op>
 *
 * The test is on the whole top byte, so a flagged operand (tainted / secret / error) takes the
 * slow path and the runtime keeps owning flag propagation and the error short-circuit. An
 * arithmetic result that left i32 range also falls through to the runtime, which is what
 * promotes it to a heap wide-int; so does a zero or -1 divisor (the domain error and the
 * INT32_MIN special case). This is a static test on the operands at the point of use — not
 * speculation: no profiling, no deopt, no tier-up.
 *
 * Emitting it moves the emission point (a diamond joining on the frame + the result), so it is
 * only reached where the caller allowed that: `cx->move_ok_here`. */
typedef enum { GOP_NONE, GOP_ARITH, GOP_DIVREM, GOP_CMP, GOP_WRAP } GuardKind;

static GuardKind guard_kind_for(const char *fn, IrBinOp *bop, IrCmpOp *cop) {
  if (!strcmp(fn, "jacl_add")) { *bop = IRB_ADD;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_sub")) { *bop = IRB_SUB;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_mul")) { *bop = IRB_MUL;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_div")) { *bop = IRB_DIV_S; return GOP_DIVREM; }
  if (!strcmp(fn, "jacl_mod")) { *bop = IRB_REM_S; return GOP_DIVREM; }
  /* `+% -% *%` are defined to wrap, so the fast path is the bare i32 op — no range check. */
  if (!strcmp(fn, "jacl_wrap_add")) { *bop = IRB_ADD; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_wrap_sub")) { *bop = IRB_SUB; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_wrap_mul")) { *bop = IRB_MUL; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_lt"))  { *cop = IRB_LT_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_le"))  { *cop = IRB_LE_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_gt"))  { *cop = IRB_GT_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_ge"))  { *cop = IRB_GE_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_eq"))  { *cop = IRB_EQ;    return GOP_CMP;    }
  if (!strcmp(fn, "jacl_ne"))  { *cop = IRB_NE;    return GOP_CMP;    }
  return GOP_NONE;
}

/* `lhs`/`rhs` are boxed JaclVals live in the current block. Returns the result, live in the
 * block that is current on return. Falls back to the plain call when the op has no native
 * lowering, when the caller did not allow a block move, or when the frame is already at the
 * width limit. */
static IrVal emit_binop_guarded(Cx *cx, int move_ok, const char *fn, IrVal lhs, IrVal rhs) {
  IrBinOp bop = IRB_ADD; IrCmpOp cop = IRB_EQ;
  GuardKind k = guard_kind_for(fn, &bop, &cop);
  if (cx->failed || !move_ok || k == GOP_NONE || frame_width(cx) > IRB_MAX_FRAME - 1)
    return emit_binop_call(cx, fn, lhs, rhs);

  int w = frame_width(cx);
  IrBlock fast = new_i64_block(cx, w + 2);   /* frame + lhs + rhs */
  IrBlock slow = new_i64_block(cx, w + 2);   /* frame + lhs + rhs */
  IrBlock join = new_i64_block(cx, w + 1);   /* frame + the result */

  /* both operands are exactly tag I32 with no flag bits set */
  IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_I32_SHIFTED);
  IrVal xa = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, lhs, tag);
  IrVal xb = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, rhs, tag);
  IrVal both = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, xa, xb);
  IrVal hi = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_MASK_SHIFTED);
  IrVal hib = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, both, hi);
  IrVal zero64 = irb_const_i64(cx->f, cx->cur, 0);
  IrVal ok = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, hib, zero64);
  if (k == GOP_DIVREM) {
    /* a 0 or -1 divisor stays with the runtime (domain error / INT32_MIN overflow), and the
     * native divide must not be reached for it — so fold the test in here, before the branch.
     * With the tag pinned to plain I32 the divisor's whole word is the comparison. */
    IrVal d0 = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
    IrVal dm1 = irb_const_i64(cx->f, cx->cur, jaclval_i32(-1));
    IrVal n0 = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, rhs, d0);
    IrVal nm1 = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, rhs, dm1);
    ok = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ok, n0);
    ok = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ok, nm1);
  }
  IrVal edge[IRB_MAX_FRAME + 2];
  fill_frame(cx, edge);
  edge[w] = lhs; edge[w + 1] = rhs;
  irb_br_if(cx->f, cx->cur, ok, fast, edge, w + 2, slow, edge, w + 2);

  /* fast: both operands are plain i32 */
  enter_frame_block(cx, fast);
  IrVal fa = (IrVal)w, fb = (IrVal)(w + 1);
  IrVal ia = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, fa);
  IrVal ib = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, fb);
  IrVal fedge[IRB_MAX_FRAME + 2];
  if (k == GOP_CMP) {
    IrVal c = irb_intcmp(cx->f, cx->cur, IRB_I32, cop, ia, ib);
    IrVal cz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, c);
    IrVal bt = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);   /* bool tag; payload 0/1 */
    IrVal res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, cz, bt);
    fill_frame(cx, fedge); fedge[w] = res;
    irb_br(cx->f, cx->cur, join, fedge, w + 1);
  } else if (k == GOP_DIVREM || k == GOP_WRAP) {
    /* The whole answer is the bare i32 op: a divisor of 0 or -1 was excluded by the guard
     * above, and a wrapping op has nothing to exclude. */
    IrVal q = irb_intbin(cx->f, cx->cur, IRB_I32, bop, ia, ib);
    IrVal res = box_i32(cx, q);
    fill_frame(cx, fedge); fedge[w] = res;
    irb_br(cx->f, cx->cur, join, fedge, w + 1);
  } else {
    /* 64-bit op on the sign-extended operands, then back to the runtime if the result left
     * i32 range — `jacl_add` & co. promote an overflowing i32 op to a heap wide int. */
    IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, ia);
    IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, ib);
    IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, bop, ea, eb);
    IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r);
    IrVal wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, narrow);
    IrVal fits = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, wide, r);
    IrVal res = box_i32(cx, narrow);
    fill_frame(cx, fedge); fedge[w] = res;
    IrVal sedge[IRB_MAX_FRAME + 2];
    fill_frame(cx, sedge); sedge[w] = fa; sedge[w + 1] = fb;
    irb_br_if(cx->f, cx->cur, fits, join, fedge, w + 1, slow, sedge, w + 2);
  }

  /* slow: the runtime call, on the operands threaded in */
  enter_frame_block(cx, slow);
  IrVal sv = emit_binop_call(cx, fn, (IrVal)w, (IrVal)(w + 1));
  IrVal sedge2[IRB_MAX_FRAME + 2];
  fill_frame(cx, sedge2); sedge2[w] = sv;
  irb_br(cx->f, cx->cur, join, sedge2, w + 1);

  enter_frame_block(cx, join);
  return (IrVal)w;                            /* the join's result param */
}

/* Call the closure `cv` with the `argc` values in `av`, all valid in the current block, as the
 * shape it was made with says (jacl_closure_new_shape): one taking exactly argc parameters is
 * called with them; one whose last parameter collects the rest (#280) with them packed in a
 * vector, when argc covers its fixed ones; any other is not called, and the result is the
 * catchable error `proc 'NAME' expects …` (#281: the call trapped the guest). `name` names the
 * callee for that message (NULL: unnamed). Emission continues in a merge block; the result is
 * returned there. The paths are new blocks, so a value the caller needs afterwards must ride the
 * frame: a binding, or a pin. */
static IrVal emit_closure_invoke(Cx *cx, IrVal cv, const IrVal *av, uint32_t argc,
                                 const char *name, uint32_t nlen) {
  if (cx->failed || !frame_guard(cx)) return 0;
  IrVal fa[] = {cx->sp, cv, irb_const_i64(cx->f, cx->cur, (int64_t)argc)};
  IrVal fr = emit_rt_call(cx, "jacl_closure_fn_for", fa, 3);
  IrVal hi = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHR_U, fr, irb_const_i64(cx->f, cx->cur, 32));
  IrVal direct = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, hi, irb_const_i64(cx->f, cx->cur, 0));
  int w = frame_width(cx);
  int x = w + 2 + (int)argc;                     /* frame, closure, function, arguments */
  IrBlock call_blk = new_i64_block(cx, x), other_blk = new_i64_block(cx, x);
  IrBlock pack_blk = new_i64_block(cx, x), err_blk = new_i64_block(cx, x);
  IrBlock merge = new_i64_block(cx, w + 1);
  IrVal edge[IRB_MAX_FRAME + 2 + CG_MAX_PARAMS + 2];
  fill_frame(cx, edge);
  edge[w] = cv; edge[w + 1] = fr;
  for (uint32_t i = 0; i < argc; i++) edge[w + 2 + i] = av[i];
  irb_br_if(cx->f, cx->cur, direct, call_blk, edge, x, other_blk, edge, x);

  IrType r1[] = {IRB_I64};
  IrVal out[IRB_MAX_FRAME + 2];
  enter_frame_block(cx, call_blk);              /* exactly argc parameters */
  {
    IrVal cargs[2 + CG_MAX_PARAMS]; IrType sig[2 + CG_MAX_PARAMS];
    cargs[0] = cx->sp; cargs[1] = (IrVal)w; sig[0] = sig[1] = IRB_I64;
    for (uint32_t i = 0; i < argc; i++) { cargs[2 + i] = (IrVal)(w + 2 + i); sig[2 + i] = IRB_I64; }
    IrVal fnw = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, (IrVal)(w + 1));
    IrVal r = irb_call_indirect(cx->f, cx->cur, sig, (int)argc + 2, r1, 1, fnw, cargs, (int)argc + 2);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, other_blk);             /* packed for a rest parameter, or neither */
  {
    IrVal h = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHR_U, (IrVal)(w + 1), irb_const_i64(cx->f, cx->cur, 32));
    IrVal packed = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, h, irb_const_i64(cx->f, cx->cur, 1));
    fill_frame(cx, edge);
    for (int k = 0; k < 2 + (int)argc; k++) edge[w + k] = (IrVal)(w + k);
    irb_br_if(cx->f, cx->cur, packed, pack_blk, edge, x, err_blk, edge, x);
  }
  enter_frame_block(cx, pack_blk);
  {
    IrVal ea[] = {cx->sp};
    IrVal vec = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
    for (uint32_t i = 0; i < argc; i++) {
      IrVal pa[] = {cx->sp, vec, (IrVal)(w + 2 + i)};
      vec = emit_rt_call(cx, "jacl_vec_push", pa, 3);
    }
    IrType sig[] = {IRB_I64, IRB_I64, IRB_I64};
    IrVal cargs[] = {cx->sp, (IrVal)w, vec};
    IrVal fnw = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, (IrVal)(w + 1));
    IrVal r = irb_call_indirect(cx->f, cx->cur, sig, 3, r1, 1, fnw, cargs, 3);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, err_blk);
  {
    IrVal nm = name ? compile_string_literal(cx, name, nlen) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    IrVal ea[] = {cx->sp, nm, (IrVal)w, irb_const_i64(cx->f, cx->cur, (int64_t)argc)};
    IrVal r = emit_rt_call(cx, "jacl_closure_arity_error", ea, 4);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, merge);
  return (IrVal)w;
}

/* The name a call's head gives its callee, for an arity error: `f` in `[$f …]` and `[f …]`. */
static void call_head_name(AstNode *head, const char **name, uint32_t *nlen) {
  *name = NULL; *nlen = 0;
  if (head && head->type == AST_VAR_REF) { *name = head->data.var_ref.name; *nlen = head->data.var_ref.length; }
  else if (head && head->type == AST_LIT_STRING) { *name = head->data.lit_string.value; *nlen = head->data.lit_string.length; }
}

/* Call `cval` as a closure with `argc` args (compiled inside the call arm), guarding against
 * a non-closure head: `[42 1]` would otherwise read a garbage function index and trap, so
 * branch on is-closure and yield a clean `cannot call` error. The result flows through a
 * merge block (block-local SSA); cval is threaded into the call arm as an extra param. */
static IrVal emit_guarded_closure_call(Cx *cx, IrVal cval, AstNode *head, AstNode **args, uint32_t argc) {
  IrVal isc = emit_rt_call(cx, "jacl_is_closure_v", (IrVal[]){cx->sp, cval}, 2);
  IrVal truth = emit_truthy(cx, isc);
  if (!frame_guard(cx)) return 0;
  int w = frame_width(cx);
  IrBlock call_blk = new_i64_block(cx, w + 1);   /* frame + cval */
  IrBlock err_blk = new_i64_block(cx, w);
  IrBlock merge = new_i64_block(cx, w + 1);      /* frame + result */
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  frame[w] = cval;
  irb_br_if(cx->f, cx->cur, truth, call_blk, frame, w + 1, err_blk, frame, w);

  enter_frame_block(cx, call_blk);
  {
    IrVal cv = (IrVal)w;                          /* threaded cval */
    /* `cv` (a param of this block) has to survive the arguments' compilation: an argument may
     * move the emission point, and it does not ride the frame on its own. The callee index is
     * read from it *after* the arguments — a pin rides the frame as an i64 block param, so the
     * i32 `call_indirect` index cannot be pinned (it failed verification, jacl #170). */
    int pm = pin_mark(cx);
    int p_cv = pin_push(cx, cv);
    uint32_t nca = argc < CG_MAX_PARAMS ? argc : CG_MAX_PARAMS;
    IrVal av[CG_MAX_PARAMS];
    if (nca && !compile_operands(cx, args, nca, av)) return 0;
    IrVal c = pin_get(cx, p_cv);
    pin_release(cx, pm, 1);
    const char *name; uint32_t nlen;
    call_head_name(head, &name, &nlen);
    IrVal r = emit_closure_invoke(cx, c, av, nca, name, nlen);
    if (cx->failed) return 0;
    fill_frame(cx, frame);
    frame[w] = r;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, err_blk);
  {
    IrVal err = emit_rt_call(cx, "jacl_cannot_call", (IrVal[]){cx->sp}, 1);
    fill_frame(cx, frame);
    frame[w] = err;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, merge);
  return (IrVal)w;                                 /* the merged result */
}

static int kw_is(AstNode *n, const char *kw, uint32_t kl) {
  return n->type == AST_LIT_STRING && n->data.lit_string.length == kl &&
         memcmp(n->data.lit_string.value, kw, kl) == 0;
}

/* The name a pattern's `..name` collects into, when it parsed as a spread of a bare word; else NULL. */
static AstNode *rest_spread_name(AstNode *n) {
  return n->type == AST_SPREAD && n->data.spread.expr->type == AST_LIT_STRING ? n->data.spread.expr : NULL;
}

/* ---- closures ---- */

#define CG_CAP_MAX CG_MAX_PARAMS

static int is_shell_chain(AstNode *node);
static AstNode *shell_chain_last(AstNode *node);
static int set_has(const char **ns, const uint32_t *ls, int n, const char *s, uint32_t l) {
  for (int i = 0; i < n; i++) if (ls[i] == l && memcmp(ns[i], s, l) == 0) return 1;
  return 0;
}
static void set_add(const char **ns, uint32_t *ls, int *n, const char *s, uint32_t l) {
  if (set_has(ns, ls, *n, s, l)) return;
  if (*n < CG_CAP_MAX) { ns[*n] = s; ls[*n] = l; (*n)++; }
}

/* Names bound *inside* a closure body (def/mut/set targets + for loop vars), collected
 * across the whole body, so the capture scan excludes them. Conservative w.r.t. inner
 * shadowing (rare). */
static void collect_bound(AstNode *node, const char **ns, uint32_t *ls, int *n) {
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) collect_bound(node->data.block.commands[i], ns, ls, n);
  } else if (node->type == AST_RETURN) {
    if (node->data.return_stmt.value) collect_bound(node->data.return_stmt.value, ns, ls, n);
  } else if (node->type == AST_COMMAND) {
    uint8_t hid = node->data.command.head_id;
    AstNode **args = node->data.command.args; uint32_t argc = node->data.command.arg_count;
    /* def/mut/for introduce bindings; `set` only mutates an existing one (so it does
     * not make the name closure-local — a `set` on a captured var still captures). */
    if ((hid == HEAD_DEF || hid == HEAD_MUT || hid == HEAD_FOR) &&
        argc >= 1 && args[0]->type == AST_LIT_STRING)
      set_add(ns, ls, n, args[0]->data.lit_string.value, args[0]->data.lit_string.length);
    for (uint32_t i = 0; i < argc; i++) collect_bound(args[i], ns, ls, n);
  }
}

/* Free variables: var-refs in the body not bound locally but present in the enclosing
 * env (cx) — these become the closure's captured upvalues. Descends into nested
 * closures so a transitively-needed outer var is captured here too. */
static void set_add_marked(const char **arr, uint32_t *lens, uint32_t *marks, int *n,
                           const char *s, uint32_t l, uint32_t m) {
  for (int i = 0; i < *n; i++)
    if (lens[i] == l && marks[i] == m && memcmp(arr[i], s, l) == 0) return;
  if (*n < CG_CAP_MAX) { arr[*n] = s; lens[*n] = l; marks[*n] = m; (*n)++; }
}

static void collect_caps(Cx *cx, AstNode *node, const char **bound, uint32_t *blen, int nb,
                         const char **caps, uint32_t *clen, uint32_t *cmarks, int *nc) {
  if (node->type == AST_VAR_REF) {
    const char *nm = node->data.var_ref.name; uint32_t nl = node->data.var_ref.length;
    Binding *b = env_lookup_marked(cx, nm, nl, node->scope_mark);
    if (!set_has(bound, blen, nb, nm, nl) && b) set_add_marked(caps, clen, cmarks, nc, nm, nl, b->scope_mark);
  } else if (node->type == AST_RETURN) {
    if (node->data.return_stmt.value) collect_caps(cx, node->data.return_stmt.value, bound, blen, nb, caps, clen, cmarks, nc);
  } else if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) collect_caps(cx, node->data.block.commands[i], bound, blen, nb, caps, clen, cmarks, nc);
  } else if (node->type == AST_COMMAND) {
    /* a `set NAME …` target is a reference (by name), so it captures too */
    if (node->data.command.head_id == HEAD_SET && node->data.command.arg_count >= 1 &&
        node->data.command.args[0]->type == AST_LIT_STRING) {
      const char *nm = node->data.command.args[0]->data.lit_string.value;
      uint32_t nl = node->data.command.args[0]->data.lit_string.length;
      Binding *b = env_lookup_marked(cx, nm, nl, node->data.command.args[0]->scope_mark);
      if (!set_has(bound, blen, nb, nm, nl) && b) set_add_marked(caps, clen, cmarks, nc, nm, nl, b->scope_mark);
    }
    if (node->data.command.head) collect_caps(cx, node->data.command.head, bound, blen, nb, caps, clen, cmarks, nc);
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) collect_caps(cx, node->data.command.args[i], bound, blen, nb, caps, clen, cmarks, nc);
  }
}

HeadId jacl_compute_head_id_bridge(AstNode *head); /* frontend (via the unity driver) */

/* Is `node` a closure literal? Lambda `[\ {params} {body}]` (params in a BLOCK) or
 * anonymous `[proc {params} {body}]` (empty name). Fills the out-params if so. */
static int closure_literal(AstNode *node, AstNode **pnode, int *in_block, AstNode **body) {
  if (node->type != AST_COMMAND) return 0;
  AstNode *h = node->data.command.head;
  uint32_t argc = node->data.command.arg_count;
  if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 1 && h->data.lit_string.value[0] == '\\') {
    if (argc == 2 && node->data.command.args[0]->type == AST_BLOCK && node->data.command.args[1]->type == AST_BLOCK) {
      *pnode = node->data.command.args[0]; *in_block = 1; *body = node->data.command.args[1]; return 1;
    }
    return 0;
  }
  if (node->data.command.head_id == HEAD_PROC && argc >= 3 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    /* Anonymous ([proc {x} {…}]) or NESTED NAMED procs — both compile as closures,
     * so both count for the enclosing function's capture scan. (Top-level named
     * procs never reach this: they're filtered by is_proc_def before scanning.) */
    *pnode = node->data.command.args[1]; *in_block = 0; *body = node->data.command.args[argc - 1]; return 1;
  }
  return 0;
}

/* Extract closure param names (tolerant — returns the count, 0 on malformed). Lambda
 * params arrive in a BLOCK (`[\ {x} …]`), anon proc params in a command
 * (`[proc {x} …]`); both flatten to type/name tokens (types skipped). */
static int closure_param_names(AstNode *pnode, int in_block, const char **ns, uint32_t *ls, int *rest) {
  AstNode *toks[CG_MAX_PARAMS * 2 + 4]; int nt = 0;
  if (rest) *rest = 0;
  if (!pnode) return 0; /* a parameterless closure (e.g. a spawn block) */
  if (in_block) {
    if (pnode->type != AST_BLOCK) return 0;
    for (uint32_t i = 0; i < pnode->data.block.count; i++) {
      AstNode *cmd = pnode->data.block.commands[i];
      if (cmd->type != AST_COMMAND) return 0;
      if (cmd->data.command.head && nt < CG_MAX_PARAMS * 2) toks[nt++] = cmd->data.command.head;
      for (uint32_t j = 0; j < cmd->data.command.arg_count && nt < CG_MAX_PARAMS * 2; j++) toks[nt++] = cmd->data.command.args[j];
    }
  } else {
    if (pnode->type != AST_COMMAND) return 0;
    if (pnode->data.command.head) toks[nt++] = pnode->data.command.head;
    for (uint32_t j = 0; j < pnode->data.command.arg_count && nt < CG_MAX_PARAMS * 2; j++) toks[nt++] = pnode->data.command.args[j];
  }
  if (nt == 0) return 0;
  if (nt == 1 && toks[0]->type == AST_LIT_STRING && toks[0]->data.lit_string.length == 0) return 0;
  int np = 0, i = 0;
  while (i < nt && np < CG_MAX_PARAMS) {
    /* `..name`, the last parameter, collects the rest (#280): the word `..` before the name
     * when `..` heads its own command (`{a, ..rest}`), else a spread of the name */
    AstNode *rn = rest_spread_name(toks[i]);
    if (!rn && kw_is(toks[i], "..", 2) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) rn = toks[i + 1];
    if (rn) {
      ns[np] = rn->data.lit_string.value; ls[np] = rn->data.lit_string.length; np++;
      if (rest) *rest = 1;
      return np;
    }
    if (toks[i]->type == AST_COMMAND && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 1;
    if (toks[i]->type != AST_LIT_STRING) return np;
    const char *s = toks[i]->data.lit_string.value; uint32_t n = toks[i]->data.lit_string.length;
    AstNode *nmtok = toks[i];
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) { nmtok = toks[i + 1]; i += 2; }
    else i += 1;
    ns[np] = nmtok->data.lit_string.value; ls[np] = nmtok->data.lit_string.length; np++;
  }
  return np;
}

/* Syntactic free var-refs of `node` (names referenced but not in `bound`) added to a set. */
static void add_free_varrefs(AstNode *node, const char **bound, uint32_t *blen, int nb,
                             const char **set, uint32_t *slen, int *sn) {
  if (node->type == AST_VAR_REF) {
    const char *nm = node->data.var_ref.name; uint32_t nl = node->data.var_ref.length;
    if (!set_has(bound, blen, nb, nm, nl)) set_add(set, slen, sn, nm, nl);
  } else if (node->type == AST_RETURN) {
    if (node->data.return_stmt.value) add_free_varrefs(node->data.return_stmt.value, bound, blen, nb, set, slen, sn);
  } else if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) add_free_varrefs(node->data.block.commands[i], bound, blen, nb, set, slen, sn);
  } else if (node->type == AST_COMMAND) {
    if (node->data.command.head_id == HEAD_SET && node->data.command.arg_count >= 1 &&
        node->data.command.args[0]->type == AST_LIT_STRING) {
      const char *nm = node->data.command.args[0]->data.lit_string.value;
      uint32_t nl = node->data.command.args[0]->data.lit_string.length;
      if (!set_has(bound, blen, nb, nm, nl)) set_add(set, slen, sn, nm, nl);
    }
    if (node->data.command.head) add_free_varrefs(node->data.command.head, bound, blen, nb, set, slen, sn);
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) add_free_varrefs(node->data.command.args[i], bound, blen, nb, set, slen, sn);
  } else if (node->type == AST_SHELL_CMD) {
    add_free_varrefs(node->data.shell_cmd.head, bound, blen, nb, set, slen, sn);
    for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) add_free_varrefs(node->data.shell_cmd.args[i], bound, blen, nb, set, slen, sn);
  }
}

/* Mark the global a var-ref or `set` target names, unless the enclosing proc binds it itself. Walks
 * the whole body (nested closures too) and marks as it goes — no bounded name set — so a large proc
 * cannot hide a reference. `bound` saturating at CG_CAP_MAX only marks more (still correct). */
static void mark_global_ref(Cx *cx, const char *nm, uint32_t nl, const char **bound, uint32_t *blen, int nb) {
  if (set_has(bound, blen, nb, nm, nl)) return;
  for (int g = 0; g < cx->nglobals; g++)
    if (cx->globalslen[g] == nl && memcmp(cx->globals[g], nm, nl) == 0) cx->global_shared[g] = 1;
}
static void mark_free_global_refs(Cx *cx, AstNode *node, const char **bound, uint32_t *blen, int nb) {
  if (node->type == AST_VAR_REF) {
    mark_global_ref(cx, node->data.var_ref.name, node->data.var_ref.length, bound, blen, nb);
  } else if (node->type == AST_RETURN) {
    if (node->data.return_stmt.value) mark_free_global_refs(cx, node->data.return_stmt.value, bound, blen, nb);
  } else if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) mark_free_global_refs(cx, node->data.block.commands[i], bound, blen, nb);
  } else if (node->type == AST_COMMAND) {
    if (node->data.command.head_id == HEAD_SET && node->data.command.arg_count >= 1 &&
        node->data.command.args[0]->type == AST_LIT_STRING)
      mark_global_ref(cx, node->data.command.args[0]->data.lit_string.value,
                      node->data.command.args[0]->data.lit_string.length, bound, blen, nb);
    if (node->data.command.head) mark_free_global_refs(cx, node->data.command.head, bound, blen, nb);
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) mark_free_global_refs(cx, node->data.command.args[i], bound, blen, nb);
  } else if (node->type == AST_SHELL_CMD) {
    mark_free_global_refs(cx, node->data.shell_cmd.head, bound, blen, nb);
    for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) mark_free_global_refs(cx, node->data.shell_cmd.args[i], bound, blen, nb);
  }
}

/* Mark the top-level `mut`s some proc refers to (jacl #168). Top-level code keeps a top-level
 * binding in a local (fast in a top-level loop) and mirrors it into the global map where it is
 * defined, while procs read and write the map. A `mut` a proc touches would then have two copies:
 * a proc's `set` never reached top-level reads, and a top-level `set` never reached a proc. So
 * such a `mut` gets no top-level local and every access goes through the map. A `def` cannot be
 * set, so its mirror stays exact. The scan is conservative (a proc param or a typed local
 * shadowing the name also counts), which only costs that name the map lookup. */
static void mark_proc_global_refs(Cx *cx, AstNode *node) {
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) mark_proc_global_refs(cx, node->data.block.commands[i]);
    return;
  }
  if (node->type != AST_COMMAND) return;
  AstNode **a = node->data.command.args; uint32_t ac = node->data.command.arg_count;
  if (node->data.command.head_id == HEAD_PROC && ac >= 3 && a[ac - 1]->type == AST_BLOCK) {
    const char *bound[CG_CAP_MAX]; uint32_t blen[CG_CAP_MAX]; int nb = 0;
    collect_bound(a[ac - 1], bound, blen, &nb);
    mark_free_global_refs(cx, a[ac - 1], bound, blen, nb);
  }
  for (uint32_t i = 0; i < ac; i++) mark_proc_global_refs(cx, a[i]);
}

/* Build the "captured names" set for the function whose body region is `node`: the free
 * variables of every closure literal directly within it (not descending into a closure,
 * whose own captures are computed when it is compiled). A `mut` among these is boxed. */
static void capset_scan(Cx *cx, AstNode *node) {
  AstNode *pnode, *body; int in_block;
  if (closure_literal(node, &pnode, &in_block, &body)) {
    const char *pn[CG_MAX_PARAMS]; uint32_t pl[CG_MAX_PARAMS];
    int np = closure_param_names(pnode, in_block, pn, pl, NULL);
    const char *bound[CG_CAP_MAX]; uint32_t blen[CG_CAP_MAX]; int nb = 0;
    for (int k = 0; k < np; k++) set_add(bound, blen, &nb, pn[k], pl[k]);
    collect_bound(body, bound, blen, &nb);
    add_free_varrefs(body, bound, blen, nb, cx->capset, cx->capsetlen, &cx->ncapset);
    return; /* don't descend into the closure */
  }
  /* `[\ * $it 2]`, an implicit-`it` lambda: its body is the command its args make, as
   * compile_expr builds it. */
  AstNode *h = node->type == AST_COMMAND ? node->data.command.head : NULL;
  if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 1 && h->data.lit_string.value[0] == '\\' &&
      node->data.command.arg_count >= 1 && node->data.command.args[0]->type != AST_BLOCK) {
    AstNode cmd = *node;
    cmd.data.command.head = node->data.command.args[0];
    cmd.data.command.args = node->data.command.args + 1;
    cmd.data.command.arg_count = node->data.command.arg_count - 1;
    cmd.data.command.head_id = jacl_compute_head_id_bridge(cmd.data.command.head);
    const char *bound[1] = {"it"}; uint32_t blen[1] = {2};
    add_free_varrefs(&cmd, bound, blen, 1, cx->capset, cx->capsetlen, &cx->ncapset);
    return;
  }
  if (node->type == AST_RETURN) { if (node->data.return_stmt.value) capset_scan(cx, node->data.return_stmt.value); return; }
  if (node->type == AST_BLOCK) { for (uint32_t i = 0; i < node->data.block.count; i++) capset_scan(cx, node->data.block.commands[i]); return; }
  /* `!a | !b &` runs as `spawn {!a | !b}` (compile_shell_chain): its names are a closure's. */
  if (is_shell_chain(node) && shell_chain_last(node)->data.shell_cmd.background) {
    add_free_varrefs(node, NULL, NULL, 0, cx->capset, cx->capsetlen, &cx->ncapset);
    return;
  }
  if (node->type == AST_COMMAND) {
    uint8_t hid = node->data.command.head_id;
    /* spawn/parallel/race run each { block } as a 0-param closure (compile_closure). Treat
     * those blocks like closure bodies here so a `mut` they capture is boxed at its
     * declaration — otherwise the capture site hits "captured mutable not boxed". */
    if (hid == HEAD_SPAWN || hid == HEAD_PARALLEL || hid == HEAD_RACE) {
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        AstNode *blk = node->data.command.args[i];
        if (blk->type == AST_BLOCK) {
          const char *bound[CG_CAP_MAX]; uint32_t blen[CG_CAP_MAX]; int nb = 0;
          collect_bound(blk, bound, blen, &nb);
          add_free_varrefs(blk, bound, blen, nb, cx->capset, cx->capsetlen, &cx->ncapset);
        } else capset_scan(cx, blk);
      }
      return;
    }
    if (node->data.command.head) capset_scan(cx, node->data.command.head);
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) capset_scan(cx, node->data.command.args[i]);
  }
}

static void capset_reset(Cx *cx) { cx->ncapset = 0; }
static int is_captured_name(Cx *cx, const char *s, uint32_t l) {
  return set_has(cx->capset, cx->capsetlen, cx->ncapset, s, l);
}

static void pending_add(Cx *cx, IrFunc *func, AstNode *body,
                        const char **pn, uint32_t *pl, int np, int rest,
                        const char **cn, uint32_t *cl, const uint32_t *cm, const int *cc, int nc) {
  if (cx->npending == cx->cap_pending) {
    cx->cap_pending = cx->cap_pending ? cx->cap_pending * 2 : 8;
    cx->pending = realloc(cx->pending, (size_t)cx->cap_pending * sizeof(Pending));
    if (!cx->pending) { fprintf(stderr, "codegen: oom\n"); abort(); }
  }
  Pending *p = &cx->pending[cx->npending++];
  p->func = func; p->body = body; p->nparams = np; p->rest = rest; p->ncaps = nc;
  for (int i = 0; i < np; i++) { p->pnames[i] = pn[i]; p->plens[i] = pl[i]; }
  for (int i = 0; i < nc; i++) { p->cnames[i] = cn[i]; p->clens[i] = cl[i]; p->cmarks[i] = cm[i]; p->ccell[i] = cc[i]; }
}

/* Compile a closure literal: build the closure object (ref.func + captured values) at
 * the current site, and enqueue its body for deferred compilation. `pnode` holds the
 * params (a BLOCK for `\`, a command for `proc`). Returns the closure JaclVal. */
static IrVal compile_closure(Cx *cx, AstNode *pnode, int in_block, AstNode *body, AstNode *ret_ann) {
  const char *pn[CG_MAX_PARAMS]; uint32_t pl[CG_MAX_PARAMS];
  int rest;
  int np = closure_param_names(pnode, in_block, pn, pl, &rest);

  const char *bound[CG_CAP_MAX]; uint32_t blen[CG_CAP_MAX]; int nb = 0;
  for (int k = 0; k < np; k++) set_add(bound, blen, &nb, pn[k], pl[k]);
  collect_bound(body, bound, blen, &nb);
  const char *cn[CG_CAP_MAX]; uint32_t cl[CG_CAP_MAX]; uint32_t cm[CG_CAP_MAX]; int nc = 0;
  collect_caps(cx, body, bound, blen, nb, cn, cl, cm, &nc);

  /* closure function: (i64 sp, i64 self, params…) -> i64, or (sp, self, args) when the last
   * parameter collects the rest, every argument in one vector */
  int nfp = rest ? 1 : np;
  IrType pt[2 + CG_MAX_PARAMS];
  pt[0] = IRB_I64; pt[1] = IRB_I64;
  for (int k = 0; k < nfp; k++) pt[2 + k] = IRB_I64;
  IrType r1[] = {IRB_I64};
  IrFunc *fn = irb_func_new(cx->m, pt, 2 + nfp, r1, 1);

  /* build the closure object at the creation site, capturing current values; a captured
   * `mut` is a cell, so we capture the shared cell pointer (mutations stay visible). */
  IrVal fnref = irb_ref_func(cx->f, cx->cur, fn);
  IrVal fnref64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, fnref);
  IrVal nupv = irb_const_i64(cx->f, cx->cur, nc);
  IrVal shape = irb_const_i64(cx->f, cx->cur, rest ? (int64_t)((np - 1) | CLOSURE_REST) : np);
  IrVal new_args[] = {cx->sp, fnref64, nupv, shape};
  IrVal clos = emit_rt_call(cx, "jacl_closure_new_shape", new_args, 4);
  int ccell[CG_CAP_MAX];
  for (int i = 0; i < nc; i++) {
    Binding *b = env_lookup_marked(cx, cn[i], cl[i], cm[i]);
    if (!b) { cx_failf(cx, "codegen: cannot capture undefined '%.*s'", cn[i], cl[i]); return 0; }
    if (b->is_mut && !b->is_cell) { cx_fail(cx, "internal: captured mutable not boxed"); return 0; }
    ccell[i] = b->is_cell;
    IrVal idx = irb_const_i64(cx->f, cx->cur, i);
    IrVal set_args[] = {cx->sp, clos, idx, b->value}; /* cell pointer or by-value */
    (void)emit_rt_call(cx, "jacl_closure_set", set_args, 4);
  }
  /* Record the signature for runtime introspection (print of the closure value). Only
   * proc-style params (a command list) carry type annotations; `\`-lambda params arrive as
   * a BLOCK and are untyped, so they fall back to `<closure>` at print time. */
  if (!in_block) {
    char sig[256];
    size_t sl = format_proc_sig(sig, sizeof sig, "", 0, /*is_closure=*/1, pnode, ret_ann);
    IrVal sigv = compile_string_literal(cx, sig, (uint32_t)sl);
    IrVal ra[] = {cx->sp, fnref64, sigv};
    (void)emit_rt_call(cx, "jacl_proc_sig_register", ra, 3);
  }
  pending_add(cx, fn, body, pn, pl, np, rest, cn, cl, cm, ccell, nc);
  return clos;
}

/* Compile one if/elif clause whose condition is args[start] and then-block is
 * args[start+1], with the remaining args[start+2..] describing the else part:
 *   (nothing)            -> nil
 *   { block }            -> else block (braces-only else)
 *   "else" { block }     -> else block
 *   "elif" cond { ... }  -> a nested if (recurse). Mirrors the flat parser shape.
 * Emits an SSA diamond joining on the frame + the clause's result value. */
static IrVal compile_if_chain(Cx *cx, AstNode **args, uint32_t argc, uint32_t start) {
  if (start + 1 >= argc || args[start + 1]->type != AST_BLOCK) {
    cx_fail(cx, "if/elif needs a condition and a { then-block }"); return 0;
  }
  if (!frame_guard(cx)) return 0;

  cx->move_ok = 1;   /* consumed right here, so a block move is fine */
  IrVal cond = compile_expr(cx, args[start]);
  if (cx->failed) return 0;
  IrVal truth = emit_truthy(cx, cond);

  int w = frame_width(cx);
  IrBlock then_blk = new_i64_block(cx, w);
  IrBlock else_blk = new_i64_block(cx, w);
  IrBlock join_blk = new_i64_block(cx, w + 1); /* +1: the clause's result */

  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, then_blk, frame, w, else_blk, frame, w);

  /* then */
  enter_frame_block(cx, then_blk);
  IrVal then_res = compile_expr(cx, args[start + 1]); /* AST_BLOCK opens its own scope */
  if (cx->failed) return 0;
  IrVal targs[IRB_MAX_FRAME + 2];
  fill_frame(cx, targs); targs[w] = then_res;
  irb_br(cx->f, cx->cur, join_blk, targs, w + 1);

  /* else */
  enter_frame_block(cx, else_blk);
  IrVal else_res;
  uint32_t next = start + 2;
  if (next >= argc) {
    else_res = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  } else if (kw_is(args[next], "elif", 4)) {
    else_res = compile_if_chain(cx, args, argc, next + 1);
  } else if (kw_is(args[next], "else", 4)) {
    if (next + 1 >= argc || args[next + 1]->type != AST_BLOCK) { cx_fail(cx, "else needs a { block }"); return 0; }
    else_res = compile_expr(cx, args[next + 1]);
  } else if (args[next]->type == AST_BLOCK) {
    else_res = compile_expr(cx, args[next]);
  } else {
    cx_fail(cx, "malformed if (expected elif/else or an else block)"); return 0;
  }
  if (cx->failed) return 0;
  IrVal eargs[IRB_MAX_FRAME + 2];
  fill_frame(cx, eargs); eargs[w] = else_res;
  irb_br(cx->f, cx->cur, join_blk, eargs, w + 1);

  /* join: continue here; the result is the extra param at index w */
  enter_frame_block(cx, join_blk);
  return (IrVal)w;
}

static IrVal compile_if(Cx *cx, AstNode *node) {
  return compile_if_chain(cx, node->data.command.args, node->data.command.arg_count, 0);
}

/* Short-circuit `&&` / `||` over two operands: `a && b` → `if a { b } { false }`,
 * `a || b` → `if a { true } { b }` — b is compiled only on the branch that needs it. */
static IrVal compile_short_circuit(Cx *cx, AstNode *a, AstNode *b, int is_and) {
  if (!frame_guard(cx)) return 0;
  cx->move_ok = 1;   /* consumed right here, so a block move is fine */
  IrVal cond = compile_expr(cx, a);
  if (cx->failed) return 0;
  IrVal truth = emit_truthy(cx, cond);
  int w = frame_width(cx);
  IrBlock then_blk = new_i64_block(cx, w);
  IrBlock else_blk = new_i64_block(cx, w);
  IrBlock join_blk = new_i64_block(cx, w + 1);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, then_blk, frame, w, else_blk, frame, w);

  enter_frame_block(cx, then_blk);
  IrVal then_res = is_and ? compile_expr(cx, b) : irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
  if (cx->failed) return 0;
  IrVal targs[IRB_MAX_FRAME + 2];
  fill_frame(cx, targs); targs[w] = then_res;
  irb_br(cx->f, cx->cur, join_blk, targs, w + 1);

  enter_frame_block(cx, else_blk);
  IrVal else_res = is_and ? irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE) : compile_expr(cx, b);
  if (cx->failed) return 0;
  IrVal eargs[IRB_MAX_FRAME + 2];
  fill_frame(cx, eargs); eargs[w] = else_res;
  irb_br(cx->f, cx->cur, join_blk, eargs, w + 1);

  enter_frame_block(cx, join_blk);
  return (IrVal)w;
}

/* [while COND { BODY }] — header carries the frame and merges the preheader edge with
 * the body back-edge; the loop value is nil. */
static IrVal compile_while(Cx *cx, AstNode *node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode **args = node->data.command.args;
  if (argc != 2 || args[1]->type != AST_BLOCK) { cx_fail(cx, "while needs a condition and a { body }"); return 0; }
  if (!frame_guard(cx)) return 0;

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  IrBlock body = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);

  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  /* header: test the condition */
  enter_loop_header(cx, header);
  cx->move_ok = 1;   /* consumed right here, so a block move is fine */
  IrVal cond = compile_expr(cx, args[0]);
  if (cx->failed) return 0;
  IrVal truth = emit_truthy(cx, cond);
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, body, frame, w, exit_blk, frame, w);

  /* body: run, then loop back with the updated frame */
  enter_frame_block(cx, body);
  { int si = cx->in_loop; IrBlock sc = cx->loop_continue, sb = cx->loop_break; int sw = cx->loop_width; int sk = cx->loop_brk_ok;
    cx->in_loop = 1; cx->loop_continue = header; cx->loop_break = exit_blk; cx->loop_width = w; cx->loop_brk_ok = 0;
    (void)compile_expr(cx, args[1]); /* body value discarded */
    cx->in_loop = si; cx->loop_continue = sc; cx->loop_break = sb; cx->loop_width = sw; cx->loop_brk_ok = sk; }
  if (cx->failed) return 0;
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  /* exit: continue here */
  enter_frame_block(cx, exit_blk);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}

/* Hidden, un-nameable frame slot holding a for-loop's (loop-invariant) end bound.
 * The leading control byte can't appear in a `$ident` var-ref, so it never collides. */
#define FOR_END_SENTINEL "\x01""for-end"
#define FOR_END_SENTINEL_LEN 8
#define FOR_GEN_SENTINEL "\x01""for-gen"
#define FOR_GEN_SENTINEL_LEN 8

/* [for GEN_CALL name { body }] — drive a generator (a fiber): resume it each iteration,
 * bind `name` to the yielded value, stop when it returns (done). */
static IrVal compile_for_generator(Cx *cx, AstNode *gen_call, const char *name, uint32_t nlen, uint32_t nmark, AstNode *body) {
  scope_enter(cx);
  IrVal gen = compile_expr(cx, gen_call); /* jacl_gen_new(...) — the generator object */
  if (cx->failed) { scope_exit(cx); return 0; }
  env_define(cx, FOR_GEN_SENTINEL, FOR_GEN_SENTINEL_LEN, gen, /*is_mut=*/0, /*is_cell=*/0);
  env_define_marked(cx, name, nlen, nmark, gen, /*is_mut=*/1, /*is_cell=*/0); /* loop var, set each iter */
  if (cx->failed) { scope_exit(cx); return 0; }
  if (!frame_guard(cx)) { scope_exit(cx); return 0; }

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  IrBlock body_blk = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);

  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  /* header: v = gen_next(g); name = v; if gen_done(g) -> exit else body */
  enter_loop_header(cx, header);
  {
    Binding *bg = env_lookup(cx, FOR_GEN_SENTINEL, FOR_GEN_SENTINEL_LEN);
    IrVal na[] = {cx->sp, bg->value};
    IrVal v = emit_rt_call(cx, "jacl_gen_next", na, 2);
    env_lookup_marked(cx, name, nlen, nmark)->value = v;
    IrVal da[] = {cx->sp, bg->value};
    IrVal d = emit_rt_call(cx, "jacl_gen_done", da, 2);
    IrVal truth = emit_truthy(cx, d);
    fill_frame(cx, frame);
    irb_br_if(cx->f, cx->cur, truth, exit_blk, frame, w, body_blk, frame, w);
  }

  /* body: run with $name bound, loop back */
  enter_frame_block(cx, body_blk);
  (void)compile_expr(cx, body);
  if (cx->failed) { scope_exit(cx); return 0; }
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  enter_frame_block(cx, exit_blk);
  scope_exit(cx);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}

/* [for {INIT; COND; STEP} { body }] — C-style: INIT runs once, in the loop's own scope, then
 * `while COND { body; STEP }`, with `continue` landing on STEP. The loop is nil. */
static IrVal compile_for_cstyle(Cx *cx, AstNode *hdr, AstNode *body) {
  if (hdr->data.block.count != 3) { cx_fail(cx, "C-style for needs {init; cond; step}"); return 0; }
  AstNode **part = hdr->data.block.commands;
  scope_enter(cx);
  cx->move_ok = 1;
  (void)compile_expr(cx, part[0]);
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  IrBlock body_blk = new_i64_block(cx, w);
  IrBlock step_blk = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);

  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  enter_loop_header(cx, header);
  cx->move_ok = 1;
  IrVal cond = compile_expr(cx, part[1]);
  if (cx->failed) { scope_exit(cx); return 0; }
  IrVal truth = emit_truthy(cx, cond);
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, body_blk, frame, w, exit_blk, frame, w);

  enter_frame_block(cx, body_blk);
  { int si = cx->in_loop; IrBlock sc = cx->loop_continue, sb = cx->loop_break; int sw = cx->loop_width; int sk = cx->loop_brk_ok;
    cx->in_loop = 1; cx->loop_continue = step_blk; cx->loop_break = exit_blk; cx->loop_width = w; cx->loop_brk_ok = 0;
    (void)compile_expr(cx, body);
    cx->in_loop = si; cx->loop_continue = sc; cx->loop_break = sb; cx->loop_width = sw; cx->loop_brk_ok = sk; }
  if (cx->failed) { scope_exit(cx); return 0; }
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, step_blk, frame, w);

  enter_frame_block(cx, step_blk);
  cx->move_ok = 1;
  (void)compile_expr(cx, part[2]);
  if (cx->failed) { scope_exit(cx); return 0; }
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  enter_frame_block(cx, exit_blk);
  scope_exit(cx);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}

/* Synthesized AST nodes (heap-allocated; live for the compile) for sugar forms. */
static AstNode *synth_word(const char *v, uint32_t len) {
  AstNode *n = calloc(1, sizeof(AstNode));
  n->type = AST_LIT_STRING;
  n->data.lit_string.value = v;
  n->data.lit_string.length = len;
  return n;
}
static AstNode *synth_varref(const char *v, uint32_t len) {
  AstNode *n = calloc(1, sizeof(AstNode));
  n->type = AST_VAR_REF;
  n->data.var_ref.name = v;
  n->data.var_ref.length = len;
  return n;
}
static AstNode *synth_int(int32_t v) {
  AstNode *n = calloc(1, sizeof(AstNode));
  n->type = AST_LIT_INT;
  n->data.lit_int.value = v;
  return n;
}
static AstNode *synth_command(AstNode *head, AstNode **args, uint32_t argc) {
  AstNode *n = calloc(1, sizeof(AstNode));
  n->type = AST_COMMAND;
  n->data.command.head = head;
  n->data.command.args = args;
  n->data.command.arg_count = argc;
  n->data.command.head_id = jacl_compute_head_id_bridge(head);
  return n;
}

/* Is this node a call to a registered generator proc? */
static Proc *generator_call(Cx *cx, AstNode *n) {
  if (!n || n->type != AST_COMMAND || !n->data.command.head ||
      n->data.command.head->type != AST_LIT_STRING) return NULL;
  Proc *p = proc_lookup(cx, n->data.command.head->data.lit_string.value,
                        n->data.command.head->data.lit_string.length);
  return (p && p->is_generator) ? p : NULL;
}

/* Does this expression evaluate to a *typed* stream — i.e. one whose materialized
 * (collected/transformed/filtered/taken) form is a `[Vec T]` that prints comma-style?
 * The leaf is a generator proc annotated `[Stream T]`; the stream combinators preserve
 * the typedness of their source. Used to stamp the result vector with JACL_TAG_TVEC. */
static int expr_is_typed_stream(Cx *cx, AstNode *n) {
  if (!n || n->type != AST_COMMAND) return 0;
  uint8_t hid = n->data.command.head_id;
  AstNode **a = n->data.command.args;
  uint32_t ac = n->data.command.arg_count;
  if (hid == HEAD_COLLECT && ac == 1) return expr_is_typed_stream(cx, a[0]);
  if ((hid == HEAD_TRANSFORM || hid == HEAD_FILTER || hid == HEAD_TAKE) && ac == 2)
    return expr_is_typed_stream(cx, a[0]);
  Proc *p = generator_call(cx, n);
  return p && p->returns_stream;
}

/* Eagerly drain a source (an already-evaluated generator object or vec-like) into a
 * fresh vector, optionally applying a closure per element (transform) or using its
 * truthiness as a keep test (filter). Frame-threaded like the other loops. */
/* Emit the synchronous fire of an atom's watchers after a commit: for each (key, cb) pair
 * in the atom's watcher list, call `cb(old, new)` in registration order. A frame-threaded
 * loop (like the stream drains). Re-entrancy — a watcher that itself resets/swaps the atom —
 * works for free: that nested commit runs its own emitted firing loop during the call. On a
 * box (no watcher slot) jacl_atom_watchers yields nil and the loop exits immediately. */
/* Hidden, un-nameable frame slots for `swap`'s compare-and-swap retry loop (see HEAD_SWAP). */
#define SW_REF "\x01""sw-ref"
#define SW_CLO "\x01""sw-clo"
#define SW_CUR "\x01""sw-cur"
#define SW_NEW "\x01""sw-new"
#define WT_W   "\x01""wt-w"
#define WT_OLD "\x01""wt-old"
#define WT_NEW "\x01""wt-new"
#define WT_IDX "\x01""wt-idx"
#define WT_CAR "\x01""wt-carry"
/* Returns `carry` threaded through the loop so it stays a valid SSA value in the block the
 * caller resumes in (the exit block); callers use it as the reset/swap result. */
static IrVal emit_fire_watchers(Cx *cx, IrVal atom, IrVal oldv, IrVal newv, IrVal carry) {
  IrVal wa[] = {cx->sp, atom};
  IrVal w = emit_rt_call(cx, "jacl_atom_watchers", wa, 2);
  scope_enter(cx);
  env_define(cx, WT_W, 5, w, 0, 0);
  env_define(cx, WT_OLD, 7, oldv, 0, 0);
  env_define(cx, WT_NEW, 7, newv, 0, 0);
  env_define(cx, WT_CAR, 9, carry, 0, 0);
  env_define(cx, WT_IDX, 7, irb_const_i64(cx->f, cx->cur, jaclval_i32(0)), /*is_mut=*/1, 0);
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return carry; }
  int wd = frame_width(cx);
  IrBlock header = new_i64_block(cx, wd);
  IrBlock body = new_i64_block(cx, wd);
  IrBlock next = new_i64_block(cx, wd);
  IrBlock exit_blk = new_i64_block(cx, wd);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, wd);

  enter_frame_block(cx, header);
  {
    Binding *bw = env_lookup(cx, WT_W, 5);
    Binding *bi = env_lookup(cx, WT_IDX, 7);
    IrVal la[] = {cx->sp, bw->value};
    IrVal len = emit_rt_call(cx, "jacl_len", la, 2);       /* nil watchers -> error -> exit */
    IrVal cond = emit_binop_call(cx, "jacl_lt", bi->value, len);
    IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
    IrVal is_true = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, cond, ctrue);
    fill_frame(cx, frame);
    irb_br_if(cx->f, cx->cur, is_true, body, frame, wd, exit_blk, frame, wd);
  }
  enter_frame_block(cx, body);
  {
    Binding *bw = env_lookup(cx, WT_W, 5);
    Binding *bi = env_lookup(cx, WT_IDX, 7);
    Binding *bo = env_lookup(cx, WT_OLD, 7);
    Binding *bn = env_lookup(cx, WT_NEW, 7);
    IrVal one = irb_const_i64(cx->f, cx->cur, jaclval_i32(1));
    IrVal idx1 = emit_binop_call(cx, "jacl_add", bi->value, one);
    IrVal ga[] = {cx->sp, bw->value, idx1};
    IrVal cb = emit_rt_call(cx, "jacl_index_get", ga, 3);   /* the callback at [idx+1] */
    IrVal wa[] = {bo->value, bn->value};
    (void)emit_closure_invoke(cx, cb, wa, 2, NULL, 0);
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, next, frame, wd);
  }
  enter_frame_block(cx, next);
  {
    Binding *bi = env_lookup(cx, WT_IDX, 7);
    IrVal two = irb_const_i64(cx->f, cx->cur, jaclval_i32(2));
    bi->value = emit_binop_call(cx, "jacl_add", bi->value, two);
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, header, frame, wd);
  }
  enter_frame_block(cx, exit_blk);
  IrVal result = env_lookup(cx, WT_CAR, 9)->value;   /* carry, rebound to the exit block */
  scope_exit(cx);
  return result;
}

#define ST_SRC "\x01""st-src"
#define ST_ACC "\x01""st-acc"
#define ST_CLO "\x01""st-clo"
#define ST_IDX "\x01""st-idx"
static IrVal stream_into_vec(Cx *cx, IrVal src, int is_gen, IrVal clo, int is_filter) {
  scope_enter(cx);
  IrVal ea[] = {cx->sp};
  IrVal acc0 = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
  env_define(cx, ST_SRC, 7, src, 0, 0);
  env_define(cx, ST_ACC, 7, acc0, 1, 0);
  if (clo) env_define(cx, ST_CLO, 7, clo, 0, 0);
  if (!is_gen) {
    IrVal zero = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
    env_define(cx, ST_IDX, 7, zero, 1, 0);
  }
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  /* gen mode threads the header-produced element into the body as an extra param
   * (block-local SSA: header values are invisible in the body otherwise). */
  IrBlock body_blk = new_i64_block(cx, is_gen ? w + 1 : w);
  IrBlock push_blk = new_i64_block(cx, w + 1);   /* extra param: the value to push */
  IrBlock next_blk = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  IrVal elem = 0;
  enter_loop_header(cx, header);
  if (is_gen) {
    Binding *bs = env_lookup(cx, ST_SRC, 7);
    IrVal na[] = {cx->sp, bs->value};
    elem = emit_rt_call(cx, "jacl_gen_next", na, 2);
    IrVal da[] = {cx->sp, bs->value};
    IrVal d = emit_rt_call(cx, "jacl_gen_done", da, 2);
    IrVal truth = emit_truthy(cx, d);
    fill_frame(cx, frame);
    frame[w] = elem;
    irb_br_if(cx->f, cx->cur, truth, exit_blk, frame, w, body_blk, frame, w + 1);
  } else {
    Binding *bs = env_lookup(cx, ST_SRC, 7);
    Binding *bi = env_lookup(cx, ST_IDX, 7);
    IrVal la[] = {cx->sp, bs->value};
    IrVal len = emit_rt_call(cx, "jacl_len", la, 2);
    IrVal cond = emit_binop_call(cx, "jacl_lt", bi->value, len);
    IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
    IrVal is_true = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, cond, ctrue);
    fill_frame(cx, frame);
    irb_br_if(cx->f, cx->cur, is_true, body_blk, frame, w, exit_blk, frame, w);
  }

  /* body: fetch elem (vec mode), apply the closure, decide push vs skip */
  enter_frame_block(cx, body_blk);
  {
    if (!is_gen) {
      Binding *bs = env_lookup(cx, ST_SRC, 7);
      Binding *bi = env_lookup(cx, ST_IDX, 7);
      IrVal ga[] = {cx->sp, bs->value, bi->value};
      elem = emit_rt_call(cx, "jacl_index_get", ga, 3);
    } else {
      elem = (IrVal)w;   /* the threaded extra block param (see body_blk creation) */
    }
    IrVal keep = elem;
    if (clo) {
      IrVal cv = env_lookup(cx, ST_CLO, 7)->value;
      int pe = pin_push(cx, elem);                  /* a filter keeps the element itself */
      IrVal r = emit_closure_invoke(cx, cv, &elem, 1, NULL, 0);
      elem = pin_get(cx, pe);
      pin_drop(cx, pe);
      if (is_filter) {
        IrVal truth = emit_truthy(cx, r);
        fill_frame(cx, frame);
        frame[w] = elem;
        irb_br_if(cx->f, cx->cur, truth, push_blk, frame, w + 1, next_blk, frame, w);
        goto after_branch;
      }
      keep = r;
    }
    fill_frame(cx, frame);
    frame[w] = keep;
    irb_br(cx->f, cx->cur, push_blk, frame, w + 1);
  }
after_branch:

  /* push: acc = vec_push(acc, value-param) */
  enter_frame_block(cx, push_blk);
  {
    Binding *ba = env_lookup(cx, ST_ACC, 7);
    IrVal pushed = (IrVal)w;   /* the extra block param */
    IrVal pa[] = {cx->sp, ba->value, pushed};
    ba->value = emit_rt_call(cx, "jacl_vec_push", pa, 3);
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, next_blk, frame, w);
  }

  /* next: advance (vec mode) and loop */
  enter_frame_block(cx, next_blk);
  {
    if (!is_gen) {
      Binding *bi = env_lookup(cx, ST_IDX, 7);
      IrVal one = irb_const_i64(cx->f, cx->cur, jaclval_i32(1));
      bi->value = emit_binop_call(cx, "jacl_add", bi->value, one);
    }
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, header, frame, w);
  }

  enter_frame_block(cx, exit_blk);
  Binding *ba = env_lookup(cx, ST_ACC, 7);
  IrVal out = ba->value;
  scope_exit(cx);
  return out;
}

/* filter/transform over a MAP: iterate its entries (i-th key/value), call the 2-param
 * callback cb(k, v), and build a NEW map. filter keeps (k, v) where cb is truthy; transform
 * maps each entry to cb's returned `[vec newk newv]` pair. Mirrors the old VM, which
 * dispatches filter/transform on the source's runtime type (map -> map, vec -> vec). */
static IrVal stream_into_map(Cx *cx, IrVal src, IrVal clo, int is_filter) {
  scope_enter(cx);
  IrVal ea[] = {cx->sp};
  IrVal acc0 = emit_rt_call(cx, "jacl_map_empty", ea, 1);
  env_define(cx, ST_SRC, 7, src, 0, 0);
  env_define(cx, ST_ACC, 7, acc0, 1, 0);
  env_define(cx, ST_CLO, 7, clo, 0, 0);
  env_define(cx, ST_IDX, 7, irb_const_i64(cx->f, cx->cur, jaclval_i32(0)), 1, 0);
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  IrBlock body_blk = new_i64_block(cx, w);
  IrBlock next_blk = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  /* header: i < len(src) (entry count) */
  enter_loop_header(cx, header);
  {
    Binding *bs = env_lookup(cx, ST_SRC, 7);
    Binding *bi = env_lookup(cx, ST_IDX, 7);
    IrVal la[] = {cx->sp, bs->value};
    IrVal len = emit_rt_call(cx, "jacl_len", la, 2);
    IrVal cond = emit_binop_call(cx, "jacl_lt", bi->value, len);
    IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
    IrVal is_true = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, cond, ctrue);
    fill_frame(cx, frame);
    irb_br_if(cx->f, cx->cur, is_true, body_blk, frame, w, exit_blk, frame, w);
  }

  /* body: k/v = i-th entry; r = cb(sp, cb, k, v) */
  enter_frame_block(cx, body_blk);
  {
    Binding *bs = env_lookup(cx, ST_SRC, 7);
    Binding *bi = env_lookup(cx, ST_IDX, 7);
    Binding *bc = env_lookup(cx, ST_CLO, 7);
    IrVal ka[] = {cx->sp, bs->value, bi->value};
    IrVal key = emit_rt_call(cx, "jacl_iter_key_at", ka, 3);
    IrVal va[] = {cx->sp, bs->value, bi->value};
    IrVal val = emit_rt_call(cx, "jacl_iter_val_at", va, 3);
    IrVal kv[] = {key, val};
    IrVal r = emit_closure_invoke(cx, bc->value, kv, 2, NULL, 0);
    if (is_filter) {
      /* keep the ORIGINAL (k, v) when cb is truthy. Recompute k/v in the keep block from
       * the frame-carried src + i (block-local SSA — body's key/val aren't visible there). */
      IrVal truth = emit_truthy(cx, r);
      IrBlock keep_blk = new_i64_block(cx, w);
      fill_frame(cx, frame);
      irb_br_if(cx->f, cx->cur, truth, keep_blk, frame, w, next_blk, frame, w);
      enter_frame_block(cx, keep_blk);
      Binding *ks = env_lookup(cx, ST_SRC, 7);
      Binding *ki = env_lookup(cx, ST_IDX, 7);
      Binding *ba = env_lookup(cx, ST_ACC, 7);
      IrVal ka2[] = {cx->sp, ks->value, ki->value};
      IrVal k2 = emit_rt_call(cx, "jacl_iter_key_at", ka2, 3);
      IrVal va2[] = {cx->sp, ks->value, ki->value};
      IrVal v2 = emit_rt_call(cx, "jacl_iter_val_at", va2, 3);
      IrVal sa[] = {cx->sp, ba->value, k2, v2};
      ba->value = emit_rt_call(cx, "jacl_map_set", sa, 4);
      fill_frame(cx, frame);
      irb_br(cx->f, cx->cur, next_blk, frame, w);
    } else {
      /* transform: cb returned [vec newk newv]; put (newk, newv) into the result map. */
      Binding *ba = env_lookup(cx, ST_ACC, 7);
      IrVal g0[] = {cx->sp, r, irb_const_i64(cx->f, cx->cur, jaclval_i32(0))};
      IrVal nk = emit_rt_call(cx, "jacl_vec_get_at", g0, 3);
      IrVal g1[] = {cx->sp, r, irb_const_i64(cx->f, cx->cur, jaclval_i32(1))};
      IrVal nv = emit_rt_call(cx, "jacl_vec_get_at", g1, 3);
      IrVal sa[] = {cx->sp, ba->value, nk, nv};
      ba->value = emit_rt_call(cx, "jacl_map_set", sa, 4);
      fill_frame(cx, frame);
      irb_br(cx->f, cx->cur, next_blk, frame, w);
    }
  }

  /* next: i = i + 1 */
  enter_frame_block(cx, next_blk);
  {
    Binding *bi = env_lookup(cx, ST_IDX, 7);
    IrVal one = irb_const_i64(cx->f, cx->cur, jaclval_i32(1));
    bi->value = emit_binop_call(cx, "jacl_add", bi->value, one);
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, header, frame, w);
  }

  enter_frame_block(cx, exit_blk);
  IrVal out = env_lookup(cx, ST_ACC, 7)->value;
  scope_exit(cx);
  return out;
}

/* filter/transform: dispatch on the source's runtime type — a map builds a map (2-param
 * callback over key/value), anything else builds a vec via stream_into_vec. src and clo are
 * carried as frame locals so both branches can read them across the block split. */
static IrVal compile_filter_transform(Cx *cx, IrVal src, IrVal clo, int is_filter) {
  scope_enter(cx);
  env_define(cx, "\x01""ft-src", 7, src, 0, 0);
  env_define(cx, "\x01""ft-clo", 7, clo, 0, 0);
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }
  int w = frame_width(cx);
  IrVal ma[] = {cx->sp, src};
  IrVal is_map = emit_rt_call(cx, "jacl_is_map_v", ma, 2);
  IrVal truth = emit_truthy(cx, is_map);
  IrBlock map_blk = new_i64_block(cx, w);
  IrBlock vec_blk = new_i64_block(cx, w);
  IrBlock merge = new_i64_block(cx, w + 1);   /* extra param: the result collection */
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, map_blk, frame, w, vec_blk, frame, w);

  enter_frame_block(cx, map_blk);
  {
    IrVal s = env_lookup(cx, "\x01""ft-src", 7)->value;
    IrVal c = env_lookup(cx, "\x01""ft-clo", 7)->value;
    IrVal rm = stream_into_map(cx, s, c, is_filter);
    fill_frame(cx, frame); frame[w] = rm;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, vec_blk);
  {
    IrVal s = env_lookup(cx, "\x01""ft-src", 7)->value;
    IrVal c = env_lookup(cx, "\x01""ft-clo", 7)->value;
    IrVal rv = stream_into_vec(cx, s, /*is_gen=*/0, c, is_filter);
    fill_frame(cx, frame); frame[w] = rv;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, merge);
  scope_exit(cx);
  return (IrVal)w;   /* the merge block's extra param = the result */
}

/* Leave the current computation with `errv` when `truth` is set — to the enclosing
 * `[try …]` handler if there is one, else returning it from the function. Emission
 * continues in the not-taken block. This is the statement-position error auto-return's
 * machinery, shared so a typed i64 overflow can use it: a raw 64-bit word has no spare bits
 * to carry an error flag, so its overflow has to be a branch rather than a value (#106). */
static void emit_error_branch_if(Cx *cx, IrVal truth, IrVal errv) {
  if (cx->failed || !frame_guard(cx)) return;
  int w = frame_width(cx);
  IrBlock cont = new_i64_block(cx, w);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  if (cx->in_try) {
    /* inside [try …]: route the error (appended after the try-entry frame prefix)
     * to the handler block instead of returning from the function. */
    IrVal hf[IRB_MAX_FRAME + 2];
    for (int i = 0; i < cx->try_width; i++) hf[i] = frame[i];
    hf[cx->try_width] = errv;
    irb_br_if(cx->f, cx->cur, truth, cx->try_target, hf, cx->try_width + 1, cont, frame, w);
  } else {
    IrBlock err_blk = new_i64_block(cx, 2);
    IrVal ef[2] = {cx->sp, errv};
    irb_br_if(cx->f, cx->cur, truth, err_blk, ef, 2, cont, frame, w);
    cx->cur = err_blk;
    if (cx->in_repl_proc) emit_void_call_sp(cx, (IrVal)0, "jacl_repl_call_leave");
    /* err_blk's param 0 is sp (for shadow-root unlink on return) and param 1 (v1) is the error
     * value. A raw entry returns it as the pair's error word, with a 0 value word. */
    if (cx->ret_raw == REP_TAGGED) {
      IrVal rv[1] = {(IrVal)1};
      irb_return(cx->f, err_blk, rv, 1);
    } else {
      IrVal rv[2] = {irb_const_i64(cx->f, err_blk, 0), (IrVal)1};
      irb_return(cx->f, err_blk, rv, 2);
    }
  }
  enter_frame_block(cx, cont);
}

/* Statement-position error auto-return (old-VM semantics): if a non-tail statement
 * evaluates to an error-flagged value, return it from the enclosing function now. */
static void emit_stmt_error_check(Cx *cx, IrVal v) {
  if (cx->failed) return;
  emit_error_branch_if(cx, emit_is_error_bit(cx, v), v);
}

/* A binding statement (def/mut/set) CAPTURES its value: an error bound to a name does not
 * auto-return; it propagates only when the name is later USED unhandled (matching the old VM,
 * where a def leaves no error on the stack for CHECK_ERROR). So `def r [await $f]` /
 * `def e [error …]` can be inspected with error?/error-val. */
static int stmt_is_binding(AstNode *stmt) {
  if (stmt->type != AST_COMMAND) return 0;
  uint8_t hid = stmt->data.command.head_id;
  return hid == HEAD_DEF || hid == HEAD_MUT || hid == HEAD_SET;
}

/* Zero-filled fixed-size buffer (dynamic Buf: an arr with n i32-0 elements). */
#define CG_MAX_BUF_DIMS 6   /* mirrors flatbuf.c FB_MAX_DIMS (jacl_fbuf_new_nd's arity) */
static IrVal emit_type_default(Cx *cx, AstNode *tnode, int depth); /* fwd */
static int buf_scalar_code(AstNode *inner);   /* fwd */
static int buf_flat_dims(AstNode *ann, int32_t *dims, int *ndims);         /* fwd */
static IrVal emit_fbuf_ctor(Cx *cx, int code, const int32_t *dims, int ndims); /* fwd */
static int32_t buf_ann_size(AstNode *ann);    /* fwd */
static AstNode *ann_elem_node(AstNode *ann);  /* fwd */
static IrVal emit_buf_new(Cx *cx, AstNode *ann) {
  /* A scalar-leaf buffer (any nesting depth) is a flat, zeroed, C-ABI blob (same as
   * emit_type_default) — so `def [Buf N …] b` with no initializer decays to a real address
   * like the literal form, and a nested one lays out row-major/contiguous. */
  int32_t dims[CG_MAX_BUF_DIMS]; int ndims;
  int code = buf_flat_dims(ann, dims, &ndims);
  if (code >= 0) return emit_fbuf_ctor(cx, code, dims, ndims);
  /* Non-scalar leaf (dyn/str/struct/…): the JaclVal-array model, one zero element per slot. */
  int32_t n = buf_ann_size(ann);
  AstNode *elem_node = ann_elem_node(ann);
  IrVal ea[] = {cx->sp};
  IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);
  for (int32_t k = 0; k < n; k++) {
    /* Each slot takes its element type's zero: a struct-element buf zero-inits a fresh
     * struct per slot, a nested [Buf M U] element a fresh zero inner buffer, numeric
     * elements a plain 0. */
    IrVal zero = emit_type_default(cx, elem_node, 0);
    IrVal pa[] = {cx->sp, av, zero};
    (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
  }
  return av;
}
/* The struct a value is known to hold, for `def {..}` (#280): the typer's verdict, or — for a
 * struct an earlier REPL line declared, which this line's typer never saw — a constructor of it.
 * NULL when neither can tell. */
static SDef *value_sdef(Cx *cx, AstNode *v) {
  if (v->inferred_type == TYPE_STRUCT && v->inferred_struct_idx != UINT32_MAX)
    for (int i = 0; i < cx->nsdefs; i++)
      if (cx->sdefs[i].tidx == v->inferred_struct_idx) return &cx->sdefs[i];
  if (v->type == AST_COMMAND && v->data.command.head && v->data.command.head->type == AST_LIT_STRING)
    return sdef_lookup(cx, v->data.command.head->data.lit_string.value,
                       v->data.command.head->data.lit_string.length);
  return NULL;
}

/* Record a typed collection annotation on the just-defined binding. */
static void bind_annotate(Cx *cx, const char *name, uint32_t len,
                          const char *et, uint32_t etl, int32_t bufn) {
  Binding *b = env_lookup(cx, name, len);
  if (!b) return;
  b->elem_type = et; b->elem_type_len = etl; b->buf_size = bufn;
}
/* The element-type token of an `[Arr T]` / `[Buf N T]` / `[Vec T]` annotation. */
static AstNode *ann_elem_type(AstNode *ann) {
  if (!ann || ann->type != AST_COMMAND || !ann->data.command.head ||
      ann->data.command.head->type != AST_LIT_STRING) return NULL;
  uint32_t hl = ann->data.command.head->data.lit_string.length;
  const char *hn = ann->data.command.head->data.lit_string.value;
  uint32_t ti = 0;
  if ((hl == 3 && (!memcmp(hn, "Arr", 3) || !memcmp(hn, "Vec", 3)))) ti = 0;
  else if (hl == 3 && !memcmp(hn, "Buf", 3)) ti = 1;      /* [Buf N T] */
  else return NULL;
  if (ann->data.command.arg_count <= ti) return NULL;
  AstNode *t = ann->data.command.args[ti];
  return (t->type == AST_LIT_STRING) ? t : NULL;
}
/* Statically check a literal element against a declared numeric/str element type.
 * Only literals are checked (everything else is dynamic). Fails compilation with
 * old-VM-shaped messages on a provable mismatch. */
static int check_elem_literal(Cx *cx, AstNode *e, const char *et, uint32_t etl) {
  int decl_str = (etl == 3 && memcmp(et, "str", 3) == 0);
  /* Only enforce for types we understand statically: numerics + str. `dyn` (and any
   * compound/unknown type) accepts everything. */
  if (!decl_str && !cg_is_type_kw(et, etl)) return 1;
  if (etl == 3 && memcmp(et, "dyn", 3) == 0) return 1;
  if (e->type == AST_LIT_INT && decl_str) {
    char msg[128];
    snprintf(msg, sizeof msg, "element type i32 does not match the declared %.*s element",
             (int)etl, et);
    cx_fail(cx, msg);
    return 0;
  }
  if (e->type == AST_LIT_STRING && !decl_str) {
    char msg[160];
    snprintf(msg, sizeof msg, "\"%.*s\" is not a %.*s value",
             (int)e->data.lit_string.length, e->data.lit_string.value, (int)etl, et);
    cx_fail(cx, msg);
    return 0;
  }
  return 1;
}

/* Is this annotation command a `[Buf N T]`? Returns N (or -1). */
static int32_t buf_ann_size(AstNode *ann) {
  if (!ann || ann->type != AST_COMMAND || !ann->data.command.head ||
      ann->data.command.head->type != AST_LIT_STRING) return -1;
  if (ann->data.command.head->data.lit_string.length != 3 ||
      memcmp(ann->data.command.head->data.lit_string.value, "Buf", 3) != 0) return -1;
  if (ann->data.command.arg_count < 1 || ann->data.command.args[0]->type != AST_LIT_INT) return -1;
  if (!lit_fits_i32(ann->data.command.args[0])) return -1;   /* no buffer is that long */
  return (int32_t)ann->data.command.args[0]->data.lit_int.value;
}

/* The flat-buffer element code for a scalar element type keyword (i8=0 … f64=9), or -1 for
 * a non-scalar element (dyn/str/struct/nested buffer) — those stay on the JaclVal-array
 * model. Drives whether a `[Buf N T]` is lowered to a flat, C-ABI blob. */
static int buf_scalar_code(AstNode *inner) {
  if (!inner || inner->type != AST_LIT_STRING) return -1;
  const char *s = inner->data.lit_string.value; uint32_t n = inner->data.lit_string.length;
  static const struct { const char *k; uint32_t n; int code; } T[] = {
    {"i8", 2, 0}, {"u8", 2, 1}, {"i16", 3, 2}, {"u16", 3, 3}, {"i32", 3, 4},
    {"u32", 3, 5}, {"i64", 3, 6}, {"u64", 3, 7}, {"f32", 3, 8}, {"f64", 3, 9}};
  for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++)
    if (T[i].n == n && memcmp(T[i].k, s, n) == 0) return T[i].code;
  return -1;
}

/* Walk a (possibly nested) `[Buf N1 [Buf N2 … T]]` annotation, collecting each dimension
 * size into dims[] until a scalar leaf. Returns the leaf scalar code (0..9) and sets *ndims;
 * returns -1 if the leaf is non-scalar (dyn/str/struct) or the nesting exceeds CG_MAX_BUF_DIMS
 * — those stay on the JaclVal-array model. */
static int buf_flat_dims(AstNode *ann, int32_t *dims, int *ndims) {
  *ndims = 0;
  AstNode *cur = ann;
  while (cur) {
    int32_t n = buf_ann_size(cur);
    if (n < 0) return -1;                       /* not a [Buf N …] */
    if (*ndims >= CG_MAX_BUF_DIMS) return -1;    /* too deep for the flat model */
    dims[(*ndims)++] = n;
    AstNode *inner = ann_elem_node(cur);
    int code = buf_scalar_code(inner);
    if (code >= 0) return code;                 /* scalar leaf reached */
    if (buf_ann_size(inner) >= 0) { cur = inner; continue; }  /* another [Buf M …] level */
    return -1;                                  /* non-scalar, non-buf leaf -> array model */
  }
  return -1;
}
/* Emit the constructor for a flat scalar-leaf buffer of shape dims[0..ndims). A 1-D buffer
 * uses jacl_fbuf_new(count, code); a nested one uses jacl_fbuf_new_nd(code, ndims, d0…d5). */
static IrVal emit_fbuf_ctor(Cx *cx, int code, const int32_t *dims, int ndims) {
  if (ndims <= 1) {
    IrVal a[] = {cx->sp, irb_const_i64(cx->f, cx->cur, jaclval_i32(dims[0])),
                 irb_const_i64(cx->f, cx->cur, jaclval_i32(code))};
    return emit_rt_call(cx, "jacl_fbuf_new", a, 3);
  }
  IrVal a[3 + CG_MAX_BUF_DIMS];
  a[0] = cx->sp;
  a[1] = irb_const_i64(cx->f, cx->cur, jaclval_i32(code));
  a[2] = irb_const_i64(cx->f, cx->cur, jaclval_i32(ndims));
  for (int k = 0; k < CG_MAX_BUF_DIMS; k++)
    a[3 + k] = irb_const_i64(cx->f, cx->cur, jaclval_i32(k < ndims ? dims[k] : 0));
  return emit_rt_call(cx, "jacl_fbuf_new_nd", a, 3 + CG_MAX_BUF_DIMS);
}
/* Fill a flat scalar-leaf buffer from a (possibly nested) literal `[[Buf Nk …] a0 a1 …]`.
 * `buf_view` is the IR value of the buffer (or, in recursion, a sub-view) to fill; trailing
 * or missing elements stay zero. At the scalar-leaf level each element is written with
 * jacl_fbuf_set; at an inner level it descends into sub-view k (jacl_fbuf_get, which aliases
 * the shared blob) and recurses on the child literal. Returns 0 (cx->failed) on error. */
static int emit_nd_literal_fill(Cx *cx, IrVal buf_view, AstNode *lit, int ndims_remaining) {
  AstNode *h = lit->data.command.head;
  AstNode *btt = ann_elem_type(h);            /* leaf scalar name (checks); NULL at inner levels */
  int32_t nk = buf_ann_size(h);
  uint32_t given = lit->data.command.arg_count;
  for (uint32_t k = 0; k < given && (int32_t)k < nk; k++) {
    AstNode *a = lit->data.command.args[k];
    IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)k));
    if (ndims_remaining <= 1) {               /* scalar leaf: write the element in place */
      if (btt && !check_elem_literal(cx, a, btt->data.lit_string.value, btt->data.lit_string.length))
        return 0;
      int pin = pin_push(cx, buf_view);
      IrVal e = compile_expr(cx, a);
      buf_view = pin_get(cx, pin);
      pin_drop(cx, pin);
      if (cx->failed) return 0;
      IrVal sa[] = {cx->sp, buf_view, idx, e};
      (void)emit_rt_call(cx, "jacl_fbuf_set", sa, 4);
    } else {                                  /* inner level: descend into the sub-view and recurse */
      if (a->type != AST_COMMAND) { cx_fail(cx, "nested buffer literal expected an inner [Buf …] literal"); return 0; }
      IrVal ga[] = {cx->sp, buf_view, idx};
      IrVal sub = emit_rt_call(cx, "jacl_fbuf_get", ga, 3);
      if (!emit_nd_literal_fill(cx, sub, a, ndims_remaining - 1)) return 0;
    }
  }
  return 1;
}

/* Flag which params are declared `[Buf N T]` — those are passed by value (the callee
 * works on a copy). Walks the param tokens the same way extract_param_names_v counts them,
 * so is_buf[k] lines up with param k. */
static void scan_buf_params(AstNode *plist, int *is_buf, int cap) {
  for (int j = 0; j < cap; j++) is_buf[j] = 0;
  if (!plist || plist->type != AST_COMMAND) return;
  AstNode *toks[CG_MAX_PARAMS * 2]; int nt = 0;
  AstNode *h = plist->data.command.head;
  if (h) toks[nt++] = h;
  for (uint32_t i = 0; i < plist->data.command.arg_count && nt < CG_MAX_PARAMS * 2; i++)
    toks[nt++] = plist->data.command.args[i];
  int np = 0, i = 0;
  while (i < nt && np < cap) {
    if (toks[i]->type == AST_LIT_STRING && toks[i]->data.lit_string.length == 2 &&
        memcmp(toks[i]->data.lit_string.value, "..", 2) == 0) { i += 1; if (i >= nt) break; }
    int buf = 0;
    if (toks[i]->type == AST_COMMAND && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) {
      if (buf_ann_size(toks[i]) >= 0) buf = 1;   /* `[Buf N T] name` */
      i += 1;                                     /* skip the compound type; toks[i] is the name */
    }
    if (i >= nt || toks[i]->type != AST_LIT_STRING) return;
    const char *s = toks[i]->data.lit_string.value; uint32_t n = toks[i]->data.lit_string.length;
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 2;
    else i += 1;
    is_buf[np++] = buf;
  }
}

/* Declared fixed `[Buf N T]` length of each param (or -1 if the param isn't a fixed buffer),
 * so a call site can reject a size-mismatched by-value buffer argument. Mirrors
 * scan_buf_params' token walk, capturing N instead of a flag. */
static void scan_buf_param_sizes(AstNode *plist, int32_t *sizes, int cap) {
  for (int j = 0; j < cap; j++) sizes[j] = -1;
  if (!plist || plist->type != AST_COMMAND) return;
  AstNode *toks[CG_MAX_PARAMS * 2]; int nt = 0;
  AstNode *h = plist->data.command.head;
  if (h) toks[nt++] = h;
  for (uint32_t i = 0; i < plist->data.command.arg_count && nt < CG_MAX_PARAMS * 2; i++)
    toks[nt++] = plist->data.command.args[i];
  int np = 0, i = 0;
  while (i < nt && np < cap) {
    if (toks[i]->type == AST_LIT_STRING && toks[i]->data.lit_string.length == 2 &&
        memcmp(toks[i]->data.lit_string.value, "..", 2) == 0) { i += 1; if (i >= nt) break; }
    int32_t bs = -1;
    if (toks[i]->type == AST_COMMAND && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) {
      bs = buf_ann_size(toks[i]);   /* `[Buf N T] name` -> N (or -1 for a non-Buf compound) */
      i += 1;
    }
    if (i >= nt || toks[i]->type != AST_LIT_STRING) return;
    const char *s = toks[i]->data.lit_string.value; uint32_t n = toks[i]->data.lit_string.length;
    if (cg_is_type_prefix(s, n) && i + 1 < nt && toks[i + 1]->type == AST_LIT_STRING) i += 2;
    else i += 1;
    sizes[np++] = bs;
  }
}
/* The statically-known `[Buf N T]` outer length of an argument expression, or -1 if unknown
 * (a runtime-computed buffer isn't checked). Covers a bound buffer var and a buffer literal. */
static int32_t arg_static_buf_size(Cx *cx, AstNode *arg) {
  if (!arg) return -1;
  if (arg->type == AST_VAR_REF) {
    Binding *b = env_lookup_marked(cx, arg->data.var_ref.name, arg->data.var_ref.length, arg->scope_mark);
    return b ? b->buf_size : -1;
  }
  if (arg->type == AST_COMMAND && arg->data.command.head &&
      arg->data.command.head->type == AST_COMMAND)
    return buf_ann_size(arg->data.command.head);   /* `[[Buf N T] …]` literal */
  return -1;
}
/* Reject a size-mismatched by-value `[Buf N T]` argument at a user-proc call (a [Buf 4]
 * where [Buf 16] is declared). The reference VM catches this as a slot-level arity mismatch
 * and surfaces its arity message, which renders the user-visible param count on both sides
 * ("expected N arguments but got N") — we match that observable text. Only fires when both
 * the param's and the argument's buffer sizes are statically known. Returns 0 on a mismatch
 * (compilation failed); 1 otherwise. */
static int check_buf_arg_sizes(Cx *cx, Proc *p, AstNode *node) {
  if (p->is_generator || p->variadic) return 1;
  uint32_t argc = node->data.command.arg_count;
  int32_t psz[CG_MAX_PARAMS];
  scan_buf_param_sizes(p->def->data.command.args[1], psz, p->arity);
  for (uint32_t i = 0; i < argc && (int)i < p->arity; i++) {
    if (psz[i] < 0) continue;
    int32_t asz = arg_static_buf_size(cx, node->data.command.args[i]);
    if (asz >= 0 && asz != psz[i]) {
      char msg[160];
      snprintf(msg, sizeof msg, "expected %d arguments but got %u", p->arity, argc);
      cx_fail(cx, msg);
      return 0;
    }
  }
  return 1;
}

/* Is `h` a type-constructor head — `[Arr T]` / `[Vec T]` / `[Map K V]` / `[Buf N T]`?
 * These share the AST_COMMAND-head shape with a closure-valued expression head
 * (e.g. `[vec-get $fns i]`), so the direct-call path must skip them and let the typed
 * collection-constructor path handle them. */
static int is_type_ctor_head(AstNode *h) {
  if (!h || h->type != AST_COMMAND) return 0;
  AstNode *ih = h->data.command.head;
  if (ih && ih->type == AST_LIT_STRING && ih->data.lit_string.length == 3) {
    const char *s = ih->data.lit_string.value;
    if (!memcmp(s, "Arr", 3) || !memcmp(s, "Vec", 3) || !memcmp(s, "Map", 3)) return 1;
  }
  return buf_ann_size(h) >= 0;   /* [Buf N T] */
}

/* The element type NODE of an `[Arr T]`/`[Vec T]`/`[Buf N T]` annotation — unlike
 * ann_elem_type, this returns compound element types (e.g. a nested `[Buf M U]`) too. */
static AstNode *ann_elem_node(AstNode *ann) {
  if (!ann || ann->type != AST_COMMAND || !ann->data.command.head ||
      ann->data.command.head->type != AST_LIT_STRING) return NULL;
  uint32_t hl = ann->data.command.head->data.lit_string.length;
  const char *hn = ann->data.command.head->data.lit_string.value;
  uint32_t ti;
  if (hl == 3 && (memcmp(hn, "Arr", 3) == 0 || memcmp(hn, "Vec", 3) == 0)) ti = 0;
  else if (hl == 3 && memcmp(hn, "Buf", 3) == 0) ti = 1;   /* [Buf N T] */
  else return NULL;
  return ann->data.command.arg_count > ti ? ann->data.command.args[ti] : NULL;
}

/* The zero value for a declared type NODE: a scalar/str/struct name via the field-
 * default path, and a nested `[Buf M U]` as a fresh zero inner buffer (recursively). */
static IrVal emit_type_default(Cx *cx, AstNode *tnode, int depth) {
  if (!tnode || depth > 8) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  if (tnode->type == AST_LIT_STRING)
    return emit_field_default(cx, tnode->data.lit_string.value,
                              tnode->data.lit_string.length, depth);
  if (tnode->type == AST_COMMAND) {
    int32_t m = buf_ann_size(tnode);
    if (m >= 0) {
      int32_t dims[CG_MAX_BUF_DIMS]; int ndims;
      int code = buf_flat_dims(tnode, dims, &ndims);
      if (code >= 0)   /* scalar-leaf buffer (any depth) -> a flat, zeroed, C-ABI blob */
        return emit_fbuf_ctor(cx, code, dims, ndims);
      AstNode *inner = ann_elem_node(tnode);
      IrVal ea[] = {cx->sp};
      IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);   /* nested / heap-element: array model */
      for (int32_t k = 0; k < m; k++) {
        IrVal e = emit_type_default(cx, inner, depth + 1);
        IrVal pa[] = {cx->sp, av, e};
        (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
      }
      return av;
    }
  }
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}

#define FOR_IDX_SENTINEL "\x01""for-idx"
#define FOR_IDX_SENTINEL_LEN 8
#define FOR_COLL_SENTINEL "\x01""for-coll"
#define FOR_COLL_SENTINEL_LEN 9
#define BRK_SENTINEL "\x01""brk"
#define BRK_SENTINEL_LEN 4

/* `for COLL name { body }` (bind each element) / `for COLL $cb` (call a closure per
 * element): an index loop over a VECTOR — i in 0..len, elem = coll[i]. The header
 * exits when `i < len` is false OR errors (a non-vector's jacl_len yields error, so
 * iteration over an unsupported collection terminates instead of spinning). */
static IrVal compile_for_each(Cx *cx, AstNode *coll_node, const char *name, uint32_t nlen,
                              uint32_t nmark, AstNode *body, AstNode *cb_node,
                              const char *key_name, uint32_t klen, uint32_t kmark) {
  scope_enter(cx);
  /* A generator source (`for [gen] $cb`, `for [gen] k v {body}`) has no jacl_len — drain
   * it into a vector first so the index-based iteration below sees the elements. The
   * canonical single-name generator forms are handled earlier by compile_for_generator;
   * this covers the callback and two-name shapes. */
  IrVal coll;
  if (generator_call(cx, coll_node)) {
    IrVal g = compile_expr(cx, coll_node);
    if (cx->failed) { scope_exit(cx); return 0; }
    coll = stream_into_vec(cx, g, /*is_gen=*/1, /*clo=*/0, /*is_filter=*/0);
  } else {
    coll = compile_expr(cx, coll_node);
  }
  if (cx->failed) { scope_exit(cx); return 0; }
  IrVal cb = 0;
  if (cb_node) {
    int pin = pin_push(cx, coll);
    cb = compile_expr(cx, cb_node);
    coll = pin_get(cx, pin);
    pin_drop(cx, pin);
    if (cx->failed) { scope_exit(cx); return 0; }
  }
  IrVal la[] = {cx->sp, coll};
  IrVal len = emit_rt_call(cx, "jacl_len", la, 2);
  IrVal zero = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
  env_define(cx, FOR_IDX_SENTINEL, FOR_IDX_SENTINEL_LEN, zero, /*is_mut=*/1, /*is_cell=*/0);
  env_define(cx, FOR_END_SENTINEL, FOR_END_SENTINEL_LEN, len, 0, 0);
  env_define(cx, FOR_COLL_SENTINEL, FOR_COLL_SENTINEL_LEN, coll, 0, 0);
  if (cb_node) env_define(cx, "\x01""for-cb", 7, cb, 0, 0);
  /* Two-name form `for COLL k v { body }` binds the key alongside the value. */
  if (key_name) env_define_marked(cx, key_name, klen, kmark, zero, /*is_mut=*/1, /*is_cell=*/0);
  /* A loop variable captured by a closure in the body (e.g. `for … i { spawn { … $i … } }`)
   * is boxed in a heap cell so the closure sees each iteration's value; each step writes the
   * cell rather than rebinding the SSA slot. */
  if (name && is_captured_name(cx, name, nlen)) {
    IrVal zc[] = {cx->sp, zero};
    IrVal cell = emit_rt_call(cx, "jacl_cell_new", zc, 2);
    env_define_marked(cx, name, nlen, nmark, cell, /*is_mut=*/1, /*is_cell=*/1);
  } else if (name) {
    env_define_marked(cx, name, nlen, nmark, zero, /*is_mut=*/1, /*is_cell=*/0);
  }
  /* `break V` result slot: a hidden mutable local (nil by default) that a `break`
   * inside the body writes; the loop evaluates to it. Threaded like any frame local. */
  env_define(cx, BRK_SENTINEL, BRK_SENTINEL_LEN, irb_const_i64(cx->f, cx->cur, JACLVAL_NIL),
             /*is_mut=*/1, /*is_cell=*/0);
  if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }

  int w = frame_width(cx);
  IrBlock header = new_i64_block(cx, w);
  IrBlock body_blk = new_i64_block(cx, w);
  IrBlock step_blk = new_i64_block(cx, w);
  IrBlock exit_blk = new_i64_block(cx, w);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br(cx->f, cx->cur, header, frame, w);

  /* header: continue iff (i < len) is exactly true (an error compare exits) */
  enter_loop_header(cx, header);
  {
    Binding *bi = env_lookup(cx, FOR_IDX_SENTINEL, FOR_IDX_SENTINEL_LEN);
    Binding *be = env_lookup(cx, FOR_END_SENTINEL, FOR_END_SENTINEL_LEN);
    IrVal cond = emit_binop_call(cx, "jacl_lt", bi->value, be->value);
    IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
    IrVal is_true = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, cond, ctrue);
    fill_frame(cx, frame);
    irb_br_if(cx->f, cx->cur, is_true, body_blk, frame, w, exit_blk, frame, w);
  }

  /* body: elem = coll[i]; run body / call cb; i = i + 1 */
  enter_frame_block(cx, body_blk);
  {
    Binding *bi = env_lookup(cx, FOR_IDX_SENTINEL, FOR_IDX_SENTINEL_LEN);
    Binding *bc = env_lookup(cx, FOR_COLL_SENTINEL, FOR_COLL_SENTINEL_LEN);
    /* iter-val-at handles vec/arr (index -> element) and map (i-th value) uniformly. */
    IrVal ga[] = {cx->sp, bc->value, bi->value};
    IrVal elem = emit_rt_call(cx, "jacl_iter_val_at", ga, 3);
    int si = cx->in_loop; IrBlock sc = cx->loop_continue, sb2 = cx->loop_break; int sw = cx->loop_width; int sk = cx->loop_brk_ok;
    cx->in_loop = 1; cx->loop_continue = step_blk; cx->loop_break = exit_blk; cx->loop_width = w; cx->loop_brk_ok = 1;
    if (name) {
      if (key_name) {   /* two-name: bind the key to the i-th key (map key / vec index) */
        IrVal ka[] = {cx->sp, bc->value, bi->value};
        env_lookup_marked(cx, key_name, klen, kmark)->value = emit_rt_call(cx, "jacl_iter_key_at", ka, 3);
      }
      Binding *bn = env_lookup_marked(cx, name, nlen, nmark);
      if (bn->is_cell) { IrVal a[] = {cx->sp, bn->value, elem}; (void)emit_rt_call(cx, "jacl_cell_set", a, 3); }
      else bn->value = elem;
      (void)compile_expr(cx, body);
    } else {
      Binding *bcb = env_lookup(cx, "\x01""for-cb", 7);
      /* A 2-param callback `cb {k, v}` gets (key, value) — over a map the key/value pair,
       * over a vec/arr the index/element; a 1-param callback gets just the value. Read the
       * arity from the callback proc when it is a named proc value; default to 1. */
      int cbarity = 1;
      if (cb_node->type == AST_VAR_REF) {
        Proc *cp = proc_lookup(cx, cb_node->data.var_ref.name, cb_node->data.var_ref.length);
        if (cp && !cp->variadic && cp->arity >= 1 && cp->arity <= 2) cbarity = cp->arity;
      }
      if (cbarity == 2) {
        IrVal ka[] = {cx->sp, bc->value, bi->value};
        IrVal key = emit_rt_call(cx, "jacl_iter_key_at", ka, 3);
        IrVal kv[] = {key, elem};
        (void)emit_closure_invoke(cx, bcb->value, kv, 2, NULL, 0);
      } else {
        (void)emit_closure_invoke(cx, bcb->value, &elem, 1, NULL, 0);
      }
    }
    cx->in_loop = si; cx->loop_continue = sc; cx->loop_break = sb2; cx->loop_width = sw; cx->loop_brk_ok = sk;
    if (cx->failed) { scope_exit(cx); return 0; }
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, step_blk, frame, w);
  }

  /* step: i = i + 1, back to the header */
  enter_frame_block(cx, step_blk);
  {
    Binding *bi = env_lookup(cx, FOR_IDX_SENTINEL, FOR_IDX_SENTINEL_LEN);
    IrVal one = irb_const_i64(cx->f, cx->cur, jaclval_i32(1));
    bi->value = emit_binop_call(cx, "jacl_add", bi->value, one);
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, header, frame, w);
  }

  enter_frame_block(cx, exit_blk);
  IrVal brkv = env_lookup(cx, BRK_SENTINEL, BRK_SENTINEL_LEN)->value;   /* break V result */
  scope_exit(cx);
  return brkv;
}

/* [try { body } e { handler }] — the body's value (or any statement-position
 * error inside it) routes to the handler with `e` bound to the raw error value;
 * otherwise try evaluates to the body's value. Join carries the result. */
static IrVal compile_try(Cx *cx, AstNode *node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode **args = node->data.command.args;
  if (argc != 3) {
    char msg[128];
    snprintf(msg, sizeof msg, "builtin 'try' expects 3 arguments but got %u", argc);
    cx_fail(cx, msg);
    return 0;
  }
  if (args[0]->type != AST_BLOCK || args[1]->type != AST_LIT_STRING ||
      args[2]->type != AST_BLOCK) {
    cx_fail(cx, "try needs `{ body } name { handler }`");
    return 0;
  }
  if (!frame_guard(cx)) return 0;
  int w = frame_width(cx);
  IrBlock err_h = new_i64_block(cx, w + 1);      /* frame + the error value */
  IrBlock join = new_i64_block(cx, w + 1);       /* frame + the try result  */
  IrVal frame[IRB_MAX_FRAME + 2];

  int st = cx->in_try; IrBlock stt = cx->try_target; int stw = cx->try_width;
  cx->in_try = 1; cx->try_target = err_h; cx->try_width = w;
  IrVal bv = compile_expr(cx, args[0]);
  cx->in_try = st; cx->try_target = stt; cx->try_width = stw;
  if (cx->failed) return 0;
  /* the body VALUE may itself be an error: route it too */
  IrVal truth = emit_is_error_bit(cx, bv);
  fill_frame(cx, frame);
  frame[w] = bv;
  irb_br_if(cx->f, cx->cur, truth, err_h, frame, w + 1, join, frame, w + 1);

  /* handler: e = error value (flag intact, so error-val / error? work on it) */
  enter_frame_block(cx, err_h);
  scope_enter(cx);
  env_define_marked(cx, args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                    args[1]->scope_mark, (IrVal)w, /*is_mut=*/0, /*is_cell=*/0);
  IrVal hv = compile_expr(cx, args[2]);
  scope_exit(cx);
  if (cx->failed) return 0;
  fill_frame(cx, frame);
  frame[w] = hv;
  irb_br(cx->f, cx->cur, join, frame, w + 1);

  enter_frame_block(cx, join);
  return (IrVal)w;                                /* the join's result param */
}

/* [for NAME in <range> { body }] — scaffold supports integer ranges only:
 * `in [range A B]` / `in [range-inclusive A B]` is rejected for now, and the flat
 * `A .. B` form. General iteration over collections (the stream protocol) is later. */
static IrVal compile_for(Cx *cx, AstNode *node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode **args = node->data.command.args;
  if (argc == 2 && args[0]->type == AST_BLOCK && args[1]->type == AST_BLOCK)
    return compile_for_cstyle(cx, args[0], args[1]);
  /* Canonical `for COLLECTION name { body }` over a generator (collection is a call to
   * a generator proc). Other canonical collections are reconciled in Phase 4. */
  if (argc == 3 && args[1]->type == AST_LIT_STRING && args[2]->type == AST_BLOCK &&
      args[0]->type == AST_COMMAND && args[0]->data.command.head &&
      args[0]->data.command.head->type == AST_LIT_STRING) {
    Proc *p = proc_lookup(cx, args[0]->data.command.head->data.lit_string.value,
                          args[0]->data.command.head->data.lit_string.length);
    if (p && p->is_generator)
      return compile_for_generator(cx, args[0], args[1]->data.lit_string.value,
                                   args[1]->data.lit_string.length, args[1]->scope_mark, args[2]);
  }
  /* `for COLL k v { body }` — two-name iteration (map: key + value; vec/arr: index +
   * element). Both names bind per iteration via the iter-key/iter-val accessors. */
  if (argc == 4 && args[1]->type == AST_LIT_STRING && args[2]->type == AST_LIT_STRING &&
      args[3]->type == AST_BLOCK) {
    return compile_for_each(cx, args[0], args[2]->data.lit_string.value,
                            args[2]->data.lit_string.length, args[2]->scope_mark, args[3], NULL,
                            args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                            args[1]->scope_mark);
  }
  /* `for COLL name { body }` — element iteration (COLL is any expression). */
  if (argc == 3 && args[1]->type == AST_LIT_STRING && args[2]->type == AST_BLOCK) {
    return compile_for_each(cx, args[0], args[1]->data.lit_string.value,
                            args[1]->data.lit_string.length, args[1]->scope_mark, args[2], NULL,
                            NULL, 0, 0);
  }
  /* `for COLL { body }` — implicit `$it` element binding (generator or vec-like). */
  if (argc == 2 && args[1]->type == AST_BLOCK) {
    if (generator_call(cx, args[0]))
      return compile_for_generator(cx, args[0], "it", 2, args[1]->scope_mark, args[1]);
    return compile_for_each(cx, args[0], "it", 2, args[1]->scope_mark, args[1], NULL, NULL, 0, 0);
  }
  /* `for COLL $cb` — call a closure per element. */
  if (argc == 2 && args[1]->type != AST_BLOCK && args[1]->type != AST_LIT_STRING) {
    return compile_for_each(cx, args[0], NULL, 0, 0, NULL, args[1], NULL, 0, 0);
  }
  cx_fail(cx, "for requires: $collection { body }, $collection [enum] value { body }, or $collection $callback");
  return 0;
}

/* Extract a binding identifier from a node. A bare word (AST_LIT_STRING) is the usual case;
 * a var-ref (AST_VAR_REF) is a macro-introduced name — a `[gensym]` expands to a gensym'd
 * var-ref used as a binding name, and gensym names are globally unique, so binding by that
 * name string is already hygienic. Returns 0 if the node is neither. */
static int binding_ident(AstNode *n, const char **name, uint32_t *len) {
  if (n->type == AST_LIT_STRING) { *name = n->data.lit_string.value; *len = n->data.lit_string.length; return 1; }
  if (n->type == AST_VAR_REF)    { *name = n->data.var_ref.name;     *len = n->data.var_ref.length;     return 1; }
  return 0;
}

/* The binding name of a def/mut/set: args[0] must be a bare word or a macro-introduced name. */
static int binding_name(Cx *cx, AstNode *cmd, const char **name, uint32_t *len) {
  if (cmd->data.command.arg_count < 2 || !binding_ident(cmd->data.command.args[0], name, len)) {
    cx_fail(cx, "binding form needs a name and a value");
    return 0;
  }
  return 1;
}

/* A top-level proc referenced as a VALUE (`$cb`): a zero-capture closure over a
 * lazily-created adapter with the closure ABI (sp, self, a…) that calls the proc
 * (sp, a…). Built once per proc; safe mid-compilation (saves/restores cx). */
static IrFunc *proc_value_wrapper(Cx *cx, Proc *p) {
  if (p->wrapper) return p->wrapper;
  IrType pt[2 + CG_MAX_PARAMS];
  IrType r1[] = {IRB_I64};
  /* A variadic proc's adapter takes (sp, self, args), its arguments packed in one vector (its
   * shape says so, proc_value_shape), and passes the proc its fixed ones and the rest. */
  int n = p->variadic ? 3 : 2 + p->arity;
  for (int k = 0; k < n; k++) pt[k] = IRB_I64;
  IrFunc *w = irb_func_new(cx->m, pt, n, r1, 1);
  IrFunc *sf = cx->f; IrBlock sb = cx->cur; IrVal ssp = cx->sp; uint8_t srr = cx->ret_raw;
  cx->f = w;
  cx->ret_raw = REP_TAGGED;    /* the wrapper has the closure ABI: one tagged result */
  cx->cur = irb_block(w, pt, n);
  cx->sp = 0;
  IrVal cargs[1 + CG_MAX_PARAMS];
  cargs[0] = 0;                                     /* sp (param 0; self at 1 is not passed on) */
  if (p->variadic) {
    for (int k = 0; k < p->fixed_arity; k++) {
      IrVal ga[] = {0, (IrVal)2, irb_const_i64(w, cx->cur, jaclval_i32(k))};
      cargs[1 + k] = emit_rt_call(cx, "jacl_vec_get_at", ga, 3);
    }
    IrVal sa[] = {0, (IrVal)2, irb_const_i64(w, cx->cur, jaclval_i32(p->fixed_arity)),
                  irb_const_i64(w, cx->cur, jaclval_i32(0x3fffffff))};
    cargs[1 + p->fixed_arity] = emit_rt_call(cx, "jacl_vec_slice", sa, 4);
  } else {
    for (int k = 0; k < p->arity; k++) cargs[1 + k] = (IrVal)(2 + k);
  }
  IrVal r = irb_call(w, cx->cur, p->func, cargs, 1 + p->arity);
  if (cx->repl) emit_keep_self(cx);
  irb_return(w, cx->cur, &r, 1);
  p->wrapper = w;
  cx->f = sf; cx->cur = sb; cx->sp = ssp; cx->ret_raw = srr;
  return w;
}

/* The shape of a proc's value (jacl_closure_new_shape): its arity, or its fixed parameters and
 * CLOSURE_REST when its last collects the rest. */
static int64_t proc_value_shape(Proc *p) {
  return p->variadic ? (int64_t)(p->fixed_arity | CLOSURE_REST) : (int64_t)p->arity;
}

/* A top-level proc as a value (`$cb`): a zero-capture closure over its adapter, its signature
 * registered so `print $proc` shows `<proc name(types) -> ret>`. */
static IrVal proc_value(Cx *cx, Proc *pv) {
  IrFunc *w = proc_value_wrapper(cx, pv);
  IrVal fnref = irb_ref_func(cx->f, cx->cur, w);
  IrVal fnref64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, fnref);
  IrVal nupv = irb_const_i64(cx->f, cx->cur, 0);
  IrVal na[] = {cx->sp, fnref64, nupv, irb_const_i64(cx->f, cx->cur, proc_value_shape(pv))};
  IrVal clos = emit_rt_call(cx, "jacl_closure_new_shape", na, 4);
  uint32_t pargc = pv->def->data.command.arg_count;
  AstNode *params = pv->def->data.command.args[1];
  AstNode *ret_ann = (pargc >= 4) ? pv->def->data.command.args[pargc - 2] : NULL;
  char sig[256];
  size_t sl = format_proc_sig(sig, sizeof sig, pv->name, pv->len, /*is_closure=*/0, params, ret_ann);
  IrVal sigv = compile_string_literal(cx, sig, (uint32_t)sl);
  IrVal ra[] = {cx->sp, fnref64, sigv};
  (void)emit_rt_call(cx, "jacl_proc_sig_register", ra, 3);
  return clos;
}

/* Lower one expression to an i64 SSA value (a JaclVal) in the current block. */
/* Lower a `syntax-quote` template into runtime construction of a plain-data syntax
 * value — a jaclrt vector [kind, scope_mark, flags, pos, ...payload], the representation
 * codegen/selfhost/macro_staging/syn_rt.c decodes/encodes (docs/TEMEN_MACRO_STAGING_PLAN.md,
 * option B; the payload of each kind is listed in syn_rt.h). An `~unquote` hole evaluates its
 * child (already a syntax value) and splices it in. Every expression node kind can appear in
 * a template; the top-level declarations cannot.
 *
 * `pos` is 0 on every node built here: the macro made it, so it takes the macro call's
 * position when the expansion comes back (syn_wire.c).
 *
 * NOTE (hygiene): scope_mark is baked from the template node here (0 for a top-level
 * `syntax-quote`). Macro-introduced names are not marked per expansion yet: codegen resolves
 * names by spelling alone, so a mark it does not read would only make the typer — which does
 * read marks — disagree with it about which binding a name means. A macro that needs a
 * temporary uses `[gensym]`. */
static IrVal syn_i32(Cx *cx, int32_t x) {
  return irb_const_i64(cx->f, cx->cur, jaclval_i32(x));
}
static IrVal syn_vpush(Cx *cx, IrVal vec, IrVal elem) {
  IrVal a[] = {cx->sp, vec, elem};
  return emit_rt_call(cx, "jacl_vec_push", a, 3);
}
static IrVal syn_vconcat(Cx *cx, IrVal a_vec, IrVal b_vec) {
  IrVal a[] = {cx->sp, a_vec, b_vec};
  return emit_rt_call(cx, "jacl_vec_concat", a, 3);
}
static IrVal compile_unquote_operand(Cx *cx, AstNode *child);   /* fwd: syn_push_items splices */
/* A template child that may be absent: its syntax value, or nil. */
static IrVal syn_opt(Cx *cx, AstNode *t) {
  return t ? compile_synquote(cx, t) : irb_const_i64(cx->f, cx->cur, 0 /* JACL_NIL */);
}
/* Push each of `items` onto `v`; a `~@x` item concatenates its vec-of-syntax instead (mirrors
 * the legacy compiler's has-splice branch: OP_VEC_CONCAT vs OP_VEC_PUSH). */
static IrVal syn_push_items(Cx *cx, IrVal v, AstNode **items, uint32_t n) {
  for (uint32_t i = 0; i < n && !cx->failed; i++) {
    AstNode *it = items[i];
    if (it->type == AST_UNQUOTE_SPLICING)
      v = syn_vconcat(cx, v, compile_unquote_operand(cx, it->data.unquote_splicing.child));
    else
      v = syn_vpush(cx, v, compile_synquote(cx, it));
  }
  return v;
}
/* Compile an unquote/unquote-splicing operand -> a syntax value (or, for splicing, a vec of
 * syntax values). A bare word `~x` / `~@x` parses as AST_LIT_STRING "x"; resolve it as a
 * variable reference to the parameter/local (mirrors the legacy VM's
 * syntax__compile_unquote_child). Any other expression compiles normally. */
static IrVal compile_unquote_operand(Cx *cx, AstNode *child) {
  if (child && child->type == AST_LIT_STRING) {
    AstNode vref;
    memset(&vref, 0, sizeof vref);
    vref.type = AST_VAR_REF;
    vref.start = child->start;
    vref.end = child->end;
    vref.scope_mark = child->scope_mark;
    vref.data.var_ref.name = child->data.lit_string.value;
    vref.data.var_ref.length = child->data.lit_string.length;
    return compile_expr(cx, &vref);
  }
  return compile_expr(cx, child);
}
static IrVal compile_synquote(Cx *cx, AstNode *t) {
  if (cx->failed) return 0;
  if (!t) { cx_fail(cx, "syntax-quote: null template node"); return 0; }
  if (t->type == AST_UNQUOTE)
    return compile_unquote_operand(cx, t->data.unquote.child);   /* hole -> a syntax value */
  if (t->type == AST_UNQUOTE_SPLICING) {
    /* `~@x` splices a vec of syntax values into the enclosing command/block, so it is only
     * meaningful in that position (handled in the COMMAND/BLOCK cases below). */
    cx_fail(cx, "syntax-quote: ~@ (unquote-splicing) can only appear in a command or block");
    return 0;
  }
  /* `[gensym]` / `[gensym "prefix"]` inside a staged-macro syntax-quote mints a fresh
   * hygienic var-ref name at runtime (mirrors the legacy compiler's OP_SYNTAX_OP subop 16),
   * rather than being built as a literal `gensym` command. */
  if (cx->staged_macro && t->type == AST_COMMAND && t->data.command.head &&
      t->data.command.head->type == AST_LIT_STRING &&
      t->data.command.head->data.lit_string.length == 6 &&
      memcmp(t->data.command.head->data.lit_string.value, "gensym", 6) == 0 &&
      t->data.command.arg_count <= 1) {
    IrVal prefix;
    if (t->data.command.arg_count == 1 && t->data.command.args[0]->type == AST_LIT_STRING)
      prefix = compile_string_literal(cx, t->data.command.args[0]->data.lit_string.value,
                                      t->data.command.args[0]->data.lit_string.length);
    else
      prefix = irb_const_i64(cx->f, cx->cur, 0 /* JACL_NIL -> default prefix "g" */);
    IrVal ga[] = {cx->sp, prefix};
    return emit_rt_call(cx, "synrt_gensym", ga, 2);
  }
  IrVal empty[] = {cx->sp};
  IrVal v = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
  v = syn_vpush(cx, v, syn_i32(cx, (int32_t)t->type));
  v = syn_vpush(cx, v, syn_i32(cx, (int32_t)t->scope_mark));
  v = syn_vpush(cx, v, syn_i32(cx, (t->is_caret ? 1 : 0) | (t->is_gensym ? 2 : 0)));
  v = syn_vpush(cx, v, syn_i32(cx, 0));   /* position handle: made by the macro */
  switch (t->type) {
    case AST_LIT_INT:
      /* Any literal ordinary code accepts can be quoted (jacl #113): `lit_int_val` gives the
       * inline constant where one fits and builds the canonical boxed i64 where it does not,
       * which is exactly what the staged wire now carries. A *bigint* literal has no 64-bit
       * form at all and is refused rather than truncated (#105's ruling). */
      if (t->data.lit_int.big) {
        cx_fail(cx, "bigint literal in a quoted syntax node is unsupported (jacl #113)");
        return 0;
      }
      v = syn_vpush(cx, v, lit_int_val(cx, t->data.lit_int.value));
      break;
    case AST_LIT_FLOAT: {
      union { float f; uint32_t u; } fb; fb.f = (float)t->data.lit_float.value;
      v = syn_vpush(cx, v, syn_i32(cx, (int32_t)fb.u));
      break;
    }
    case AST_LIT_STRING:
      v = syn_vpush(cx, v, compile_string_literal(cx, t->data.lit_string.value, t->data.lit_string.length));
      break;
    case AST_VAR_REF:
      v = syn_vpush(cx, v, compile_string_literal(cx, t->data.var_ref.name, t->data.var_ref.length));
      break;
    case AST_COMMAND:
      v = syn_vpush(cx, v, syn_i32(cx, (int32_t)t->data.command.head_id));
      v = syn_vpush(cx, v, syn_opt(cx, t->data.command.head));
      v = syn_push_items(cx, v, t->data.command.args, t->data.command.arg_count);
      break;
    case AST_BLOCK:
      v = syn_vpush(cx, v, syn_i32(cx, t->data.block.trailing_semi ? 1 : 0));
      v = syn_push_items(cx, v, t->data.block.commands, t->data.block.count);
      break;
    case AST_INTERP_STRING:
      v = syn_push_items(cx, v, t->data.interp_string.segments, t->data.interp_string.count);
      break;
    case AST_QUOTE:        v = syn_vpush(cx, v, compile_synquote(cx, t->data.quote.child)); break;
    case AST_SYNTAX_QUOTE: v = syn_vpush(cx, v, compile_synquote(cx, t->data.syntax_quote.child)); break;
    case AST_SPREAD:       v = syn_vpush(cx, v, compile_synquote(cx, t->data.spread.expr)); break;
    case AST_BREAK:        v = syn_vpush(cx, v, syn_opt(cx, t->data.break_stmt.value)); break;
    case AST_RETURN:       v = syn_vpush(cx, v, syn_opt(cx, t->data.return_stmt.value)); break;
    case AST_CONTINUE:     break;
    case AST_SHELL_CMD:
      v = syn_vpush(cx, v, syn_i32(cx, (int32_t)t->data.shell_cmd.head_id));
      v = syn_vpush(cx, v, syn_i32(cx, (t->data.shell_cmd.background ? 1 : 0) |
                                       (t->data.shell_cmd.stream ? 2 : 0)));
      v = syn_vpush(cx, v, compile_synquote(cx, t->data.shell_cmd.head));
      v = syn_push_items(cx, v, t->data.shell_cmd.args, t->data.shell_cmd.arg_count);
      break;
    default:
      cx_fail(cx, "syntax-quote: unsupported template node kind");
      break;
  }
  return v;
}

/* One group of `compile_expr`'s AST_COMMAND dispatch, split out of it so each emitted function
 * stays under the browser host's per-function optimizer limit (temen#1384: the ~0.75 MB body
 * TurboFan zone-OOMs on, and the 512 KB cap the playground sets to keep it interpreted). Pure
 * extraction — every guard body is byte-for-byte what it was inline, `return`s included.
 *
 * Handles control/statement forms and member access: pipe, extern, if, while, &&/||, for, try, with-ctx,
 * return, yield, assert-type, print, spawn, await, parallel, race, `->`/`?.` access.
 *
 * `*handled` is 1 when one of this group's guards matched (the return value is then the compiled
 * value), 0 when none did and the caller must fall through to the next group. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
/* Whether `node` is `!cmd` or a `|` chain ending in `!cmd`: either a pure pipeline of program
 * stages (`!a | !b | !c`) or a JACL value piped into program stages (`$val | !a | !b`, #336). */
static int is_shell_chain(AstNode *node) {
  if (node->type == AST_SHELL_CMD) return 1;
  return node->type == AST_COMMAND && node->data.command.head_id == HEAD_PIPE &&
         node->data.command.arg_count == 2 &&
         node->data.command.args[1]->type == AST_SHELL_CMD;
}

/* The leading non-program JACL expression feeding stage 0's stdin (`$val | !a | !b`), or NULL. */
static AstNode *shell_chain_input(AstNode *node) {
  while (node->type == AST_COMMAND && node->data.command.head_id == HEAD_PIPE &&
         node->data.command.arg_count == 2 &&
         node->data.command.args[1]->type == AST_SHELL_CMD) {
    node = node->data.command.args[0];
  }
  return node->type == AST_SHELL_CMD ? NULL : node;
}

/* The vector of argv vectors `[[name arg…] …]` for a shell chain, left to right. */
static IrVal compile_shell_stages(Cx *cx, AstNode *node) {
  IrVal stages;
  if (node->type == AST_SHELL_CMD) {
    IrVal empty[] = {cx->sp};
    stages = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
  } else {
    AstNode *lhs = node->data.command.args[0];
    if (is_shell_chain(lhs)) {
      stages = compile_shell_stages(cx, lhs);
    } else {
      IrVal empty[] = {cx->sp};
      stages = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
    }
    node = node->data.command.args[1];
  }
  if (cx->failed) return 0;
  IrVal empty[] = {cx->sp};
  IrVal argv = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
  IrVal headv = compile_expr(cx, node->data.shell_cmd.head);
  if (cx->failed) return 0;
  { IrVal a[] = {cx->sp, argv, headv}; argv = emit_rt_call(cx, "jacl_vec_push", a, 3); }
  for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) {
    /* `..$args` splices the vector's elements, one argument each. */
    AstNode *an = node->data.shell_cmd.args[i];
    int spread = an->type == AST_SPREAD;
    IrVal e = compile_elem_pinned(cx, spread ? an->data.spread.expr : an, &argv);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, argv, e};
    argv = emit_rt_call(cx, spread ? "jacl_vec_concat" : "jacl_vec_push", a, 3);
  }
  IrVal a[] = {cx->sp, stages, argv};
  return emit_rt_call(cx, "jacl_vec_push", a, 3);
}

/* A shell chain's last program. */
static AstNode *shell_chain_last(AstNode *node) {
  return node->type == AST_SHELL_CMD ? node : node->data.command.args[1];
}

/* A shell chain run as one pipeline (docs/UNIR_PIPELINES.md). Its value is the exit record, and
 * its output goes to the enclosing output; or, if it feeds a JACL stage, its value is its
 * output as a channel read end. */
static IrVal compile_shell_chain(Cx *cx, AstNode *node) {
  AstNode *last = shell_chain_last(node);
  if (last->data.shell_cmd.background) {
    /* `!a | !b &` is `spawn {!a | !b}` (decision 50): the Future is the Job. The spawned chain
     * is a copy with the mark cleared, so the AST is left as parsed. */
    AstNode *fg = calloc(1, sizeof(AstNode));
    *fg = *last;
    fg->data.shell_cmd.background = 0;
    AstNode *chain = fg;
    if (node != last) {
      AstNode **pa = calloc(2, sizeof(AstNode *));
      pa[0] = node->data.command.args[0];
      pa[1] = fg;
      chain = synth_command(node->data.command.head, pa, 2);
    }
    AstNode *block = calloc(1, sizeof(AstNode));
    block->type = AST_BLOCK;
    block->start = node->start;
    block->end = node->end;
    block->data.block.commands = calloc(1, sizeof(AstNode *));
    block->data.block.commands[0] = chain;
    block->data.block.count = 1;
    IrVal clos = compile_closure(cx, NULL, 0, block, NULL);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, clos};
    return emit_rt_call(cx, "jacl_spawn", a, 2);
  }
  AstNode *input_node = shell_chain_input(node);
  int stream = last->data.shell_cmd.stream;
  if (input_node) {
    /* Compile the JACL input first (left-to-right), pinned across stage argv compilation. */
    int mv = cx->move_ok_here;
    cx->move_ok = mv;
    IrVal inp = compile_expr(cx, input_node);
    if (cx->failed) return 0;
    int pin = pin_push(cx, inp);
    cx->move_ok = mv;
    IrVal stages = compile_shell_stages(cx, node);
    inp = pin_get(cx, pin);
    pin_drop(cx, pin);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, stages, inp};
    return emit_rt_call(cx, stream ? "jacl_pipeline_stream_in" : "jacl_pipeline_in", a, 3);
  }
  IrVal stages = compile_shell_stages(cx, node);
  if (cx->failed) return 0;
  IrVal a[] = {cx->sp, stages};
  return emit_rt_call(cx, stream ? "jacl_pipeline_stream" : "jacl_pipeline", a, 2);
}

__attribute__((noinline))
static IrVal compile_cmd_control_forms(Cx *cx, AstNode *node, uint8_t hid, int *handled) {
  *handled = 1;
  if (hid == HEAD_PIPE && node->data.command.arg_count == 2) {
    AstNode *lhs = node->data.command.args[0];
    AstNode *rhs = node->data.command.args[1];
    /* `!a x | !b | !c` — one pipeline of program stages. */
    if (is_shell_chain(node)) return compile_shell_chain(cx, node);
    /* `!a | f` — f reads the pipeline's output as a channel. */
    if (is_shell_chain(lhs)) shell_chain_last(lhs)->data.shell_cmd.stream = 1;
    if (rhs->type == AST_COMMAND) {
      uint32_t oc = rhs->data.command.arg_count;
      AstNode **na = (AstNode **)calloc(oc + 1, sizeof(AstNode *));
      na[0] = lhs;
      for (uint32_t i = 0; i < oc; i++) na[1 + i] = rhs->data.command.args[i];
      return compile_expr(cx, synth_command(rhs->data.command.head, na, oc + 1));
    }
    AstNode **na = (AstNode **)calloc(1, sizeof(AstNode *));
    na[0] = lhs;
    return compile_expr(cx, synth_command(rhs, na, 1));
  }

  /* An `extern` declaration is a compile-time signature record (registered in pass 0b);
   * as a statement it produces nil. */
  if (hid == HEAD_EXTERN) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  if (hid == HEAD_IF) return compile_if(cx, node);
  if (hid == HEAD_WHILE) return compile_while(cx, node);
  /* `and` / `or` are the prelude's names for `&&` / `||`; its macros do not run on the emit
   * path, so they are lowered here by name, as `incr` and `assert` are. */
  AstNode *named = node->data.command.head;
  int is_named_and = named && kw_is(named, "and", 3), is_named_or = named && kw_is(named, "or", 2);
  if (hid == HEAD_AMP_AMP || hid == HEAD_PIPE_PIPE || is_named_and || is_named_or) {
    /* `[&& a b …]` / `[|| a b …]` — short-circuit logical fold. Reference lowers
     * `&& L R` as `if L {R} {false}` and `|| L R` as `if L {true} {R}`. With more than
     * two operands it right-folds: `[&& a b c]` == `a && (b && c)`. */
    int is_and = (hid == HEAD_AMP_AMP) || is_named_and;
    AstNode **args = node->data.command.args;
    uint32_t ac = node->data.command.arg_count;
    if (ac == 0)
      return irb_const_i64(cx->f, cx->cur, is_and ? JACLVAL_TRUE : JACLVAL_FALSE);
    if (ac == 1) return compile_expr(cx, args[0]);
    if (ac == 2) return compile_short_circuit(cx, args[0], args[1], is_and);
    AstNode **rest = (AstNode **)calloc(ac - 1, sizeof(AstNode *));
    for (uint32_t i = 1; i < ac; i++) rest[i - 1] = args[i];
    AstNode *tail = synth_command(node->data.command.head, rest, ac - 1);
    return compile_short_circuit(cx, args[0], tail, is_and);
  }
  if (hid == HEAD_FOR) return compile_for(cx, node);
  if (hid == HEAD_TRY) return compile_try(cx, node);
  if (hid == HEAD_WITH_ENV && node->data.command.arg_count == 2 &&
      node->data.command.args[1]->type == AST_BLOCK) {
    /* [with-env M { body }] is [with-ctx {env M} { body }]: the programs started in the body are
     * spawned with environment M (docs/CTX_ENV.md). M is an expression, or a `{KEY VALUE …}`
     * block, which reads as [map KEY VALUE …]. */
    AstNode *m = node->data.command.args[0];
    if (m->type == AST_BLOCK) {
      AstNode **kv = calloc(2 * m->data.block.count + 1, sizeof(AstNode *));
      for (uint32_t i = 0; i < m->data.block.count; i++) {
        AstNode *c = m->data.block.commands[i];
        if (c->type != AST_COMMAND || !c->data.command.head ||
            c->data.command.head->type != AST_LIT_STRING || c->data.command.arg_count != 1) {
          cx_fail(cx, "with-env entries must be `KEY VALUE` pairs");
          return 0;
        }
        kv[2 * i] = c->data.command.head;
        kv[2 * i + 1] = c->data.command.args[0];
      }
      m = synth_command(synth_word("map", 3), kv, 2 * m->data.block.count);
    }
    AstNode **ea = calloc(1, sizeof(AstNode *));
    ea[0] = m;
    AstNode *ov = calloc(1, sizeof(AstNode));
    ov->type = AST_BLOCK;
    ov->data.block.commands = calloc(1, sizeof(AstNode *));
    ov->data.block.commands[0] = synth_command(synth_word("env", 3), ea, 1);
    ov->data.block.count = 1;
    AstNode **wa = calloc(2, sizeof(AstNode *));
    wa[0] = ov;
    wa[1] = node->data.command.args[1];
    return compile_expr(cx, synth_command(synth_word("with-ctx", 8), wa, 2));
  }
  if (hid == HEAD_WITH_CTX && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_BLOCK &&
      node->data.command.args[1]->type == AST_BLOCK) {
    /* [with-ctx {field VAL …} { body }] — override fields for the block, restore
     * after. The saved `old` context must survive the body's control flow (a nested
     * with-ctx / if / loop opens new blocks), so it is bound as a frame-threaded
     * local rather than a bare SSA value in the entry block. */
    scope_enter(cx);
    IrVal ga[] = {cx->sp};
    IrVal old = emit_rt_call(cx, "jacl_ctx_get", ga, 1);
    env_define(cx, "\x01""wctx-old", 9, old, /*is_mut=*/0, /*is_cell=*/0);
    AstNode *ov = node->data.command.args[0];
    for (uint32_t i = 0; i < ov->data.block.count; i++) {
      AstNode *cmd = ov->data.block.commands[i];
      if (cmd->type != AST_COMMAND || !cmd->data.command.head ||
          cmd->data.command.head->type != AST_LIT_STRING || cmd->data.command.arg_count != 1) {
        cx_fail(cx, "with-ctx overrides must be `field VALUE` pairs");
        scope_exit(cx); return 0;
      }
      int wpm = pin_push(cx, compile_string_literal(cx, cmd->data.command.head->data.lit_string.value,
                                                    cmd->data.command.head->data.lit_string.length));
      IrVal v = compile_expr(cx, cmd->data.command.args[0]);
      if (cx->failed) { scope_exit(cx); return 0; }
      IrVal fname = pin_get(cx, wpm);
      pin_drop(cx, wpm);
      IrVal sa[] = {cx->sp, fname, v};
      (void)emit_rt_call(cx, "jacl_ctx_set_field", sa, 3);
    }
    IrVal bv = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) { scope_exit(cx); return 0; }
    IrVal ra[] = {cx->sp, env_lookup(cx, "\x01""wctx-old", 9)->value};
    (void)emit_rt_call(cx, "jacl_ctx_swap", ra, 2);
    scope_exit(cx);
    return bv;
  }

  /* bracket-form `[return]` / `[return V]`. A value-returning return inside a
   * generator is illegal (stream consumers discard it). A top-level bare `[return]`
   * as a block statement is intercepted by compile_tail's block loop (which ends the
   * body / exhausts the generator); reaching here means a nested/mid-expression
   * position, which returns from the proc as AST_RETURN does (#192). */
  if (hid == HEAD_RETURN) {
    AstNode *rv = node->data.command.arg_count >= 1 ? node->data.command.args[0] : NULL;
    if (cx->cur_is_generator && rv) {
      cx_fail(cx, "cannot return a value from a generator (proc contains `yield`)");
      return 0;
    }
    return compile_early_return(cx, rv);
  }

  /* `yield V` — suspend the current fiber, yielding V; result is the resume arg. */
  if (hid == HEAD_YIELD) {
    IrVal v = (node->data.command.arg_count >= 1)
                  ? compile_expr(cx, node->data.command.args[0])
                  : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    if (cx->failed) return 0;
    return irb_suspend(cx->f, cx->cur, v);
  }

  /* `[assert-type EXPR TYPE]` — a purely static check (the compiler proves the
   * inferred type matches). It has NO runtime effect and, crucially, must NOT
   * evaluate EXPR — so codegen drops it entirely, yielding nil. */
  if (hid == HEAD_ASSERT_TYPE) {
    return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  }

  /* `print V` — write V's text + newline to stdout via the powerbox Stream capability
   * (jacl_print → libc write → Stream.write). The harness wraps the program with temen's
   * synth_powerbox_start, so the stdout handle is stashed before the program runs. */
  if (hid == HEAD_PRINT) {
    IrVal v = (node->data.command.arg_count >= 1)
                  ? compile_expr(cx, node->data.command.args[0])
                  : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_print", a, 2);
  }

  /* `spawn { block }` — the block is a 0-param closure (capturing free vars) run on
   * a task fiber; returns a future. */
  if (hid == HEAD_SPAWN) {
    if (node->data.command.arg_count != 1 || node->data.command.args[0]->type != AST_BLOCK) {
      cx_fail(cx, "spawn needs a single { block }"); return 0;
    }
    IrVal clos = compile_closure(cx, NULL, 0, node->data.command.args[0], NULL);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, clos};
    return emit_rt_call(cx, "jacl_spawn", a, 2);
  }
  /* `await $f` — suspend THIS fiber with the future's raw job pointer (the STREAM tag
   * masked off); the scheduler resumes it in place with the result. Emitting the
   * `suspend` op inline — rather than suspending inside the jacl_await import — is what
   * makes the resume continue past the await instead of replaying the fiber's prefix
   * (a suspend that unwinds through an import frame restarts the caller on resume; a
   * direct suspend op resumes at the suspend point, exactly as `yield` does). */
  if (hid == HEAD_AWAIT) {
    if (node->data.command.arg_count != 1) { cx_fail(cx, "await needs one argument"); return 0; }
    IrVal f = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal mask = irb_const_i64(cx->f, cx->cur, (int64_t)0x00FFFFFFFFFFFFFFLL);  /* JACL_PAYLOAD_MASK */
    IrVal raw = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, f, mask);
    return irb_suspend(cx->f, cx->cur, raw);
  }
  /* `parallel { } { } …` — run each block (a 0-param closure) on the worker pool,
   * returning a vector of their results in order. Real parallelism across vCPUs. */
  if (hid == HEAD_PARALLEL) {
    uint32_t n = node->data.command.arg_count;
    IrVal ve[] = {cx->sp};
    IrVal vec = emit_rt_call(cx, "jacl_vec_empty", ve, 1);
    for (uint32_t i = 0; i < n && i < CG_MAX_PARAMS; i++) {
      if (node->data.command.args[i]->type != AST_BLOCK) { cx_fail(cx, "parallel takes { blocks }"); return 0; }
      IrVal clos = compile_closure(cx, NULL, 0, node->data.command.args[i], NULL);
      if (cx->failed) return 0;
      IrVal pa[] = {cx->sp, vec, clos};
      vec = emit_rt_call(cx, "jacl_vec_push", pa, 3);
    }
    IrVal pa[] = {cx->sp, vec};
    return emit_rt_call(cx, "jacl_parallel", pa, 2);
  }
  /* `race { } { } …` — run each block on the pool; return the first block's result
   * (deterministic; cancellation of the losers is a follow-on). */
  if (hid == HEAD_RACE) {
    uint32_t n = node->data.command.arg_count;
    if (n == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    IrVal ve[] = {cx->sp};
    IrVal vec = emit_rt_call(cx, "jacl_vec_empty", ve, 1);
    for (uint32_t i = 0; i < n; i++) {
      if (node->data.command.args[i]->type != AST_BLOCK) { cx_fail(cx, "race takes { blocks }"); return 0; }
      IrVal clos = compile_closure(cx, NULL, 0, node->data.command.args[i], NULL);
      if (cx->failed) return 0;
      IrVal pa[] = {cx->sp, vec, clos};
      vec = emit_rt_call(cx, "jacl_vec_push", pa, 3);
    }
    IrVal pa[] = {cx->sp, vec};
    return emit_rt_call(cx, "jacl_race", pa, 2);
  }

  /* Closure literals. Lambda `[\ {params} {body}]`: head is the bare word "\",
   * params in a BLOCK. Anonymous proc `[proc {params} {body}]`: an empty name. */
  {
    AstNode *h = node->data.command.head;
    uint32_t argc = node->data.command.arg_count;
    if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 1 &&
        h->data.lit_string.value[0] == '\\') {
      if (argc >= 1 && node->data.command.args[0]->type != AST_BLOCK) {
        /* `[\\ * $it 2]` — implicit-`it` lambda whose body is the given command. */
        AstNode *body = synth_command(node->data.command.args[0],
                                      node->data.command.args + 1, argc - 1);
        AstNode *pn = synth_command(synth_word("it", 2), NULL, 0);
        return compile_closure(cx, pn, /*in_block=*/0, body, NULL);
      }
      if (argc != 2 || node->data.command.args[0]->type != AST_BLOCK ||
          node->data.command.args[1]->type != AST_BLOCK) {
        cx_fail(cx, "lambda must be [\\ {params} {body}]"); return 0;
      }
      return compile_closure(cx, node->data.command.args[0], /*in_block=*/1,
                             node->data.command.args[1], NULL);
    }
    if (hid == HEAD_PROC) {
      int anon = argc >= 3 && node->data.command.args[0]->type == AST_LIT_STRING &&
                 node->data.command.args[0]->data.lit_string.length == 0;
      AstNode *ret_ann = (argc >= 4) ? node->data.command.args[argc - 2] : NULL;
      if (!anon) {
        /* Nested named proc: compile as a closure bound to the name. */
        IrVal cl = compile_closure(cx, node->data.command.args[1], /*in_block=*/0,
                                   node->data.command.args[argc - 1], ret_ann);
        if (cx->failed) return 0;
        env_define_marked(cx, node->data.command.args[0]->data.lit_string.value,
                          node->data.command.args[0]->data.lit_string.length,
                          node->data.command.args[0]->scope_mark, cl, 0, 0);
        return cl;
      }
      return compile_closure(cx, node->data.command.args[1], /*in_block=*/0,
                             node->data.command.args[argc - 1], ret_ann);
    }
  }

  /* Indexed arrow access `$b->7` — [. EXPR INT] over a buf/arr/vec. A constant
   * index against a fixed [Buf N T] binding is bounds-checked at compile time. */
  if (hid == HEAD_DOT && node->data.command.arg_count == 2 &&
      node->data.command.args[1]->type == AST_LIT_INT) {
    if (node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *bb = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      int64_t ix = node->data.command.args[1]->data.lit_int.value;
      if (bb && bb->buf_size >= 0 && (ix < 0 || ix >= bb->buf_size)) {
        char msg[128];
        snprintf(msg, sizeof msg, "buf index %lld out of bounds for [Buf %d %.*s]",
                 (long long)ix, bb->buf_size, (int)bb->elem_type_len, bb->elem_type ? bb->elem_type : "");
        cx_fail(cx, msg);
        return 0;
      }
    }
    IrVal bv = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal idx = lit_int_node(cx, node->data.command.args[1]);
    IrVal a[] = {cx->sp, bv, idx};
    return emit_rt_call(cx, "jacl_index_get", a, 3);
  }
  /* Dynamic dot `[. EXPR $k]` — the key expression decides index vs field. */
  if (hid == HEAD_DOT && node->data.command.arg_count == 2 &&
      node->data.command.args[1]->type != AST_LIT_STRING &&
      node->data.command.args[1]->type != AST_LIT_INT) {
    IrVal sk[2];
    if (!compile_operands(cx, node->data.command.args, 2, sk)) return 0;
    IrVal sv = sk[0], kv = sk[1];
    /* A dynamic index into a nested-buffer dimension (the typer stamped the dimension's
     * static size on this arrow node) is bounds-checked at runtime. */
    if (node->inferred_buf_len > 0) {
      IrVal dv = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)node->inferred_buf_len));
      IrVal a[] = {cx->sp, sv, kv, dv};
      return emit_rt_call(cx, "jacl_buf_offset_checked", a, 4);
    }
    IrVal a[] = {cx->sp, sv, kv};
    return emit_rt_call(cx, "jacl_dot_dyn", a, 3);
  }
  /* Field access `[. EXPR field]` (from `$e->field`). */
  if (hid == HEAD_DOT && node->data.command.arg_count == 2 &&
      node->data.command.args[1]->type == AST_LIT_STRING) {
    IrVal sv = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal fname = compile_string_literal(cx, node->data.command.args[1]->data.lit_string.value,
                                         node->data.command.args[1]->data.lit_string.length);
    IrVal a[] = {cx->sp, sv, fname};
    return emit_rt_call(cx, "jacl_field_get", a, 3);
  }
  /* 3-arg dot mutation `[. EXPR key VALUE]` (== `set EXPR->key VALUE`): a string
   * key writes a struct field, an int key writes an arr/buf element, and a dynamic
   * key routes through the runtime dispatch. */
  if (hid == HEAD_DOT && node->data.command.arg_count == 3) {
    AstNode *keyn = node->data.command.args[1];
    int dpm = pin_mark(cx);
    (void)pin_push(cx, compile_expr(cx, node->data.command.args[0]));
    if (cx->failed) return 0;
    if (keyn->type == AST_LIT_INT) {
      (void)pin_push(cx, lit_int_node(cx, keyn));
      IrVal val = compile_expr(cx, node->data.command.args[2]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, pin_get(cx, dpm), pin_get(cx, dpm + 1), val};
      pin_release(cx, dpm, 2);
      return emit_rt_call(cx, "jacl_arr_set_at", a, 4);
    }
    if (keyn->type == AST_LIT_STRING) {
      (void)pin_push(cx, compile_string_literal(cx, keyn->data.lit_string.value,
                                                keyn->data.lit_string.length));
      IrVal val = compile_expr(cx, node->data.command.args[2]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, pin_get(cx, dpm), pin_get(cx, dpm + 1), val};
      pin_release(cx, dpm, 2);
      return emit_rt_call(cx, "jacl_struct_put", a, 4);
    }
    (void)pin_push(cx, compile_expr(cx, keyn));
    if (cx->failed) return 0;
    IrVal val = compile_expr(cx, node->data.command.args[2]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, pin_get(cx, dpm), pin_get(cx, dpm + 1), val};
    pin_release(cx, dpm, 2);
    return emit_rt_call(cx, "jacl_dot_dyn_set", a, 4);
  }

  /* Optional chaining `[?. EXPR key]` — nil short-circuits to nil, a map reads the
   * entry (missing -> nil). A bareword key compiles as a string (like `->`). */
  if (hid == HEAD_QDOT && node->data.command.arg_count == 2) {
    int qpm = pin_mark(cx);
    (void)pin_push(cx, compile_expr(cx, node->data.command.args[0]));
    if (cx->failed) return 0;
    AstNode *keyn = node->data.command.args[1];
    IrVal kv = (keyn->type == AST_LIT_STRING)
                   ? compile_string_literal(cx, keyn->data.lit_string.value,
                                            keyn->data.lit_string.length)
                   : compile_expr(cx, keyn);
    if (cx->failed) return 0;
    IrVal sv = pin_get(cx, qpm);
    pin_release(cx, qpm, 1);
    IrVal a[] = {cx->sp, sv, kv};
    return emit_rt_call(cx, "jacl_qdot", a, 3);
  }
  *handled = 0;
  return 0;
}

/* One group of `compile_expr`'s AST_COMMAND dispatch, split out of it so each emitted function
 * stays under the browser host's per-function optimizer limit (temen#1384: the ~0.75 MB body
 * TurboFan zone-OOMs on, and the 512 KB cap the playground sets to keep it interpreted). Pure
 * extraction — every guard body is byte-for-byte what it was inline, `return`s included.
 *
 * Handles closure-valued heads, the typed/destructuring `def`/`mut`/`set` forms, and the collection and
 * arithmetic builtins (vec, map, length, concat).
 *
 * `*handled` is 1 when one of this group's guards matched (the return value is then the compiled
 * value), 0 when none did and the caller must fall through to the next group. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static IrVal compile_cmd_binding_forms(Cx *cx, AstNode *node, uint8_t hid, int *handled) {
  *handled = 1;
  /* Calling a closure value: the head is an expression (e.g. `[$f x]`). */
  /* A closure-valued head: either `[$f a…]` (var-ref) or a general expression head
   * `[[vec-get $fns i] a…]` / `[[pick-fn] a…]` (a command that evaluates to a
   * closure). Both compile the head to a value and call it through the closure ABI
   * (sp, self, args…) via call_indirect. */
  if (node->data.command.head && (node->data.command.head->type == AST_VAR_REF ||
          (node->data.command.head->type == AST_COMMAND &&
           !is_type_ctor_head(node->data.command.head)))) {
    IrVal cval = compile_expr(cx, node->data.command.head);
    if (cx->failed) return 0;
    return emit_guarded_closure_call(cx, cval, node->data.command.head, node->data.command.args, node->data.command.arg_count);
  }

  /* `def [Buf N T] name` — zero-filled fixed buffer declaration (no initializer). */
  if (hid == HEAD_DEF && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_COMMAND &&
      node->data.command.args[1]->type == AST_LIT_STRING &&
      buf_ann_size(node->data.command.args[0]) >= 0) {
    IrVal bv = emit_buf_new(cx, node->data.command.args[0]);
    env_define_marked(cx, node->data.command.args[1]->data.lit_string.value,
                      node->data.command.args[1]->data.lit_string.length,
                      node->data.command.args[1]->scope_mark, bv, 0, 0);
    {
      AstNode *tt = ann_elem_type(node->data.command.args[0]);
      if (tt) bind_annotate(cx, node->data.command.args[1]->data.lit_string.value,
                            node->data.command.args[1]->data.lit_string.length,
                            tt->data.lit_string.value, tt->data.lit_string.length,
                            buf_ann_size(node->data.command.args[0]));
    }
    return bv;
  }

  /* Named destructuring `def {x, y} V` — the target parses as a BLOCK of name
   * tokens (like a closure param list); bind each name to V's field/entry. */
  if (hid == HEAD_DEF && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_BLOCK &&
      node->data.command.args[1]->type != AST_BLOCK) {
    AstNode *blk = node->data.command.args[0];
    AstNode *toks[CG_MAX_PARAMS]; int nt = 0;
    int all_fields = 0;   /* a bare `..` (`{..}`, `{x, ..}`): every field not named (#280) */
    for (uint32_t i = 0; i < blk->data.block.count; i++) {
      AstNode *cmd = blk->data.block.commands[i];
      if (kw_is(cmd, "..", 2)) { all_fields = 1; continue; }
      if (cmd->type != AST_COMMAND) { nt = -1; break; }
      if (cmd->data.command.head && nt < CG_MAX_PARAMS) toks[nt++] = cmd->data.command.head;
      for (uint32_t j = 0; j < cmd->data.command.arg_count && nt < CG_MAX_PARAMS; j++)
        toks[nt++] = cmd->data.command.args[j];
    }
    if (nt > 0 && kw_is(toks[nt - 1], "..", 2)) { all_fields = 1; nt--; }   /* `{x ..}` */
    if (all_fields && nt >= 0) {
      /* The field names come from the struct the value is known to hold. */
      SDef *sd = value_sdef(cx, node->data.command.args[1]);
      if (!sd) {
        cx_fail(cx, "`def {..}` binds every field of a struct, so it needs a value whose struct "
                    "type is known at compile time; for any other value, name the fields: "
                    "`def {x, y} V`");
        return 0;
      }
      for (int f = 0; f < sd->nf && nt < CG_MAX_PARAMS; f++) {
        int named = 0;
        for (int k = 0; k < nt; k++)
          if (kw_is(toks[k], sd->fn[f], sd->fl[f])) named = 1;
        if (!named) toks[nt++] = synth_word(sd->fn[f], sd->fl[f]);
      }
    }
    int all_words = nt > 0;
    for (int i = 0; i < nt; i++)
      if (toks[i]->type != AST_LIT_STRING && !rest_spread_name(toks[i])) all_words = 0;
    if (all_words) {
      IrVal v = compile_expr(cx, node->data.command.args[1]);
      if (cx->failed) return 0;
      for (int k = 0, pos = 0; k < nt; k++, pos++) {
        /* `..rest` — the trailing name collects V[pos..] into a fresh vector (positional). It is
         * the word `..` before the name when `..` heads its own command (`{a, ..rest}`), else a
         * spread of the name (`{a ..rest}`). */
        AstNode *rn = rest_spread_name(toks[k]);
        if (!rn && kw_is(toks[k], "..", 2) && k + 1 < nt) rn = toks[k + 1];
        if (rn) {
          /* The rest of a vector from `pos` on; of a struct or a map, its other fields. */
          IrVal ea[] = {cx->sp};
          IrVal names = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
          for (int j = 0; j < k; j++) {
            IrVal nm = compile_string_literal(cx, toks[j]->data.lit_string.value, toks[j]->data.lit_string.length);
            IrVal pa[] = {cx->sp, names, nm};
            names = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          }
          IrVal ra[] = {cx->sp, v, irb_const_i64(cx->f, cx->cur, jaclval_i32(pos)), names};
          IrVal rest = emit_rt_call(cx, "jacl_destructure_rest", ra, 4);
          env_define_marked(cx, rn->data.lit_string.value, rn->data.lit_string.length,
                            rn->scope_mark, rest, /*is_mut=*/0, /*is_cell=*/0);
          break;   /* rest is always last */
        }
        IrVal fname = compile_string_literal(cx, toks[k]->data.lit_string.value,
                                             toks[k]->data.lit_string.length);
        IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32(pos));
        IrVal ga[] = {cx->sp, v, fname, idx};   /* struct/map by name, vec/arr by pos */
        IrVal fv = emit_rt_call(cx, "jacl_field_or_index", ga, 4);
        env_define_marked(cx, toks[k]->data.lit_string.value, toks[k]->data.lit_string.length,
                          toks[k]->scope_mark, fv, /*is_mut=*/0, /*is_cell=*/0);
        if (cx->failed) return 0;
      }
      return v;
    }
  }
  if (hid == HEAD_DEF && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_DESTRUCTURE_NAMED) {
    AstNode *d = node->data.command.args[0];
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    for (uint32_t k = 0; k < d->data.destructure_named.count; k++) {
      const char *nm = d->data.destructure_named.names[k];
      uint32_t nl = d->data.destructure_named.name_lens[k];
      IrVal fname = compile_string_literal(cx, nm, nl);
      IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)k));
      IrVal ga[] = {cx->sp, v, fname, idx};   /* struct/map by name, vec/arr by pos */
      IrVal fv = emit_rt_call(cx, "jacl_field_or_index", ga, 4);
      env_define_marked(cx, nm, nl, d->scope_mark, fv, /*is_mut=*/0, /*is_cell=*/0);
      if (cx->failed) return 0;
    }
    return v;
  }
  /* Node-form vec destructuring `def [a b …] V` (AST_DESTRUCTURE_VEC). */
  if (hid == HEAD_DEF && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_DESTRUCTURE_VEC) {
    AstNode *d = node->data.command.args[0];
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    for (uint32_t k = 0; k < d->data.destructure_vec.count; k++) {
      const char *nm = d->data.destructure_vec.names[k];
      uint32_t nl = d->data.destructure_vec.name_lens[k];
      if (nl == 1 && nm[0] == '_') continue;           /* wildcard */
      IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)k));
      IrVal ga[] = {cx->sp, v, idx};
      IrVal ev = emit_rt_call(cx, "jacl_index_get", ga, 3);
      env_define_marked(cx, nm, nl, d->scope_mark, ev, /*is_mut=*/0, /*is_cell=*/0);
      if (cx->failed) return 0;
    }
    return v;
  }

  /* Positional destructuring `def [a b …] V` — bind each name to V[i]. */
  if (hid == HEAD_DEF && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_COMMAND) {
    AstNode *tgt = node->data.command.args[0];
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    AstNode *toks[CG_MAX_PARAMS]; int nt = 0;
    if (tgt->data.command.head && nt < CG_MAX_PARAMS) toks[nt++] = tgt->data.command.head;
    for (uint32_t i = 0; i < tgt->data.command.arg_count && nt < CG_MAX_PARAMS; i++)
      toks[nt++] = tgt->data.command.args[i];
    for (int i = 0; i < nt; i++) {
      /* `..rest` (an AST_SPREAD token) binds the remaining elements V[i..] as a
       * fresh vector; it is the final pattern element. */
      if (toks[i]->type == AST_SPREAD && toks[i]->data.spread.expr) {
        AstNode *rn = toks[i]->data.spread.expr;
        const char *rnm = rn->type == AST_VAR_REF ? rn->data.var_ref.name
                        : rn->type == AST_LIT_STRING ? rn->data.lit_string.value : NULL;
        uint32_t rnl = rn->type == AST_VAR_REF ? rn->data.var_ref.length
                     : rn->type == AST_LIT_STRING ? rn->data.lit_string.length : 0;
        if (!rnm) { cx_fail(cx, "rest pattern needs a name"); return 0; }
        IrVal start = irb_const_i64(cx->f, cx->cur, jaclval_i32(i));
        IrVal big = irb_const_i64(cx->f, cx->cur, jaclval_i32(0x3fffffff));
        IrVal sa[] = {cx->sp, v, start, big};
        IrVal rest = emit_rt_call(cx, "jacl_vec_slice", sa, 4);
        env_define_marked(cx, rnm, rnl, rn->scope_mark, rest, 0, 0);
        break;
      }
      if (toks[i]->type != AST_LIT_STRING) { cx_fail(cx, "destructuring name must be a bare word"); return 0; }
      IrType sig[] = {IRB_I64, IRB_I64, IRB_I32};
      IrType r1[] = {IRB_I64};
      IrVal h = irb_const_i32(cx->f, cx->cur, 0);
      IrVal idx = irb_const_i32(cx->f, cx->cur, i);
      IrVal ga[] = {cx->sp, v, idx};
      IrVal elem = irb_call_import(cx->f, cx->cur, "jacl_vec_get", sig, 3, r1, 1, h, ga, 3);
      env_define_marked(cx, toks[i]->data.lit_string.value, toks[i]->data.lit_string.length,
                        toks[i]->scope_mark, elem, /*is_mut=*/0, /*is_cell=*/0);
    }
    return v;
  }

  if (hid == HEAD_DEF || hid == HEAD_MUT) {
    /* Optional leading type annotation — `def i64 x V` (scalar keyword) or
     * `def [Vec T] xs V` (compound) — is skipped: every value is a uniform
     * JaclVal here; the typer's inferred types drive unboxed lowering. */
    AstNode **bargs = node->data.command.args;
    uint32_t bargc = node->data.command.arg_count;
    uint32_t tshift = 0;
    if (bargc >= 3 && bargs[1]->type == AST_LIT_STRING) {
      if (bargs[0]->type == AST_COMMAND) tshift = 1;
      else if (bargs[0]->type == AST_LIT_STRING &&
               cg_is_type_prefix(bargs[0]->data.lit_string.value, bargs[0]->data.lit_string.length))
        tshift = 1;   /* `def i64 x V`, `def Point p V` (struct type prefix) */
    }
    const char *name; uint32_t len;
    if (bargc < 2 + tshift || !binding_ident(bargs[tshift], &name, &len)) {
      cx_fail(cx, "binding form needs a name and a value");
      return 0;
    }
    /* `def i64 x V` — the binding holds a raw, untagged 64-bit word (#106), so compile the
     * value straight to one rather than boxing it and immediately unboxing. */
    /* Slice 1a kept the raw representation to an *immutable* local inside a proc, because
     * `set` had no raw store. It does now (#94 item 2), so a `mut` takes it too — which is
     * the case that matters for speed: every loop accumulator is a `mut`, so until this
     * every loop-carried typed value round-tripped through the tagged form and its
     * arithmetic fell back to the dynamic tower. (That is the whole of why an annotated
     * `sieve` was 1.6x while an annotated `fib`, which carries nothing across an
     * assignment, was 3.2x.)
     *
     * Still excluded, and for the same reasons as before: a top-level binding is mirrored
     * into the global map, and a captured `mut` lives in a heap cell — both store a
     * JaclVal, so a value bound that way stays tagged until those paths learn raw words. */
    int decl_raw = tshift && bargs[0]->type == AST_LIT_STRING &&
                   bargs[0]->data.lit_string.length == 3 &&
                   !cx->at_top_level && !is_captured_name(cx, name, len);
    int decl_i64 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "i64", 3) == 0;
    /* `def`/`mut i32 x V` is raw only where the typer actually *proved* the value is an i32
     * (#114). The gate matters more here than it does for i64: i64's fallback crossing goes
     * through `jacl_i64_unbox`, which type-checks and hands back 0 for a non-number, whereas
     * narrowing a tagged value to i32 is a bare truncation — on a string binding that is the
     * low half of a pointer, re-tagged as a perfectly plausible integer. Silent garbage is
     * the one failure mode this representation must not have, so where the typer is unsure
     * the binding stays tagged. */
    int decl_i32 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "i32", 3) == 0 &&
                   bargs[tshift + 1]->inferred_type == TYPE_I32;
    /* `def`/`mut u32/u64 x V` — same trade, same gate (#119). The unsigned widths need the typer's
     * proof for the reason i32 does and more so: their tagged-to-raw crossing is a runtime
     * unbox, and handing it a string would return 0 rather than garbage, but 0 is still not
     * an answer. Where the typer is unsure the binding stays tagged (V7). */
    int decl_u32 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "u32", 3) == 0 &&
                   bargs[tshift + 1]->inferred_type == TYPE_U32;
    int decl_u64 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "u64", 3) == 0 &&
                   bargs[tshift + 1]->inferred_type == TYPE_U64;
    IrVal val;
    /* Which representation `val` arrives in — the binding's own reads dispatch on the slot's
     * `rep`, so a writer has to say what it is handing over. */
    uint8_t val_rep = decl_i64 ? REP_I64 : decl_i32 ? REP_I32
                    : decl_u32 ? REP_U32 : decl_u64 ? REP_U64 : REP_TAGGED;
    if (decl_i64) {
      val = compile_i64_tree(cx, bargs[tshift + 1]);
      if (cx->failed) return 0;
    } else if (decl_i32) {
      val = compile_i32_tree_raw(cx, bargs[tshift + 1]);
      if (cx->failed) return 0;
    } else if (decl_u32 || decl_u64) {
      val = compile_uint_tree_raw(cx, bargs[tshift + 1], decl_u32 ? 32 : 64);
      if (cx->failed) return 0;
    } else {
      cx->move_ok = 1;   /* the value goes straight into the binding */
      val = compile_expr(cx, bargs[tshift + 1]);
      if (cx->failed) return 0;
      /* `def f64 x V` — widen the value to the declared wide scalar so arithmetic on it
       * promotes past 32 bits. The `u64` case is the same fallback for a `u64` binding the
       * typer could *not* prove (a top-level or captured one, or a value of unproved type):
       * it stays tagged, and the `0x0F` tag is the only record that it means unsigned. That
       * tag is on its way out (#119 step 3) — a proved `u64` binding above now takes the raw
       * path and never acquires one. */
      if (tshift && bargs[0]->type == AST_LIT_STRING && bargs[0]->data.lit_string.length == 3) {
        const char *tw = bargs[0]->data.lit_string.value;
        int kind = !memcmp(tw, "u64", 3) ? 0x0F : !memcmp(tw, "f64", 3) ? 0x10 : 0;
        if (kind) {
          IrVal kc = irb_const_i64(cx->f, cx->cur, jaclval_i32(kind));
          IrVal wa[] = {cx->sp, val, kc};
          val = emit_rt_call(cx, "jacl_widen_to", wa, 3);
        }
      }
    }
    /* Re-declaring an existing mutable inside a proc rebinds it rather than block-
     * shadowing: `mut` is function-scoped, so `mut n 7` in an if-branch updates the
     * enclosing `n` (matching the reference VM, where a suspending proc's locals are
     * deduped state fields). Top-level redeclaration keeps its own path (the global
     * mirror); a same-name def is left to error via env_define. */
    uint32_t name_mark = bargs[tshift]->scope_mark;
    if (hid == HEAD_MUT && !cx->at_top_level) {
      Binding *ex = env_lookup_exact(cx, name, len, name_mark);
      if (ex && ex->is_mut) {
        /* The slot's representation is whatever its FIRST declaration chose; this
         * re-declaration's annotation (or lack of one) decides only how `val` arrives, so
         * the two can disagree and `bind_store` reconciles them. */
        bind_store(cx, ex, val, val_rep);
        return val;
      }
    }
    /* A module-scope top-level `mut` becomes one boxed cell, bound both locally and in
     * the global map, so the defining module and any importer (`use {x}`) share it —
     * `deref`/`reset` on either side see each other's writes (the reference's module box).
     * Bound before the plain/captured paths so it wins for a module program's globals. */
    if (cx->module_mode && hid == HEAD_MUT && cx->at_top_level && is_global_name(cx, name, len)) {
      IrVal ba[] = {cx->sp, val};
      IrVal box = emit_rt_call(cx, "jacl_box_new", ba, 2);
      env_define_marked(cx, name, len, name_mark, box, /*is_mut=*/1, /*is_cell=*/0);
      IrVal key = compile_string_literal(cx, name, len);
      IrVal ga[] = {cx->sp, key, box};
      (void)emit_rt_call(cx, "jacl_global_set", ga, 3);
      return box;
    }
    /* A top-level `mut` some proc reads or sets lives in the global map only (jacl #168): no local
     * or cell, so top-level code and its closures reach it through the map as the procs do, and a
     * write on either side is seen by the other. (See mark_proc_global_refs.) */
    if (hid == HEAD_MUT && cx->at_top_level && is_shared_global(cx, name, len)) {
      IrVal key = compile_string_literal(cx, name, len);
      IrVal ga[] = {cx->sp, key, val};
      (void)emit_rt_call(cx, "jacl_global_set", ga, 3);
      return val;
    }
    /* A `mut` captured by a closure is boxed in a heap cell so the mutation is
     * shared; `def` (immutable) and uncaptured `mut` stay plain SSA values. */
    if (hid == HEAD_MUT && is_captured_name(cx, name, len)) {
      IrVal a[] = {cx->sp, val};
      IrVal cell = emit_rt_call(cx, "jacl_cell_new", a, 2);
      env_define_marked(cx, name, len, name_mark, cell, /*is_mut=*/1, /*is_cell=*/1);
    } else {
      env_define_marked(cx, name, len, name_mark, val, hid == HEAD_MUT, /*is_cell=*/0);
      if ((decl_i64 || decl_i32 || decl_u32 || decl_u64) && !cx->failed) {
        Binding *nb = env_lookup_marked(cx, name, len, name_mark);   /* an untagged word, not a JaclVal */
        if (nb) nb->rep = decl_i64 ? REP_I64 : decl_i32 ? REP_I32
                        : decl_u32 ? REP_U32 : REP_U64;
      }
      /* Carry a typed-collection stamp onto the binding: from the def's own
       * annotation (`def [Arr T] a V`) or from a typed constructor value
       * (`def a [[Arr T] …]` — the ctor's head IS the annotation). */
      AstNode *annsrc = NULL;
      if (tshift && bargs[0]->type == AST_COMMAND) annsrc = bargs[0];
      else if (bargs[tshift + 1]->type == AST_COMMAND &&
               bargs[tshift + 1]->data.command.head &&
               bargs[tshift + 1]->data.command.head->type == AST_COMMAND)
        annsrc = bargs[tshift + 1]->data.command.head;
      if (annsrc) {
        AstNode *tt = ann_elem_type(annsrc);
        if (tt) bind_annotate(cx, name, len, tt->data.lit_string.value,
                              tt->data.lit_string.length, buf_ann_size(annsrc));
      }
    }
    /* A top-level binding mirrors into the module-global map so procs/closures see it. */
    if (cx->at_top_level && is_global_name(cx, name, len)) {
      IrVal key = compile_string_literal(cx, name, len);
      IrVal ga[] = {cx->sp, key, val};
      (void)emit_rt_call(cx, "jacl_global_set", ga, 3);
    }
    return val;
  }
  if (hid == HEAD_SET) {
    /* `set $b->7 V` — indexed in-place element mutation (buf/arr). */
    if (node->data.command.arg_count == 2 && node->data.command.args[0]->type == AST_COMMAND &&
        node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
        node->data.command.args[0]->data.command.arg_count == 2 &&
        node->data.command.args[0]->data.command.args[1]->type == AST_LIT_INT) {
      AstNode *dot = node->data.command.args[0];
      int spm = pin_mark(cx);
      (void)pin_push(cx, compile_expr(cx, dot->data.command.args[0]));
      if (cx->failed) return 0;
      (void)pin_push(cx, lit_int_node(cx, dot->data.command.args[1]));
      IrVal val = compile_expr(cx, node->data.command.args[1]);
      if (cx->failed) return 0;
      IrVal bv = pin_get(cx, spm), idx = pin_get(cx, spm + 1);
      pin_release(cx, spm, 2);
      IrVal a[] = {cx->sp, bv, idx, val};
      return emit_rt_call(cx, "jacl_arr_set_at", a, 4);
    }
    /* `set $b->$k V` — dynamic dot target (index or struct field). */
    if (node->data.command.arg_count == 2 && node->data.command.args[0]->type == AST_COMMAND &&
        node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
        node->data.command.args[0]->data.command.arg_count == 2 &&
        node->data.command.args[0]->data.command.args[1]->type != AST_LIT_STRING &&
        node->data.command.args[0]->data.command.args[1]->type != AST_LIT_INT) {
      AstNode *dot = node->data.command.args[0];
      AstNode *ops[3] = {dot->data.command.args[0], dot->data.command.args[1],
                         node->data.command.args[1]};
      IrVal ov[3];
      if (!compile_operands(cx, ops, 3, ov)) return 0;
      IrVal a[] = {cx->sp, ov[0], ov[1], ov[2]};
      return emit_rt_call(cx, "jacl_dot_dyn_set", a, 4);
    }
    /* `set $ctx->field V` — the ambient context is a map (not a struct), so route
     * to jacl_ctx_set_field, which updates the runtime-global ctx in place (so a
     * later `$ctx->field` read observes it). Only when `ctx` is the ambient keyword
     * (no local binding shadows it). */
    if (node->data.command.arg_count == 2 && node->data.command.args[0]->type == AST_COMMAND &&
        node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
        node->data.command.args[0]->data.command.arg_count == 2 &&
        node->data.command.args[0]->data.command.args[1]->type == AST_LIT_STRING &&
        node->data.command.args[0]->data.command.args[0]->type == AST_VAR_REF &&
        node->data.command.args[0]->data.command.args[0]->data.var_ref.length == 3 &&
        memcmp(node->data.command.args[0]->data.command.args[0]->data.var_ref.name, "ctx", 3) == 0 &&
        !env_lookup(cx, "ctx", 3)) {
      AstNode *dot = node->data.command.args[0];
      int cpm = pin_push(cx, compile_string_literal(cx, dot->data.command.args[1]->data.lit_string.value,
                                                    dot->data.command.args[1]->data.lit_string.length));
      IrVal val = compile_expr(cx, node->data.command.args[1]);
      if (cx->failed) return 0;
      IrVal fname = pin_get(cx, cpm);
      pin_drop(cx, cpm);
      IrVal a[] = {cx->sp, fname, val};
      return emit_rt_call(cx, "jacl_ctx_set_field", a, 3);
    }
    /* `set $p->x V` — in-place struct field mutation. */
    if (node->data.command.arg_count == 2 && node->data.command.args[0]->type == AST_COMMAND &&
        node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
        node->data.command.args[0]->data.command.arg_count == 2 &&
        node->data.command.args[0]->data.command.args[1]->type == AST_LIT_STRING) {
      AstNode *dot = node->data.command.args[0];
      int fpm = pin_mark(cx);
      (void)pin_push(cx, compile_expr(cx, dot->data.command.args[0]));
      if (cx->failed) return 0;
      (void)pin_push(cx, compile_string_literal(cx, dot->data.command.args[1]->data.lit_string.value,
                                                dot->data.command.args[1]->data.lit_string.length));
      IrVal val = compile_expr(cx, node->data.command.args[1]);
      if (cx->failed) return 0;
      IrVal sv = pin_get(cx, fpm), fname = pin_get(cx, fpm + 1);
      pin_release(cx, fpm, 2);
      IrVal a[] = {cx->sp, sv, fname, val};
      return emit_rt_call(cx, "jacl_struct_put", a, 4);
    }
    const char *name; uint32_t len;
    if (!binding_name(cx, node, &name, &len)) return 0;
    uint32_t set_mark = node->data.command.args[0]->scope_mark;
    /* A raw binding keeps its representation across the assignment (#94 item 2): compile the
     * RHS straight to a raw word rather than boxing it here and unboxing on the next read,
     * so a typed accumulator stays unboxed through a loop and its arithmetic stays native.
     *
     * Gated on the typer having proved the RHS is the slot's type, which is the same gate
     * the declaration used — and not merely belt-and-braces: #115's commitment-site rule
     * already refuses a `dyn` RHS here, so a mismatch means the typer was unsure, and V7
     * says an unsure value stays tagged. The fallback converts on the way in, which is what
     * a read of a tagged binding does today, so it is no worse than before for that case.
     *
     * The rep is read BEFORE compiling: the raw tree compilers push pins, and a pin push can
     * reallocate `cx->locals` and invalidate a `Binding *`, so the binding is looked up
     * again afterwards (as this path already did). */
    uint8_t srep = REP_TAGGED;
    {
      Binding *pre = env_lookup_marked(cx, name, len, set_mark);
      if (pre && !pre->is_cell && pre->rep != REP_TAGGED &&
          node->data.command.args[1]->inferred_type == type_for_rep(pre->rep))
        srep = pre->rep;
    }
    IrVal val;
    switch (srep) {
      case REP_I64: val = compile_i64_tree(cx, node->data.command.args[1]); break;
      case REP_I32: val = compile_i32_tree_raw(cx, node->data.command.args[1]); break;
      case REP_U32: val = compile_uint_tree_raw(cx, node->data.command.args[1], 32); break;
      case REP_U64: val = compile_uint_tree_raw(cx, node->data.command.args[1], 64); break;
      default:
        cx->move_ok = 1;   /* the value goes straight into the binding */
        val = compile_expr(cx, node->data.command.args[1]);
        break;
    }
    if (cx->failed) return 0;
    Binding *bd = env_lookup_marked(cx, name, len, set_mark);
    if (!bd) {
      /* `set` of a top-level (module-global) binding: write the global map. A global is
       * never raw (`decl_raw` excludes top level), so `val` is tagged here. */
      if (is_global_name(cx, name, len)) {
        IrVal key = compile_string_literal(cx, name, len);
        IrVal a[] = {cx->sp, key, val};
        return emit_rt_call(cx, "jacl_global_set", a, 3);
      }
      cx_failf(cx, "codegen: set of undefined variable '%.*s'", name, len); return 0;
    }
    if (!bd->is_mut) { cx_failf(cx, "codegen: cannot mutate immutable binding '%.*s'", name, len); return 0; }
    bind_store(cx, bd, val, srep);
    /* Like the `def`/`mut` forms above, a raw binding's assignment has a raw word as its
     * expression value. Statement position discards it, and a raw store has no bit for an
     * error flag anyway (V6) — the tree compiler already turned any failure into the branch
     * out of this statement, so there is nothing for a consumer to inspect. */
    return val;
  }

  /* Vector literal `[vec e0 e1 …]` → empty + push each element. */
  if (hid == HEAD_VEC) {
    IrVal empty[] = {cx->sp};
    IrVal acc = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
      /* `..$xs` splices the vector's elements, as into a variadic call's rest vector. */
      AstNode *an = node->data.command.args[i];
      int spread = an->type == AST_SPREAD;
      IrVal e = compile_elem_pinned(cx, spread ? an->data.spread.expr : an, &acc);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, acc, e};
      acc = emit_rt_call(cx, spread ? "jacl_vec_concat" : "jacl_vec_push", a, 3);
    }
    return acc;
  }
  /* Map literal `[map k0 v0 k1 v1 …]` → empty + set each pair. */
  if (hid == HEAD_MAP) {
    if (node->data.command.arg_count % 2 != 0) {
      char msg[128];
      snprintf(msg, sizeof msg,
               "builtin 'map' expects an even number of arguments but got %u",
               node->data.command.arg_count);
      cx_fail(cx, msg);
      return 0;
    }
    IrVal empty[] = {cx->sp};
    IrVal acc = emit_rt_call(cx, "jacl_map_empty", empty, 1);
    for (uint32_t i = 0; i + 1 < node->data.command.arg_count; i += 2) {
      int pin = pin_push(cx, acc);
      IrVal kv[2];
      if (!compile_operands(cx, node->data.command.args + i, 2, kv)) return 0;
      acc = pin_get(cx, pin);
      pin_drop(cx, pin);
      IrVal a[] = {cx->sp, acc, kv[0], kv[1]};
      acc = emit_rt_call(cx, "jacl_map_set", a, 4);
    }
    return acc;
  }
  /* `[length X]` → jacl_len (string / vec / map). */
  if (hid == HEAD_LENGTH && node->data.command.arg_count == 1) {
    IrVal v = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_len", a, 2);
  }
  /* `[concat a b …]` — variadic (0..N args), single-allocation for 3+ args (#336). */
  if (hid == HEAD_CONCAT) {
    uint32_t argc = node->data.command.arg_count;
    if (argc == 0) return compile_string_literal(cx, "", 0);
    if (argc == 1) {
      IrVal v = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, v};
      return emit_rt_call(cx, "jacl_str_concat_one", a, 2);
    }
    if (argc == 2) {
      IrVal acc = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      IrVal s = compile_elem_pinned(cx, node->data.command.args[1], &acc);
      if (cx->failed) return 0;
      return emit_binop_call(cx, "jacl_str_concat", acc, s);
    }
    /* Chunk into single-alloc batches of at most 32 args so operand pinning never crowds IRB_MAX_FRAME. */
    IrVal acc = 0;
    uint32_t pos = 0;
    while (pos < argc) {
      uint32_t take = argc - pos;
      uint32_t max_chunk = acc ? 31u : 32u;
      if (take > max_chunk) take = max_chunk;
      uint32_t total = take + (acc ? 1u : 0u);
      IrVal ops[32];
      int mark = pin_mark(cx);
      int mv = cx->move_ok_here;
      uint32_t idx = 0;
      if (acc) {
        (void)pin_push(cx, acc);
        idx = 1;
      }
      for (uint32_t i = 0; i < take; i++) {
        cx->move_ok = mv;
        (void)pin_push(cx, compile_expr(cx, node->data.command.args[pos + i]));
        if (cx->failed) { pin_release(cx, mark, (int)(idx + i + 1)); return 0; }
      }
      for (uint32_t i = 0; i < total; i++) ops[i] = pin_get(cx, mark + (int)i);
      pin_release(cx, mark, (int)total);
      uint32_t frame_bytes = ((2u + total) * 8u + 15u) & ~15u;
      IrVal frame_ptr = cx->sp;
      IrVal callee_sp = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, cx->sp,
                                   irb_const_i64(cx->f, cx->cur, (int64_t)frame_bytes));
      for (uint32_t i = 0; i < total; i++) {
        irb_store(cx->f, cx->cur, IRB_STORE_I64, frame_ptr, ops[i], (uint64_t)(16u + i * 8u), 3);
      }
      IrVal a[] = {callee_sp, frame_ptr, irb_const_i64(cx->f, cx->cur, (int64_t)total)};
      acc = emit_rt_call(cx, "jacl_str_concat_n", a, 3);
      pos += take;
    }
    return acc;
  }
  *handled = 0;
  return 0;
}

/* One group of `compile_expr`'s AST_COMMAND dispatch, split out of it so each emitted function
 * stays under the browser host's per-function optimizer limit (temen#1384: the ~0.75 MB body
 * TurboFan zone-OOMs on, and the 512 KB cap the playground sets to keep it interpreted). Pure
 * extraction — every guard body is byte-for-byte what it was inline, `return`s included.
 *
 * Handles binary runtime ops, extern and user-proc calls, stream forms (collect/transform/filter/take),
 * pointer ops, and first/count.
 *
 * `*handled` is 1 when one of this group's guards matched (the return value is then the compiled
 * value), 0 when none did and the caller must fall through to the next group. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static IrVal compile_cmd_call_forms(Cx *cx, AstNode *node, uint8_t hid, int *handled) {
  *handled = 1;
  const char *fn = binary_runtime_fn(hid);
  if (fn) {
    uint32_t argc = node->data.command.arg_count;
    AstNode **args = node->data.command.args;
    /* Operator spread `[+ ..$v]` — fold the operator over the collection at runtime
     * (the element count is dynamic). Arithmetic operators only. */
    if (argc == 1 && args[0]->type == AST_SPREAD) {
      int opid = hid == HEAD_PLUS ? 0 : hid == HEAD_MINUS ? 1 : hid == HEAD_STAR ? 2
               : hid == HEAD_SLASH ? 3 : hid == HEAD_PERCENT ? 4 : -1;
      if (opid >= 0) {
        IrVal v = compile_expr(cx, args[0]->data.spread.expr);
        if (cx->failed) return 0;
        IrVal oc = irb_const_i64(cx->f, cx->cur, jaclval_i32(opid));
        IrVal a[] = {cx->sp, v, oc};
        return emit_rt_call(cx, "jacl_vec_reduce", a, 3);
      }
    }
    /* Unary minus `[- x]` — negate via `0 - x`, so it inherits jacl_sub's full
     * numeric promotion (i32 → i64 on overflow, f64, …) instead of an i32-only path. */
    if (argc == 1 && hid == HEAD_MINUS) {
      IrVal x = compile_expr(cx, args[0]);
      if (cx->failed) return 0;
      IrVal zero = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
      return emit_binop_call(cx, "jacl_sub", zero, x);
    }
    if (argc < 2) {
      AstNode *h = node->data.command.head;
      if (h && h->type == AST_LIT_STRING) {
        char msg[128];
        snprintf(msg, sizeof msg, "builtin '%.*s' expects 2 arguments but got %u",
                 (int)h->data.lit_string.length, h->data.lit_string.value, argc);
        cx_fail(cx, msg);
      } else {
        cx_fail(cx, "operator needs at least 2 arguments");
      }
      return 0;
    }
    /* Type-driven: native i32 arithmetic when the typer proved i32 (boxed once). */
    if (i32_arith(node)) return compile_i32_tree(cx, node);
    /* ...the unsigned widths likewise, on the real unsigned opcodes (#119). */
    { int uw = uint_width(node);
      if (uw && uint_arith(node, uw)) return compile_uint_tree(cx, node, uw); }
    /* ...and a native comparison when it proved both operands the same integer width (#94). */
    { int uns; int cw = typed_cmp_width(node, &uns);
      if (cw) return compile_typed_cmp(cx, node, cw, uns); }
    /* Dynamic fold. The accumulator is pinned across each operand's compilation: an operand
     * (an `[if …]`, or a nested guarded binop) may leave the current block, which would
     * strand a value computed before it. With that in hand the operands inherit this node's
     * move permission — the fold can absorb their block moves. */
    int mv = cx->move_ok_here;
    cx->move_ok = mv;
    IrVal acc = compile_expr(cx, args[0]);
    if (cx->failed) return 0;
    for (uint32_t i = 1; i < argc; i++) {
      int pin = pin_push(cx, acc);
      cx->move_ok = mv;
      IrVal rhs = compile_expr(cx, args[i]);
      if (cx->failed) return 0;
      acc = pin_get(cx, pin);
      pin_drop(cx, pin);
      acc = emit_binop_guarded(cx, mv, fn, acc, rhs);
    }
    return acc;
  }

  /* A call to a user-defined proc (matched by name — may collide with a builtin
   * head id like `count`, which we route to the user proc). */
  AstNode *head = node->data.command.head;
  /* A call to a declared extern (FFI): resolve to a C-ABI `call.import`. Checked before
   * user procs — an extern name can't collide with a proc (both live in one namespace). */
  if (head && head->type == AST_LIT_STRING) {
    EDef *e = edef_lookup(cx, head->data.lit_string.value, head->data.lit_string.length);
    if (e) return emit_extern_call(cx, e, node);
  }
  if (head && head->type == AST_LIT_STRING) {
    Proc *p = proc_lookup(cx, head->data.lit_string.value, head->data.lit_string.length);
    if (p) {
      uint32_t argc = node->data.command.arg_count;
      /* Variadic proc `[f a b c]` (proc has `..rest`): pass the fixed params
       * directly and pack the trailing args into the rest vector. */
      if (!p->is_generator && p->variadic) {
        if ((int)argc < p->fixed_arity) {
          char msg[160];
          snprintf(msg, sizeof msg, "proc '%.*s' expects at least %d arguments but got %u",
                   (int)head->data.lit_string.length, head->data.lit_string.value,
                   p->fixed_arity, argc);
          cx_fail(cx, msg);
          return 0;
        }
        IrVal cargs[1 + CG_MAX_PARAMS];
        if (p->fixed_arity &&
            !compile_operands(cx, node->data.command.args, (uint32_t)p->fixed_arity, cargs + 1))
          return 0;
        /* The fixed arguments must survive the rest vector's construction, which compiles
         * more operands. */
        int pmv = pin_mark(cx);
        for (int i = 0; i < p->fixed_arity; i++) (void)pin_push(cx, cargs[1 + i]);
        IrVal ve[] = {cx->sp};
        IrVal rest = emit_rt_call(cx, "jacl_vec_empty", ve, 1);
        for (uint32_t i = (uint32_t)p->fixed_arity; i < argc; i++) {
          AstNode *an = node->data.command.args[i];
          if (an->type == AST_SPREAD) {
            /* `..$xs` at the call site — splice the collection's elements into the rest
             * vector rather than pushing the collection itself. */
            IrVal sv = compile_elem_pinned(cx, an->data.spread.expr, &rest);
            if (cx->failed) return 0;
            IrVal ca[] = {cx->sp, rest, sv};
            rest = emit_rt_call(cx, "jacl_vec_concat", ca, 3);
          } else {
            IrVal e = compile_elem_pinned(cx, an, &rest);
            if (cx->failed) return 0;
            IrVal pa[] = {cx->sp, rest, e};
            rest = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          }
        }
        for (int i = 0; i < p->fixed_arity; i++) cargs[1 + i] = pin_get(cx, pmv + i);
        pin_release(cx, pmv, p->fixed_arity);
        cargs[0] = cx->sp;
        cargs[1 + p->fixed_arity] = rest;
        emit_trace_line(cx, node->start.line);
        return irb_call(cx->f, cx->cur, p->func, cargs, p->fixed_arity + 2);
      }
      /* Spread into a fixed-arity proc `[add3 ..$v]` — the single spread supplies
       * all N params by index (v[0..N)); the runtime index-get errors if v is short. */
      if (!p->is_generator && argc == 1 &&
          node->data.command.args[0]->type == AST_SPREAD) {
        IrVal vec = compile_expr(cx, node->data.command.args[0]->data.spread.expr);
        if (cx->failed) return 0;
        IrVal cargs[1 + CG_MAX_PARAMS];
        cargs[0] = cx->sp;
        for (int i = 0; i < p->arity && i < CG_MAX_PARAMS; i++) {
          IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32(i));
          IrVal ga[] = {cx->sp, vec, idx};
          cargs[1 + i] = emit_rt_call(cx, "jacl_index_get", ga, 3);
        }
        emit_trace_line(cx, node->start.line);
        return irb_call(cx->f, cx->cur, p->func, cargs, p->arity + 1);
      }
      if ((int)argc != p->arity) {
        {
          char msg[160];
          snprintf(msg, sizeof msg, "proc '%.*s' expects %d arguments but got %u",
                   (int)head->data.lit_string.length, head->data.lit_string.value,
                   p->arity, argc);
          cx_fail(cx, msg);
        }
        return 0;
      }
      /* A by-value `[Buf N T]` param rejects a differently-sized buffer argument. */
      if (!check_buf_arg_sizes(cx, p, node)) return 0;
      /* A generator proc-call constructs a generator object (a fiber over the
       * function), not a direct call: jacl_gen_new(ref.func, arg). */
      if (p->is_generator) {
        IrVal fnref = irb_ref_func(cx->f, cx->cur, p->func);
        IrVal fnref64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, fnref);
        IrVal arg;
        if (argc <= 1) {
          arg = (argc == 1) ? compile_expr(cx, node->data.command.args[0])
                            : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
          if (cx->failed) return 0;
        } else {
          /* Multi-parameter generator: the fiber ABI carries a single resume arg, so pack
           * the N args into one vector — the fiber's prologue unpacks it into the params. */
          IrVal empty[] = {cx->sp};
          IrVal vec = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
          for (uint32_t gi = 0; gi < argc; gi++) {
            IrVal e = compile_elem_pinned(cx, node->data.command.args[gi], &vec);
            if (cx->failed) return 0;
            IrVal pa[] = {cx->sp, vec, e};
            vec = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          }
          arg = vec;
        }
        IrVal a[] = {cx->sp, fnref64, arg};
        return emit_rt_call(cx, "jacl_gen_new", a, 3);
      }
      /* Raw entry (#94 slice 2a/2b). */
      IrVal raw2[2];
      int rawk = emit_raw_call(cx, node, p, raw2);
      if (cx->failed) return 0;
      if (rawk == 1) return raw2[0];
      if (rawk == 2) {
        /* A raw return arriving in a dyn context: re-box the value, unless the error word
         * says there is no value. Branchless — see emit_select_nonzero. */
        IrVal boxed = emit_box_raw(cx, p->rawret, raw2[0]);
        return emit_select_nonzero(cx, raw2[1], raw2[1], boxed);
      }
      IrVal args[1 + CG_MAX_PARAMS];
      if (argc && !compile_operands(cx, node->data.command.args, argc, args + 1)) return 0;
      args[0] = cx->sp; /* data-SP ABI: thread sp as the leading argument */
      emit_trace_line(cx, node->start.line);  /* record the call site on the caller frame */
      return irb_call(cx->f, cx->cur, p->func, args, (int)argc + 1);
    }
  }

  /* Calling a named BINDING that holds a closure (`def f [\\ …]; [f x]`): the head
   * word resolves in the environment (no proc matched above) → closure call. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING) {
    Binding *hb = env_lookup_marked(cx, node->data.command.head->data.lit_string.value,
                                    node->data.command.head->data.lit_string.length,
                                    node->data.command.head->scope_mark);
    if (hb) {
      IrVal cval = hb->value;
      if (hb->is_cell) { IrVal a[] = {cx->sp, cval}; cval = emit_rt_call(cx, "jacl_cell_get", a, 2); }
      return emit_guarded_closure_call(cx, cval, node->data.command.head, node->data.command.args, node->data.command.arg_count);
    }
    /* At a REPL, an earlier line's proc is a closure in the global map (temen_codegen_repl). */
    const char *gn = node->data.command.head->data.lit_string.value;
    uint32_t gl = node->data.command.head->data.lit_string.length;
    if (cx->repl && is_global_name(cx, gn, gl)) {
      IrVal key = compile_string_literal(cx, gn, gl);
      IrVal a[] = {cx->sp, key};
      IrVal cval = emit_rt_call(cx, "jacl_global_get", a, 2);
      return emit_guarded_closure_call(cx, cval, node->data.command.head, node->data.command.args, node->data.command.arg_count);
    }
  }

  /* Streams, EAGER for now: [collect S] / [transform S C] / [filter S C] evaluate
   * to a vector immediately (the corpus collects lazily-built pipelines right
   * away, so eager evaluation is output-equivalent; true laziness is a later
   * pass). S may be a generator call, a nested transform/filter, or vec-like. */
  if (hid == HEAD_COLLECT || hid == HEAD_TRANSFORM || hid == HEAD_FILTER) {
    uint32_t want = (hid == HEAD_COLLECT) ? 1 : 2;
    AstNode *h = node->data.command.head;
    if (node->data.command.arg_count != want && h && h->type == AST_LIT_STRING) {
      char msg[128];
      snprintf(msg, sizeof msg, "builtin '%.*s' expects %u argument%s but got %u",
               (int)h->data.lit_string.length, h->data.lit_string.value,
               want, want == 1 ? "" : "s", node->data.command.arg_count);
      cx_fail(cx, msg);
      return 0;
    }
  }
  if ((hid == HEAD_COLLECT && node->data.command.arg_count == 1) ||
      ((hid == HEAD_TRANSFORM || hid == HEAD_FILTER) && node->data.command.arg_count == 2)) {
    AstNode *srcn = node->data.command.args[0];
    /* Compile the SOURCE before the closure. A source that is itself a multi-block
     * stream expression (nested filter/transform, or a generator drain) leaves the
     * cursor in a later block; a closure compiled first would be an SSA value from an
     * earlier block, invalid there (block-local SSA) — the frame would carry garbage. */
    IrVal src;
    int is_gen = 0;
    if (generator_call(cx, srcn)) {
      src = compile_expr(cx, srcn);        /* jacl_gen_new(...) */
      is_gen = 1;
    } else {
      src = compile_expr(cx, srcn);        /* vec-like (incl. nested eager stream) */
    }
    if (cx->failed) return 0;
    IrVal clo = 0;
    if (hid != HEAD_COLLECT) {
      int pin = pin_push(cx, src);
      clo = compile_expr(cx, node->data.command.args[1]);
      src = pin_get(cx, pin);
      pin_drop(cx, pin);
      if (cx->failed) return 0;
    }
    IrVal result;
    if (hid == HEAD_COLLECT && !is_gen) {
      /* A channel read end's bytes as a string; a vec is itself. */
      IrVal ca[] = {cx->sp, src};
      result = emit_rt_call(cx, "jacl_collect", ca, 2);
    } else if ((hid == HEAD_FILTER || hid == HEAD_TRANSFORM) && !is_gen) {
      /* filter/transform over a non-generator source dispatch on runtime type: a map
       * builds a map (2-param key/value callback), else a vec. */
      result = compile_filter_transform(cx, src, clo, hid == HEAD_FILTER);
    } else {
      result = stream_into_vec(cx, src, is_gen, clo, hid == HEAD_FILTER);
    }
    if (cx->failed) return 0;
    /* Stamp the materialized vector as a typed vec when the underlying stream is typed
     * (a `[Stream T]` generator). jacl_tvec_mark only re-tags a plain vec, so a map
     * result or an already-typed source vec passes through unchanged (idempotent). */
    if (expr_is_typed_stream(cx, node)) {
      IrVal ta[] = {cx->sp, result};
      result = emit_rt_call(cx, "jacl_tvec_mark", ta, 2);
    }
    return result;
  }

  /* `[take SRC N]` — first N elements of a stream, eagerly. A generator source is
   * drained into a vector first (finite corpus generators), then sliced to N; a
   * vec-like source is sliced directly. Result is a vector (an eager stream). */
  if (hid == HEAD_TAKE && node->data.command.arg_count == 2) {
    IrVal src;
    if (generator_call(cx, node->data.command.args[0])) {
      IrVal g = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      src = stream_into_vec(cx, g, /*is_gen=*/1, /*clo=*/0, /*is_filter=*/0);
    } else {
      src = compile_expr(cx, node->data.command.args[0]);
    }
    if (cx->failed) return 0;
    int tkpm = pin_push(cx, src);
    IrVal n = compile_expr(cx, node->data.command.args[1]);
    src = pin_get(cx, tkpm);
    pin_drop(cx, tkpm);
    if (cx->failed) return 0;
    IrVal zero = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
    IrVal a[] = {cx->sp, src, zero, n};
    return emit_rt_call(cx, "jacl_vec_slice", a, 4);
  }

  /* Typed pointers. `[ptr-null [Ptr T]]` is a null (0) address; `[ptr-cast [Ptr T]
   * $addr]` wraps a u64 address; both carry the pointee type name `T` so the value
   * prints `Ptr<T>(0xADDR)`. `[ptr-addr $p]` recovers the raw address. The name comes
   * from the `[Ptr T]` annotation (args[0]): a bracket command whose sole arg is T. */
  if ((hid == HEAD_PTR_NULL && node->data.command.arg_count == 1) ||
      (hid == HEAD_PTR_CAST && node->data.command.arg_count == 2)) {
    AstNode *ptr_ty = node->data.command.args[0];
    const char *pn = "?"; uint32_t pnl = 1;
    if (ptr_ty->type == AST_COMMAND && ptr_ty->data.command.arg_count >= 1 &&
        ptr_ty->data.command.args[0]->type == AST_LIT_STRING) {
      pn = ptr_ty->data.command.args[0]->data.lit_string.value;
      pnl = ptr_ty->data.command.args[0]->data.lit_string.length;
    }
    IrVal addr = (hid == HEAD_PTR_NULL) ? irb_const_i64(cx->f, cx->cur, jaclval_i32(0))
                                        : compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    IrVal name = compile_string_literal(cx, pn, pnl);
    IrVal a[] = {cx->sp, addr, name};
    return emit_rt_call(cx, "jacl_ptr_cast", a, 3);
  }
  if (hid == HEAD_PTR_ADDR && node->data.command.arg_count == 1) {
    IrVal v = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_ptr_addr", a, 2);
  }
  /* `[addr $buf->i]` — a fat pointer { base, offset } over a buffer element. The
   * arg is a dot access `[. base idx]`; take base + index and build the pointer. */
  if (hid == HEAD_ADDR && node->data.command.arg_count == 1 &&
      node->data.command.args[0]->type == AST_COMMAND &&
      node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
      node->data.command.args[0]->data.command.arg_count == 2) {
    AstNode *dot = node->data.command.args[0];
    int apm = pin_push(cx, compile_expr(cx, dot->data.command.args[0]));
    if (cx->failed) return 0;
    AstNode *ixn = dot->data.command.args[1];
    IrVal idx = (ixn->type == AST_LIT_INT) ? lit_int_node(cx, ixn)
                                           : compile_expr(cx, ixn);
    if (cx->failed) return 0;
    IrVal base = pin_get(cx, apm);
    pin_drop(cx, apm);
    IrVal a[] = {cx->sp, base, idx};
    return emit_rt_call(cx, "jacl_addr_of", a, 3);
  }

  /* `[first SRC]` / `[count SRC]` — the first element / element count of a stream.
   * A generator source is drained into a vector first (finite corpus generators). */
  if ((hid == HEAD_FIRST || hid == HEAD_COUNT) && node->data.command.arg_count == 1) {
    IrVal src;
    if (generator_call(cx, node->data.command.args[0])) {
      IrVal g = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      src = stream_into_vec(cx, g, /*is_gen=*/1, /*clo=*/0, /*is_filter=*/0);
    } else {
      src = compile_expr(cx, node->data.command.args[0]);
    }
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, src};
    return emit_rt_call(cx, hid == HEAD_FIRST ? "jacl_first" : "jacl_len", a, 2);
  }

  /* Mutable-array constructor: `[[Arr T] e0 e1 …]` (typed head — element type is
   * dynamic for now) and the untyped literal `[arr e0 e1 …]`. */
  {
    AstNode *h2 = node->data.command.head;
    int is_arr_ctor = (hid == HEAD_ARR);
    int32_t bufn = -1;
    int is_vec_ctor = 0, is_map_ctor = 0;
    if (!is_arr_ctor && h2 && h2->type == AST_COMMAND && h2->data.command.head &&
        h2->data.command.head->type == AST_LIT_STRING &&
        h2->data.command.head->data.lit_string.length == 3) {
      if (memcmp(h2->data.command.head->data.lit_string.value, "Arr", 3) == 0) is_arr_ctor = 1;
      else if (memcmp(h2->data.command.head->data.lit_string.value, "Vec", 3) == 0) is_vec_ctor = 1;
      else if (memcmp(h2->data.command.head->data.lit_string.value, "Map", 3) == 0) is_map_ctor = 1;
    }
    if (!is_arr_ctor && !is_vec_ctor && !is_map_ctor) bufn = buf_ann_size(h2);
    if (is_map_ctor) {
      /* `[[Map K V] k0 v0 k1 v1 …]` — a typed map literal (element types are
       * carried typer-side; codegen builds the dynamic map, checking arity). */
      if (node->data.command.arg_count % 2 != 0) {
        cx_fail(cx, "typed map literal needs an even number of arguments (key value …)");
        return 0;
      }
      IrVal ea[] = {cx->sp};
      IrVal acc = emit_rt_call(cx, "jacl_map_empty", ea, 1);
      for (uint32_t i = 0; i + 1 < node->data.command.arg_count; i += 2) {
        int pin = pin_push(cx, acc);
        IrVal kv[2];
        if (!compile_operands(cx, node->data.command.args + i, 2, kv)) return 0;
        acc = pin_get(cx, pin);
        pin_drop(cx, pin);
        IrVal pa[] = {cx->sp, acc, kv[0], kv[1]};
        acc = emit_rt_call(cx, "jacl_map_set", pa, 4);
      }
      return acc;
    }
    if (is_vec_ctor) {
      /* `[[Vec T] e0 e1 …]` — a persistent vector with literal element checks. */
      AstNode *vtt = ann_elem_type(h2);
      IrVal ea[] = {cx->sp};
      IrVal acc = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        if (vtt && !check_elem_literal(cx, node->data.command.args[i],
                                       vtt->data.lit_string.value, vtt->data.lit_string.length))
          return 0;
        IrVal e = compile_elem_pinned(cx, node->data.command.args[i], &acc);
        if (cx->failed) return 0;
        IrVal pa[] = {cx->sp, acc, e};
        acc = emit_rt_call(cx, "jacl_vec_push", pa, 3);
      }
      return acc;
    }
    if (bufn >= 0) {
      /* `[[Buf N T] e0 e1 …]`: fixed length N — given elements, rest zero-by-type
       * (nested `[Buf M U]` elements get fresh zero inner buffers, recursively). */
      AstNode *btt = ann_elem_type(h2);           /* scalar element name (for checks) */
      AstNode *bnode = ann_elem_node(h2);         /* element type node (incl. compound) */
      uint32_t given = node->data.command.arg_count;
      int32_t fdims[CG_MAX_BUF_DIMS]; int fndims;
      int fcode = buf_flat_dims(h2, fdims, &fndims);
      if (fcode >= 0 && fndims > 1) {
        /* Nested scalar-leaf literal -> one flat blob, filled recursively (row-major);
         * missing sub-buffers / trailing elements stay zero. */
        IrVal av = emit_fbuf_ctor(cx, fcode, fdims, fndims);
        if (!emit_nd_literal_fill(cx, av, node, fndims)) return 0;
        return av;
      }
      if (fcode >= 0) {   /* depth-1 scalar-leaf buffer -> flat blob; write given elements in place */
        IrVal na[] = {cx->sp, irb_const_i64(cx->f, cx->cur, jaclval_i32(bufn)),
                      irb_const_i64(cx->f, cx->cur, jaclval_i32(fcode))};
        IrVal av = emit_rt_call(cx, "jacl_fbuf_new", na, 3);
        for (uint32_t k = 0; k < given && (int32_t)k < bufn; k++) {
          if (btt && !check_elem_literal(cx, node->data.command.args[k],
                                         btt->data.lit_string.value, btt->data.lit_string.length))
            return 0;
          IrVal e = compile_elem_pinned(cx, node->data.command.args[k], &av);
          if (cx->failed) return 0;
          IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)k));
          IrVal sa[] = {cx->sp, av, idx, e};
          (void)emit_rt_call(cx, "jacl_fbuf_set", sa, 4);
        }
        return av;
      }
      IrVal ea[] = {cx->sp};
      IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);   /* nested / heap-element: array model */
      for (int32_t k = 0; k < bufn; k++) {
        if ((uint32_t)k < given && btt &&
            !check_elem_literal(cx, node->data.command.args[k],
                                btt->data.lit_string.value, btt->data.lit_string.length))
          return 0;
        IrVal e = ((uint32_t)k < given)
                      ? compile_elem_pinned(cx, node->data.command.args[k], &av)
                      : emit_type_default(cx, bnode, 0);
        if (cx->failed) return 0;
        IrVal pa[] = {cx->sp, av, e};
        (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
      }
      return av;
    }
    if (is_arr_ctor) {
      AstNode *att = (h2 && h2->type == AST_COMMAND) ? ann_elem_type(h2) : NULL;
      IrVal ea[] = {cx->sp};
      IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        if (att && !check_elem_literal(cx, node->data.command.args[i],
                                       att->data.lit_string.value, att->data.lit_string.length))
          return 0;
        IrVal e = compile_elem_pinned(cx, node->data.command.args[i], &av);
        if (cx->failed) return 0;
        IrVal pa[] = {cx->sp, av, e};
        (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
      }
      return av;
    }
  }
  *handled = 0;
  return 0;
}

/* One group of `compile_expr`'s AST_COMMAND dispatch, split out of it so each emitted function
 * stays under the browser host's per-function optimizer limit (temen#1384: the ~0.75 MB body
 * TurboFan zone-OOMs on, and the 512 KB cap the playground sets to keep it interpreted). Pure
 * extraction — every guard body is byte-for-byte what it was inline, `return`s included.
 *
 * Handles struct construction, `to`, swap/reset, stack-trace, the remaining named builtins, panic and
 * `interpret`.
 *
 * `*handled` is 1 when one of this group's guards matched (the return value is then the compiled
 * value), 0 when none did and the caller must fall through to the next group. */
/* `[assert PRED]`: nil when PRED holds. When it fails, PRED's own error if it is one, else an
 * error whose message is "assertion failed: <source>", as the prelude macro words it (its
 * expansion, `[if PRED {} { panic "assertion failed: …" }]`, does not run on the emit path).
 * Only the failing branch builds the message, so a passing assert allocates nothing. */
static IrVal compile_assert(Cx *cx, AstNode *pred) {
  IrVal v = compile_expr(cx, pred);
  if (cx->failed || !frame_guard(cx)) return 0;
  IrVal held = emit_truthy(cx, v);
  IrVal zero = irb_const_i32(cx->f, cx->cur, 0);
  IrVal not_held = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, held, zero);
  IrVal fails = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR, not_held, emit_is_error_bit(cx, v));
  int w = frame_width(cx);
  IrBlock fail_blk = new_i64_block(cx, w + 1);   /* + PRED's value */
  IrBlock join = new_i64_block(cx, w + 1);       /* + the assert's value */
  IrVal fa[IRB_MAX_FRAME + 2], ja[IRB_MAX_FRAME + 2];
  fill_frame(cx, fa); fa[w] = v;
  fill_frame(cx, ja); ja[w] = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  irb_br_if(cx->f, cx->cur, fails, fail_blk, fa, w + 1, join, ja, w + 1);

  enter_frame_block(cx, fail_blk);
  static const char pre[] = "assertion failed: ";
  arena_t arena = {0};
  const char *src = ast_pretty_print(pred, &arena);
  uint32_t pl = sizeof pre - 1, sl = (uint32_t)strlen(src);
  char *msg = arena_alloc(&arena, pl + sl);
  memcpy(msg, pre, pl);
  memcpy(msg + pl, src, sl);
  IrVal m = compile_string_literal(cx, msg, pl + sl);
  arena_destroy(&arena);
  IrVal a[] = {cx->sp, (IrVal)w, m};
  IrVal e = emit_rt_call(cx, "jacl_assert_failed", a, 3);
  fill_frame(cx, ja); ja[w] = e;
  irb_br(cx->f, cx->cur, join, ja, w + 1);

  enter_frame_block(cx, join);
  return (IrVal)w;
}

/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static IrVal compile_cmd_struct_forms(Cx *cx, AstNode *node, uint8_t hid, int *handled) {
  *handled = 1;
  /* Struct constructor `[Point x 1 y 2]` — named (field value) pairs; declared
   * fields not given stay nil. Field slots are initialized in declaration order
   * (names + nil), then the provided pairs overwrite by name. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING) {
    SDef *sd = sdef_lookup(cx, node->data.command.head->data.lit_string.value,
                           node->data.command.head->data.lit_string.length);
    if (sd) {
      /* Base: every field at its type's zero default (structs zero recursively). */
      IrVal sv = emit_struct_zero(cx, sd, 0);
      uint32_t argc2 = node->data.command.arg_count;
      for (uint32_t i = 0; i + 1 < argc2; i += 2) {
        if (node->data.command.args[i]->type != AST_LIT_STRING) {
          cx_fail(cx, "struct constructor expects `field value` pairs"); return 0;
        }
        int spm = pin_mark(cx);
        (void)pin_push(cx, sv);
        (void)pin_push(cx, compile_string_literal(cx, node->data.command.args[i]->data.lit_string.value,
                                                  node->data.command.args[i]->data.lit_string.length));
        IrVal val = compile_expr(cx, node->data.command.args[i + 1]);
        if (cx->failed) return 0;
        sv = pin_get(cx, spm);
        IrVal fname = pin_get(cx, spm + 1);
        pin_release(cx, spm, 2);
        IrVal pa[] = {cx->sp, sv, fname, val};
        (void)emit_rt_call(cx, "jacl_struct_put", pa, 4);
      }
      return sv;
    }
  }

  /* `[to TYPE V]` — cast (the TYPE word compiles as a string). */
  if (hid == HEAD_TO && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    int tpm = pin_push(cx, compile_string_literal(cx, node->data.command.args[0]->data.lit_string.value,
                                                  node->data.command.args[0]->data.lit_string.length));
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    IrVal tn = pin_get(cx, tpm);
    pin_drop(cx, tpm);
    IrVal a[] = {cx->sp, v, tn};
    return emit_rt_call(cx, "jacl_to_cast", a, 3);
  }
  /* `[swap $ref $f]` — apply the closure to the deref'd value, store it back, and yield the new
   * value (box or atom). Atomic (jacl #152): the store is a compare-and-swap against the value `f`
   * was applied to (`jacl_box_cas`), and a lost race — another worker committed in between — reads
   * and applies again. A frame-threaded loop like emit_fire_watchers', since SSA values do not
   * cross blocks. `f` may therefore run more than once, as a retrying swap's does. */
  if (hid == HEAD_SWAP && node->data.command.arg_count == 2) {
    IrVal rc[2];
    if (!compile_operands(cx, node->data.command.args, 2, rc)) return 0;
    IrVal nil = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    scope_enter(cx);
    env_define(cx, SW_REF, 7, rc[0], 0, 0);
    env_define(cx, SW_CLO, 7, rc[1], 0, 0);
    env_define(cx, SW_CUR, 7, nil, /*is_mut=*/1, 0);
    env_define(cx, SW_NEW, 7, nil, /*is_mut=*/1, 0);
    if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }
    int wd = frame_width(cx);
    IrBlock attempt = new_i64_block(cx, wd);
    IrBlock done = new_i64_block(cx, wd);
    IrVal frame[IRB_MAX_FRAME + 2];
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, attempt, frame, wd);

    enter_frame_block(cx, attempt);
    {
      IrVal ref = env_lookup(cx, SW_REF, 7)->value, clo = env_lookup(cx, SW_CLO, 7)->value;
      IrVal da[] = {cx->sp, ref};
      IrVal cur = emit_rt_call(cx, "jacl_box_get", da, 2);
      int pc = pin_push(cx, cur);                   /* the CAS compares with it */
      IrVal nv = emit_closure_invoke(cx, clo, &cur, 1, NULL, 0);
      cur = pin_get(cx, pc);
      pin_drop(cx, pc);
      ref = env_lookup(cx, SW_REF, 7)->value;
      IrVal ca[] = {cx->sp, ref, cur, nv};
      IrVal committed = emit_rt_call(cx, "jacl_box_cas", ca, 4);
      env_lookup(cx, SW_CUR, 7)->value = cur;
      env_lookup(cx, SW_NEW, 7)->value = nv;
      IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
      IrVal ok = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, committed, ctrue);
      fill_frame(cx, frame);
      irb_br_if(cx->f, cx->cur, ok, done, frame, wd, attempt, frame, wd);
    }
    enter_frame_block(cx, done);
    IrVal ref = env_lookup(cx, SW_REF, 7)->value;
    IrVal cur = env_lookup(cx, SW_CUR, 7)->value;
    IrVal nv = env_lookup(cx, SW_NEW, 7)->value;
    scope_exit(cx);
    IrVal r = emit_fire_watchers(cx, ref, cur, nv, nv);   /* atoms notify watchers (old, new) */
    if (cx->failed) return 0;
    return r;
  }

  /* `[reset $ref V]` — set the value and, for an atom, notify watchers (old, new). */
  if (hid == HEAD_RESET && node->data.command.arg_count == 2) {
    IrVal rv2[2];
    if (!compile_operands(cx, node->data.command.args, 2, rv2)) return 0;
    IrVal ref = rv2[0], v = rv2[1];
    IrVal da[] = {cx->sp, ref};
    IrVal old = emit_rt_call(cx, "jacl_box_get", da, 2);
    IrVal sa[] = {cx->sp, ref, v};
    (void)emit_rt_call(cx, "jacl_box_set", sa, 3);
    IrVal r = emit_fire_watchers(cx, ref, old, v, v);
    if (cx->failed) return 0;
    return r;
  }

  /* `[stack-trace]` — the trace captured at the most recent `error` (empty string if
   * none). Frames are recorded by the call-stack instrumentation (gated on wants_trace). */
  if (hid == HEAD_STACK_TRACE && node->data.command.arg_count == 0) {
    IrVal a[] = {cx->sp};
    return emit_rt_call(cx, "jacl_stack_trace", a, 1);
  }

  /* `[timeout D { body }]` — bound the body's sleep time to D. Opens a deadline, runs the
   * body inline, and closes it: an error value if the deadline fired, else the body value.
   * Cooperative (single-threaded), so only the body's sleeping is bounded, not CPU work. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 7 &&
      memcmp(node->data.command.head->data.lit_string.value, "timeout", 7) == 0 &&
      node->data.command.arg_count == 2 && node->data.command.args[1]->type == AST_BLOCK) {
    IrVal d = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal ba[] = {cx->sp, d};
    (void)emit_rt_call(cx, "jacl_timeout_begin", ba, 2);
    /* the body is a block: it can move the emission point, but nothing from before it is
     * used afterwards (the timeout handle lives in the runtime), so no pin is needed */
    IrVal bv = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    IrVal ea[] = {cx->sp, bv};
    return emit_rt_call(cx, "jacl_timeout_end", ea, 2);
  }

  /* `[not COND]` — by name (no interned head id): boolean negation via jacl_not. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 3 &&
      memcmp(node->data.command.head->data.lit_string.value, "not", 3) == 0 &&
      node->data.command.arg_count == 1) {
    IrVal v = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_not", a, 2);
  }

  /* `[incr NAME]` / `[incr NAME AMOUNT]` — the prelude's counted-loop step sugar, by name:
   * increment the mutable binding NAME in place (`set NAME [+ $NAME amount]`, amount = 1). */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 4 &&
      memcmp(node->data.command.head->data.lit_string.value, "incr", 4) == 0 &&
      node->data.command.arg_count >= 1 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    AstNode *namew = node->data.command.args[0];
    AstNode *vref = synth_varref(namew->data.lit_string.value, namew->data.lit_string.length);
    AstNode *amount = (node->data.command.arg_count >= 2) ? node->data.command.args[1] : synth_int(1);
    AstNode **plusargs = (AstNode **)calloc(2, sizeof(AstNode *));
    plusargs[0] = vref; plusargs[1] = amount;
    AstNode *plus = synth_command(synth_word("+", 1), plusargs, 2);
    AstNode **setargs = (AstNode **)calloc(2, sizeof(AstNode *));
    setargs[0] = namew; setargs[1] = plus;
    return compile_expr(cx, synth_command(synth_word("set", 3), setargs, 2));
  }

  /* `[assert COND]` — by name (no interned head id): nil or an error (which the
   * statement-position auto-return then propagates). */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 6 &&
      memcmp(node->data.command.head->data.lit_string.value, "assert", 6) == 0 &&
      node->data.command.arg_count >= 1) {
    /* Two forms: `[assert EXPR]` (single truthy check) and the predicate form
     * `[assert OP a b …]`, which evaluates `[OP a b …]` and asserts its truth. */
    AstNode *pred = node->data.command.arg_count == 1
                        ? node->data.command.args[0]
                        : synth_command(node->data.command.args[0], node->data.command.args + 1,
                                        node->data.command.arg_count - 1);
    return compile_assert(cx, pred);
  }

  /* `[panic]` / `[panic MSG]` — halt with a message (surfaced as a propagating error).
   * With no arg the message defaults to "panic". The prelude's `assert` macro expands
   * to `[if PRED {} { panic … }]`, so this is the failure sink for user macros. */
  if (hid == HEAD_PANIC) {
    IrVal msg = node->data.command.arg_count >= 1
                    ? compile_expr(cx, node->data.command.args[0])
                    : compile_string_literal(cx, "panic", 5);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, msg};
    return emit_rt_call(cx, "jacl_panic", a, 2);
  }

  /* `[interpret SRC]` / `[interpret PRELUDE SRC]` — metacircular eval. There is no JACL
   * compiler in the AOT guest, so this resolves the "interp" host capability and ships the
   * source (and, for the 2-arg form, the allowed-name set) to the embedder. */
  if (hid == HEAD_INTERPRET) {
    if (node->data.command.arg_count == 1) {
      IrVal src = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, src};
      return emit_rt_call(cx, "jacl_interpret1", a, 2);
    }
    if (node->data.command.arg_count == 2) {
      IrVal ps[2];
      if (!compile_operands(cx, node->data.command.args, 2, ps)) return 0;
      IrVal a[] = {cx->sp, ps[0], ps[1]};
      return emit_rt_call(cx, "jacl_interpret2", a, 3);
    }
    cx_fail(cx, "interpret expects 1 or 2 arguments");
    return 0;
  }

  /* The syntax builtins, in a staged macro body only: they read and build the plain-data syntax
   * values of codegen/selfhost/macro_staging/syn_rt.h, which exist only while a macro runs, and
   * the staging runtime (not the program's) defines them. [head a…] → synrt_*(sp, a…). A bare
   * `[gensym]` / `[gensym PREFIX]` here mints a name as one inside a syntax-quote does. */
  if (cx->staged_macro) {
    static const struct { HeadId hid; const char *fn; uint32_t arity; } SB[] = {
      {HEAD_SYNTAX_KIND,     "synrt_syntax_kind",     1},
      {HEAD_SYNTAX_DATUM,    "synrt_syntax_datum",    1},
      {HEAD_SYNTAX_HEAD,     "synrt_syntax_head",     1},
      {HEAD_SYNTAX_ARGS,     "synrt_syntax_args",     1},
      {HEAD_SYNTAX_COMMANDS, "synrt_syntax_commands", 1},
      {HEAD_SYNTAX_POS,      "synrt_syntax_pos",      1},
      {HEAD_SYNTAX_STR,      "synrt_syntax_str",      1},
      {HEAD_MAKE_SYNTAX,     "synrt_make_syntax2",    2},
      {HEAD_MAKE_SYNTAX,     "synrt_make_syntax3",    3},
      {HEAD_SYNTAX_ERROR,    "synrt_syntax_error1",   1},
      {HEAD_SYNTAX_ERROR,    "synrt_syntax_error2",   2},
    };
    AstNode *hd = node->data.command.head;
    uint32_t argc = node->data.command.arg_count;
    if (hd && hd->type == AST_LIT_STRING && hd->data.lit_string.length == 6 &&
        memcmp(hd->data.lit_string.value, "gensym", 6) == 0 && argc <= 1) {
      IrVal prefix = argc == 1 ? compile_expr(cx, node->data.command.args[0])
                               : irb_const_i64(cx->f, cx->cur, 0 /* JACL_NIL -> "g" */);
      if (cx->failed) return 0;
      IrVal ga[] = {cx->sp, prefix};
      return emit_rt_call(cx, "synrt_gensym", ga, 2);
    }
    int known = 0;
    for (size_t i = 0; i < sizeof SB / sizeof SB[0]; i++) {
      if (SB[i].hid != (HeadId)hid) continue;
      known = 1;
      if (SB[i].arity != argc) continue;
      IrVal ops[3];
      if (!compile_operands(cx, node->data.command.args, argc, ops)) return 0;
      IrVal a[4] = {cx->sp, ops[0], ops[1], ops[2]};
      return emit_rt_call(cx, SB[i].fn, a, (int)argc + 1);
    }
    if (known) {
      cx_failf(cx, "codegen: builtin '%.*s' got the wrong number of arguments",
               hd->data.lit_string.value, hd->data.lit_string.length);
      return 0;
    }
  }

  /* Fixed-arity builtins with JaclVal-uniform runtime entry points: [head a…] →
   * jacl_*(sp, a…). Checked after user procs, so a same-named proc wins. */
  {
    static const struct { HeadId hid; const char *fn; uint32_t arity; } BI[] = {
      {HEAD_TO_STRING,  "jacl_to_string",  1},
      {HEAD_VEC_GET,    "jacl_vec_get_at", 2},
      {HEAD_VEC_PUSH,   "jacl_vec_push_v", 2},
      {HEAD_VEC_SET,    "jacl_vec_set_at", 3},
      {HEAD_VEC_LEN,    "jacl_len",        1},
      {HEAD_VEC_SLICE,  "jacl_vec_slice",  3},
      {HEAD_RANGE_INCLUSIVE, "jacl_range_inclusive", 2},
      {HEAD_TILDE,      "jacl_not",        1},
      {HEAD_PTR_DEREF,  "jacl_ptr_deref",  1},
      {HEAD_PTR_OFFSET, "jacl_ptr_offset", 2},
      {HEAD_INDEX,      "jacl_index_op",   2},
      {HEAD_SLICE,      "jacl_slice_op",   3},
      {HEAD_MAP_GET,    "jacl_map_get",    2},
      {HEAD_MAP_SET,    "jacl_map_set",    3},
      {HEAD_MAP_HAS,    "jacl_map_has_v",  2},
      {HEAD_MAP_LEN,    "jacl_len",        1},
      {HEAD_MAP_REMOVE, "jacl_map_remove", 2},
      {HEAD_MAP_KEYS,   "jacl_map_keys_v", 1},
      {HEAD_MAP_VALS,   "jacl_map_vals_v", 1},
      {HEAD_ERROR_Q,    "jacl_is_error_v", 1},
      {HEAD_ERROR,      "jacl_error_new",  1},
      {HEAD_ERROR_VAL,  "jacl_error_val",  1},
      {HEAD_BOX,        "jacl_box_new",    1},
      {HEAD_DEREF,      "jacl_box_get",    1},
      {HEAD_UNBOX,      "jacl_box_get",    1},
      {HEAD_RESET,      "jacl_box_set",    2},
      {HEAD_BOX_Q,      "jacl_is_box_v",   1},
      {HEAD_ARR_GET,    "jacl_arr_get_at", 2},
      {HEAD_ARR_SET,    "jacl_arr_set_at", 3},
      {HEAD_ARR_PUSH,   "jacl_arr_push_v", 2},
      {HEAD_ARR_POP,    "jacl_arr_pop",    1},
      {HEAD_ARR_LEN,    "jacl_len",        1},
      {HEAD_BUF_GET,    "jacl_arr_get_at", 2},
      {HEAD_BUF_UGET,   "jacl_arr_get_at", 2},
      {HEAD_BUF_SET,    "jacl_arr_set_at", 3},
      {HEAD_BUF_USET,   "jacl_arr_set_at", 3},
      {HEAD_BUF_LEN,    "jacl_len",        1},
      {HEAD_BUF_STRING, "jacl_fbuf_string", 1},
      {HEAD_BYTE_LENGTH, "jacl_byte_len",  1},
      {HEAD_STR_FIND,    "jacl_str_find",        2},
      {HEAD_STR_FIND,    "jacl_str_find_from",   3},
      {HEAD_SPLIT,       "jacl_str_split",       2},
      {HEAD_REPLACE,     "jacl_str_replace",     3},
      {HEAD_STARTS_WITH, "jacl_str_starts_with", 2},
      {HEAD_ENDS_WITH,   "jacl_str_ends_with",   2},
      {HEAD_READ_LINE,  "jacl_read_line",  0},
      {HEAD_TRY_READ_LINE, "jacl_try_read_line", 0},
      {HEAD_SLEEP,      "jacl_sleep",      1},
      {HEAD_ATOM,       "jacl_atom_new",   1},
      {HEAD_ATOM_Q,     "jacl_is_atom_v",  1},
      {HEAD_WATCH,      "jacl_watch",      3},
      {HEAD_UNWATCH,    "jacl_unwatch",    2},
      {HEAD_FUTURE_Q,   "jacl_is_future_v", 1},
      {HEAD_READ_FILE,   "jacl_read_file",   1},
      {HEAD_WRITE_FILE,  "jacl_write_file",  2},
      {HEAD_DELETE_FILE, "jacl_delete_file", 1},
      {HEAD_FILE_EXISTS, "jacl_file_exists", 1},
      {HEAD_LIST_DIR,    "jacl_list_dir",    1},
      {HEAD_FILE_INFO,   "jacl_file_info",   1},
      {HEAD_APPEND_FILE, "jacl_append_file", 2},
      {HEAD_RANGE,      "jacl_range_vec",  2},
      {HEAD_ASSERT_TYPE,"jacl_assert_type", 2},
      {HEAD_VEC_CONCAT, "jacl_vec_concat", 2},
      {HEAD_LINES,      "jacl_lines",      1},
      {HEAD_INTERPRET_PRELUDE, "jacl_interpret_prelude", 0},
      {HEAD_CHANNEL,    "jacl_channel",    0},
      {HEAD_CHANNEL,    "jacl_channel_n",  1},
      {HEAD_READ,       "jacl_chan_read",  2},
      {HEAD_WRITE,      "jacl_chan_write", 2},
      {HEAD_CLOSE,      "jacl_chan_close", 1},
      {HEAD_STDIN,      "jacl_stdin",      0},
      {HEAD_STDOUT,     "jacl_stdout",     0},
      {HEAD_STDERR,     "jacl_stderr",     0},
      {HEAD_ARGS,       "jacl_args",       0},
      {HEAD_EMIT,       "jacl_emit",       1},
      {HEAD_EMIT,       "jacl_emit_as",    2},
      {HEAD_SERVICE,    "jacl_service",    1},
      {HEAD_SERVICE,    "jacl_service_n",  2},
      {HEAD_SERVICE_CALL, "jacl_service_call", 2},
      {HEAD_SERVICE_EVENT, "jacl_service_event", 2},
      {HEAD_SERVICE_SEND, "jacl_service_send", 2},
      {HEAD_SERVICE_SCHEMA, "jacl_service_schema", 2},
      {HEAD_MUX,        "jacl_mux",        1},
      {HEAD_MUX,        "jacl_mux_n",      2},
      {HEAD_MUX,        "jacl_mux_opts",   3},
      {HEAD_MUX_STREAM, "jacl_mux_stream", 1},
      {HEAD_MUX_STREAM, "jacl_mux_stream_p", 2},
      {HEAD_MUX_ACCEPT, "jacl_mux_accept", 2},
      {HEAD_MUX_SEND,   "jacl_mux_send",   3},
      {HEAD_MUX_SEND,   "jacl_mux_send_entry", 4},
      {HEAD_MUX_RECV,   "jacl_mux_recv",   3},
      {HEAD_MUX_FINISH, "jacl_mux_finish", 2},
      {HEAD_MUX_RESET,  "jacl_mux_reset",  2},
      {HEAD_MUX_RESET,  "jacl_mux_reset_c", 3},
      {HEAD_MUX_CLOSE,  "jacl_mux_close",  1},
      {HEAD_CAPS,       "jacl_caps",       0},
      {HEAD_BINS,       "jacl_bins",       0},
      {HEAD_CAP_LABEL,  "jacl_cap_label",  1},
      {HEAD_HOME,       "jacl_home",       2},
      {HEAD_HOME_LIMITS, "jacl_home_limits", 1},
      {HEAD_HOME_PUT,   "jacl_home_put",   3},
      {HEAD_HOME_NEXT,  "jacl_home_next",  2},
      {HEAD_HOME_ENDED, "jacl_home_ended", 1},
      {HEAD_JOB_WAIT,   "jacl_job_wait",   1},
      {HEAD_REGION,     "jacl_region",     2},
      {HEAD_REGION_PRESENT, "jacl_region_present", 6},
      {HEAD_REGION_NEXT, "jacl_region_next", 2},
      {HEAD_REGION_CLOSE, "jacl_region_close", 1},
      {HEAD_FULL_SCREEN, "jacl_full_screen", 4},
      {HEAD_SCHEMA,     "jacl_schema",     1},
      {HEAD_TRANSCRIPT, "jacl_transcript", 3},
      {HEAD_TRANSCRIPT_LINE, "jacl_transcript_line", 2},
      {HEAD_TRANSCRIPT_LINE_FULL, "jacl_transcript_line_full", 5},
      {HEAD_TRANSCRIPT_OVERLAY, "jacl_transcript_overlay", 6},
      {HEAD_TRANSCRIPT_JOB_BLOCK, "jacl_transcript_job_block", 1},
      {HEAD_TRANSCRIPT_BLOCK, "jacl_transcript_block", 4},
      {HEAD_TRANSCRIPT_OUTPUT, "jacl_transcript_output", 3},
      {HEAD_TRANSCRIPT_PUSH, "jacl_transcript_push", 3},
      {HEAD_TRANSCRIPT_WRITE, "jacl_transcript_write", 3},
      {HEAD_TRANSCRIPT_END, "jacl_transcript_end", 2},
      {HEAD_TRANSCRIPT_FLUSH, "jacl_transcript_flush", 1},
      {HEAD_TRANSCRIPT_JOB, "jacl_transcript_job", 3},
      {HEAD_TRANSCRIPT_JOB_END, "jacl_transcript_job_end", 2},
      {HEAD_TRANSCRIPT_PICK, "jacl_transcript_pick", 3},
      {HEAD_HANDLER_OPEN, "jacl_handler_open", 5},
      {HEAD_LEGACY_JOB, "jacl_legacy_job", 4},
      {HEAD_REPL_EVAL,  "jacl_repl_eval",  1},
      {HEAD_REPL_EVAL,  "jacl_repl_eval_fuel", 2},
      {HEAD_REPL_EVAL,  "jacl_repl_eval_budget", 3},
      {HEAD_REPL_ANALYZE, "jacl_repl_analyze", 1},
      {HEAD_REPL_ENV,   "jacl_repl_env",   0},
      {HEAD_TYPEOF,     "jacl_typeof",     1},
      {HEAD_CANCEL,     "jacl_cancel",     1},
      {HEAD_SUSPEND,    "jacl_suspend",    1},
      {HEAD_RESUME,     "jacl_resume",     1},
      {HEAD_DONE_Q,     "jacl_done",       1},
      {HEAD_CLOCK,      "jacl_clock",      0},
      {HEAD_ENTROPY,    "jacl_entropy",    0},
      {HEAD_EMBED_REQ,  "jacl_embed_req",  0},
      {HEAD_EMBED_REPLY,"jacl_embed_reply",1},
      {HEAD_HOST_CALL,  "jacl_host_call",  2},
      {HEAD_TUI_NEW,    "jacl_tui_new",    0},
      {HEAD_TUI_FREE,   "jacl_tui_free",   1},
      {HEAD_TUI_EVENT,  "jacl_tui_event",  2},
      {HEAD_TUI_PENDING,"jacl_tui_pending",1},
      {HEAD_TUI_BEGIN,  "jacl_tui_begin",  1},
      {HEAD_TUI_SPLIT,  "jacl_tui_split",  3},
      {HEAD_TUI_PUT,    "jacl_tui_put",    4},
      {HEAD_TUI_FILL,   "jacl_tui_fill",   3},
      {HEAD_TUI_TEXT,   "jacl_tui_text",   4},
      {HEAD_TUI_LIST,   "jacl_tui_list",   5},
      {HEAD_TUI_TABLE,  "jacl_tui_table",  7},
      {HEAD_TUI_INPUT,  "jacl_tui_input",  5},
      {HEAD_TUI_PASSWORD,"jacl_tui_password",5},
      {HEAD_TUI_BUTTON, "jacl_tui_button", 4},
      {HEAD_TUI_KEY,    "jacl_tui_key",    1},
      {HEAD_TUI_PRESENT,"jacl_tui_present",2},
      {HEAD_SET_TAINT,  "jacl_set_taint_v",1},
      {HEAD_SET_TAINT,  "jacl_set_taint_v2",2},
      {HEAD_CLEAR_TAINT,"jacl_clear_taint_v",1},
      {HEAD_CLEAR_TAINT,"jacl_clear_taint_v2",2},
      {HEAD_TAINTED_Q,  "jacl_is_tainted_v",1},
      {HEAD_TAINT_ORIGIN,"jacl_taint_origin_v",1},
      {HEAD_SET_SECRET, "jacl_set_secret_v",1},
      {HEAD_SET_SECRET, "jacl_set_secret_v2",2},
      {HEAD_CLEAR_SECRET,"jacl_clear_secret_v",1},
      {HEAD_CLEAR_SECRET,"jacl_clear_secret_v2",2},
      {HEAD_SECRET_Q,   "jacl_is_secret_v",1},
      {HEAD_SECRET_ORIGIN,"jacl_secret_origin_v",1},
    };
    /* Stamped-element static check: [arr-push $a LIT] against a typed binding. */
    if ((HeadId)hid == HEAD_ARR_PUSH && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *ab = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      int ann_dyn = ab && ab->elem_type && ab->elem_type_len == 3 &&
                    memcmp(ab->elem_type, "dyn", 3) == 0;
      if (ab && ab->elem_type && !ann_dyn && cg_is_type_kw(ab->elem_type, ab->elem_type_len)) {
        AstNode *e = node->data.command.args[1];
        int decl_str = (ab->elem_type_len == 3 && memcmp(ab->elem_type, "str", 3) == 0);
        if (e->type == AST_LIT_INT && decl_str) {
          char msg[160];
          snprintf(msg, sizeof msg,
                   "arr-push: element type i32 does not match the declared %.*s element",
                   (int)ab->elem_type_len, ab->elem_type);
          cx_fail(cx, msg);
          return 0;
        }
        if (e->type == AST_LIT_STRING && !decl_str) {
          char msg[160];
          snprintf(msg, sizeof msg,
                   "arr-push: element type str does not match the declared %.*s element",
                   (int)ab->elem_type_len, ab->elem_type);
          cx_fail(cx, msg);
          return 0;
        }
      }
    }
    /* `arr-set` into a typed integer-scalar array: an OOB set grows with 0 (the typed
     * default) rather than nil, so a later in-bounds read returns 0. */
    if ((HeadId)hid == HEAD_ARR_SET && node->data.command.arg_count == 3 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *ab = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      if (ab && ab->elem_type && cg_is_int_scalar(ab->elem_type, ab->elem_type_len)) {
        IrVal aiv[3];
        if (!compile_operands(cx, node->data.command.args, 3, aiv)) return 0;
        IrVal a[] = {cx->sp, aiv[0], aiv[1], aiv[2]};
        return emit_rt_call(cx, "jacl_arr_set_at_zero", a, 4);
      }
    }
    /* `buf-get $b $i` on a typed fixed buffer: bounds-check against the declared length
     * at runtime, erroring `index N out of bounds for [Buf N T]`. (Literal-index arrow
     * access is checked at compile time; `buf-unchecked-get` skips the check entirely.) */
    if ((HeadId)hid == HEAD_BUF_GET && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *bb = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      if (bb && bb->buf_size >= 0 && bb->elem_type) {
        char ts[96];
        int tn = snprintf(ts, sizeof ts, " out of bounds for [Buf %d %.*s]",
                          bb->buf_size, (int)bb->elem_type_len, bb->elem_type);
        IrVal bi2[2];
        if (!compile_operands(cx, node->data.command.args, 2, bi2)) return 0;
        IrVal bv = bi2[0], iv = bi2[1];
        IrVal sz = irb_const_i64(cx->f, cx->cur, jaclval_i32(bb->buf_size));
        IrVal tsv = compile_string_literal(cx, ts, (uint32_t)tn);
        IrVal a[] = {cx->sp, bv, iv, sz, tsv};
        return emit_rt_call(cx, "jacl_buf_get_checked", a, 5);
      }
    }
    /* `buf-get EXPR $i` where EXPR is a typed buffer with a static length carried on the
     * node (a struct field, `[buf-get $h->magic $i]`): dimension-checked at runtime. */
    if ((HeadId)hid == HEAD_BUF_GET && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type != AST_VAR_REF &&
        node->data.command.args[0]->inferred_buf_len > 0) {
      uint32_t dim = node->data.command.args[0]->inferred_buf_len;
      IrVal bi3[2];
      if (!compile_operands(cx, node->data.command.args, 2, bi3)) return 0;
      IrVal bv = bi3[0], iv = bi3[1];
      IrVal dv = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)dim));
      IrVal a[] = {cx->sp, bv, iv, dv};
      return emit_rt_call(cx, "jacl_buf_offset_checked", a, 4);
    }
    /* One-arg `[slice s N]` — slice from N to the end. The BI table only carries the
     * fixed-arity 3-arg `[slice s a b]` form; here the end index is synthesized as the
     * source's own length ([length s]), then the same jacl_slice_op is emitted. */
    if ((HeadId)hid == HEAD_SLICE && node->data.command.arg_count == 2) {
      IrVal ss[2];
      if (!compile_operands(cx, node->data.command.args, 2, ss)) return 0;
      IrVal s = ss[0], start = ss[1];
      IrVal la[] = {cx->sp, s};
      IrVal len = emit_rt_call(cx, "jacl_len", la, 2);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, s, start, len};
      return emit_rt_call(cx, "jacl_slice_op", a, 4);
    }
    /* `error V` while tracing: stamp the error line on the top frame and snapshot the
     * call stack, so a later `[stack-trace]` in the handler shows where it was raised.
     * Falls through to the BI table, which emits the actual jacl_error_new. */
    if (cx->wants_trace && (HeadId)hid == HEAD_ERROR && node->data.command.arg_count == 1) {
      emit_trace_line(cx, node->start.line);
      IrVal sa[] = {cx->sp};
      (void)emit_rt_call(cx, "jacl_trace_snapshot", sa, 1);
    }
    for (size_t bi = 0; bi < sizeof(BI) / sizeof(BI[0]); bi++) {
      if (BI[bi].hid != (HeadId)hid) continue;
      /* A head may have several arities (`[channel]`, `[channel CAP]`): take the entry whose
       * arity matches, and report the first one's if none does. */
      for (size_t bj = bi + 1; node->data.command.arg_count != BI[bi].arity &&
                               bj < sizeof(BI) / sizeof(BI[0]); bj++)
        if (BI[bj].hid == (HeadId)hid && BI[bj].arity == node->data.command.arg_count) bi = bj;
      if (node->data.command.arg_count != BI[bi].arity) {
        char msg[160];
        snprintf(msg, sizeof msg, "builtin '%.*s' expects %u argument%s but got %u",
                 (int)node->data.command.head->data.lit_string.length,
                 node->data.command.head->data.lit_string.value,
                 BI[bi].arity, BI[bi].arity == 1 ? "" : "s", node->data.command.arg_count);
        cx_fail(cx, msg);
        return 0;
      }
      IrVal a[1 + 8];
      int bpm = pin_mark(cx);
      for (uint32_t i = 0; i < BI[bi].arity; i++) {
        AstNode *an = node->data.command.args[i];
        /* assert-type's TYPE argument is a bare word: pass it as a string. */
        IrVal v = ((HeadId)hid == HEAD_ASSERT_TYPE && i == 1 && an->type == AST_LIT_STRING)
                      ? compile_string_literal(cx, an->data.lit_string.value,
                                               an->data.lit_string.length)
                      : compile_expr(cx, an);
        (void)pin_push(cx, v);
        if (cx->failed) { pin_release(cx, bpm, (int)i + 1); return 0; }
      }
      for (uint32_t i = 0; i < BI[bi].arity; i++) a[1 + i] = pin_get(cx, bpm + (int)i);
      pin_release(cx, bpm, (int)BI[bi].arity);
      a[0] = cx->sp;
      return emit_rt_call(cx, BI[bi].fn, a, (int)BI[bi].arity + 1);
    }
  }
  *handled = 0;
  return 0;
}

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
      uint8_t hid = node->data.command.head_id;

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
    uint8_t hid = node->data.command.head_id;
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
    uint8_t hid = node->data.command.head_id;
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
    uint8_t hid = node->data.command.head_id;
    if (hid == HEAD_SPAWN || hid == HEAD_AWAIT || hid == HEAD_PARALLEL ||
        hid == HEAD_RACE || hid == HEAD_YIELD || hid == HEAD_SLEEP ||
        hid == HEAD_CANCEL || hid == HEAD_SUSPEND || hid == HEAD_RESUME ||
        hid == HEAD_DONE_Q || hid == HEAD_PIPE || hid == HEAD_CHANNEL ||
        hid == HEAD_MUX || hid == HEAD_REPL_EVAL)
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
        /* In the raw entry a typed param's slot holds an untagged word, so the binding says
         * so and every read goes through `env_value`/`env_raw_*` as it does for a `def`. */
        if (rep != REP_TAGGED) {
          Binding *b = env_lookup(cx, names[k], lens[k]);
          if (b) b->rep = rep;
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

  for (uint32_t i = 0; i < count; i++)                /* pass 0: struct declarations */
    if (nodes[i]->type == AST_DEFSTRUCT) sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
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

  for (uint32_t i = 0; i < count; i++)
    if (nodes[i]->type == AST_DEFSTRUCT) sdef_register(&cx, nodes[i], nodes[i]->inferred_struct_idx);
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
