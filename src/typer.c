/*
 * JACL Type Inference Pass — Phase 3 foundation + scope skeleton.
 *
 * Walks the AST after parsing/macro-expansion and before codegen, populating
 * `node->inferred_type` (and `inferred_struct_idx` for structs).
 *
 * Phase 3a: literals + structural recursion.
 * Phase 3b (this commit): scope tracker + var-ref + simple def/mut.
 *
 * Dual-track contract: compiler.c continues to compute types its own way;
 * the typer pass runs alongside but does not yet drive codegen decisions.
 * When typer and compiler disagree, that's a bug in the typer (compiler.c
 * is the ground truth until Phase 3c switches consumers).
 */

#ifndef TYPER_C
#define TYPER_C

#define TYPER_MAX_BINDINGS    1024
#define TYPER_MAX_PROCS        256
#define TYPER_MAX_PROC_PARAMS   32
#define TYPER_MAX_STRUCTS      256
#define TYPER_MAX_STRUCT_FIELDS 32
#define TYPER_MAX_NARROWINGS   8

/* Captured first error from a typer pass; passed back to callers (mainly
 * compiler.c) so compilation can fail with a type-error message that
 * was detected during typing rather than codegen. The buffer is inline
 * so no arena allocation is needed at the typer boundary; the caller
 * copies into its own arena-backed error storage if it needs the
 * message to outlive the typer pass. */
/* Mirrors the definition in jacl.h — the unity build does not include that header, it
 * parallels it (same arrangement as the Token struct). Keep the two in sync. */
typedef struct TyperResult {
  uint32_t error_count;
  uint32_t first_error_line;
  uint32_t first_error_col;
  char     first_error[256];   /* "" when error_count == 0 */
} TyperResult;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint32_t    scope_mark;       /* hygiene mark from binding's AST node */
  uint8_t     type;             /* JaclType */
  uint32_t    struct_idx;       /* UINT32_MAX if not a struct/typed-collection;
                                 * for typed-vec/map: element idx */
  uint32_t    key_struct_idx;   /* TYPE_TYPED_MAP key idx; UINT32_MAX otherwise */
  uint32_t    buf_len;          /* TYPE_BUF N; 0 otherwise. See BUFFER_DESIGN.md */
  uint32_t    buf_inner_len;    /* TYPE_BUF M for nested [Buf N [Buf M T]]; 0 for scalar/struct element. M4.2 */
  uint32_t    scope_depth;      /* depth at which this binding was pushed */
  /* Typed-closure signature (TYPE_CLOSURE bound via a [Proc [P…] R]
   * annotation; TYPED_CLOSURES_DESIGN.md Phase B). is_typed_closure gates a
   * proxy at the call site so `[f args]` narrows to the declared return and
   * checks arg types — mirroring a named proc's TyperProc. */
  bool        is_typed_closure;
  uint8_t     proc_param_count;
  uint8_t     proc_param_types[TYPER_MAX_PROC_PARAMS];
  uint8_t     proc_return_type;
  uint32_t    proc_return_struct_idx;
  uint32_t    proc_return_key_struct_idx; /* [Map K V] return: KEY idx (else dyn) */
  bool        is_param;
  bool        is_mut;
  uint32_t    proc_depth;       /* proc nesting depth where this binding was defined */
} TyperBinding;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint8_t     return_type;          /* JaclType */
  uint32_t    return_struct_idx;    /* UINT32_MAX if not struct */
  /* For a [Map K V] return, the KEY idx (the value/element idx rides
   * return_struct_idx); UINT32_MAX (dyn key) otherwise. Lets a call result
   * `[f …]` narrow to a fully-typed map so map-get on it types the key. */
  uint32_t    return_key_struct_idx;
  uint8_t     param_count;
  uint8_t     param_types[TYPER_MAX_PROC_PARAMS];
  /* For TYPE_PTR / TYPE_STRUCT params, the pointee/struct idx
   * (scalar-encoded via JACL_SCALAR_TYPE_IDX or real struct registry
   * idx). UINT32_MAX otherwise. Used by extern call sites to verify
   * [Buf N T] → [Ptr T] decay matches the param's declared pointee
   * exactly. See BUFFER_DESIGN.md M3. */
  uint32_t    param_struct_idxs[TYPER_MAX_PROC_PARAMS];
  /* Full ENCODED idx per param (scalar sentinel / struct idx / shape idx for a
   * compound — [Vec T], [Map K V], [Arr T], nested [Proc …]). Unlike
   * param_struct_idxs (the element/value idx), this carries a map's key AND
   * value (via the interned shape), so a proc value with a compound param can be
   * narrowed/conformed uniformly. UINT32_MAX if not computed. */
  uint32_t    param_shape_idxs[TYPER_MAX_PROC_PARAMS];
} TyperProc;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint8_t     field_count;
  uint8_t     field_types[TYPER_MAX_STRUCT_FIELDS]; /* JaclType per field; TYPE_STRUCT if a nested struct */
  const char* field_names[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_name_lens[TYPER_MAX_STRUCT_FIELDS];
  /* For TYPE_STRUCT fields, the index of the nested struct in
   * tc->structs (so chained `$x.field.subfield` can resolve the
   * subfield's type). UINT32_MAX for non-struct fields or unresolved. */
  uint32_t    field_struct_idxs[TYPER_MAX_STRUCT_FIELDS];
  /* For TYPE_BUF fields, the declared fixed length N of `[Buf N T]`; 0 otherwise. Lets a
   * field access (`$h->magic`) carry the buffer size for a runtime bounds check. */
  uint32_t    field_buf_lens[TYPER_MAX_STRUCT_FIELDS];
  bool        field_is_mut[TYPER_MAX_STRUCT_FIELDS];
} TyperStruct;

/* Imported entity from an AST_USE — see jacl.h forward declaration.
 * The compiler builds an array of these from each AST_USE's
 * resolved exports and hands the array to the typer.
 *
 * The struct carries both procs and value imports (def/mut). The
 * `arity` field disambiguates: arity >= 0 → callable proc (param
 * info in param_types); arity < 0 → static value (return_type is
 * the value's type, param_types unused).
 *
 * Two binding flavors share this struct:
 *   - Top-level destructuring (`use "path" {names}`): `binding == NULL`.
 *     The pre-pass registers callable entries as TyperProcs in
 *     tc.procs and value entries as TyperBindings.
 *   - Module-binding (`use "path" name` then `[$name->fn]` or
 *     `$name->field`): `binding` set to the binding name. Resolved
 *     at use sites by typer__find_bound_export when an AST_COMMAND
 *     head or HEAD_DOT 2-arg expression names that binding. */
typedef struct TyperImportProc {
  const char* name;
  uint32_t    name_len;
  uint8_t     return_type;
  uint8_t     param_types[TYPER_MAX_PROC_PARAMS];
  uint8_t     param_count;
  int16_t     arity;          /* >= 0: callable proc; < 0: static value */
  const char* binding;        /* NULL for top-level destructuring imports */
  uint32_t    binding_len;
} TyperImportProc;

typedef struct {
  TyperBinding bindings[TYPER_MAX_BINDINGS];
  uint32_t     binding_count;
  uint32_t     scope_depth;
  uint32_t     proc_depth;
  bool         in_generator;
  bool         in_suspending_proc;
  /* Global proc registry — populated by a pre-pass over top-level so
   * that calls (which may appear before the proc definition) can look
   * up signatures. */
  TyperProc    procs[TYPER_MAX_PROCS];
  uint32_t     proc_count;
  /* Global struct registry — populated by the same pre-pass. Used by
   * struct constructor narrowing: when a command head matches a
   * registered struct name, propagate field types to the args. */
  TyperStruct  structs[TYPER_MAX_STRUCTS];
  uint32_t     struct_count;
  /* Contextual type hint: parent's "expected_type". Mirrors compiler.c's
   * c->expected_type. Set by callers (e.g., typed def/mut) before recursing
   * into the value expression; restored after. */
  JaclType     expected_type;
  /* Element-type idx of the enclosing generator's declared [Stream T]
   * return annotation. UINT32_MAX means either "not inside a generator"
   * or "[Stream dyn] / no annotation" — in both cases yield is lenient.
   * Saved on the stack across typer__handle_proc so nested procs don't
   * leak through. Encoded the same way as inferred_struct_idx on a
   * stream-valued node (JACL_SCALAR_TYPE_IDX sentinel for scalar
   * elements, real struct registry idx for struct elements). */
  uint32_t     yield_elem_struct_idx;
  /* Flow-typing narrowings from [box? Type $var] guards in if-branches.
   * Mirrors compiler.c:2810-2817. Active only inside the then-branch of
   * a box?-guarded if; saved/restored across branch boundaries. */
  struct {
    const char* name;
    uint32_t    name_len;
    uint32_t    scope_mark;
    uint8_t     box_type;        /* JaclType */
    uint32_t    box_struct_idx;  /* UINT32_MAX if not struct */
  } narrowings[TYPER_MAX_NARROWINGS];
  uint32_t     narrowing_count;
  /* Imports array, kept alive by the caller for the duration of the
   * walk. Only entries with binding != NULL are read post-pre-pass —
   * those represent module-binding form imports
   * (`use "lib" m` → `[$m->fn]`) and are looked up by
   * typer__find_bound_export when a HEAD_DOT command resolves to a
   * binding. Top-level destructuring entries (binding == NULL) are
   * already copied into tc->procs by the pre-pass. */
  TyperImportProc*        imports;
  uint32_t                import_count;
  /* First-error capture. NULL when the caller doesn't want typer
   * errors (syntax.c macro-body pre-typing, test_typer harness).
   * typer__error is a no-op when result is NULL. */
  TyperResult* result;
  /* Type-shape registry for typed-vec / typed-map shapes encountered
   * during typing. Bindings store a registry idx in struct_idx for
   * typed-collection buf-element types; narrowing in HEAD_BUF_GET
   * reads the shape entry to recover K / V. Separate from the
   * compiler's runtime StructTypeRegistry -- both maintain their own,
   * indexed differently but representing the same shapes. Lifetime is
   * bounded to typer_infer; freed at the end. See
   * docs/TYPE_REGISTRY_REFACTOR.md. */
  StructTypeRegistry shape_reg;
  /* step 2b: the SHARED struct registry (== the compiler's, survives to runtime).
   * Used to intern proc shapes lazily at stamp points so the compiler can read a
   * closure's signature from inferred_proc_shape_idx instead of re-deriving it.
   * NULL when no seed registry was provided. Distinct from shape_reg (the typer's
   * transient registry for its own type-checking). */
  StructTypeRegistry* shared_reg;
} TyperCtx;

/* Record a type error. Stores location + message of the first error;
 * later errors only bump the count. The caller (compiler.c) copies
 * the captured message into its own arena-backed reporting before
 * compilation continues. No-op when tc->result is NULL. */
static void typer__error(TyperCtx* tc, uint32_t line, uint32_t col,
                         const char* msg) {
  if (!tc->result) return;
  tc->result->error_count++;
  if (tc->result->first_error[0] == '\0') {
    tc->result->first_error_line = line;
    tc->result->first_error_col  = col;
    size_t cap = sizeof(tc->result->first_error);
    size_t len = strlen(msg);
    if (len >= cap) len = cap - 1;
    memcpy(tc->result->first_error, msg, len);
    tc->result->first_error[len] = '\0';
  }
}

static void typer__infer_node(TyperCtx* tc, AstNode* node);
static bool typer__check_lit_range(TyperCtx* tc, AstNode* node, JaclType want);
static bool typer__is_int_width(JaclType t);
static bool typer__int_range(JaclType t, int64_t* lo, uint64_t* hi);
static bool typer__big_lit_u64(const AstNode* n, uint64_t* out);
static JaclType typer__retype_literal(TyperCtx* tc, AstNode* v, JaclType want);
static void typer__check_proc_literal_conforms(TyperCtx* tc, AstNode* literal,
                                               const uint8_t* ptypes,
                                               const uint32_t* pstruct_idxs,
                                               uint8_t pcount, uint8_t rtype,
                                               uint32_t rstruct_idx);
static bool typer__proc_shapes_conform(TyperCtx* tc, uint32_t a_idx, uint32_t b_idx);
static const TyperStruct* typer__find_struct(TyperCtx* tc, const char* name, uint32_t name_len);
/* The index of the struct named `name`, or UINT32_MAX. An empty name names no struct: the reserved
 * slots 0 and 1 have an empty one until filled (slot 0 never is), and comparing against them would
 * hand memcmp a NULL name. */
static uint32_t typer__struct_index(const TyperCtx* tc, const char* name, uint32_t name_len) {
  if (name_len == 0) return UINT32_MAX;
  for (uint32_t i = 0; i < tc->struct_count; i++)
    if (tc->structs[i].name_len == name_len && memcmp(tc->structs[i].name, name, name_len) == 0)
      return i;
  return UINT32_MAX;
}
static bool typer__body_yields(AstNode* node);
static bool typer__body_suspends(AstNode* node);
static uint32_t typer__register_inline_struct(TyperCtx* tc,
                                               const char* spec, uint32_t spec_len);

/* --- Scope helpers --- */

static void typer__scope_push(TyperCtx* tc) {
  tc->scope_depth++;
}

static void typer__scope_pop(TyperCtx* tc) {
  while (tc->binding_count > 0 &&
         tc->bindings[tc->binding_count - 1].scope_depth >= tc->scope_depth) {
    tc->binding_count--;
  }
  if (tc->scope_depth > 0) tc->scope_depth--;
}

static void typer__scope_add(TyperCtx* tc, const char* name, uint32_t name_len,
                             uint32_t scope_mark, uint8_t type,
                             uint32_t struct_idx) {
  if (tc->binding_count >= TYPER_MAX_BINDINGS) return;
  TyperBinding* b = &tc->bindings[tc->binding_count++];
  b->name           = name;
  b->name_len       = name_len;
  b->scope_mark     = scope_mark;
  b->type           = type;
  b->struct_idx     = struct_idx;
  b->key_struct_idx = UINT32_MAX;
  b->buf_len        = 0;
  b->buf_inner_len  = 0;
  b->scope_depth    = tc->scope_depth;
  b->is_typed_closure = false;
  b->proc_return_key_struct_idx = UINT32_MAX;
  b->is_param       = false;
  b->is_mut         = false;
  b->proc_depth     = tc->proc_depth;
}

static const TyperBinding* typer__scope_resolve(TyperCtx* tc,
                                                 const char* name,
                                                 uint32_t name_len,
                                                 uint32_t scope_mark) {
  /* Walk inward-out: most recently pushed binding wins. Match scope_mark
   * for hygiene — macro-introduced bindings shouldn't clash with user
   * bindings of the same spelling. */
  for (int32_t i = (int32_t)tc->binding_count - 1; i >= 0; i--) {
    TyperBinding* b = &tc->bindings[i];
    if (b->name_len == name_len &&
        b->scope_mark == scope_mark &&
        memcmp(b->name, name, name_len) == 0) {
      return b;
    }
  }
  /* Fallback: a macro-introduced reference (scope_mark != 0) may resolve to an unmarked
   * outer binding (scope_mark == 0), while an unmarked caller reference (scope_mark == 0)
   * must never capture a macro-introduced binding (scope_mark != 0). */
  if (scope_mark != 0) {
    for (int32_t i = (int32_t)tc->binding_count - 1; i >= 0; i--) {
      TyperBinding* b = &tc->bindings[i];
      if (b->name_len == name_len &&
          b->scope_mark == 0 &&
          memcmp(b->name, name, name_len) == 0) {
        return b;
      }
    }
  }
  return NULL;
}

/* --- Command handlers --- */

/* Mirror of compiler__is_typed_collection_scalar — the JaclTypes valid
 * as scalar element/key/value types in [Vec T] / [Map T] / [Map K V]
 * constructors. Used by the typer's element-type checks so we only
 * fire when the declared scalar type is actually a supported one;
 * otherwise we leave the error to the compiler's separate
 * "only value-type scalars supported" diagnostic. */
static bool typer__is_typed_collection_scalar(JaclType t) {
  return t == TYPE_I32 || t == TYPE_I64 || t == TYPE_U32 || t == TYPE_U64 ||
         t == TYPE_F32 || t == TYPE_F64;
}

/* Recognize [Future T] type-annotation expressions. Returns true and
 * writes *out_struct_idx with the element type encoding (scalar
 * sentinel for type keywords, real struct idx for struct names) when
 * the node is a valid [Future T]. Used by typer__handle_def_or_mut
 * and typer__parse_params to set the binding's TYPE_FUTURE element
 * type. The compiler doesn't need a parallel recognizer because
 * futures don't have a typed-constructor surface form like
 * [[Vec T] e1 e2 ...] — the only producer is `spawn`. */
static bool typer__future_type(TyperCtx* tc, AstNode* node,
                               uint32_t* out_struct_idx) {
  *out_struct_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 6 ||
      memcmp(h->data.lit_string.value, "Future", 6) != 0) return false;
  if (node->data.command.arg_count != 1) return false;
  AstNode* arg = node->data.command.args[0];
  if (arg->type != AST_LIT_STRING) return false;
  const char* nm = arg->data.lit_string.value;
  uint32_t    nl = arg->data.lit_string.length;
  if (is_type_keyword(nm, nl)) {
    *out_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    return true;
  }
  uint32_t si = typer__struct_index(tc, nm, nl);
  if (si != UINT32_MAX) {
    *out_struct_idx = si;
    return true;
  }
  /* Unknown type name — still recognize as Future so the compiler
   * can backstop the unknown-type error. Element idx stays sentinel. */
  return true;
}

/* Recognize [Box T] type-annotation expressions. Returns true and writes
 * *out_struct_idx with the boxed-value encoding (scalar sentinel for
 * type keywords like i64, real struct idx for Point). Used wherever a
 * [Box T] annotation can appear (def/mut bindings, proc params/return,
 * and as a [Buf N [Box T]] element type). Same shape as
 * typer__future_type — single type-name argument. */
static bool typer__box_type(TyperCtx* tc, AstNode* node,
                            uint32_t* out_struct_idx) {
  *out_struct_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 3 ||
      memcmp(h->data.lit_string.value, "Box", 3) != 0) return false;
  if (node->data.command.arg_count != 1) return false;
  AstNode* arg = node->data.command.args[0];
  if (arg->type != AST_LIT_STRING) return false;
  const char* nm = arg->data.lit_string.value;
  uint32_t    nl = arg->data.lit_string.length;
  if (is_type_keyword(nm, nl)) {
    *out_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    return true;
  }
  uint32_t si = typer__struct_index(tc, nm, nl);
  if (si != UINT32_MAX) {
    *out_struct_idx = si;
    return true;
  }
  /* Unknown type name — still recognize as Box; element idx stays
   * sentinel so downstream code treats it as box-of-dyn. */
  return true;
}

/* Recognize [Arr T] type-annotation expressions (mutable array). Returns
 * true and writes *out_elem_idx with the element encoding (scalar sentinel
 * for type keywords like i32, real struct idx for Point). Same shape as
 * typer__box_type. See ARR_DESIGN.md. */
static bool typer__arr_type(TyperCtx* tc, AstNode* node,
                            uint32_t* out_elem_idx) {
  *out_elem_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 3 ||
      memcmp(h->data.lit_string.value, "Arr", 3) != 0) return false;
  if (node->data.command.arg_count != 1) return false;
  AstNode* arg = node->data.command.args[0];
  if (arg->type != AST_LIT_STRING) return false;
  const char* nm = arg->data.lit_string.value;
  uint32_t    nl = arg->data.lit_string.length;
  if (is_type_keyword(nm, nl)) {
    *out_elem_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    return true;
  }
  uint32_t si = typer__struct_index(tc, nm, nl);
  if (si != UINT32_MAX) {
    *out_elem_idx = si;
    return true;
  }
  /* Unknown element type name — still recognize as Arr; elem idx stays
   * sentinel so downstream treats it as arr-of-dyn. */
  return true;
}

/* Recognize [Stream T] type-annotation expressions. Returns true and
 * writes *out_struct_idx with the element encoding (scalar sentinel
 * for type keywords like i64, real struct idx for Point). Used on the
 * proc return-type position so generator return narrows from a bare
 * TYPE_STREAM to a stream-of-T. Same shape as typer__future_type —
 * single type-name argument. */
static bool typer__stream_type(TyperCtx* tc, AstNode* node,
                               uint32_t* out_struct_idx) {
  *out_struct_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 6 ||
      memcmp(h->data.lit_string.value, "Stream", 6) != 0) return false;
  if (node->data.command.arg_count != 1) return false;
  AstNode* arg = node->data.command.args[0];
  if (arg->type != AST_LIT_STRING) return false;
  const char* nm = arg->data.lit_string.value;
  uint32_t    nl = arg->data.lit_string.length;
  if (nl == 3 && memcmp(nm, "dyn", 3) == 0) {
    /* Explicit [Stream dyn] — element idx stays UINT32_MAX, same as
     * an unannotated generator. Recognized so the syntax is permitted
     * without falling through to the "unknown type name" backstop. */
    return true;
  }
  if (is_type_keyword(nm, nl)) {
    *out_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    return true;
  }
  uint32_t si = typer__struct_index(tc, nm, nl);
  if (si != UINT32_MAX) {
    *out_struct_idx = si;
    return true;
  }
  /* Unknown element — still recognize as Stream; element idx stays
   * sentinel so downstream consumers treat it as [Stream dyn]. */
  return true;
}

/* Resolve one type-name node inside a [Proc …] signature to a portable
 * encoding. Scalar keywords (incl. `dyn`) are supported; struct names and
 * compound types ([Vec T], nested [Proc …], …) are Phase B3 — recognized as
 * a closure type but reported unsupported so the caller can error rather than
 * silently bind a rep-mismatched closure. Returns the JaclType; *out_idx is a
 * scalar sentinel (JACL_SCALAR_TYPE_IDX) and *out_supported reflects support. */
/* fwd: a compound [Proc …] slot ([Vec T], [Map K V], nested [Proc …]) interns
 * its shape (defined below); the decode maps a shape kind back to a JaclType. */
static uint32_t typer__nested_elem_shape(TyperCtx* tc, AstNode* en);
static JaclType typer__buf_elem_decode(TyperCtx* tc, uint32_t encoded,
                                       uint32_t* out_inner_value_idx,
                                       uint32_t* out_inner_key_idx);

static JaclType typer__proc_sig_elem(TyperCtx* tc, AstNode* n,
                                     uint32_t* out_idx, bool* out_supported) {
  *out_idx = UINT32_MAX;
  *out_supported = false;
  if (n && n->type == AST_COMMAND) {
    /* A COMPOUND slot ([Vec T], [Map K V], nested [Proc …], …). Now that the
     * typer interns into the shared registry (unification 2b), the nested shape
     * idx is portable across passes, so a compound param/return is supported —
     * intern it and carry the shape idx. UINT32_MAX ⇒ malformed → unsupported. */
    uint32_t sh = typer__nested_elem_shape(tc, n);
    if (sh != UINT32_MAX) {
      *out_idx = sh;
      *out_supported = true;
      return typer__buf_elem_decode(tc, sh, NULL, NULL);
    }
    return TYPE_DYN;  /* malformed compound — unsupported */
  }
  if (!n || n->type != AST_LIT_STRING) return TYPE_DYN;
  const char* nm = n->data.lit_string.value;
  uint32_t    nl = n->data.lit_string.length;
  if (nl == 3 && memcmp(nm, "dyn", 3) == 0) {
    *out_supported = true;
    return TYPE_DYN;  /* dyn is an ordinary type (TYPED_CLOSURES_DESIGN §2.5) */
  }
  if (is_type_keyword(nm, nl)) {
    JaclType t = type_from_keyword(nm, nl);
    *out_idx = JACL_SCALAR_TYPE_IDX(t);
    *out_supported = true;
    return t;
  }
  /* Struct name → TYPE_STRUCT + portable struct idx (B3 struct-in-[Proc …]). */
  const TyperStruct* sd = typer__find_struct(tc, nm, nl);
  if (sd) {
    *out_idx = (uint32_t)(sd - tc->structs);
    *out_supported = true;
    return TYPE_STRUCT;
  }
  return TYPE_DYN;  /* unknown name */
}

/* Recognize a [Proc [P…] R] type-annotation expression (TYPED_CLOSURES_DESIGN
 * §3). Layout: head "Proc"; args[0] is the bracketed PARAM LIST (an
 * AST_COMMAND — `[]`, `[i64]`, `[i64 i64]`); optional args[1] is the RETURN
 * type (bare keyword), defaulting to nil. Returns true iff the node is a
 * [Proc …] shape (so the caller binds a TYPE_CLOSURE). Fills the param/return
 * signature; *out_supported is false when any param/return is a struct or
 * compound type (Phase B3) so the caller can emit a "not yet supported" error
 * instead of silently degrading. Param names are not permitted — the list is
 * a list of TYPES (positional calls), enforced by requiring lit-string types. */
static bool typer__proc_type(TyperCtx* tc, AstNode* node,
                             uint8_t* out_param_count,
                             JaclType* out_param_types,
                             uint32_t* out_param_struct_idxs,
                             JaclType* out_return_type,
                             uint32_t* out_return_struct_idx,
                             bool* out_supported) {
  *out_param_count = 0;
  *out_return_type = TYPE_DYN;  /* no declared return ⇒ dyn (see compiler mirror) */
  *out_return_struct_idx = UINT32_MAX;
  *out_supported = true;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 4 ||
      memcmp(h->data.lit_string.value, "Proc", 4) != 0) return false;
  uint32_t ac = node->data.command.arg_count;
  if (ac != 1 && ac != 2) { *out_supported = false; return true; } /* malformed */
  AstNode* plist = node->data.command.args[0];
  if (!plist || plist->type != AST_COMMAND) { *out_supported = false; return true; }
  /* Collect param type nodes: [head] + args, skipping the empty-`[]` head. */
  AstNode* phead = plist->data.command.head;
  bool empty_head = (phead && phead->type == AST_LIT_STRING &&
                     phead->data.lit_string.length == 0);
  uint8_t pc = 0;
  if (phead && !empty_head) {
    if (pc >= TYPER_MAX_PROC_PARAMS) { *out_supported = false; return true; }
    bool sup; uint32_t idx;
    out_param_types[pc] = typer__proc_sig_elem(tc, phead, &idx, &sup);
    out_param_struct_idxs[pc] = idx;
    if (!sup) *out_supported = false;
    pc++;
  }
  for (uint32_t i = 0; i < plist->data.command.arg_count; i++) {
    if (pc >= TYPER_MAX_PROC_PARAMS) { *out_supported = false; return true; }
    bool sup; uint32_t idx;
    out_param_types[pc] = typer__proc_sig_elem(tc, plist->data.command.args[i],
                                               &idx, &sup);
    out_param_struct_idxs[pc] = idx;
    if (!sup) *out_supported = false;
    pc++;
  }
  *out_param_count = pc;
  if (ac == 2) {
    bool sup; uint32_t idx;
    *out_return_type = typer__proc_sig_elem(tc, node->data.command.args[1],
                                            &idx, &sup);
    *out_return_struct_idx = idx;
    if (!sup) *out_supported = false;
  }
  return true;
}

/* Recognize [Ptr T] type-annotation expressions. Returns true and writes
 * *out_struct_idx with the pointee encoding (scalar sentinel for type
 * keywords like *i32, real struct idx for *Point). Used everywhere a
 * [Ptr T] annotation appears (def/mut/set, proc params/return, extern).
 * Mirrors typer__future_type's shape — single type-name argument. */
/* Forward declaration: defined further down. Used here to support
 * [Ptr [Buf N T]] slice-passing param types -- the inner buf shape is
 * interned via this helper. */
static bool typer__buf_type_full(TyperCtx* tc, AstNode* node,
                                 uint32_t* out_struct_idx, uint32_t* out_len,
                                 uint32_t* out_inner_len,
                                 uint32_t* out_typed_elem_idx);
static bool typer__ptr_type(TyperCtx* tc, AstNode* node,
                            uint32_t* out_struct_idx) {
  *out_struct_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 3 ||
      memcmp(h->data.lit_string.value, "Ptr", 3) != 0) return false;
  if (node->data.command.arg_count != 1) return false;
  AstNode* arg = node->data.command.args[0];
  if (arg->type == AST_LIT_STRING) {
    const char* nm = arg->data.lit_string.value;
    uint32_t    nl = arg->data.lit_string.length;
    if (is_type_keyword(nm, nl)) {
      *out_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
      return true;
    }
    uint32_t si = typer__struct_index(tc, nm, nl);
    if (si != UINT32_MAX) {
      *out_struct_idx = si;
      return true;
    }
    /* Unknown pointee name — still recognize as Ptr. */
    return true;
  }
  /* [Ptr [Buf N T]] -- slice passing across proc boundaries. Intern
   * the inner [Buf N T] as a TYPE_SHAPE_BUF in the typer's registry
   * (including the outer N) and use its idx as the pointee. */
  if (arg->type == AST_COMMAND && arg->data.command.head &&
      arg->data.command.head->type == AST_LIT_STRING &&
      arg->data.command.head->data.lit_string.length == 3 &&
      memcmp(arg->data.command.head->data.lit_string.value, "Buf", 3) == 0) {
    uint32_t inner_sidx;
    uint32_t inner_len;
    uint32_t inner_inner_len = 0;
    if (typer__buf_type_full(tc, arg, &inner_sidx, &inner_len,
                             &inner_inner_len, NULL) &&
        inner_len > 0 && inner_sidx != UINT32_MAX) {
      uint32_t shape_idx = type_shape_intern_buf(tc->shared_reg,
                                                  inner_len, inner_sidx);
      if (shape_idx != UINT32_MAX) {
        *out_struct_idx = shape_idx;
        return true;
      }
    }
    /* Recognized as Ptr but inner buf shape malformed -- still a Ptr. */
    return true;
  }
  return true;
}

/* Recognize [Buf N T] type-annotation expressions. Returns true and
 * writes *out_struct_idx with the element encoding (scalar sentinel
 * via JACL_SCALAR_TYPE_IDX, or a real struct registry idx for struct
 * elements) and *out_len with N. Returns false if the node isn't a
 * [Buf ...] shape at all.
 *
 * Validation errors (zero/negative N, non-literal N, unrecognized T)
 * still return true (recognized as a buf annotation) but write
 * sentinel values so the caller can emit a precise diagnostic:
 *   - *out_len = 0 means "N not a positive int literal"
 *   - *out_struct_idx = UINT32_MAX means "T not a recognized scalar
 *     keyword or struct name"
 *
 * See BUFFER_DESIGN.md M1 / M4.1. */
/* Decode a typer-side buf-element encoding. Three ranges:
 *   - scalar sentinel (>= JACL_SCALAR_VEC_BASE): primitive elem.
 *   - shape idx (>= TYPER_MAX_STRUCTS, < JACL_SCALAR_VEC_BASE):
 *     typed-vec / typed-map shape from tc->shape_reg.
 *   - struct idx (< TYPER_MAX_STRUCTS): user struct from tc->structs.
 *
 * Writes V and K's encodings via the out params for typed-collection
 * shapes (out_inner_value_idx, out_inner_key_idx). For struct/scalar
 * elements they're left UINT32_MAX. */

/* Is `idx` a parametric SHAPE entry (typed-vec/map/buf/ptr/future/box/arr/
 * proc) in the typer's shape registry — as opposed to a struct idx, a scalar
 * sentinel, or UINT32_MAX? KIND-based, not range-based: it asks the registry
 * entry's kind rather than testing the [TYPER_MAX_STRUCTS, count) band. In
 * today's offset layout the reserved [0, TYPER_MAX_STRUCTS) prefix is
 * calloc'd to TYPE_SHAPE_NONE and shapes live at >= TYPER_MAX_STRUCTS, so this
 * is exactly equivalent to the old range test; once struct and shape entries
 * share one registry it stays correct because it reads the kind tag. All
 * parametric kinds are >= TYPE_SHAPE_TYPED_VEC (NONE/STRUCT/CTX sort below).
 * See docs/TYPER_SHAPE_UNIFICATION_AUDIT.md. */
static bool typer__is_shape_idx(const TyperCtx* tc, uint32_t idx) {
  return idx < tc->shared_reg->count &&
         tc->shared_reg->shapes[idx].kind >= TYPE_SHAPE_TYPED_VEC;
}

static JaclType typer__buf_elem_decode(TyperCtx* tc, uint32_t encoded,
                                        uint32_t* out_inner_value_idx,
                                        uint32_t* out_inner_key_idx) {
  if (out_inner_value_idx) *out_inner_value_idx = UINT32_MAX;
  if (out_inner_key_idx)   *out_inner_key_idx   = UINT32_MAX;
  if (encoded == UINT32_MAX) return TYPE_DYN;
  if (JACL_IS_SCALAR_TYPE_IDX(encoded)) {
    return JACL_TYPE_IDX_TO_SCALAR(encoded);
  }
  if (typer__is_shape_idx(tc, encoded)) {
    TypeShape* shape = &tc->shared_reg->shapes[encoded];
    switch (shape->kind) {
      case TYPE_SHAPE_TYPED_VEC:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.tvec.elem_idx;
        return TYPE_TYPED_VEC;
      case TYPE_SHAPE_TYPED_ARR:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.tarr.elem_idx;
        return TYPE_TYPED_ARR;
      case TYPE_SHAPE_TYPED_MAP:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.tmap.value_idx;
        if (out_inner_key_idx)   *out_inner_key_idx   = shape->u.tmap.key_idx;
        return TYPE_TYPED_MAP;
      case TYPE_SHAPE_BUF:
        /* T's encoding via out_inner_value_idx. N reachable via
         * shape->u.buf.len (callers that need stride consult it). */
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.buf.elem_idx;
        return TYPE_BUF;
      case TYPE_SHAPE_PTR:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.ptr.pointee_idx;
        return TYPE_PTR;
      case TYPE_SHAPE_FUTURE:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.future.resolves_to_idx;
        return TYPE_FUTURE;
      case TYPE_SHAPE_BOX:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.box.boxes_idx;
        return TYPE_BOX;
      case TYPE_SHAPE_PROC:
        if (out_inner_value_idx) *out_inner_value_idx = shape->u.proc.return_idx;
        return TYPE_CLOSURE;
      default:
        return TYPE_DYN;
    }
  }
  /* Struct idx range. */
  return TYPE_STRUCT;
}

/* Resolve a typed-collection ELEMENT type expression — `[Vec T]`,
 * `[Map V]`, `[Map K V]` as the element of an outer ref-element vec
 * ([Vec [Vec i64]] etc.) — into a TYPER-SIDE shape idx (interned in
 * tc->shape_reg). Returns UINT32_MAX when the expression isn't a
 * recognizable nested collection. Cross-registry rule: the returned idx
 * lives only in typer bindings / typer-local decisions, NEVER on AST
 * stamps (docs/TYPE_REGISTRY_REFACTOR.md). */
static uint32_t typer__intern_proc_shape(TyperCtx* tc, AstNode* node,
                                         bool* out_supported); /* fwd (B3c) */

static uint32_t typer__nested_elem_shape(TyperCtx* tc, AstNode* en) {
  if (!en || en->type != AST_COMMAND || !en->data.command.head ||
      en->data.command.head->type != AST_LIT_STRING) return UINT32_MAX;
  const char* hn = en->data.command.head->data.lit_string.value;
  uint32_t    hl = en->data.command.head->data.lit_string.length;
  uint32_t    ac = en->data.command.arg_count;
  /* B3c: a [Proc [P…] R] element type interns a TYPE_SHAPE_PROC. Handled up
   * front because the param list `[P…]` is an AST_COMMAND that the generic
   * inner-arg loop below would misparse as a nested collection. */
  if (hl == 4 && memcmp(hn, "Proc", 4) == 0) {
    bool sup = true;
    uint32_t ps = typer__intern_proc_shape(tc, en, &sup);
    return (sup && ps != UINT32_MAX) ? ps : UINT32_MAX;
  }
  /* Inner type-name → portable encoding (scalar sentinel / struct idx). */
  uint32_t inner[2] = { UINT32_MAX, UINT32_MAX };
  for (uint32_t i = 0; i < ac && i < 2; i++) {
    AstNode* a = en->data.command.args[i];
    if (a && a->type == AST_COMMAND) {
      /* Depth-2+ element type expression ([Vec [Vec [Vec T]]] …): recurse —
       * the inner shape idx becomes this level's element encoding. Shape
       * idxs nest fine inside the typer's own registry (they only ever live
       * in typer bindings / typer-local decode). */
      inner[i] = typer__nested_elem_shape(tc, a);
      if (inner[i] == UINT32_MAX) return UINT32_MAX;
      continue;
    }
    if (!a || a->type != AST_LIT_STRING) return UINT32_MAX;
    const char* nm = a->data.lit_string.value;
    uint32_t    nl = a->data.lit_string.length;
    if (is_type_keyword(nm, nl)) {
      inner[i] = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    } else {
      uint32_t si = typer__struct_index(tc, nm, nl);
      if (si != UINT32_MAX) inner[i] = si;
      if (inner[i] == UINT32_MAX) return UINT32_MAX;
    }
  }
  if (hl == 3 && memcmp(hn, "Vec", 3) == 0 && ac == 1)
    return type_shape_intern_typed_vec(tc->shared_reg, inner[0]);
  if (hl == 3 && memcmp(hn, "Arr", 3) == 0 && ac == 1)
    return type_shape_intern_typed_arr(tc->shared_reg, inner[0]);
  /* One-arg [Map V] removed — dyn keys are spelled [Map dyn V]. A dyn
   * key keyword normalizes to the UINT32_MAX dyn-key convention (the
   * VM's 0xFFFF) rather than the scalar-dyn sentinel. */
  if (hl == 3 && memcmp(hn, "Map", 3) == 0 && ac == 2) {
    uint32_t kidx = (inner[0] == JACL_SCALAR_TYPE_IDX(TYPE_DYN))
                    ? UINT32_MAX : inner[0];
    return type_shape_intern_typed_map(tc->shared_reg, kidx, inner[1]);
  }
  return UINT32_MAX;
}

/* Decode an interned typed-map SHAPE (from typer__nested_elem_shape) to
 * its PORTABLE binding encoding, honoring the map rep rule: ref-kind
 * VALUES (str/dyn) select the PLAIN traced map rep (TYPE_MAP + stamps);
 * value-kind values keep TYPE_TYPED_MAP. Without this, a nested
 * [Vec [Map K str]] element would be stamped TYPE_TYPED_MAP and typed
 * map opcodes would run against the plain rep. */
static void typer__decode_map_shape(uint32_t iv, uint32_t ik,
                                    JaclType* t, uint32_t* si,
                                    uint32_t* ki) {
  bool val_ref = JACL_IS_SCALAR_TYPE_IDX(iv) &&
                 (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                  JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN);
  if (val_ref) {
    *t  = TYPE_MAP;
    *si = (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR) ? iv : UINT32_MAX;
  } else {
    *t  = TYPE_TYPED_MAP;
    *si = iv;
  }
  *ki = ik;
}

/* For a HEAD_DOT arrow `recv->lit_int_idx`, walk inside-out through
 * consecutive HEAD_DOT(_, LIT_INT) arrows to find an innermost
 * AST_VAR_REF bound to either:
 *   - TYPE_BUF with nested-buf shape (depth >= 3, encoded via the
 *     typer's TYPE_SHAPE_BUF chain), or
 *   - TYPE_PTR whose pointee shape idx is a TYPE_SHAPE_BUF (decomposed
 *     chain: `let p = $cube->1; $p->2->3`).
 *
 * Returns true with the result type for the chain segment up to and
 * including this arrow: TYPE_PTR for intermediate steps; the leaf
 * scalar/struct for the deepest arrow.
 *
 * For intermediate steps, also writes `*out_remaining_shape_idx` =
 * the typer-side shape idx for the remaining buf-shape after this
 * arrow. NULL-tolerant. Callers that bind a name to an intermediate
 * pointer (e.g. typer__handle_def_or_mut) read it to keep the
 * binding's shape live; callers that just need the result type pass
 * NULL.
 *
 * Returns false for non-chains, depth-2 receivers (handled by the
 * existing per-arrow path), or non-buf/non-ptr bases. Callers fall
 * through to the existing handlers.
 *
 * The intermediate-step result's `inferred_struct_idx` stays
 * UINT32_MAX on the AST node -- the cross-registry rule
 * (docs/TYPE_REGISTRY_REFACTOR.md) forbids typer-side shape idxes
 * from reaching the compiler via AST node fields. The compiler
 * recovers the shape by re-walking the AST chain itself; only the
 * typer's binding table carries the typer-side shape idx. */
static bool typer__nested_buf_chain_result(TyperCtx* tc,
                                            AstNode* outer_recv,
                                            AstNode* outer_int,
                                            JaclType* out_type,
                                            uint32_t* out_sidx,
                                            uint32_t* out_remaining_shape_idx,
                                            uint32_t* out_index_dim) {
  if (out_remaining_shape_idx) *out_remaining_shape_idx = UINT32_MAX;
  if (out_index_dim) *out_index_dim = 0;
  /* Index-arrow check: anything other than a name field (LIT_STRING)
   * counts as an index. Dynamic indices like `$slice->$i` parse with
   * AST_VAR_REF here. */
  if (!outer_int || outer_int->type == AST_LIT_STRING) return false;
  AstNode* idx_nodes[16];
  int chain_depth = 1;
  idx_nodes[0] = outer_int;
  AstNode* cur = outer_recv;
  while (cur && cur->type == AST_COMMAND &&
         cur->data.command.head_id == HEAD_DOT &&
         cur->data.command.arg_count == 2 &&
         cur->data.command.args[1] &&
         cur->data.command.args[1]->type != AST_LIT_STRING) {
    if (chain_depth >= 16) return false;
    idx_nodes[chain_depth++] = cur->data.command.args[1];
    cur = cur->data.command.args[0];
  }
  /* Validate that non-literal indices type as integer (i8..u64) or
   * dyn. Anything else (struct, string, float, ...) means this isn't a
   * buf chain after all -- bail so the existing handler reports it. */
  for (int k = 0; k < chain_depth; k++) {
    if (idx_nodes[k]->type == AST_LIT_INT) continue;
    JaclType it = (JaclType)idx_nodes[k]->inferred_type;
    if (it == TYPE_DYN) continue;
    if (it != TYPE_I8 && it != TYPE_U8 &&
        it != TYPE_I16 && it != TYPE_U16 &&
        it != TYPE_I32 && it != TYPE_U32 &&
        it != TYPE_I64 && it != TYPE_U64) {
      return false;
    }
  }
  if (!cur || cur->type != AST_VAR_REF) return false;
  const TyperBinding* b = typer__scope_resolve(tc,
      cur->data.var_ref.name, cur->data.var_ref.length, cur->scope_mark);
  if (!b || b->struct_idx == UINT32_MAX) return false;

  /* shape_after[k] = encoding visible after taking k arrows (1..num_dims).
   * The encoding at index num_dims is the leaf (non-BUF). */
  uint32_t shape_after[16];
  int      num_dims = 1;
  if (b->type == TYPE_BUF) {
    /* TYPE_BUF binding: dim 0 = b->buf_len; shape after 1 arrow lives at
     * b->struct_idx (a TYPE_SHAPE_BUF or a leaf encoding). */
    shape_after[1] = b->struct_idx;
  } else if (b->type == TYPE_PTR) {
    /* TYPE_PTR binding with a buf-shape pointee: the pointer addresses
     * the start of the shape entry's [Buf N T] region. Dim 0 = shape
     * length; shape after 1 arrow = shape.elem_idx. */
    if (!typer__is_shape_idx(tc, b->struct_idx) ||
        tc->shared_reg->shapes[b->struct_idx].kind != TYPE_SHAPE_BUF) {
      return false;
    }
    shape_after[1] = tc->shared_reg->shapes[b->struct_idx].u.buf.elem_idx;
  } else {
    return false;
  }
  uint32_t cur_enc = shape_after[1];
  while (typer__is_shape_idx(tc, cur_enc) &&
         tc->shared_reg->shapes[cur_enc].kind == TYPE_SHAPE_BUF) {
    if (num_dims >= 15) return false;
    cur_enc = tc->shared_reg->shapes[cur_enc].u.buf.elem_idx;
    num_dims++;
    shape_after[num_dims] = cur_enc;
  }
  uint32_t leaf_enc = cur_enc;

  /* Gate:
   *   TYPE_BUF base, num_dims == 2 -- defer to existing per-arrow path
   *     when ALL indices are LIT_INT (preserves the well-tested
   *     depth-2 codegen). Intervene only if any index is dynamic.
   *   TYPE_BUF base, num_dims >= 3 -- always intervene.
   *   TYPE_PTR-with-buf-shape base -- always intervene; the existing
   *     per-arrow handler doesn't recognize buf-shape pointees. */
  if (b->type == TYPE_BUF && num_dims < 2) return false;
  if (b->type == TYPE_BUF && num_dims == 2) {
    bool any_dyn = false;
    for (int k = 0; k < chain_depth; k++) {
      if (idx_nodes[k]->type != AST_LIT_INT) { any_dyn = true; break; }
    }
    if (!any_dyn) return false;
  }
  if (chain_depth > num_dims) return false;

  if (chain_depth == num_dims) {
    if (JACL_IS_SCALAR_TYPE_IDX(leaf_enc)) {
      JaclType t = JACL_TYPE_IDX_TO_SCALAR(leaf_enc);
      switch (t) {
        case TYPE_I8: case TYPE_U8:
        case TYPE_I16: case TYPE_U16:
          *out_type = TYPE_I32; break;
        default:
          *out_type = t; break;
      }
      *out_sidx = UINT32_MAX;
    } else {
      *out_type = TYPE_STRUCT;
      *out_sidx = leaf_enc;
    }
  } else {
    /* Intermediate: yield [Ptr <UINT32_MAX>] on the AST; the typer-side
     * remaining-shape idx goes back via out_remaining_shape_idx so the
     * def handler can store it on the binding (kept off the AST node by
     * the cross-registry rule). */
    *out_type = TYPE_PTR;
    *out_sidx = UINT32_MAX;
    if (out_remaining_shape_idx) {
      *out_remaining_shape_idx = shape_after[chain_depth];
    }
  }
  /* The static size of the dimension this arrow's OUTERMOST index (idx_nodes[0], i.e.
   * `outer_int`) steps into: dim 0 is the base buffer's length, deeper dims read the
   * TYPE_SHAPE_BUF length. Used to bounds-check a dynamic index at runtime. */
  if (out_index_dim) {
    int d = chain_depth - 1;
    if (d == 0) {
      *out_index_dim = (b->type == TYPE_BUF) ? b->buf_len
                     : tc->shared_reg->shapes[b->struct_idx].u.buf.len;
    } else if (typer__is_shape_idx(tc, shape_after[d]) &&
               tc->shared_reg->shapes[shape_after[d]].kind == TYPE_SHAPE_BUF) {
      *out_index_dim = tc->shared_reg->shapes[shape_after[d]].u.buf.len;
    }
  }
  return true;
}

/* Compile-time type check on a buf-set value. Decodes the buf's
 * element type from `recv_encoded` (binding.struct_idx) and compares
 * to the value's inferred type. Emits a typer error on mismatch.
 * Lenient for dyn values (they may narrow at runtime and the compiler
 * keeps its own runtime check) and for unknown buf encodings (the
 * compiler will reject at codegen).
 *
 * Closes the soundness gap noted in BUFFER_DESIGN.md M4.4 ext
 * follow-ups: without this, a `[Buf N [Vec i64]]` would silently
 * accept a `[Vec str]` value, and a later vec-get on the buf-derived
 * typed-vec would interpret bytes as the wrong type. */
static void typer__check_buf_set_value(TyperCtx* tc, uint32_t recv_encoded,
                                        AstNode* val) {
  if (recv_encoded == UINT32_MAX) return;
  JaclType vt = (JaclType)val->inferred_type;
  if (vt == TYPE_DYN) return;  /* dyn always lenient */
  uint32_t inner_v = UINT32_MAX, inner_k = UINT32_MAX;
  JaclType elem = typer__buf_elem_decode(tc, recv_encoded,
                                          &inner_v, &inner_k);
  bool ok = false;
  switch (elem) {
    case TYPE_BOOL: ok = (vt == TYPE_BOOL); break;
    case TYPE_I8: case TYPE_U8:
    case TYPE_I16: case TYPE_U16:
    case TYPE_I32: case TYPE_U32:
      ok = (vt == TYPE_I32 || vt == TYPE_U32); break;
    case TYPE_I64: ok = (vt == TYPE_I64 || vt == TYPE_I32); break;
    case TYPE_U64: ok = (vt == TYPE_U64); break;
    case TYPE_F32:
    case TYPE_F64: ok = (vt == TYPE_F32 || vt == TYPE_F64); break;
    case TYPE_TYPED_VEC:
      ok = (vt == TYPE_TYPED_VEC && val->inferred_struct_idx == inner_v);
      break;
    case TYPE_TYPED_MAP:
      ok = (vt == TYPE_TYPED_MAP &&
            val->inferred_struct_idx == inner_v &&
            val->inferred_key_struct_idx == inner_k);
      break;
    case TYPE_STRUCT:
      /* struct buf elements encode the struct idx in recv_encoded
       * directly (not via a registry shape). Compare struct idx. */
      ok = (vt == TYPE_STRUCT && val->inferred_struct_idx == recv_encoded);
      break;
    case TYPE_PTR:
      ok = (vt == TYPE_PTR && val->inferred_struct_idx == inner_v);
      break;
    case TYPE_FUTURE:
      ok = (vt == TYPE_FUTURE && val->inferred_struct_idx == inner_v);
      break;
    case TYPE_STR: ok = (vt == TYPE_STR); break;
    case TYPE_VEC:
      /* plain vec accepts both typed and untyped vec values */
      ok = (vt == TYPE_VEC || vt == TYPE_TYPED_VEC); break;
    case TYPE_MAP:
      ok = (vt == TYPE_MAP || vt == TYPE_TYPED_MAP); break;
    case TYPE_STREAM:  ok = (vt == TYPE_STREAM); break;
    case TYPE_CLOSURE: ok = (vt == TYPE_CLOSURE); break;
    case TYPE_BOX:     ok = (vt == TYPE_BOX); break;
    default: ok = true; break;  /* unknown elem encoding: defer to compiler */
  }
  if (!ok) {
    char err[256];
    /* When both sides are the same outer kind (typed-vec / typed-map),
     * the bare "X does not match X" is unhelpful. Distinguish by inner
     * T when possible. */
    if (elem == TYPE_TYPED_VEC && vt == TYPE_TYPED_VEC) {
      snprintf(err, sizeof(err),
          "type error: buf-set value is a typed-vec with a different "
          "element type than the buf's [Vec T]");
    } else if (elem == TYPE_TYPED_MAP && vt == TYPE_TYPED_MAP) {
      snprintf(err, sizeof(err),
          "type error: buf-set value is a typed-map with different K or V "
          "than the buf's [Map K V]");
    } else if (elem == TYPE_STRUCT && vt == TYPE_STRUCT) {
      snprintf(err, sizeof(err),
          "type error: buf-set value is a different struct type than the "
          "buf's element struct");
    } else if (elem == TYPE_PTR && vt == TYPE_PTR) {
      snprintf(err, sizeof(err),
          "type error: buf-set value is a pointer to a different type than "
          "the buf's [Ptr T]");
    } else if (elem == TYPE_FUTURE && vt == TYPE_FUTURE) {
      snprintf(err, sizeof(err),
          "type error: buf-set value is a future of a different type than "
          "the buf's [Future T]");
    } else {
      snprintf(err, sizeof(err),
          "type error: buf-set value type %s does not match buf element type %s",
          type_name(vt), type_name(elem));
    }
    typer__error(tc, val->start.line, val->start.column, err);
  }
}

/* Recognize `[Buf N T]` -- and its nested form `[Buf N [Buf M T]]` --
 * and the typed-collection element form `[Buf N [Vec T]]` (M4.4 ext).
 *
 *   *out_struct_idx: element T encoding -- JACL_SCALAR_TYPE_IDX(scalar)
 *                    for scalar T, or struct registry idx for value-
 *                    struct T (M4.1). For the nested form, the encoding
 *                    is the *inner* scalar T (M4.2 limits inner element
 *                    to scalars; deeper nesting / struct-inner are
 *                    deferred). For the typed-vec form, the encoding is
 *                    JACL_SCALAR_TYPE_IDX(TYPE_TYPED_VEC).
 *   *out_len:        outer N.
 *   *out_inner_len:  M for the nested form; 0 for the flat / typed-vec forms.
 *   *out_typed_elem_idx (NULL-tolerant): for the typed-vec form, the
 *                    inner T's encoding (scalar sentinel or struct idx).
 *                    UINT32_MAX otherwise.
 *
 * Returns true if the head is "Buf" (shape may still be invalid -- the
 * caller distinguishes via the sentinel out values for the precise
 * diagnostic).
 *
 * See BUFFER_DESIGN.md M1 / M4.1 / M4.2 / M4.4. */
static bool typer__buf_type_full(TyperCtx* tc, AstNode* node,
                                 uint32_t* out_struct_idx, uint32_t* out_len,
                                 uint32_t* out_inner_len,
                                 uint32_t* out_typed_elem_idx) {
  *out_struct_idx = UINT32_MAX;
  *out_len = 0;
  *out_inner_len = 0;
  if (out_typed_elem_idx) *out_typed_elem_idx = UINT32_MAX;
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 3 ||
      memcmp(h->data.lit_string.value, "Buf", 3) != 0) return false;
  if (node->data.command.arg_count != 2) return true; /* shape error; caller reports */
  AstNode* n_arg = node->data.command.args[0];
  AstNode* t_arg = node->data.command.args[1];
  if (n_arg->type == AST_LIT_INT && n_arg->data.lit_int.value > 0 &&
      n_arg->data.lit_int.value <= INT32_MAX) {
    *out_len = (uint32_t)n_arg->data.lit_int.value;
  }
  if (t_arg->type == AST_LIT_STRING) {
    const char* nm = t_arg->data.lit_string.value;
    uint32_t    nl = t_arg->data.lit_string.length;
    if (is_type_keyword(nm, nl)) {
      *out_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    } else {
      /* Struct element (M4.1): look up by name in the typer's struct
       * registry. Real struct indices live below JACL_SCALAR_VEC_BASE
       * so the encoding is unambiguous with the scalar sentinel. */
      uint32_t si = typer__struct_index(tc, nm, nl);
      if (si != UINT32_MAX) *out_struct_idx = si;
    }
  } else if (t_arg->type == AST_COMMAND &&
             t_arg->data.command.head &&
             t_arg->data.command.head->type == AST_LIT_STRING &&
             t_arg->data.command.head->data.lit_string.length == 3 &&
             memcmp(t_arg->data.command.head->data.lit_string.value, "Buf", 3) == 0) {
    /* Nested buf element type: [Buf N [Buf M ...]] -- recursively
     * intern the inner buf as a TYPE_SHAPE_BUF entry (Phase 5b of
     * TYPE_REGISTRY_REFACTOR.md). The outer buf binding's struct_idx
     * holds the inner shape's registry idx; the inner shape itself
     * carries len + elem (which may be another shape idx, allowing
     * arbitrary nesting depth at declaration time). Arrow-chain
     * indexing semantics for depth >= 3 are still being wired up;
     * declarations type cleanly and [buf-len] / [addr] work today. */
    uint32_t inner_elem_sidx = UINT32_MAX;
    uint32_t inner_M = 0;
    uint32_t inner_inner_M = 0;
    if (typer__buf_type_full(tc, t_arg, &inner_elem_sidx, &inner_M,
                             &inner_inner_M, NULL) &&
        inner_M > 0 && inner_elem_sidx != UINT32_MAX) {
      uint32_t inner_shape_idx =
          type_shape_intern_buf(tc->shared_reg, inner_M, inner_elem_sidx);
      if (inner_shape_idx != UINT32_MAX) {
        *out_struct_idx = inner_shape_idx;
      }
    }
    /* If the inner form is malformed (zero/missing N or unresolved
     * T), leave *out_struct_idx as UINT32_MAX so the caller's
     * `bad_elem` diagnostic fires. */
  } else if (t_arg->type == AST_COMMAND &&
             t_arg->data.command.head &&
             t_arg->data.command.head->type == AST_LIT_STRING &&
             t_arg->data.command.head->data.lit_string.length == 3 &&
             memcmp(t_arg->data.command.head->data.lit_string.value, "Vec", 3) == 0 &&
             t_arg->data.command.arg_count == 1 &&
             t_arg->data.command.args[0]->type == AST_LIT_STRING) {
    /* Typed-vec element type: [Buf N [Vec T]] (M4.4 ext, now via the
     * typer's shape registry as of TYPE_REGISTRY_REFACTOR.md Phase 3).
     * Interns a TYPE_SHAPE_TYPED_VEC entry; binding.struct_idx holds
     * the resulting registry idx (>= TYPER_MAX_STRUCTS, disjoint from
     * struct indices in tc->structs[]). */
    AstNode* t_inner = t_arg->data.command.args[0];
    const char* nm = t_inner->data.lit_string.value;
    uint32_t    nl = t_inner->data.lit_string.length;
    uint32_t inner_idx = UINT32_MAX;
    if (is_type_keyword(nm, nl)) {
      inner_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
    } else {
      uint32_t si = typer__struct_index(tc, nm, nl);
      if (si != UINT32_MAX) inner_idx = si;
    }
    if (inner_idx != UINT32_MAX) {
      uint32_t shape_idx = type_shape_intern_typed_vec(tc->shared_reg, inner_idx);
      if (shape_idx != UINT32_MAX) *out_struct_idx = shape_idx;
      if (out_typed_elem_idx) *out_typed_elem_idx = inner_idx; /* legacy mirror */
    }
  } else if (t_arg->type == AST_COMMAND &&
             t_arg->data.command.head &&
             t_arg->data.command.head->type == AST_LIT_STRING &&
             t_arg->data.command.head->data.lit_string.length == 3 &&
             memcmp(t_arg->data.command.head->data.lit_string.value, "Map", 3) == 0 &&
             t_arg->data.command.arg_count == 2 &&
             t_arg->data.command.args[0]->type == AST_LIT_STRING &&
             t_arg->data.command.args[1]->type == AST_LIT_STRING) {
    /* Typed-map element type: [Buf N [Map K V]] (Phase 3; the one-arg
     * [Map V] form was removed — dyn keys are spelled [Map dyn V]).
     * Each slot is a tagged JaclVal pointing to a typed-map value.
     * K + V both ride on one shape registry entry; binding stores the
     * entry's idx, freeing aux fields permanently for any future
     * nesting depth. */
    AstNode* k_node = t_arg->data.command.args[0];
    AstNode* v_node = t_arg->data.command.args[1];
    uint32_t key_idx = UINT32_MAX;
    if (k_node) {
      const char* nm = k_node->data.lit_string.value;
      uint32_t    nl = k_node->data.lit_string.length;
      if (is_type_keyword(nm, nl)) {
        JaclType kkw = type_from_keyword(nm, nl);
        /* dyn keys normalize to the UINT32_MAX convention (VM 0xFFFF). */
        key_idx = (kkw == TYPE_DYN) ? UINT32_MAX : JACL_SCALAR_TYPE_IDX(kkw);
      } else {
        uint32_t si = typer__struct_index(tc, nm, nl);
        if (si != UINT32_MAX) key_idx = si;
        if (key_idx == UINT32_MAX) return true; /* bad_elem */
      }
    }
    uint32_t value_idx = UINT32_MAX;
    {
      const char* nm = v_node->data.lit_string.value;
      uint32_t    nl = v_node->data.lit_string.length;
      if (is_type_keyword(nm, nl)) {
        value_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
      } else {
        uint32_t si = typer__struct_index(tc, nm, nl);
        if (si != UINT32_MAX) value_idx = si;
        if (value_idx == UINT32_MAX) return true; /* bad_elem */
      }
    }
    uint32_t shape_idx = type_shape_intern_typed_map(tc->shared_reg,
                                                     key_idx, value_idx);
    if (shape_idx != UINT32_MAX) *out_struct_idx = shape_idx;
  } else if (t_arg->type == AST_COMMAND) {
    /* Pointer element [Buf N [Ptr T]] (Phase 5 compose case). Each
     * slot stores a tagged JaclVal (the [Ptr T] value -- runtime
     * encoding is a heap-boxed u64). The pointee T is carried by the
     * shape entry so buf-get narrows downstream pointer-arrow chains
     * to T. */
    uint32_t pointee_idx = UINT32_MAX;
    if (typer__ptr_type(tc, t_arg, &pointee_idx)) {
      uint32_t shape_idx = type_shape_intern_ptr(tc->shared_reg, pointee_idx);
      if (shape_idx != UINT32_MAX) *out_struct_idx = shape_idx;
    } else {
      /* Future element [Buf N [Future T]] (Phase 5 compose case).
       * Same ref-elem storage pattern as Ptr; the resolved-to type T
       * is carried by the shape entry. */
      uint32_t fut_idx = UINT32_MAX;
      if (typer__future_type(tc, t_arg, &fut_idx)) {
        uint32_t shape_idx = type_shape_intern_future(tc->shared_reg, fut_idx);
        if (shape_idx != UINT32_MAX) *out_struct_idx = shape_idx;
      } else {
        /* Box element [Buf N [Box T]] (Phase 5 compose case). Tagged
         * slot, runtime is OBJ_BOX_INLINE or OBJ_MUT_REF; the inner
         * T rides on the shape entry. */
        uint32_t box_idx = UINT32_MAX;
        if (typer__box_type(tc, t_arg, &box_idx)) {
          uint32_t shape_idx = type_shape_intern_box(tc->shared_reg, box_idx);
          if (shape_idx != UINT32_MAX) *out_struct_idx = shape_idx;
        }
      }
    }
  }
  return true;
}

/* Compatibility wrapper -- the same as typer__buf_type_full but
 * discards the inner-len + typed-elem out params. Existing callers
 * that don't yet care about nested or typed-collection elements use
 * this. */
static bool typer__buf_type(TyperCtx* tc, AstNode* node,
                            uint32_t* out_struct_idx, uint32_t* out_len) {
  uint32_t inner_len_discard;
  return typer__buf_type_full(tc, node, out_struct_idx, out_len,
                              &inner_len_discard, NULL);
}

/* Recognize [Vec T] / [Map K V] type expressions. Returns 1 for
 * [Vec T], 3 for [Map K V], 0 if not a typed-collection expression.
 * Mirrors compiler__typed_collection_expr in compiler.c.
 *
 * The one-arg [Map V] form was REMOVED (2026-06-10): maps always take a
 * key and a value type, `map` is shorthand for [Map dyn dyn], and dyn
 * keys are spelled [Map dyn V]. Kind 2 is never returned anymore; the
 * surfaces that resolve type expressions call typer__map_v_form to emit
 * a targeted migration diagnostic. */
static int typer__typed_collection_kind(AstNode* node) {
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return 0;
  AstNode* h = node->data.command.head;
  if (h->type != AST_LIT_STRING || h->data.lit_string.length != 3) return 0;
  int kind = 0;
  if (memcmp(h->data.lit_string.value, "Vec", 3) == 0) kind = 1;
  else if (memcmp(h->data.lit_string.value, "Map", 3) == 0) kind = 2;
  if (kind == 0) return 0;
  uint32_t ac = node->data.command.arg_count;
  if (kind == 2) {
    if (ac == 2 &&
        node->data.command.args[0]->type == AST_LIT_STRING &&
        node->data.command.args[1]->type == AST_LIT_STRING) {
      return 3;
    }
    return 0;  /* one-arg [Map V] removed — see typer__map_v_form */
  }
  if (ac != 1 || node->data.command.args[0]->type != AST_LIT_STRING) return 0;
  return kind;
}

/* Detect the removed one-arg [Map V] form so resolution surfaces (ctor,
 * def annotation, params, return types) can emit the migration error
 * instead of a generic unknown-type diagnostic. */
static bool typer__map_v_form(AstNode* node) {
  if (!node || node->type != AST_COMMAND || !node->data.command.head) return false;
  AstNode* h = node->data.command.head;
  return h->type == AST_LIT_STRING && h->data.lit_string.length == 3 &&
         memcmp(h->data.lit_string.value, "Map", 3) == 0 &&
         node->data.command.arg_count == 1;
}

#define TYPER_MAP_V_REMOVED_MSG \
  "[Map V] was removed: maps are always [Map K V] — use [Map dyn V] " \
  "for dyn keys (`map` is shorthand for [Map dyn dyn])"

/* Try to extract a JaclType keyword from a string literal node.
 * Returns true and writes *out_type if the node is a known type keyword. */
static bool typer__node_as_type_keyword(AstNode* node, JaclType* out_type) {
  if (!node || node->type != AST_LIT_STRING) return false;
  const char* w = node->data.lit_string.value;
  uint32_t    n = node->data.lit_string.length;
  if (!is_type_keyword(w, n)) return false;
  *out_type = type_from_keyword(w, n);
  return true;
}

/* Parse the family of binding forms that resolve to def/mut/set:
 *   def NAME EXPR / mut NAME EXPR
 *   def TYPE NAME EXPR / mut TYPE NAME EXPR
 *   NAME = EXPR / NAME : EXPR     (sugar — argc=2, args[0]=name)
 *   [TYPE NAME] = EXPR / [TYPE NAME] : EXPR  (sugar — argc=2, args[0]=AST_COMMAND)
 * Adds the binding to the current scope and recurses into EXPR with
 * declared_type pushed as expected_type. Returns true if handled.
 * Does not handle destructuring forms — those default to TYPE_DYN. */
/* Forward decl: defined below; needed by the Phase B typed-closure
 * monomorphization walk in handle_def_or_mut. */
static uint32_t typer__parse_params(TyperCtx* tc, AstNode* params,
                                    AstNode* (*name_nodes_out)[TYPER_MAX_PROC_PARAMS],
                                    JaclType (*types_out)[TYPER_MAX_PROC_PARAMS],
                                    uint32_t (*struct_idxs_out)[TYPER_MAX_PROC_PARAMS],
                                    uint32_t (*shape_idxs_out)[TYPER_MAX_PROC_PARAMS]);
/* Forward decl: B3b call-return closure-binding stamp uses it before its def. */
static bool typer__decode_proc_shape(TyperCtx* tc, uint32_t shape_idx,
                                     uint8_t* out_pcount, uint8_t* out_ptypes,
                                     uint8_t* out_rtype);
/* Forward decls: a standalone proc-literal RHS bound UNTYPED (`def f [proc
 * {i32 x} i32 {…}]`) interns its (possibly partial, dyn-slotted) signature so
 * the binding inherits it. Defined below. */
static uint32_t typer__intern_proc_literal_shape(TyperCtx* tc, AstNode* lit);
static uint32_t typer__portable_proc_shape(TyperCtx* tc, uint32_t typer_idx);
/* True iff a proc literal carries ≥1 type annotation (a typed param or a
 * declared return) — the threshold for inheriting a signature on an untyped
 * binding; a fully-unannotated literal stays dyn (the bridge for untyped proc
 * bindings). */
static bool typer__proc_literal_has_annotation(TyperCtx* tc, AstNode* lit) {
  if (!lit || lit->type != AST_COMMAND ||
      lit->data.command.head_id != HEAD_PROC) return false;
  uint32_t ac = lit->data.command.arg_count;
  if (ac == 4) return true;  /* explicit return type present */
  AstNode* params = (ac == 3) ? lit->data.command.args[1] : NULL;
  if (!params) return false;
  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pc = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);
  for (uint32_t k = 0; k < pc && k < TYPER_MAX_PROC_PARAMS; k++)
    if (pt[k] != TYPE_DYN) return true;  /* a typed param */
  return false;
}

/* The word `..` of a destructuring pattern (`{..}`, `{x ..}`, `{x, ..rest}`). */
static bool typer__is_dotdot(const AstNode* n) {
  return n->type == AST_LIT_STRING && n->data.lit_string.length == 2 &&
         memcmp(n->data.lit_string.value, "..", 2) == 0;
}

/* Bind a name a `{…}` destructuring pattern introduces: at `t` when it is given, else at the
 * type of the field it names when the value is a struct with that field, else dyn. */
static void typer__bind_pattern_name(TyperCtx* tc, const TyperStruct* src, const char* nm,
                                     uint32_t nl, uint32_t mark, JaclType t) {
  uint32_t si = UINT32_MAX;
  for (uint32_t fi = 0; t == TYPE_DYN && src && fi < src->field_count; fi++) {
    if (src->field_name_lens[fi] != nl || memcmp(src->field_names[fi], nm, nl) != 0) continue;
    t = (JaclType)src->field_types[fi];
    if (t == TYPE_STRUCT) si = src->field_struct_idxs[fi];
  }
  typer__scope_add(tc, nm, nl, mark, (uint8_t)t, si);
}

static bool typer__handle_def_or_mut(TyperCtx* tc, AstNode* node) {
  AstNode** args = node->data.command.args;
  uint32_t  argc = node->data.command.arg_count;

  JaclType  declared_type = TYPE_DYN;
  AstNode*  name_node     = NULL;
  AstNode*  value_node    = NULL;

  uint32_t declared_struct_idx        = UINT32_MAX;
  uint32_t declared_buf_len           = 0;
  uint32_t declared_buf_typed_elem_idx = UINT32_MAX;

  /* Typed-closure signature from a [Proc [P…] R] annotation (Phase B). */
  bool     declared_proc          = false;
  uint8_t  declared_proc_pcount    = 0;
  JaclType declared_proc_ptypes[TYPER_MAX_PROC_PARAMS];
  uint32_t declared_proc_pidxs[TYPER_MAX_PROC_PARAMS];
  JaclType declared_proc_rtype     = TYPE_NIL;
  uint32_t declared_proc_ridx      = UINT32_MAX;

  /* No-value buf form: `def [Buf N T] NAME` — argc==2 with args[0] a
   * Buf type annotation and args[1] the bare name. Zero-init is
   * implicit (the compiler emits OP_BUF_ZERO_LOCAL). See
   * BUFFER_DESIGN.md M2 / M4.2. */
  if (argc == 2 && args[1]->type == AST_LIT_STRING) {
    uint32_t buf_sidx;
    uint32_t buf_len;
    uint32_t buf_inner_len = 0;
    uint32_t buf_typed_elem_idx = UINT32_MAX;
    if (typer__buf_type_full(tc, args[0], &buf_sidx, &buf_len,
                             &buf_inner_len, &buf_typed_elem_idx)) {
      char err[256];
      if (buf_len == 0) {
        jacl_format_buf_bad_len(err, sizeof(err));
        typer__error(tc, args[0]->start.line, args[0]->start.column, err);
      }
      if (buf_sidx == UINT32_MAX) {
        jacl_format_buf_bad_elem(err, sizeof(err));
        typer__error(tc, args[0]->start.line, args[0]->start.column, err);
      }
      typer__scope_add(tc, args[1]->data.lit_string.value,
                       args[1]->data.lit_string.length,
                       args[1]->scope_mark,
                       (uint8_t)TYPE_BUF, buf_sidx);
      if (buf_len > 0 && tc->binding_count > 0) {
        tc->bindings[tc->binding_count - 1].buf_len = buf_len;
        tc->bindings[tc->binding_count - 1].buf_inner_len = buf_inner_len;
        /* For [Buf N [Vec T]] (M4.4 ext) the inner T idx is stashed in
         * key_struct_idx so buf-get can narrow to TYPE_TYPED_VEC + T. */
        tc->bindings[tc->binding_count - 1].key_struct_idx = buf_typed_elem_idx;
      }
      node->inferred_type       = TYPE_NIL;
      node->inferred_struct_idx = UINT32_MAX;
      return true;
    }
  }

  if (argc == 3) {
    /* Keyword form: def TYPE NAME VALUE, or def StructName NAME VALUE,
     * or def [Vec T] / [Map K V] / [Buf N T] NAME VALUE for typed
     * collections / buffers. */
    if (typer__node_as_type_keyword(args[0], &declared_type)) {
      /* type keyword */
    } else if (args[0]->type == AST_LIT_STRING) {
      /* Possibly a registered struct name. */
      const TyperStruct* sd = typer__find_struct(tc,
          args[0]->data.lit_string.value, args[0]->data.lit_string.length);
      if (sd) {
        declared_type = TYPE_STRUCT;
        for (uint32_t si = 0; si < tc->struct_count; si++) {
          if (&tc->structs[si] == sd) { declared_struct_idx = si; break; }
        }
      } else {
        return false;
      }
    } else {
      uint32_t fut_sidx;
      uint32_t ptr_sidx;
      uint32_t buf_sidx;
      uint32_t buf_len;
      uint32_t buf_inner_len_3 = 0;
      uint32_t buf_typed_elem_idx_3 = UINT32_MAX;
      uint32_t box_sidx;
      uint32_t arr_elem_idx;
      bool proc_supported = true;
      if (typer__proc_type(tc, args[0], &declared_proc_pcount,
                           declared_proc_ptypes, declared_proc_pidxs,
                           &declared_proc_rtype, &declared_proc_ridx,
                           &proc_supported)) {
        if (!proc_supported) {
          typer__error(tc, args[0]->start.line, args[0]->start.column,
                       "typed-closure [Proc …] struct/compound param or return "
                       "types are not yet supported (Phase B3) — use scalar "
                       "types or `dyn`");
        }
        declared_type = TYPE_CLOSURE;
        declared_proc = true;
        {
          bool psh_sup = true;
          declared_struct_idx = typer__intern_proc_shape(tc, args[0], &psh_sup);
        }
      } else if (typer__future_type(tc, args[0], &fut_sidx)) {
        declared_type = TYPE_FUTURE;
        declared_struct_idx = fut_sidx;
      } else if (typer__ptr_type(tc, args[0], &ptr_sidx)) {
        declared_type = TYPE_PTR;
        declared_struct_idx = ptr_sidx;
      } else if (typer__box_type(tc, args[0], &box_sidx)) {
        declared_type = TYPE_BOX;
        declared_struct_idx = box_sidx;
      } else if (typer__arr_type(tc, args[0], &arr_elem_idx)) {
        /* Ref-element [Arr T] annotations (def [Arr str] / [Arr dyn] a):
         * dyn arr rep — resolve to TYPE_ARR (+ str stamp), mirroring the
         * [Vec str] annotation arm. */
        if (arr_elem_idx == JACL_SCALAR_TYPE_IDX(TYPE_STR) ||
            arr_elem_idx == JACL_SCALAR_TYPE_IDX(TYPE_DYN)) {
          declared_type = TYPE_ARR;
          declared_struct_idx =
              (arr_elem_idx == JACL_SCALAR_TYPE_IDX(TYPE_STR))
                  ? arr_elem_idx : UINT32_MAX;
        } else {
          declared_type = TYPE_TYPED_ARR;
          declared_struct_idx = arr_elem_idx;
        }
      } else if (typer__buf_type_full(tc, args[0], &buf_sidx, &buf_len,
                                      &buf_inner_len_3, &buf_typed_elem_idx_3)) {
        char err[256];
        if (buf_len == 0) {
          jacl_format_buf_bad_len(err, sizeof(err));
          typer__error(tc, args[0]->start.line, args[0]->start.column, err);
        }
        if (buf_sidx == UINT32_MAX) {
          jacl_format_buf_bad_elem(err, sizeof(err));
          typer__error(tc, args[0]->start.line, args[0]->start.column, err);
        }
        declared_type = TYPE_BUF;
        declared_struct_idx = buf_sidx;
        declared_buf_len = buf_len;
        declared_buf_typed_elem_idx = buf_typed_elem_idx_3;
        (void)buf_inner_len_3;
      } else {
        if (typer__map_v_form(args[0])) {
          typer__error(tc, args[0]->start.line, args[0]->start.column,
                       TYPER_MAP_V_REMOVED_MSG);
          return false;
        }
        int tcoll = typer__typed_collection_kind(args[0]);
        /* Ref-element / nested-element [Vec T] annotations resolve to
         * TYPE_VEC (+ stamp / typer-side shape idx in the binding). */
        bool vec_ref_ann = false;
        if (tcoll == 1 &&
            args[0]->data.command.args[0]->type == AST_LIT_STRING &&
            is_type_keyword(args[0]->data.command.args[0]->data.lit_string.value,
                            args[0]->data.command.args[0]->data.lit_string.length)) {
          JaclType aet = type_from_keyword(
              args[0]->data.command.args[0]->data.lit_string.value,
              args[0]->data.command.args[0]->data.lit_string.length);
          if (aet == TYPE_STR || aet == TYPE_DYN) {
            declared_type = TYPE_VEC;
            declared_struct_idx = (aet == TYPE_STR)
                ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
            vec_ref_ann = true;
          }
        } else if (tcoll == 0 && args[0]->data.command.head &&
                   args[0]->data.command.head->type == AST_LIT_STRING &&
                   args[0]->data.command.head->data.lit_string.length == 3 &&
                   (memcmp(args[0]->data.command.head->data.lit_string.value,
                          "Vec", 3) == 0 ||
                    memcmp(args[0]->data.command.head->data.lit_string.value,
                          "Arr", 3) == 0) &&
                   args[0]->data.command.arg_count == 1 &&
                   args[0]->data.command.args[0]->type == AST_COMMAND) {
          /* Nested-element [Vec [Proc …]] / [Arr [Proc …]] declared type:
           * plain-rep ref collection carrying the typer-side element shape on
           * the binding (the AST stamp stays suppressed; cross-registry rule).
           * vec_ref_ann reuses the skip-typed-resolution gate. */
          bool _arr_ann =
              memcmp(args[0]->data.command.head->data.lit_string.value,
                     "Arr", 3) == 0;
          uint32_t esh =
              typer__nested_elem_shape(tc, args[0]->data.command.args[0]);
          if (esh != UINT32_MAX) {
            declared_type = _arr_ann ? TYPE_ARR : TYPE_VEC;
            declared_struct_idx = esh;
            vec_ref_ann = true;
          }
        }
        /* Ref-kind VALUE [Map K V] annotations (def [Map K str] m /
         * def [Map str dyn] m): plain-map rep — resolve to TYPE_MAP;
         * stamps inherit from the RHS ctor via the TYPE_MAP def arm
         * (declared value stamp wins below). */
        if (!vec_ref_ann && tcoll == 3) {
          AstNode* vn = args[0]->data.command.args[1];
          if (vn && vn->type == AST_LIT_STRING &&
              is_type_keyword(vn->data.lit_string.value,
                              vn->data.lit_string.length)) {
            JaclType avt = type_from_keyword(vn->data.lit_string.value,
                                             vn->data.lit_string.length);
            if (avt == TYPE_STR || avt == TYPE_DYN) {
              declared_type = TYPE_MAP;
              declared_struct_idx = (avt == TYPE_STR)
                  ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
              vec_ref_ann = true;  /* reuse the skip-typed-resolution gate */
            }
          }
        }
        if (!vec_ref_ann) {
          if (tcoll == 1) declared_type = TYPE_TYPED_VEC;
          else if (tcoll == 2 || tcoll == 3) declared_type = TYPE_TYPED_MAP;
          else return false;
        }
        if (!vec_ref_ann) {
        /* Element struct_idx for [Vec T] / [Map V] / [Map K V] declared types. */
        AstNode* type_arg = (tcoll == 3)
            ? args[0]->data.command.args[1]
            : args[0]->data.command.args[0];
        if (type_arg && type_arg->type == AST_LIT_STRING) {
          const char* nm = type_arg->data.lit_string.value;
          uint32_t    nl = type_arg->data.lit_string.length;
          if (is_type_keyword(nm, nl)) {
            declared_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
          } else {
            uint32_t si = typer__struct_index(tc, nm, nl);
            if (si != UINT32_MAX) declared_struct_idx = si;
          }
        }
        }
      }
    }
    name_node  = args[1];
    value_node = args[2];
  } else if (argc == 2) {
    /* Two-arg shapes:
     *   def NAME VALUE                           — keyword + bare name
     *   [TYPE NAME] = VALUE / [TYPE NAME] : VALUE — sugar with typed LHS
     *   def DESTRUCTURE_VEC VALUE                 — vec destructuring
     *   def DESTRUCTURE_NAMED VALUE               — struct/map destructuring
     * The sugar form's LHS is an AST_COMMAND with head=type and one arg=name. */
    if (args[0]->type == AST_DESTRUCTURE_VEC) {
      JaclType saved_et = tc->expected_type;
      tc->expected_type = TYPE_DYN;
      typer__infer_node(tc, args[1]);
      tc->expected_type = saved_et;
      uint32_t cnt = args[0]->data.destructure_vec.count;
      for (uint32_t i = 0; i < cnt; i++) {
        JaclType t = TYPE_DYN;
        if (args[0]->data.destructure_vec.types &&
            args[0]->data.destructure_vec.types[i] &&
            is_type_keyword(args[0]->data.destructure_vec.types[i],
                            args[0]->data.destructure_vec.type_lens[i])) {
          t = type_from_keyword(args[0]->data.destructure_vec.types[i],
                                args[0]->data.destructure_vec.type_lens[i]);
        }
        typer__scope_add(tc,
            args[0]->data.destructure_vec.names[i],
            args[0]->data.destructure_vec.name_lens[i],
            args[0]->scope_mark, (uint8_t)t, UINT32_MAX);
      }
      node->inferred_type = TYPE_NIL;
      return true;
    }
    if (args[0]->type == AST_DESTRUCTURE_NAMED) {
      JaclType saved_et = tc->expected_type;
      tc->expected_type = TYPE_DYN;
      typer__infer_node(tc, args[1]);
      tc->expected_type = saved_et;
      uint32_t cnt = args[0]->data.destructure_named.count;
      /* If the value is a struct, look up field types from the registry
       * so destructured names get the right type. */
      const TyperStruct* src_struct = NULL;
      if (args[1]->inferred_type == TYPE_STRUCT &&
          args[1]->inferred_struct_idx != UINT32_MAX &&
          args[1]->inferred_struct_idx < tc->struct_count) {
        src_struct = &tc->structs[args[1]->inferred_struct_idx];
      }
      for (uint32_t i = 0; i < cnt; i++) {
        JaclType t = TYPE_DYN;
        /* Explicit type annotation wins. */
        if (args[0]->data.destructure_named.types &&
            args[0]->data.destructure_named.types[i] &&
            is_type_keyword(args[0]->data.destructure_named.types[i],
                            args[0]->data.destructure_named.type_lens[i])) {
          t = type_from_keyword(args[0]->data.destructure_named.types[i],
                                args[0]->data.destructure_named.type_lens[i]);
        } else if (src_struct) {
          /* Match destructured name against source struct's field names. */
          const char* dn = args[0]->data.destructure_named.names[i];
          uint32_t    dl = args[0]->data.destructure_named.name_lens[i];
          for (uint32_t fi = 0; fi < src_struct->field_count; fi++) {
            if (src_struct->field_name_lens[fi] == dl &&
                memcmp(src_struct->field_names[fi], dn, dl) == 0) {
              t = (JaclType)src_struct->field_types[fi];
              break;
            }
          }
        }
        typer__scope_add(tc,
            args[0]->data.destructure_named.names[i],
            args[0]->data.destructure_named.name_lens[i],
            args[0]->scope_mark, (uint8_t)t, UINT32_MAX);
      }
      node->inferred_type = TYPE_NIL;
      return true;
    }
    if (args[0]->type == AST_BLOCK) {
      /* `{x, y}` named destructuring (parser produces AST_BLOCK
       * with each name as a zero-arg AST_COMMAND inside).
       * Match destructured names against the source struct's field
       * types when available. The names are the ones codegen binds, so
       * none of them resolves to an outer binding here: every word of an
       * item (`{a b}` is two), `..rest` (the word `..` then the name, or a
       * spread of the name), and a bare `..`, which stands for every field
       * of the struct (#280). A typed item `i32 x` binds x at i32. */
      JaclType saved_et = tc->expected_type;
      tc->expected_type = TYPE_DYN;
      typer__infer_node(tc, args[1]);
      tc->expected_type = saved_et;
      const TyperStruct* src_struct = NULL;
      if (args[1]->inferred_type == TYPE_STRUCT &&
          args[1]->inferred_struct_idx < tc->struct_count) {
        src_struct = &tc->structs[args[1]->inferred_struct_idx];
      }
      /* Flatten the items into words as codegen does, setting typed items
       * (`i32 x`) aside. */
      uint32_t bcount = args[0]->data.block.count;
      AstNode* toks[64];  uint32_t nt = 0;
      AstNode* typed[64]; uint32_t ntyped = 0;
      AstNode* dd = NULL;   /* a bare `..`: it stands for every field */
      for (uint32_t i = 0; i < bcount; i++) {
        AstNode* item = args[0]->data.block.commands[i];
        if (typer__is_dotdot(item)) { dd = item; continue; }
        if (item->type != AST_COMMAND || !item->data.command.head) continue;
        AstNode*  h  = item->data.command.head;
        AstNode** ia = item->data.command.args;
        uint32_t  ac = item->data.command.arg_count;
        if (ac == 1 && h->type == AST_LIT_STRING && ia[0]->type == AST_LIT_STRING &&
            is_type_keyword(h->data.lit_string.value, h->data.lit_string.length)) {
          if (ntyped < 64) typed[ntyped++] = item;
          continue;
        }
        if (nt < 64) toks[nt++] = h;
        for (uint32_t j = 0; j < ac && nt < 64; j++) toks[nt++] = ia[j];
      }
      if (nt > 0 && typer__is_dotdot(toks[nt - 1])) dd = toks[--nt];   /* `{x ..}` */
      /* `..`'s fields go in first, so a field the pattern names as well
       * takes that item's type. */
      for (uint32_t fi = 0; dd && src_struct && fi < src_struct->field_count; fi++)
        typer__bind_pattern_name(tc, src_struct, src_struct->field_names[fi],
                                 src_struct->field_name_lens[fi], dd->scope_mark, TYPE_DYN);
      for (uint32_t i = 0; i < ntyped; i++) {
        AstNode* h = typed[i]->data.command.head;
        AstNode* n = typed[i]->data.command.args[0];
        typer__bind_pattern_name(tc, NULL, n->data.lit_string.value, n->data.lit_string.length,
                                 n->scope_mark,
                                 type_from_keyword(h->data.lit_string.value,
                                                   h->data.lit_string.length));
      }
      for (uint32_t k = 0; k < nt; k++) {
        /* `..rest` (the word `..` then the name, or a spread of the name)
         * collects the rest, so it is dyn; it is always last. */
        AstNode* t = toks[k];
        if (t->type == AST_SPREAD || (typer__is_dotdot(t) && k + 1 < nt)) {
          AstNode* rest = (t->type == AST_SPREAD) ? t->data.spread.expr : toks[k + 1];
          if (rest && rest->type == AST_LIT_STRING)
            typer__bind_pattern_name(tc, NULL, rest->data.lit_string.value,
                                     rest->data.lit_string.length, rest->scope_mark, TYPE_DYN);
          break;
        }
        if (t->type == AST_LIT_STRING)
          typer__bind_pattern_name(tc, src_struct, t->data.lit_string.value,
                                   t->data.lit_string.length, t->scope_mark, TYPE_DYN);
      }
      node->inferred_type = TYPE_NIL;
      return true;
    }
    if (args[0]->type == AST_COMMAND &&
        args[0]->data.command.arg_count == 0 &&
        args[0]->data.command.head &&
        args[0]->data.command.head->type == AST_LIT_STRING) {
      /* Binding name wrapped as a zero-arg command `[name]` — unwrap to the
       * head so the def/mut handler can read the name directly. */
      name_node  = args[0]->data.command.head;
      value_node = args[1];
    } else if (args[0]->type == AST_COMMAND &&
        args[0]->data.command.arg_count == 1 &&
        args[0]->data.command.head &&
        args[0]->data.command.head->type == AST_LIT_STRING) {
      /* Two shapes:
       *   [type_kw name] = value  → typed binding (declared_type set)
       *   [def name] = value      → surface `def x = 5` parses as
       *                             [= [def x] 5]; the redundant 'def'
       *                             head means "just bind name to value"
       *   [Struct name] = value   → typed struct binding (handled below
       *                             via the struct-name branch in argc==3)
       * For the typer, we just need to extract name_node; declared_type
       * is set only when the outer head is a type keyword. */
      typer__node_as_type_keyword(args[0]->data.command.head, &declared_type);
      name_node  = args[0]->data.command.args[0];
      value_node = args[1];
    } else {
      name_node  = args[0];
      value_node = args[1];
    }
  } else {
    return false;
  }

  if (name_node->type != AST_LIT_STRING) {
    /* Hygienic var-ref name forms — defer. */
    return false;
  }
  if (name_node->data.lit_string.length == 3 &&
      memcmp(name_node->data.lit_string.value, "ctx", 3) == 0) {
    typer__error(tc, name_node->start.line, name_node->start.column,
                 "'ctx' is reserved and cannot be used as a binding name");
  }

  /* Recurse into the value expression first (it must not see the new
   * binding — bindings come into scope only after their definition).
   * Push declared_type as expected_type so int/float literals can be
   * narrowed (mirrors compiler.c:6127-6129 / 6939-6941). */
  /* For an inline proc-literal RHS under a [Proc …] annotation we do the
   * declared-signature monomorphization walk (below) INSTEAD of the generic
   * walk: the generic walk types the body with the literal's own (untyped →
   * dyn) params and would raise a premature "body returns dyn" when an untyped
   * literal param needs the annotation's struct type (`{q}` under
   * [Proc [Point] …], whose `$q->x` is dyn until the param is bound to Point).
   * The re-walk binds the declared param types (incl. a struct idx). Only skip
   * the generic walk when that re-walk will actually run (a non-empty block
   * body); otherwise fall back so empty/odd literals keep their usual checks. */
  bool def_proc_mono = false;
  if (declared_proc && value_node->type == AST_COMMAND &&
      value_node->data.command.head_id == HEAD_PROC) {
    uint32_t pac0 = value_node->data.command.arg_count;
    AstNode* body0 = (pac0 == 4) ? value_node->data.command.args[3]
                   : (pac0 == 3) ? value_node->data.command.args[2] : NULL;
    AstNode* params0 = (pac0 == 3 || pac0 == 4)
                         ? value_node->data.command.args[1] : NULL;
    def_proc_mono = params0 && body0 && body0->type == AST_BLOCK &&
                    body0->data.block.count > 0;
  }
  JaclType saved_et   = tc->expected_type;
  tc->expected_type   = declared_type;
  if (!def_proc_mono) typer__infer_node(tc, value_node);
  tc->expected_type   = saved_et;
  /* The expectation reaches a bare literal directly, but a *command* value resets it at its
   * own boundary — so `def i64 d [* 2000000 1500]` walked as dyn. A constant subtree takes
   * its width from context (see typer__retype_literal), so hand it the declared one here and
   * the multiply happens at 64 bits rather than promoting and then needing a cast back. */
  if (!def_proc_mono && value_node) (void)typer__retype_literal(tc, value_node, declared_type);

  /* Untyped binding of a standalone proc-literal RHS (`def f [proc {i32 x} i32
   * {…}]`): the value walk types it TYPE_CLOSURE but doesn't intern a shape.
   * If the literal carries ≥1 annotation, intern its (possibly partial,
   * dyn-slotted) signature and stamp it so the binding inherits it below — a
   * fully-unannotated literal carries none and stays dyn. (A TYPED binding goes
   * through def_proc_mono above and already pins the declared signature.) */
  if (declared_type == TYPE_DYN && value_node &&
      value_node->type == AST_COMMAND &&
      value_node->data.command.head_id == HEAD_PROC &&
      value_node->inferred_struct_idx == UINT32_MAX &&
      typer__proc_literal_has_annotation(tc, value_node)) {
    uint32_t lsh = typer__intern_proc_literal_shape(tc, value_node);
    if (lsh != UINT32_MAX) {
      value_node->inferred_struct_idx = lsh;
      value_node->inferred_proc_shape_idx = typer__portable_proc_shape(tc, lsh);
    }
  }

  /* Phase B: monomorphize an inline proc-literal RHS against the declared
   * [Proc [P…] R] param types. The value walk above typed the body with its
   * OWN (untyped → dyn) params; re-type it ONCE more with the declared param
   * types bound, so body nodes carry typed stamps consistent with the
   * compiler's monomorphization. This is the LAST walk, so its stamps win.
   * Strict (unlike HOF inference's rollback): an explicit annotation pins the
   * types — a body that doesn't type under them is a real error. */
  if (declared_proc && value_node->type == AST_COMMAND &&
      value_node->data.command.head_id == HEAD_PROC) {
    uint8_t dpt_u8[TYPER_MAX_PROC_PARAMS];
    for (uint8_t k = 0; k < declared_proc_pcount && k < TYPER_MAX_PROC_PARAMS; k++)
      dpt_u8[k] = (uint8_t)declared_proc_ptypes[k];
    typer__check_proc_literal_conforms(tc, value_node, dpt_u8, declared_proc_pidxs,
                                       declared_proc_pcount, (uint8_t)declared_proc_rtype,
                                       declared_proc_ridx);
    uint32_t pac = value_node->data.command.arg_count;
    AstNode* params = (pac == 3 || pac == 4) ? value_node->data.command.args[1] : NULL;
    AstNode* body   = (pac == 4) ? value_node->data.command.args[3]
                    : (pac == 3) ? value_node->data.command.args[2] : NULL;
    if (params && body && body->type == AST_BLOCK && body->data.block.count > 0) {
      AstNode* pn[TYPER_MAX_PROC_PARAMS];
      JaclType pt[TYPER_MAX_PROC_PARAMS];
      uint32_t ps[TYPER_MAX_PROC_PARAMS];
      uint32_t pcount = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);
      typer__scope_push(tc);
      tc->proc_depth++;
      for (uint32_t i = 0; i < pcount; i++) {
        uint8_t  bt = (uint8_t)pt[i];
        uint32_t bs = ps[i];
        if (pt[i] == TYPE_DYN && i < declared_proc_pcount) {
          bt = (uint8_t)declared_proc_ptypes[i];
          bs = (declared_proc_ptypes[i] == TYPE_STRUCT) ? declared_proc_pidxs[i]
                                                        : UINT32_MAX;
        }
        typer__scope_add(tc, pn[i]->data.lit_string.value,
                         pn[i]->data.lit_string.length,
                         pn[i]->scope_mark, bt, bs);
        if (tc->binding_count > 0) tc->bindings[tc->binding_count - 1].is_param = true;
      }
      /* Push the declared return as expected_type on the TAIL so a bare
       * literal (`{99}` in `[Proc [] i64]`) narrows — mirrors handle_proc. */
      uint32_t bcount = body->data.block.count;
      for (uint32_t i = 0; i + 1 < bcount; i++)
        typer__infer_node(tc, body->data.block.commands[i]);
      JaclType saved_bet = tc->expected_type;
      if (declared_proc_rtype != TYPE_DYN) tc->expected_type = declared_proc_rtype;
      typer__infer_node(tc, body->data.block.commands[bcount - 1]);
      tc->expected_type = saved_bet;
      tc->proc_depth--;
      typer__scope_pop(tc);
      /* This was the only walk (the generic walk was skipped) — stamp the
       * literal as a closure value so the def-vs-actual check below sees it. */
      if (def_proc_mono) value_node->inferred_type = TYPE_CLOSURE;
    }
  }

  /* Type-check declared vs. actual. Mirrors compiler.c:6714-6726 (def)
   * and 5983-5995 (mut), but uses the shared formatters consistently.
   * Skipped for DYN declarations (decision 2 — DYN binding is itself
   * the explicit boundary marker; no cast required). Also skipped for
   * struct-to-struct since the typer doesn't yet enforce same-struct-
   * idx narrowing (compiler still owns that check). */
  if (declared_type != TYPE_DYN) {
    JaclType rhs_t = (JaclType)value_node->inferred_type;
    if (rhs_t == TYPE_DYN) {
      char err[160];
      jacl_format_assign_dyn_unnamed(err, sizeof(err), declared_type);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    } else if (rhs_t != declared_type &&
               !(declared_type == TYPE_STRUCT && rhs_t == TYPE_STRUCT)) {
      char err[160];
      jacl_format_assign_mismatch(err, sizeof(err),
          declared_type, rhs_t,
          name_node->data.lit_string.value,
          name_node->data.lit_string.length);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    } else if (declared_type == TYPE_PTR && rhs_t == TYPE_PTR &&
               declared_struct_idx != UINT32_MAX &&
               value_node->inferred_struct_idx != UINT32_MAX &&
               declared_struct_idx != value_node->inferred_struct_idx) {
      /* Both sides typed pointers but pointee idx mismatch — different
       * concrete types in spirit even though the JaclType tag matches. */
      char err[200];
      jacl_format_ptr_assign_pointee_mismatch(err, sizeof(err),
          name_node->data.lit_string.value,
          name_node->data.lit_string.length);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    } else if (declared_type == TYPE_BUF && rhs_t == TYPE_BUF &&
               declared_buf_len > 0 && value_node->inferred_buf_len > 0 &&
               declared_buf_len != value_node->inferred_buf_len) {
      char err[200];
      snprintf(err, sizeof(err),
               "type error: [Buf %u ...] constructor length must match declared [Buf %u ...]",
               (unsigned)value_node->inferred_buf_len, (unsigned)declared_buf_len);
      typer__error(tc, value_node->start.line, value_node->start.column, err);
    } else if (declared_proc && declared_type == TYPE_CLOSURE &&
               rhs_t == TYPE_CLOSURE &&
               declared_struct_idx != UINT32_MAX &&
               !(value_node->type == AST_COMMAND &&
                 value_node->data.command.head_id == HEAD_PROC)) {
      uint32_t rhs_sh = value_node->inferred_struct_idx;
      if (rhs_sh != UINT32_MAX &&
          !typer__proc_shapes_conform(tc, declared_struct_idx, rhs_sh)) {
        char err[224];
        snprintf(err, sizeof(err),
                 "type error: value for '%.*s' is not a closure conforming to the [Proc …] signature",
                 (int)name_node->data.lit_string.length, name_node->data.lit_string.value);
        typer__error(tc, value_node->start.line, value_node->start.column, err);
      }
    }
  }

  /* Effective type: declared wins. For an untyped def/mut, mirror
   * compiler.c:7013-7019: only unboxed scalars (i64/u64/f64), structs,
   * streams, and typed collections are inherited from the RHS; tagged
   * scalars (i32/u32/f32/bool/etc.) collapse to DYN.
   *
   * TYPE_BUF and TYPE_PTR are also inherited when the RHS is a typed-
   * constructor form (`[[Buf N T] ...]`, `[ptr-null [Ptr T]]`,
   * `[ptr-cast [Ptr T] $u]`, `[addr $p->field]`, etc.), letting users
   * drop the redundant LHS annotation. See BUFFER_DESIGN.md "LHS type
   * inference". */
  JaclType effective;
  if (declared_type != TYPE_DYN) {
    effective = declared_type;
  } else {
    JaclType rhs_t = (JaclType)value_node->inferred_type;
    if (is_unboxed_type(rhs_t) || rhs_t == TYPE_STRUCT ||
        rhs_t == TYPE_STREAM || is_typed_collection(rhs_t) ||
        rhs_t == TYPE_FUTURE || rhs_t == TYPE_BOX ||
        rhs_t == TYPE_BUF || rhs_t == TYPE_PTR ||
        rhs_t == TYPE_ARR || rhs_t == TYPE_TYPED_ARR) {
      effective = rhs_t;
    } else if (rhs_t == TYPE_CLOSURE &&
               value_node->inferred_struct_idx != UINT32_MAX) {
      /* A closure value with a statically-KNOWN signature — a named proc
       * (`$dbl`), a typed inline literal, or a call/get returning a [Proc …]
       * (incl. a propagated `[Vec [Proc …]]` element type) — is inherited as
       * TYPE_CLOSURE so the binding stays *passable* to a [Proc …] sink, not
       * just callable. An unannotated literal (`[proc {x} {…}]`, shape idx
       * unset) has no known signature and stays dyn. This mirrors how structs
       * and typed collections inherit their concrete type; the closure case
       * was the missing one. */
      effective = TYPE_CLOSURE;
    } else {
      effective = TYPE_DYN;
    }
  }
  uint32_t struct_idx = UINT32_MAX;
  uint32_t key_struct_idx = UINT32_MAX;
  uint32_t inherited_buf_len = 0;
  /* Ref-element [Vec T] (e.g. [Vec str]): plain-vec rep carrying a static
   * element stamp — propagate it into the binding so var-ref reads keep the
   * element type and for-loops over the binding narrow. A struct element
   * stamp (`[vec [P …] [P …]]`, #280) is what this value holds, not a
   * declared type: a `mut` may be set to any vec later, so only a `def`
   * keeps it. */
  bool vec_stamp = value_node->inferred_struct_idx != UINT32_MAX &&
                   !(node->data.command.head_id == HEAD_MUT &&
                     value_node->inferred_struct_idx < tc->struct_count);
  if (effective == TYPE_DYN && (JaclType)value_node->inferred_type == TYPE_VEC &&
      vec_stamp) {
    effective = TYPE_VEC;
  }
  if (effective == TYPE_VEC && vec_stamp) {
    struct_idx = value_node->inferred_struct_idx;
  }
  /* Ref-kind [Map ...] forms ([Map str], [Map K str], [Map str dyn]):
   * plain-map rep carrying static key/value stamps — propagate both into
   * the binding so var-ref reads keep them (mirrors the [Vec str] arm). */
  if (effective == TYPE_DYN &&
      (JaclType)value_node->inferred_type == TYPE_MAP &&
      (value_node->inferred_struct_idx != UINT32_MAX ||
       value_node->inferred_key_struct_idx != UINT32_MAX)) {
    effective = TYPE_MAP;
  }
  if (effective == TYPE_MAP) {
    if (declared_struct_idx != UINT32_MAX)
      struct_idx = declared_struct_idx;  /* def [Map K str] annotation wins */
    else if (value_node->inferred_struct_idx != UINT32_MAX)
      struct_idx = value_node->inferred_struct_idx;
    if (value_node->inferred_key_struct_idx != UINT32_MAX)
      key_struct_idx = value_node->inferred_key_struct_idx;
  }
  /* Nested compound VALUE map ([Map str [Vec i64]] …): the AST value
   * stamp is UINT32_MAX by the cross-registry rule — re-derive the
   * TYPER-SIDE value shape from the ctor head into the BINDING (mirrors
   * the [Vec [Vec T]] block above). Key stamp flows via the TYPE_MAP arm. */
  if ((JaclType)value_node->inferred_type == TYPE_MAP &&
      value_node->inferred_struct_idx == UINT32_MAX &&
      value_node->type == AST_COMMAND &&
      value_node->data.command.head &&
      value_node->data.command.head->type == AST_COMMAND &&
      value_node->data.command.head->data.command.head &&
      value_node->data.command.head->data.command.head->type ==
          AST_LIT_STRING &&
      value_node->data.command.head->data.command.head
          ->data.lit_string.length == 3 &&
      memcmp(value_node->data.command.head->data.command.head
                 ->data.lit_string.value, "Map", 3) == 0 &&
      value_node->data.command.head->data.command.arg_count == 2 &&
      value_node->data.command.head->data.command.args[1]->type ==
          AST_COMMAND) {
    uint32_t vsh = typer__nested_elem_shape(
        tc, value_node->data.command.head->data.command.args[1]);
    if (vsh != UINT32_MAX) {
      effective = TYPE_MAP;
      struct_idx = vsh;  /* typer-side shape — binding-only */
    }
  }
  /* Typed stream ([Stream T] / derived transform/filter/take streams):
   * propagate the element stamp into the binding so a def-bound stream
   * keeps narrowing at downstream consumers (for-loops, chained HOFs,
   * collect). Struct elements especially NEED this — an unstamped
   * struct-element stream compiles the dyn consumer path and trips the
   * runtime "requires a typed consumer" guard. */
  if (effective == TYPE_STREAM &&
      value_node->inferred_struct_idx != UINT32_MAX) {
    struct_idx = value_node->inferred_struct_idx;
  }
  /* Ref-element [Arr T] ([Arr str]): dyn-arr rep with a static element
   * stamp — propagate into the binding (mirrors the [Vec str] arm). */
  if (effective == TYPE_DYN &&
      (JaclType)value_node->inferred_type == TYPE_ARR &&
      value_node->inferred_struct_idx != UINT32_MAX) {
    effective = TYPE_ARR;
  }
  if (effective == TYPE_ARR) {
    if (declared_struct_idx != UINT32_MAX)
      struct_idx = declared_struct_idx;  /* def [Arr str] annotation wins */
    else if (value_node->inferred_struct_idx != UINT32_MAX)
      struct_idx = value_node->inferred_struct_idx;
  }
  /* B3c follow-up: an annotated [Vec [Proc …]]/[Vec str] binding whose RHS is
   * NOT a constructor (e.g. `def [Vec [Proc …]] more [vec-push …]`) still gets
   * its declared element shape from the annotation — the ctor re-derivation
   * below only covers literal-ctor RHSs. Without this the result binding keeps
   * no element shape and a later vec-get/for-loop can't narrow. */
  if (effective == TYPE_VEC && declared_struct_idx != UINT32_MAX) {
    struct_idx = declared_struct_idx;
  }
  /* Nested compound element ([Vec [Vec i64]], [Vec/Arr [Proc …]] …): the AST
   * stamp is UINT32_MAX by the cross-registry rule, so re-derive the
   * TYPER-SIDE element shape from the ctor head's type expression and carry it
   * in the BINDING (typer bindings may hold typer shape idxs; AST may not). */
  if (((JaclType)value_node->inferred_type == TYPE_VEC ||
       (JaclType)value_node->inferred_type == TYPE_ARR) &&
      value_node->inferred_struct_idx == UINT32_MAX &&
      value_node->type == AST_COMMAND &&
      value_node->data.command.head &&
      value_node->data.command.head->type == AST_COMMAND &&
      value_node->data.command.head->data.command.head &&
      value_node->data.command.head->data.command.head->type ==
          AST_LIT_STRING &&
      value_node->data.command.head->data.command.head
          ->data.lit_string.length == 3 &&
      (memcmp(value_node->data.command.head->data.command.head
                 ->data.lit_string.value, "Vec", 3) == 0 ||
       memcmp(value_node->data.command.head->data.command.head
                 ->data.lit_string.value, "Arr", 3) == 0) &&
      value_node->data.command.head->data.command.arg_count == 1 &&
      value_node->data.command.head->data.command.args[0]->type ==
          AST_COMMAND) {
    uint32_t esh = typer__nested_elem_shape(
        tc, value_node->data.command.head->data.command.args[0]);
    if (esh != UINT32_MAX) {
      effective = (JaclType)value_node->inferred_type;
      struct_idx = esh;
    }
  }
  /* `def row [vec-get $nested i]` where $nested's binding carries a
   * typer-side shape: when the element is itself a depth-2+ shape
   * ([Vec [Vec [Vec T]]] rows), it can't ride the AST stamp — re-derive
   * it into the NEW binding so the next get/for level narrows too. */
  if ((JaclType)value_node->inferred_type == TYPE_VEC &&
      value_node->inferred_struct_idx == UINT32_MAX &&
      value_node->type == AST_COMMAND &&
      value_node->data.command.head_id == HEAD_VEC_GET &&
      value_node->data.command.arg_count >= 1 &&
      value_node->data.command.args[0]->type == AST_VAR_REF) {
    AstNode* rv = value_node->data.command.args[0];
    const TyperBinding* vb = typer__scope_resolve(tc,
        rv->data.var_ref.name, rv->data.var_ref.length, rv->scope_mark);
    if (vb && vb->type == TYPE_VEC &&
        typer__is_shape_idx(tc, vb->struct_idx)) {
      uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
      JaclType ek = typer__buf_elem_decode(tc, vb->struct_idx, &iv, &ik);
      if (ek == TYPE_TYPED_VEC && typer__is_shape_idx(tc, iv)) {
        effective = TYPE_VEC;
        struct_idx = iv;  /* typer-side inner shape — binding-only */
      }
    }
  }
  if (effective == TYPE_STRUCT || is_typed_collection(effective) ||
      effective == TYPE_FUTURE || effective == TYPE_PTR ||
      effective == TYPE_BOX || effective == TYPE_BUF ||
      effective == TYPE_TYPED_ARR) {
    /* Declared struct (def Point r ...) / typed-collection elem
     * (def [Vec Point] ps ...) / pointer pointee
     * (def [Ptr Point] p ...) / buf elem (def [Buf N T] b ...) wins;
     * otherwise inherit from RHS. */
    if (declared_struct_idx != UINT32_MAX) {
      struct_idx = declared_struct_idx;
    } else {
      struct_idx = value_node->inferred_struct_idx;
    }
    /* Decomposed nested-buf chain: when the RHS is an intermediate
     * arrow on a nested buf chain (e.g. `let p = $cube->1`), the AST
     * node's inferred_struct_idx is UINT32_MAX by design (cross-registry
     * rule). Re-walk the chain here to get the typer-side remaining
     * shape idx and store it on the binding so subsequent `$p->...`
     * uses can re-decode the shape. */
    if (effective == TYPE_PTR && struct_idx == UINT32_MAX &&
        value_node->type == AST_COMMAND &&
        value_node->data.command.head_id == HEAD_DOT &&
        value_node->data.command.arg_count == 2) {
      JaclType chain_t = TYPE_DYN;
      uint32_t chain_sidx = UINT32_MAX;
      uint32_t remaining_shape = UINT32_MAX;
      AstNode* recv = value_node->data.command.args[0];
      AstNode* fld  = value_node->data.command.args[1];
      if (typer__nested_buf_chain_result(tc, recv, fld,
                                         &chain_t, &chain_sidx,
                                         &remaining_shape, NULL) &&
          chain_t == TYPE_PTR && remaining_shape != UINT32_MAX) {
        struct_idx = remaining_shape;
      }
    }
    /* Typed-map: also inherit key idx from RHS. */
    if (effective == TYPE_TYPED_MAP) {
      key_struct_idx = value_node->inferred_key_struct_idx;
    }
    /* Buf: also inherit N from RHS when not declared. */
    if (effective == TYPE_BUF && declared_buf_len == 0) {
      inherited_buf_len = value_node->inferred_buf_len;
    }
  }

  /* Closure binding inherited from an untyped RHS: carry the proc-shape idx so a
   * var-ref read (`$g`) keeps the signature — needed for the typer-side return
   * and reassignment conformance checks (passing to a sink already works via the
   * compiler local). Mirrors how a typed closure PARAM carries its shape. */
  if (effective == TYPE_CLOSURE && declared_type == TYPE_DYN &&
      struct_idx == UINT32_MAX &&
      value_node->inferred_struct_idx != UINT32_MAX) {
    struct_idx = value_node->inferred_struct_idx;
  }
  if (declared_proc && effective == TYPE_CLOSURE &&
      struct_idx == UINT32_MAX && declared_struct_idx != UINT32_MAX) {
    struct_idx = declared_struct_idx;
  }

  bool is_mut_decl = (node->data.command.head_id == HEAD_MUT);
  if (tc->in_suspending_proc) {
    for (uint32_t bi = tc->binding_count; bi > 0; bi--) {
      const TyperBinding* prev = &tc->bindings[bi - 1];
      if (prev->scope_depth < tc->scope_depth) break;
      if (prev->scope_depth == tc->scope_depth &&
          prev->scope_mark == name_node->scope_mark &&
          prev->name_len == name_node->data.lit_string.length &&
          memcmp(prev->name, name_node->data.lit_string.value, prev->name_len) == 0) {
        if (prev->is_mut != is_mut_decl) {
          char err[192];
          snprintf(err, sizeof(err),
                   "variable '%.*s' redeclared with different storage shape",
                   (int)prev->name_len, prev->name);
          typer__error(tc, name_node->start.line, name_node->start.column, err);
        }
        break;
      }
    }
  }
  typer__scope_add(tc, name_node->data.lit_string.value,
                   name_node->data.lit_string.length,
                   name_node->scope_mark,
                   (uint8_t)effective,
                   struct_idx);
  if (tc->binding_count > 0) {
    tc->bindings[tc->binding_count - 1].is_mut = is_mut_decl;
  }
  /* scope_add doesn't take key_struct_idx as a param; patch in place. */
  if (key_struct_idx != UINT32_MAX && tc->binding_count > 0) {
    tc->bindings[tc->binding_count - 1].key_struct_idx = key_struct_idx;
  }
  /* Phase B: stash the typed-closure signature on the binding so a call
   * `[f args]` narrows to the declared return + checks args (via the
   * bound_proxy at the call dispatch). */
  /* Record f's declared signature for an inline-literal RHS (B1/B2) OR a named
   * typed-closure RHS (`def [Proc …] f $g`, B3d — conformance enforced by the
   * compiler). Either way f's signature is the declared annotation. */
  if (declared_proc && effective == TYPE_CLOSURE && tc->binding_count > 0) {
    TyperBinding* b = &tc->bindings[tc->binding_count - 1];
    b->is_typed_closure = true;
    b->proc_param_count = declared_proc_pcount;
    for (uint32_t i = 0; i < declared_proc_pcount &&
                         i < TYPER_MAX_PROC_PARAMS; i++)
      b->proc_param_types[i] = (uint8_t)declared_proc_ptypes[i];
    b->proc_return_type = (uint8_t)declared_proc_rtype;
    /* proc_sig_elem hands back the FULL compound shape idx for a typed-collection
     * return; decode it to the element/value idx (+ a map's KEY) so the binding
     * matches the closure-PARAM convention — a body call result `[vec-get [f …]
     * 0]` / `[map-get [f …] k]` reads the receiver's typer stamp, which must be
     * the element idx, not the shape idx (a shape idx there segfaults the
     * typed-get opcode). Struct / scalar returns carry their idx directly. */
    if ((declared_proc_rtype == TYPE_TYPED_VEC ||
         declared_proc_rtype == TYPE_TYPED_ARR ||
         declared_proc_rtype == TYPE_TYPED_MAP) &&
        declared_proc_ridx != UINT32_MAX) {
      uint32_t rval = UINT32_MAX, rkey = UINT32_MAX;
      typer__buf_elem_decode(tc, declared_proc_ridx, &rval, &rkey);
      b->proc_return_struct_idx = rval;
      b->proc_return_key_struct_idx = rkey;
    } else {
      b->proc_return_struct_idx = declared_proc_ridx;
    }
  }
  /* B3b: `def f [make-adder 5]` — the RHS is a call returning a [Proc …]
   * (typer stamped the call node TYPE_CLOSURE + return shape). Stamp f as a
   * typed closure from that signature so `[f …]` narrows to the declared
   * return (via the bound_proxy). */
  if (!declared_proc && (JaclType)value_node->inferred_type == TYPE_CLOSURE &&
      value_node->inferred_struct_idx != UINT32_MAX && tc->binding_count > 0) {
    uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
    if (typer__decode_proc_shape(tc, value_node->inferred_struct_idx,
                                 &pc2, pts2, &rt2)) {
      TyperBinding* b = &tc->bindings[tc->binding_count - 1];
      b->is_typed_closure = true;
      b->proc_param_count = pc2;
      for (uint8_t k = 0; k < pc2 && k < TYPER_MAX_PROC_PARAMS; k++)
        b->proc_param_types[k] = pts2[k];
      b->proc_return_type = rt2;
      b->proc_return_struct_idx = UINT32_MAX;
    }
  }
  /* Same patch-in-place for buf_len. See BUFFER_DESIGN.md.
   * Picks the declared length when annotated; otherwise the length
   * inferred from a typed-RHS constructor. inner_len M (for the
   * nested [Buf N [Buf M T]] form) is always inherited from the RHS
   * constructor when present -- the LHS-inferred form is the only
   * way `inner_buf_len` gets populated here since the explicit
   * `def [Buf N [Buf M T]] NAME` path goes through the buf-form
   * branch above and stamps inner_len directly. M4.2. */
  if (effective == TYPE_BUF && tc->binding_count > 0) {
    uint32_t bl = declared_buf_len > 0 ? declared_buf_len : inherited_buf_len;
    if (bl > 0) tc->bindings[tc->binding_count - 1].buf_len = bl;
    /* [Buf N [Vec T]] typed-elem-T: stash on the binding's key_struct_idx
     * so buf-get can narrow the result to TYPE_TYPED_VEC + T. M4.4 ext. */
    if (declared_buf_typed_elem_idx != UINT32_MAX) {
      tc->bindings[tc->binding_count - 1].key_struct_idx =
          declared_buf_typed_elem_idx;
    }
    if (value_node->inferred_buf_inner_len > 0) {
      tc->bindings[tc->binding_count - 1].buf_inner_len =
          value_node->inferred_buf_inner_len;
    }
  }

  /* def/mut returns nil. (compiler.c's last_expr_type is sometimes left
   * as the value's type and sometimes set to NIL depending on the binding
   * path — that's the kind of inconsistency the typer pass is replacing.) */
  node->inferred_type = TYPE_NIL;
  node->inferred_struct_idx = UINT32_MAX;
  return true;
}

/* Set helper: "set NAME EXPR" (and "::" / set! sugar). The typer doesn't
 * change the binding's type — set! must agree with the existing type
 * (compiler.c enforces this). Propagate the target's type as
 * expected_type so int/float literals on the RHS narrow correctly
 * (mirrors compiler.c:6424-6426). */
static bool typer__handle_set(TyperCtx* tc, AstNode* node) {
  AstNode** args = node->data.command.args;
  uint32_t  argc = node->data.command.arg_count;
  if (argc != 2) return false;

  AstNode* target = args[0];
  AstNode* value  = args[1];

  /* Arrow form: `set $recv->field val` parses as
   * `set [. $recv field] val`. The compiler's HEAD_SET rewrite later
   * morphs this into a 3-arg dot field-set; we don't see that tree
   * yet, so detect the pre-rewrite shape here and apply the same
   * field-type check as the 3-arg dot handler in
   * typer__infer_command_inner. Covers the ctx-field-set arrow form
   * (`set $ctx->pwd val`) plus arbitrary chained struct field-set. */
  if (target->type == AST_COMMAND &&
      target->data.command.head &&
      target->data.command.head->type == AST_LIT_STRING &&
      target->data.command.head->data.lit_string.length == 1 &&
      target->data.command.head->data.lit_string.value[0] == '.' &&
      target->data.command.arg_count == 2) {
    /* handle_set runs before the args walk in typer__infer_command_inner
     * (early-return dispatch), so type target and value ourselves. Typing
     * target as a 2-arg dot recursively types its sub-args (the receiver
     * and the field literal). We re-derive the receiver struct from
     * target's args[0] to look up the field's *declared* type
     * (target->inferred_type would be the field's value type — what's
     * stored, not what we want for the check). */
    typer__infer_node(tc, target);
    typer__infer_node(tc, value);
    AstNode* recv  = target->data.command.args[0];
    AstNode* field = target->data.command.args[1];
    JaclType recv_t    = (JaclType)recv->inferred_type;
    uint32_t recv_sidx = recv->inferred_struct_idx;
    /* Bare-name fallback: the parser produces a bare LIT_STRING for
     * the innermost name in arrow chains (the compiler's rewrite
     * later converts to a var-ref). Resolve it directly so the
     * type check fires on the pre-rewrite tree. */
    if (recv_t != TYPE_STRUCT && recv->type == AST_LIT_STRING &&
        recv->data.lit_string.length > 0) {
      const TyperBinding* b = typer__scope_resolve(tc,
          recv->data.lit_string.value,
          recv->data.lit_string.length,
          recv->scope_mark);
      if (b && b->type == TYPE_STRUCT) {
        recv_t = TYPE_STRUCT;
        recv_sidx = b->struct_idx;
      }
    }
    /* Stage 5b: auto-deref [Ptr Struct] receiver for the set-arrow
     * form too, so `set $p->x val` field-checks against the pointee. */
    if (recv_t == TYPE_PTR && recv_sidx != UINT32_MAX &&
        !JACL_IS_SCALAR_TYPE_IDX(recv_sidx)) {
      recv_t = TYPE_STRUCT;
    }
    if (recv_t == TYPE_STRUCT && recv_sidx < tc->struct_count &&
        field->type == AST_LIT_STRING) {
      const TyperStruct* sd = &tc->structs[recv_sidx];
      const char* fn  = field->data.lit_string.value;
      uint32_t    fnl = field->data.lit_string.length;
      for (uint32_t fi = 0; fi < sd->field_count; fi++) {
        if (sd->field_name_lens[fi] != fnl ||
            memcmp(sd->field_names[fi], fn, fnl) != 0) continue;
        if (!sd->field_is_mut[fi]) {
          char err[224];
          snprintf(err, sizeof(err),
                   "cannot mutate immutable field '%.*s' on struct '%.*s'",
                   (int)fnl, fn, (int)sd->name_len, sd->name);
          typer__error(tc, field->start.line, field->start.column, err);
        }
        JaclType field_t = (JaclType)sd->field_types[fi];
        JaclType val_t   = typer__retype_literal(tc, value, field_t);
        if (field_t != TYPE_DYN && val_t != TYPE_DYN &&
            val_t != field_t &&
            !(field_t == TYPE_STRUCT && val_t == TYPE_STRUCT)) {
          char err[224];
          jacl_format_field_mismatch(err, sizeof(err),
              sd->name, sd->name_len, fn, fnl, field_t, val_t);
          typer__error(tc, value->start.line, value->start.column, err);
        } else if (field_t != TYPE_DYN && val_t == TYPE_DYN) {
          char err[256];
          jacl_format_field_dyn_assign(err, sizeof(err),
              sd->name, sd->name_len, fn, fnl, field_t);
          typer__error(tc, value->start.line, value->start.column, err);
        }
        break;
      }
    } else if (recv_t == TYPE_BUF && recv_sidx != UINT32_MAX &&
               field->type == AST_LIT_INT) {
      /* `set $b->i val` -- arrow buf-set. Same value-vs-element type
       * check as the [buf-set ...] builtin form above. */
      typer__check_buf_set_value(tc, recv_sidx, value);
    }
    node->inferred_type = TYPE_NIL;
    return true;
  }

  /* Resolve target's type. For `set name value`, the name is parsed as a
   * bare string literal (AST_LIT_STRING). For `$name :: value`, it's a
   * var-ref. Both forms — plus the AST_COMMAND arrow form (handled
   * above) — should look up the binding. */
  JaclType target_type = TYPE_DYN;
  const char* tname = NULL;
  uint32_t    tlen  = 0;
  if (target->type == AST_VAR_REF) {
    tname = target->data.var_ref.name;
    tlen  = target->data.var_ref.length;
  } else if (target->type == AST_LIT_STRING) {
    tname = target->data.lit_string.value;
    tlen  = target->data.lit_string.length;
  } else if (target->type == AST_COMMAND &&
             target->data.command.arg_count == 0 &&
             target->data.command.head &&
             target->data.command.head->type == AST_LIT_STRING) {
    /* `x :: value` parses x as AST_COMMAND with head LIT_STRING and no
     * args — a "command call with no args" form for bare identifiers
     * on the LHS of an infix. Treat as a name lookup. */
    tname = target->data.command.head->data.lit_string.value;
    tlen  = target->data.command.head->data.lit_string.length;
  }
  if (tname) {
    const TyperBinding* b = typer__scope_resolve(tc, tname, tlen, target->scope_mark);
    if (b) {
      target_type = (JaclType)b->type;
      if (b->is_param) {
        char err[192];
        snprintf(err, sizeof(err), "cannot mutate parameter '%.*s'", (int)tlen, tname);
        typer__error(tc, target->start.line, target->start.column, err);
      }
    }
  }
  typer__infer_node(tc, target);

  JaclType saved_et = tc->expected_type;
  tc->expected_type = target_type;
  typer__infer_node(tc, value);
  tc->expected_type = saved_et;
  if (value) (void)typer__retype_literal(tc, value, target_type);

  /* Type-check value vs. target binding's type. Mirrors compiler.c:
   * 6204-6221 (local mut path) etc. Same rules as def: skip when
   * target is DYN (boundary marker), skip struct-to-struct (compiler
   * still owns same-struct-idx narrowing). */
  if (target_type != TYPE_DYN && tname) {
    JaclType rhs_t = (JaclType)value->inferred_type;
    if (rhs_t == TYPE_DYN) {
      char err[160];
      jacl_format_assign_dyn_named(err, sizeof(err), target_type, tname, tlen);
      typer__error(tc, target->start.line, target->start.column, err);
    } else if (rhs_t != target_type &&
               !(target_type == TYPE_STRUCT && rhs_t == TYPE_STRUCT)) {
      char err[160];
      jacl_format_assign_mismatch(err, sizeof(err),
          target_type, rhs_t, tname, tlen);
      typer__error(tc, target->start.line, target->start.column, err);
    } else if (target_type == TYPE_CLOSURE && rhs_t == TYPE_CLOSURE) {
      /* Reassigning a TYPED-closure binding (`mut f $dbl; set f $g`): the new
       * closure must conform to the binding's signature (arity + exact
       * param/return types), mirroring arg-passing conformance — otherwise the
       * typed calling convention would call the wrong shape. Lenient when either
       * side lacks a known shape (a bare-dyn closure binding, or an inline
       * literal RHS that monomorphizes to the binding's type). */
      const TyperBinding* tb = typer__scope_resolve(tc, tname, tlen,
                                                    target->scope_mark);
      uint8_t vpc = 0, vrt = (uint8_t)TYPE_DYN, vpts[TYPER_MAX_PROC_PARAMS];
      if (tb && tb->is_typed_closure &&
          value->inferred_struct_idx != UINT32_MAX &&
          typer__decode_proc_shape(tc, value->inferred_struct_idx,
                                   &vpc, vpts, &vrt)) {
        bool ok = (vpc == tb->proc_param_count) &&
                  ((uint8_t)vrt == (uint8_t)tb->proc_return_type);
        for (uint8_t k = 0; ok && k < vpc && k < TYPER_MAX_PROC_PARAMS; k++)
          if (vpts[k] != (uint8_t)tb->proc_param_types[k]) ok = false;
        if (!ok) {
          char err[192];
          snprintf(err, sizeof(err),
              "type error: cannot assign a closure of a different signature to "
              "'%.*s' — reassignment must conform to the binding's [Proc …] type",
              (int)tlen, tname);
          typer__error(tc, target->start.line, target->start.column, err);
        }
      }
    }
  }

  node->inferred_type = TYPE_NIL;
  return true;
}

/* Phase B3a: intern a [Proc [P…] R] annotation as a TYPE_SHAPE_PROC in the
 * typer's shape registry; returns the shape idx (or UINT32_MAX). *out_supported
 * is false for struct/compound param/return types (B3b). Param/return idxs are
 * scalar sentinels, consistent with the compiler's intern. */
static uint32_t typer__intern_proc_shape(TyperCtx* tc, AstNode* node,
                                         bool* out_supported) {
  uint8_t  pcount;
  JaclType pts[TYPER_MAX_PROC_PARAMS];
  uint32_t pidxs[TYPER_MAX_PROC_PARAMS];
  JaclType rt; uint32_t ridx;
  if (!typer__proc_type(tc, node, &pcount, pts, pidxs, &rt, &ridx, out_supported))
    return UINT32_MAX;
  if (!*out_supported) return UINT32_MAX;
  uint32_t pool[TYPER_MAX_PROC_PARAMS];
  /* Portable encoding: scalar sentinel for a scalar, struct idx for a struct
   * (proc_sig_elem returns either in pidxs[]); dyn falls back to its sentinel. */
  for (uint8_t k = 0; k < pcount; k++)
    pool[k] = (pidxs[k] != UINT32_MAX) ? pidxs[k] : JACL_SCALAR_TYPE_IDX(pts[k]);
  uint32_t ret_enc = (ridx != UINT32_MAX) ? ridx : JACL_SCALAR_TYPE_IDX(rt);
  return type_shape_intern_proc(tc->shared_reg, pool, pcount, ret_enc);
}

/* Phase B3a / B3 struct-in-[Proc …]: decode a TYPE_SHAPE_PROC shape idx into a
 * flat signature. out_pstruct_idxs / out_rstruct_idx (NULL ok) receive the
 * struct idx for a TYPE_STRUCT param/return, UINT32_MAX otherwise. A non-scalar,
 * non-struct idx (nested compound) decodes to TYPE_DYN. */
static bool typer__decode_proc_shape_ex(TyperCtx* tc, uint32_t shape_idx,
                                        uint8_t* out_pcount, uint8_t* out_ptypes,
                                        uint8_t* out_rtype,
                                        uint32_t* out_pstruct_idxs,
                                        uint32_t* out_rstruct_idx) {
  StructTypeRegistry* reg = tc->shared_reg;
  if (shape_idx >= reg->count || reg->shapes[shape_idx].kind != TYPE_SHAPE_PROC)
    return false;
  TypeShape* s = &reg->shapes[shape_idx];
  uint16_t pc = s->u.proc.param_count;
  if (pc > TYPER_MAX_PROC_PARAMS) pc = TYPER_MAX_PROC_PARAMS;
  *out_pcount = (uint8_t)pc;
  for (uint16_t k = 0; k < pc; k++) {
    uint32_t pidx = reg->proc_param_pool[s->u.proc.params_off + k];
    uint32_t psi = UINT32_MAX;
    if (JACL_IS_SCALAR_TYPE_IDX(pidx)) {
      out_ptypes[k] = (uint8_t)JACL_TYPE_IDX_TO_SCALAR(pidx);
    } else if (pidx < tc->struct_count) {
      out_ptypes[k] = (uint8_t)TYPE_STRUCT; psi = pidx;
    } else {
      /* Nested compound ([Vec T], [Map K V], nested [Proc …]): decode to its
       * compound type and carry the idx a proc's registry slot stores for it —
       * the ELEMENT idx for a typed-vec/arr/map, the nested proc-shape idx for a
       * [Proc …] — so conformance and call-result narrowing match the direct
       * proc convention. Portable since unification 2b. */
      uint32_t inner = UINT32_MAX;
      JaclType ct = typer__buf_elem_decode(tc, pidx, &inner, NULL);
      out_ptypes[k] = (uint8_t)ct;
      psi = (ct == TYPE_CLOSURE) ? pidx : inner;
    }
    if (out_pstruct_idxs) out_pstruct_idxs[k] = psi;
  }
  uint32_t rid = s->u.proc.return_idx;
  uint32_t rsi = UINT32_MAX;
  if (JACL_IS_SCALAR_TYPE_IDX(rid)) {
    *out_rtype = (uint8_t)JACL_TYPE_IDX_TO_SCALAR(rid);
  } else if (rid < tc->struct_count) {
    *out_rtype = (uint8_t)TYPE_STRUCT; rsi = rid;
  } else {
    uint32_t rinner = UINT32_MAX;
    JaclType crt = typer__buf_elem_decode(tc, rid, &rinner, NULL);
    *out_rtype = (uint8_t)crt;
    rsi = (crt == TYPE_CLOSURE) ? rid : rinner;
  }
  if (out_rstruct_idx) *out_rstruct_idx = rsi;
  return true;
}

/* Type-only decode (the common case): mirrors *_ex but drops the struct idxs.
 * The 9 narrowing/stamp sites use this — they're lenient on the exact struct
 * (TYPE_STRUCT suffices); the compiler enforces struct-idx conformance. */
static bool typer__decode_proc_shape(TyperCtx* tc, uint32_t shape_idx,
                                     uint8_t* out_pcount, uint8_t* out_ptypes,
                                     uint8_t* out_rtype) {
  return typer__decode_proc_shape_ex(tc, shape_idx, out_pcount, out_ptypes,
                                     out_rtype, NULL, NULL);
}

/* The KEY idx of a proc shape's [Map K V] return (UINT32_MAX if the return isn't
 * a typed map, or has a dyn key). decode_proc_shape_ex hands back only the
 * return VALUE/element idx, so a typed-closure binding poking the return map's
 * key (to type a body call result's map-get) gets it through here. */
static uint32_t typer__proc_shape_return_key(TyperCtx* tc, uint32_t shape_idx) {
  StructTypeRegistry* reg = tc->shared_reg;
  if (!reg || shape_idx >= reg->count ||
      reg->shapes[shape_idx].kind != TYPE_SHAPE_PROC) return UINT32_MAX;
  uint32_t rkey = UINT32_MAX;
  typer__buf_elem_decode(tc, reg->shapes[shape_idx].u.proc.return_idx, NULL, &rkey);
  return rkey;
}

/* Validate that a proc-shape idx is a live proc shape in the shared registry and
 * return it. Since unification 2b the typer interns directly into the shared
 * registry, so a typer proc-shape idx IS already a portable shared-registry idx
 * — this is the identity, kept as a named guard at stamp sites. (All slot kinds,
 * including nested compounds, are portable now; the old scalar/struct-only
 * decline is gone.) */
static uint32_t typer__portable_proc_shape(TyperCtx* tc, uint32_t typer_idx) {
  if (!tc->shared_reg || typer_idx >= tc->shared_reg->count ||
      tc->shared_reg->shapes[typer_idx].kind != TYPE_SHAPE_PROC)
    return UINT32_MAX;
  return typer_idx;
}

/* Phase B3a: monomorphize an inline proc literal against a declared param-type
 * list (a closure ARG to a [Proc …] closure param). Types the body ONCE with
 * untyped params bound to the declared types and the declared return pushed on
 * the tail — so body nodes carry typed stamps the compiler's monomorphization
 * agrees with (literal narrowing, typed param reads). Mirrors the def-site
 * monomorphization walk in handle_def_or_mut. */
static void typer__monomorphize_proc_literal(TyperCtx* tc, AstNode* literal,
                                             const uint8_t* ptypes,
                                             const uint32_t* pstruct_idxs,
                                             uint8_t pcount, uint8_t rtype,
                                             uint32_t rstruct_idx) {
  if (!literal || literal->type != AST_COMMAND ||
      literal->data.command.head_id != HEAD_PROC) return;
  typer__check_proc_literal_conforms(tc, literal, ptypes, pstruct_idxs,
                                     pcount, rtype, rstruct_idx);
  uint32_t ac = literal->data.command.arg_count;
  AstNode* params = (ac == 3 || ac == 4) ? literal->data.command.args[1] : NULL;
  AstNode* body   = (ac == 4) ? literal->data.command.args[3]
                  : (ac == 3) ? literal->data.command.args[2] : NULL;
  if (!params || !body || body->type != AST_BLOCK ||
      body->data.block.count == 0) return;
  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pc = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);
  typer__scope_push(tc);
  tc->proc_depth++;
  for (uint32_t i = 0; i < pc; i++) {
    uint8_t bt = (uint8_t)pt[i];
    /* An explicitly-typed struct literal param keeps its own idx; a struct
     * param is the literal's own by default. */
    uint32_t psi = (pt[i] == (JaclType)TYPE_STRUCT) ? ps[i] : UINT32_MAX;
    if (pt[i] == TYPE_DYN && i < pcount) {
      bt = ptypes[i];
      /* struct-in-[Proc …]: an untyped literal param ({q}) adopts the declared
       * shape's struct idx, so `$q->field` resolves in the body. */
      if (bt == (uint8_t)TYPE_STRUCT && pstruct_idxs) psi = pstruct_idxs[i];
    }
    typer__scope_add(tc, pn[i]->data.lit_string.value,
                     pn[i]->data.lit_string.length, pn[i]->scope_mark,
                     bt, psi);
    if (tc->binding_count > 0) tc->bindings[tc->binding_count - 1].is_param = true;
  }
  uint32_t bc = body->data.block.count;
  for (uint32_t i = 0; i + 1 < bc; i++)
    typer__infer_node(tc, body->data.block.commands[i]);
  JaclType saved = tc->expected_type;
  if ((JaclType)rtype != TYPE_DYN) tc->expected_type = (JaclType)rtype;
  typer__infer_node(tc, body->data.block.commands[bc - 1]);
  tc->expected_type = saved;
  tc->proc_depth--;
  typer__scope_pop(tc);
  literal->inferred_type = TYPE_CLOSURE;
}

/* Walk a proc's params node and emit (name, type) pairs to the caller's
 * callback via the out-arrays. Mirrors compiler.c:7100-7180 simple cases:
 * plain name → TYPE_DYN, "TYPE name" pair → that type, "Struct name"
 * pair → TYPE_STRUCT. Skips compound types ([Vec T], [Map K V]) —
 * those mark the param TYPE_DYN. Returns the number of params written. */
static uint32_t typer__parse_params(TyperCtx* tc, AstNode* params,
                                    AstNode* (*name_nodes_out)[TYPER_MAX_PROC_PARAMS],
                                    JaclType (*types_out)[TYPER_MAX_PROC_PARAMS],
                                    uint32_t (*struct_idxs_out)[TYPER_MAX_PROC_PARAMS],
                                    uint32_t (*shape_idxs_out)[TYPER_MAX_PROC_PARAMS]) {
  uint32_t count = 0;
  if (!params || params->type != AST_COMMAND) return 0;
  /* Build flat element list: head + args. Head may be a LIT_STRING
   * (typical, e.g., `{i32 x}`) OR an AST_COMMAND for compound type
   * params (`{[Vec Point] pts}` → head=[Vec Point], args=[pts]). */
  AstNode* flat[TYPER_MAX_PROC_PARAMS * 2 + 2];
  uint32_t flat_n = 0;
  AstNode* phead = params->data.command.head;
  bool head_is_named =
      phead && phead->type == AST_LIT_STRING && phead->data.lit_string.length > 0;
  bool head_is_compound = phead && phead->type == AST_COMMAND;
  if (head_is_named || head_is_compound) {
    flat[flat_n++] = phead;
    for (uint32_t i = 0; i < params->data.command.arg_count
                          && flat_n < sizeof(flat)/sizeof(flat[0]); i++) {
      flat[flat_n++] = params->data.command.args[i];
    }
  }
  for (uint32_t fi = 0; fi < flat_n; fi++) {
    AstNode* elem = flat[fi];
    if (count >= TYPER_MAX_PROC_PARAMS) break;
    if (elem->type == AST_COMMAND) {
      /* compound type expr: [Vec T] / [Map K V] / [Map V] resolves to a
       * typed collection; [Ptr T] resolves to a typed pointer; anything
       * else falls back to dyn. Element/pointee struct_idx is
       * propagated so vec-get/map-get/auto-deref on the param can
       * narrow the result. */
      AstNode* ctype_node = elem;  /* the [Vec T]/[Map K V]/… node (elem is
                                    * reassigned to the name below) */
      uint32_t ptr_sidx;
      if (typer__ptr_type(tc, elem, &ptr_sidx)) {
        fi++;
        if (fi >= flat_n) break;
        AstNode* nameelem = flat[fi];
        if (nameelem->type != AST_LIT_STRING) continue;
        (*name_nodes_out)[count]   = nameelem;
        (*types_out)[count]        = TYPE_PTR;
        (*struct_idxs_out)[count]  = ptr_sidx;
        if (shape_idxs_out) (*shape_idxs_out)[count] = ptr_sidx;
        count++;
        continue;
      }
      uint32_t buf_sidx = UINT32_MAX, buf_len = 0, buf_inner_len = 0;
      if (typer__buf_type_full(tc, elem, &buf_sidx, &buf_len, &buf_inner_len, NULL) &&
          buf_len > 0 && buf_sidx != UINT32_MAX) {
        fi++;
        if (fi >= flat_n) break;
        AstNode* nameelem = flat[fi];
        if (nameelem->type != AST_LIT_STRING) continue;
        (*name_nodes_out)[count]   = nameelem;
        (*types_out)[count]        = TYPE_BUF;
        (*struct_idxs_out)[count]  = buf_sidx;
        if (shape_idxs_out) {
          uint32_t bsh = type_shape_intern_buf(tc->shared_reg, buf_len, buf_sidx);
          (*shape_idxs_out)[count] = (bsh != UINT32_MAX) ? bsh : buf_sidx;
        }
        count++;
        continue;
      }
      /* Phase B3a: [Proc [P…] R] closure param → TYPE_CLOSURE + interned shape
       * idx (so the body call narrows). Unsupported (struct/compound) types are
       * errored at the compiler; here they fall back to dyn so the typer won't
       * false-narrow. */
      if (elem->data.command.head &&
          elem->data.command.head->type == AST_LIT_STRING &&
          elem->data.command.head->data.lit_string.length == 4 &&
          memcmp(elem->data.command.head->data.lit_string.value, "Proc", 4) == 0) {
        bool sup = true;
        uint32_t shape_idx = typer__intern_proc_shape(tc, elem, &sup);
        fi++;
        if (fi >= flat_n) break;
        AstNode* nameelem = flat[fi];
        if (nameelem->type != AST_LIT_STRING) continue;
        (*name_nodes_out)[count]  = nameelem;
        (*types_out)[count]       = (sup && shape_idx != UINT32_MAX)
                                      ? TYPE_CLOSURE : TYPE_DYN;
        (*struct_idxs_out)[count] = (sup && shape_idx != UINT32_MAX)
                                      ? shape_idx : UINT32_MAX;
        if (shape_idxs_out)
          (*shape_idxs_out)[count] = (sup && shape_idx != UINT32_MAX)
                                       ? shape_idx : UINT32_MAX;
        count++;
        continue;
      }
      if (typer__map_v_form(elem)) {
        typer__error(tc, elem->start.line, elem->start.column,
                     TYPER_MAP_V_REMOVED_MSG);
      }
      int tcoll = typer__typed_collection_kind(elem);
      JaclType t = TYPE_DYN;
      uint32_t elem_sidx = UINT32_MAX;
      uint32_t arr_p_idx = UINT32_MAX;
      bool is_arr_param = (tcoll == 0) && typer__arr_type(tc, elem, &arr_p_idx);
      if (tcoll == 1) t = TYPE_TYPED_VEC;
      else if (tcoll == 2 || tcoll == 3) t = TYPE_TYPED_MAP;
      else if (is_arr_param) { t = TYPE_TYPED_ARR; elem_sidx = arr_p_idx; }
      if (tcoll == 1 || tcoll == 2 || tcoll == 3) {
        AstNode* type_arg = (tcoll == 3)
            ? elem->data.command.args[1]
            : elem->data.command.args[0];
        if (type_arg && type_arg->type == AST_LIT_STRING) {
          const char* nm = type_arg->data.lit_string.value;
          uint32_t    nl = type_arg->data.lit_string.length;
          if (is_type_keyword(nm, nl)) {
            elem_sidx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
          } else {
            uint32_t si = typer__struct_index(tc, nm, nl);
            if (si != UINT32_MAX) elem_sidx = si;
          }
        }
      }
      /* Ref-kind element/value types resolve to the PLAIN rep (the
       * erasure scheme): [Vec str] param → TYPE_VEC + str stamp,
       * [Vec dyn] → plain vec, [Arr str/dyn] → TYPE_ARR (+stamp),
       * [Map K str/dyn] → TYPE_MAP + value stamp. Mirrors the def
       * annotation resolvers. */
      if (elem_sidx != UINT32_MAX && JACL_IS_SCALAR_TYPE_IDX(elem_sidx)) {
        JaclType es = JACL_TYPE_IDX_TO_SCALAR(elem_sidx);
        if (es == TYPE_STR || es == TYPE_DYN) {
          if (t == TYPE_TYPED_VEC)      t = TYPE_VEC;
          else if (t == TYPE_TYPED_MAP) t = TYPE_MAP;
          else if (t == TYPE_TYPED_ARR) t = TYPE_ARR;
          if (es == TYPE_DYN) elem_sidx = UINT32_MAX;
        }
      }
      fi++;
      if (fi >= flat_n) break;
      elem = flat[fi];
      if (elem->type != AST_LIT_STRING) continue;
      (*name_nodes_out)[count]   = elem;
      (*types_out)[count]        = t;
      (*struct_idxs_out)[count]  = elem_sidx;
      if (shape_idxs_out) {
        /* Full encoded shape idx for the compound param: intern its shape
         * (captures a map's key AND value). Falls back to the element idx if
         * the shape isn't internable (ref-kind erasure / malformed). */
        uint32_t sh = typer__nested_elem_shape(tc, ctype_node);
        (*shape_idxs_out)[count] = (sh != UINT32_MAX) ? sh : elem_sidx;
      }
      count++;
      continue;
    }
    if (elem->type != AST_LIT_STRING) continue;
    /* Type-keyword + name pair? */
    if (is_type_keyword(elem->data.lit_string.value, elem->data.lit_string.length)) {
      JaclType t = type_from_keyword(elem->data.lit_string.value, elem->data.lit_string.length);
      fi++;
      if (fi >= flat_n) break;
      AstNode* next = flat[fi];
      if (next->type != AST_LIT_STRING) continue;
      (*name_nodes_out)[count]   = next;
      (*types_out)[count]        = t;
      (*struct_idxs_out)[count]  = UINT32_MAX;
      if (shape_idxs_out) (*shape_idxs_out)[count] = JACL_SCALAR_TYPE_IDX(t);
      count++;
    } else if (elem->data.lit_string.length == 3 &&
               memcmp(elem->data.lit_string.value, "...", 3) == 0) {
      /* variadic marker — skip */
      continue;
    } else {
      /* Struct-name + name pair? Look up. */
      uint32_t found_idx = UINT32_MAX;
      uint32_t si = typer__struct_index(tc, elem->data.lit_string.value,
                                        elem->data.lit_string.length);
      if (si != UINT32_MAX) found_idx = si;
      if (found_idx != UINT32_MAX) {
        fi++;
        if (fi >= flat_n) break;
        AstNode* next = flat[fi];
        if (next->type != AST_LIT_STRING) continue;
        (*name_nodes_out)[count]   = next;
        (*types_out)[count]        = TYPE_STRUCT;
        (*struct_idxs_out)[count]  = found_idx;
        if (shape_idxs_out) (*shape_idxs_out)[count] = found_idx;
        count++;
      } else {
        (*name_nodes_out)[count]   = elem;
        (*types_out)[count]        = TYPE_DYN;
        (*struct_idxs_out)[count]  = UINT32_MAX;
        if (shape_idxs_out)
          (*shape_idxs_out)[count] = JACL_SCALAR_TYPE_IDX(TYPE_DYN);
        count++;
      }
    }
  }
  return count;
}

/* Resolve a single type-name node (a scalar keyword like i64 or a struct name)
 * to its portable idx: a scalar sentinel for keywords, the struct registry idx
 * for a known struct, UINT32_MAX otherwise. Used for a typed collection's
 * element/key/value type in return-type resolution. */
static uint32_t typer__resolve_typename_idx(TyperCtx* tc, AstNode* type_arg) {
  if (!type_arg || type_arg->type != AST_LIT_STRING) return UINT32_MAX;
  const char* nm = type_arg->data.lit_string.value;
  uint32_t    nl = type_arg->data.lit_string.length;
  if (is_type_keyword(nm, nl))
    return JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
  return typer__struct_index(tc, nm, nl);
}

/* Resolve a proc/extern return-type AST node to (type, struct_idx, key_idx).
 * Handles all annotation shapes: type keyword (i32, str, ...),
 * struct name (Point), and compound forms ([Ptr T], [Future T],
 * [Vec T], [Arr T], [Map K V] — the last writes key_idx). Falls back to
 * (TYPE_DYN, UINT32_MAX) on unrecognized shapes — the caller can leave the proc
 * untyped. out_key_idx may be NULL. */
static void typer__resolve_return_type(TyperCtx* tc, AstNode* tn,
                                       JaclType* out_type,
                                       uint32_t* out_struct_idx,
                                       uint32_t* out_key_idx) {
  *out_type = TYPE_DYN;
  *out_struct_idx = UINT32_MAX;
  if (out_key_idx) *out_key_idx = UINT32_MAX;
  if (!tn) return;
  if (tn->type == AST_LIT_STRING) {
    const char* nm = tn->data.lit_string.value;
    uint32_t    nl = tn->data.lit_string.length;
    if (is_type_keyword(nm, nl)) {
      *out_type = type_from_keyword(nm, nl);
      return;
    }
    uint32_t si = typer__struct_index(tc, nm, nl);
    if (si != UINT32_MAX) {
      *out_type = TYPE_STRUCT;
      *out_struct_idx = si;
      return;
    }
    return;
  }
  if (tn->type == AST_COMMAND) {
    uint32_t sidx;
    /* Phase B3b: [Proc [P…] R] return type → TYPE_CLOSURE + interned shape so
     * a closure-returning proc's binding/call narrows. */
    if (tn->data.command.head && tn->data.command.head->type == AST_LIT_STRING &&
        tn->data.command.head->data.lit_string.length == 4 &&
        memcmp(tn->data.command.head->data.lit_string.value, "Proc", 4) == 0) {
      bool sup = true;
      uint32_t pshape = typer__intern_proc_shape(tc, tn, &sup);
      if (sup && pshape != UINT32_MAX) {
        *out_type = TYPE_CLOSURE;
        *out_struct_idx = pshape;
      }
      return;
    }
    if (typer__ptr_type(tc, tn, &sidx)) {
      *out_type = TYPE_PTR;
      *out_struct_idx = sidx;
      return;
    }
    if (typer__future_type(tc, tn, &sidx)) {
      *out_type = TYPE_FUTURE;
      *out_struct_idx = sidx;
      return;
    }
    if (typer__box_type(tc, tn, &sidx)) {
      *out_type = TYPE_BOX;
      *out_struct_idx = sidx;
      return;
    }
    if (typer__stream_type(tc, tn, &sidx)) {
      *out_type = TYPE_STREAM;
      *out_struct_idx = sidx;
      return;
    }
    /* [Arr T] return — typed_collection_kind only knows Vec/Map, so handle Arr
     * here, mirroring the param side: a value-kind element → TYPE_TYPED_ARR + its
     * idx; a ref-kind element (str/dyn) → the plain TYPE_ARR rep (+ str stamp). */
    {
      uint32_t arr_elem_idx;
      if (typer__arr_type(tc, tn, &arr_elem_idx)) {
        bool ref_kind = JACL_IS_SCALAR_TYPE_IDX(arr_elem_idx) &&
                        (JACL_TYPE_IDX_TO_SCALAR(arr_elem_idx) == TYPE_STR ||
                         JACL_TYPE_IDX_TO_SCALAR(arr_elem_idx) == TYPE_DYN);
        if (ref_kind) {
          *out_type = TYPE_ARR;
          *out_struct_idx = (JACL_TYPE_IDX_TO_SCALAR(arr_elem_idx) == TYPE_STR)
                              ? arr_elem_idx : UINT32_MAX;
        } else {
          *out_type = TYPE_TYPED_ARR;
          *out_struct_idx = arr_elem_idx;
        }
        return;
      }
    }
    int tcoll = typer__typed_collection_kind(tn);
    /* Ref-element / nested-element [Vec T] annotations (vec is [Vec dyn]):
     * [Vec str] / [Vec dyn] -> TYPE_VEC (+ str stamp); a compound element
     * ([Vec [Vec T]]) -> TYPE_VEC + TYPER-SIDE shape idx (binding-only;
     * never reaches AST stamps). typed_collection_kind returns 0 for
     * compound elements, so check the head directly for that case. */
    if (tcoll == 1 && tn->data.command.args[0]->type == AST_LIT_STRING &&
        is_type_keyword(tn->data.command.args[0]->data.lit_string.value,
                        tn->data.command.args[0]->data.lit_string.length)) {
      JaclType ann_et = type_from_keyword(
          tn->data.command.args[0]->data.lit_string.value,
          tn->data.command.args[0]->data.lit_string.length);
      if (ann_et == TYPE_STR || ann_et == TYPE_DYN) {
        *out_type = TYPE_VEC;
        *out_struct_idx = (ann_et == TYPE_STR)
            ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
        return;
      }
    }
    if (tcoll == 0 && tn->data.command.head &&
        tn->data.command.head->type == AST_LIT_STRING &&
        tn->data.command.head->data.lit_string.length == 3 &&
        memcmp(tn->data.command.head->data.lit_string.value, "Vec", 3) == 0 &&
        tn->data.command.arg_count == 1 &&
        tn->data.command.args[0]->type == AST_COMMAND) {
      uint32_t esh = typer__nested_elem_shape(tc, tn->data.command.args[0]);
      if (esh != UINT32_MAX) {
        *out_type = TYPE_VEC;
        *out_struct_idx = esh;
        return;
      }
    }
    if (typer__map_v_form(tn)) {
      typer__error(tc, tn->start.line, tn->start.column,
                   TYPER_MAP_V_REMOVED_MSG);
      return;
    }
    if (tcoll == 1 || tcoll == 2 || tcoll == 3) {
      *out_type = (tcoll == 1) ? TYPE_TYPED_VEC : TYPE_TYPED_MAP;
      AstNode* type_arg = (tcoll == 3)
          ? tn->data.command.args[1]
          : tn->data.command.args[0];
      *out_struct_idx = typer__resolve_typename_idx(tc, type_arg);
      /* [Map K V] return — also resolve the KEY so a call result narrows to a
       * fully-typed map (without it, map-get on the result mis-types the key). A
       * dyn key keyword normalizes to the UINT32_MAX dyn-key convention. */
      if (tcoll == 3 && out_key_idx) {
        uint32_t kidx = typer__resolve_typename_idx(tc, tn->data.command.args[0]);
        *out_key_idx = (kidx == JACL_SCALAR_TYPE_IDX(TYPE_DYN)) ? UINT32_MAX : kidx;
      }
      return;
    }
  }
}

/* A param/return type that the portable proc-shape encoding can carry as a
 * scalar sentinel: any self-describing scalar (ints, floats, bool, str, char,
 * dyn, nil). Compound/ref types (collections, closures, ptr/box/future/stream/
 * buf) need an idx the sentinel can't hold; structs ride a separate (struct-
 * idx) path. */
static bool typer__proc_shape_portable_scalar(JaclType t) {
  switch (t) {
    case TYPE_STRUCT:
    case TYPE_VEC: case TYPE_TYPED_VEC:
    case TYPE_MAP: case TYPE_TYPED_MAP:
    case TYPE_ARR: case TYPE_TYPED_ARR:
    case TYPE_CLOSURE: case TYPE_PTR: case TYPE_BOX:
    case TYPE_FUTURE: case TYPE_STREAM: case TYPE_BUF:
      return false;
    default:
      return true;
  }
}

static void typer__check_proc_literal_conforms(TyperCtx* tc, AstNode* literal,
                                               const uint8_t* ptypes,
                                               const uint32_t* pstruct_idxs,
                                               uint8_t pcount, uint8_t rtype,
                                               uint32_t rstruct_idx) {
  if (!literal || literal->type != AST_COMMAND ||
      literal->data.command.head_id != HEAD_PROC) return;
  uint32_t ac = literal->data.command.arg_count;
  AstNode* params = (ac == 3 || ac == 4) ? literal->data.command.args[1] : NULL;
  if (!params) return;
  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pc = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);
  if (pc != pcount) {
    char err[192];
    snprintf(err, sizeof(err),
             "type error: closure literal has %u parameter(s), but [Proc …] expects %u parameter(s)",
             (unsigned)pc, (unsigned)pcount);
    typer__error(tc, literal->start.line, literal->start.column, err);
    return;
  }
  for (uint32_t i = 0; i < pc; i++) {
    if (pt[i] == TYPE_DYN) continue;
    JaclType want_t = (JaclType)ptypes[i];
    if (pt[i] != want_t) {
      char err[224];
      snprintf(err, sizeof(err),
               "type error: closure literal parameter %u declares %s, but [Proc …] declares %s",
               (unsigned)(i + 1), type_name(pt[i]), type_name(want_t));
      typer__error(tc, pn[i]->start.line, pn[i]->start.column, err);
    } else if (pt[i] == TYPE_STRUCT && ps[i] != UINT32_MAX &&
               pstruct_idxs && pstruct_idxs[i] != UINT32_MAX &&
               ps[i] != pstruct_idxs[i]) {
      char err[224];
      snprintf(err, sizeof(err),
               "type error: closure literal parameter %u struct does not match the struct type declared in [Proc …]",
               (unsigned)(i + 1));
      typer__error(tc, pn[i]->start.line, pn[i]->start.column, err);
    }
  }
  if (ac == 4) {
    JaclType lit_rt = TYPE_DYN;
    uint32_t lit_rsidx = UINT32_MAX;
    typer__resolve_return_type(tc, literal->data.command.args[2],
                               &lit_rt, &lit_rsidx, NULL);
    if (lit_rt != TYPE_DYN && (JaclType)rtype != TYPE_DYN) {
      if (lit_rt != (JaclType)rtype) {
        char err[224];
        snprintf(err, sizeof(err),
                 "type error: closure literal declares return type %s, but [Proc …] declares %s",
                 type_name(lit_rt), type_name((JaclType)rtype));
        typer__error(tc, literal->data.command.args[2]->start.line,
                     literal->data.command.args[2]->start.column, err);
      } else if (lit_rt == TYPE_STRUCT && lit_rsidx != UINT32_MAX &&
                 rstruct_idx != UINT32_MAX && lit_rsidx != rstruct_idx) {
        typer__error(tc, literal->data.command.args[2]->start.line,
                     literal->data.command.args[2]->start.column,
                     "type error: closure literal return struct does not match the struct type declared in [Proc …]");
      }
    }
  }
}

/* Intern a proc LITERAL's signature (`[proc {T name…} RetType {body}]`) as a
 * TYPE_SHAPE_PROC in the typer's shape registry; returns the idx, or UINT32_MAX
 * if any param/return is a non-scalar, non-struct compound (not portable). Used
 * to stamp a DIRECT-call proc-literal head (`[[proc {Point q} i32 …] $p]`) so a
 * struct param/return rides the typed (inline) calling convention. */
static uint32_t typer__intern_proc_literal_shape(TyperCtx* tc, AstNode* lit) {
  if (!lit || lit->type != AST_COMMAND ||
      lit->data.command.head_id != HEAD_PROC)
    return UINT32_MAX;
  uint32_t ac = lit->data.command.arg_count;
  AstNode* params = (ac == 3 || ac == 4) ? lit->data.command.args[1] : NULL;
  if (!params) return UINT32_MAX;
  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pc = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);
  if (pc > TYPER_MAX_PROC_PARAMS) return UINT32_MAX;
  uint32_t pool[TYPER_MAX_PROC_PARAMS];
  for (uint32_t k = 0; k < pc; k++) {
    if (pt[k] == TYPE_STRUCT && ps[k] != UINT32_MAX) pool[k] = ps[k];
    else if (typer__proc_shape_portable_scalar(pt[k]))
      pool[k] = JACL_SCALAR_TYPE_IDX(pt[k]);
    else return UINT32_MAX;  /* compound param — not portable */
  }
  JaclType rt = TYPE_DYN; uint32_t rsi = UINT32_MAX;
  if (ac == 4) typer__resolve_return_type(tc, lit->data.command.args[2], &rt, &rsi, NULL);
  uint32_t ret_enc;
  if (rt == TYPE_STRUCT && rsi != UINT32_MAX) ret_enc = rsi;
  else if (typer__proc_shape_portable_scalar(rt))
    ret_enc = JACL_SCALAR_TYPE_IDX(rt);
  else return UINT32_MAX;  /* compound return — not portable */
  return type_shape_intern_proc(tc->shared_reg, pool, (uint8_t)pc, ret_enc);
}

/* Register a proc signature (used both by the top-level pre-pass and
 * lazily for nested procs encountered during walk). Idempotent: a proc
 * already registered (e.g., by the pre-pass) is updated, not duplicated. */
static void typer__register_proc(TyperCtx* tc, AstNode* name_node,
                                  JaclType return_type,
                                  uint32_t return_struct_idx,
                                  uint32_t return_key_struct_idx,
                                  AstNode* (*pn)[TYPER_MAX_PROC_PARAMS],
                                  JaclType (*pt)[TYPER_MAX_PROC_PARAMS],
                                  uint32_t pcount) {
  TyperProc* p = NULL;
  for (uint32_t i = 0; i < tc->proc_count; i++) {
    if (tc->procs[i].name_len == name_node->data.lit_string.length &&
        memcmp(tc->procs[i].name, name_node->data.lit_string.value,
               name_node->data.lit_string.length) == 0) {
      p = &tc->procs[i];
      break;
    }
  }
  bool is_new = false;
  if (!p) {
    if (tc->proc_count >= TYPER_MAX_PROCS) return;
    p = &tc->procs[tc->proc_count++];
    p->name     = name_node->data.lit_string.value;
    p->name_len = name_node->data.lit_string.length;
    is_new = true;
  }
  p->return_type = (uint8_t)return_type;
  p->return_struct_idx = return_struct_idx;
  p->return_key_struct_idx = return_key_struct_idx;
  if (pcount > TYPER_MAX_PROC_PARAMS) pcount = TYPER_MAX_PROC_PARAMS;
  p->param_count = (uint8_t)pcount;
  for (uint32_t i = 0; i < pcount; i++) {
    p->param_types[i] = (uint8_t)(*pt)[i];
    /* This lazy path doesn't carry struct/shape idxs; init them on a NEW entry
     * so intern_global_proc_shape falls back cleanly. Don't clobber an existing
     * entry (the pre-pass filled its full param_struct_idxs/param_shape_idxs). */
    if (is_new) {
      p->param_struct_idxs[i] = UINT32_MAX;
      p->param_shape_idxs[i]  = UINT32_MAX;
    }
  }
}

/* Proc definition introduces a new isolated scope for params + body.
 * Adds typed params (parsed via typer__parse_params) into scope so
 * var-refs inside the body resolve correctly. Also registers the proc
/* True iff two TYPE_SHAPE_PROC shapes are structurally identical — same arity,
 * each param type + struct-idx, return type + struct-idx (invariant conformance
 * for closure-value sinks). Returns false (not comparable) if either idx is
 * UINT32_MAX or doesn't decode; the caller treats that as lenient/skip. */
static bool typer__proc_shapes_conform(TyperCtx* tc, uint32_t a_idx,
                                       uint32_t b_idx) {
  if (a_idx == UINT32_MAX || b_idx == UINT32_MAX) return false;
  if (a_idx == b_idx) return true;  /* interned dedup: same idx ⇒ same shape */
  /* Different idxs ⇒ structurally different: the shared registry dedups every
   * shape (including nested compounds), so each param-pool entry and the return
   * idx is a canonical portable idx. Compare them directly — exact invariant
   * conformance that captures EVERYTHING a slot encodes: a vec/arr element, a
   * map's key AND value, a nested [Proc …] signature, a struct idx. (The old
   * decode-based check compared only a STRUCT param's idx, so a [Vec i32] vs
   * [Vec i64] / [Map i32 V] vs [Map i64 V] / nested-proc param mismatch leaked
   * through and a wrong-signature verbatim return was silently accepted.) */
  StructTypeRegistry* reg = tc->shared_reg;
  if (!reg || a_idx >= reg->count || b_idx >= reg->count) return false;
  const TypeShape* a = &reg->shapes[a_idx];
  const TypeShape* b = &reg->shapes[b_idx];
  if (a->kind != TYPE_SHAPE_PROC || b->kind != TYPE_SHAPE_PROC) return false;
  if (a->u.proc.param_count != b->u.proc.param_count) return false;
  if (a->u.proc.return_idx != b->u.proc.return_idx) return false;
  for (uint16_t k = 0; k < a->u.proc.param_count; k++) {
    if (reg->proc_param_pool[a->u.proc.params_off + k] !=
        reg->proc_param_pool[b->u.proc.params_off + k]) return false;
  }
  return true;
}

static uint32_t typer__elem_byte_size(TyperCtx* tc, uint32_t encoded) {
  if (encoded == UINT32_MAX) return 8;
  if (JACL_IS_SCALAR_TYPE_IDX(encoded)) {
    switch (JACL_TYPE_IDX_TO_SCALAR(encoded)) {
      case TYPE_I8: case TYPE_U8: case TYPE_BOOL: return 1;
      case TYPE_I16: case TYPE_U16: return 2;
      case TYPE_I32: case TYPE_U32: case TYPE_F32: return 4;
      default: return 8;
    }
  }
  if (typer__is_shape_idx(tc, encoded)) {
    const TypeShape* sh = &tc->shared_reg->shapes[encoded];
    if (sh->kind == TYPE_SHAPE_BUF) {
      return sh->u.buf.len * typer__elem_byte_size(tc, sh->u.buf.elem_idx);
    }
    return 8;
  }
  if (encoded < tc->struct_count) {
    const TyperStruct* sd = &tc->structs[encoded];
    uint32_t sz = 0;
    for (uint32_t i = 0; i < sd->field_count; i++) sz += 8;
    return sz ? sz : 8;
  }
  return 8;
}

static void typer__check_gen_tail(TyperCtx* tc, AstNode* stmt) {
  if (!stmt) return;
  if (stmt->type == AST_RETURN || stmt->type == AST_BREAK || stmt->type == AST_CONTINUE) return;
  if (stmt->type == AST_BLOCK) {
    if (stmt->data.block.count == 0 || stmt->data.block.trailing_semi) return;
    typer__check_gen_tail(tc, stmt->data.block.commands[stmt->data.block.count - 1]);
    return;
  }
  if (stmt->type == AST_COMMAND) {
    uint8_t hid = stmt->data.command.head_id;
    uint32_t ac = stmt->data.command.arg_count;
    AstNode** as = stmt->data.command.args;
    if (hid == HEAD_YIELD || hid == HEAD_DEF || hid == HEAD_MUT || hid == HEAD_SET ||
        hid == HEAD_WHILE || hid == HEAD_FOR || hid == HEAD_PRINT ||
        hid == HEAD_RESET || hid == HEAD_BUF_SET || hid == HEAD_BUF_USET ||
        hid == HEAD_SLEEP || hid == HEAD_ERROR || hid == HEAD_PANIC ||
        hid == HEAD_CANCEL || hid == HEAD_WRITE_FILE || hid == HEAD_APPEND_FILE ||
        hid == HEAD_PROC || hid == HEAD_ASSERT_TYPE || hid == HEAD_RETURN ||
        (hid == HEAD_DOT && ac == 3)) {
      return;
    }
    if (hid == HEAD_NONE && stmt->data.command.head &&
        stmt->data.command.head->type == AST_LIT_STRING) {
      const char* hn = stmt->data.command.head->data.lit_string.value;
      uint32_t    hl = stmt->data.command.head->data.lit_string.length;
      if ((hl == 6 && memcmp(hn, "assert", 6) == 0) ||
          (hl == 4 && memcmp(hn, "puts", 4) == 0)) {
        return;
      }
    }
    if (hid == HEAD_IF && ac == 2) return;
    if (hid == HEAD_IF || hid == HEAD_TRY || hid == HEAD_MATCH) {
      for (uint32_t i = 0; i < ac; i++) {
        if (as[i] && as[i]->type == AST_BLOCK) typer__check_gen_tail(tc, as[i]);
      }
      return;
    }
    if (hid == HEAD_WITH_CTX && ac == 2 && as[1] && as[1]->type == AST_BLOCK) {
      typer__check_gen_tail(tc, as[1]);
      return;
    }
  }
  typer__error(tc, stmt->start.line, stmt->start.column,
               "generator tail expression produces a value");
}

static bool typer__handle_proc(TyperCtx* tc, AstNode* node) {
  AstNode** args = node->data.command.args;
  uint32_t  argc = node->data.command.arg_count;
  uint32_t  name_idx, params_idx, body_idx;
  JaclType  return_type = TYPE_DYN;
  uint32_t  return_struct_idx = UINT32_MAX;
  uint32_t  return_key_struct_idx = UINT32_MAX;
  /* New layout: [name params (ret_type)? body]. */
  if (argc == 4) {
    typer__resolve_return_type(tc, args[2], &return_type, &return_struct_idx,
                               &return_key_struct_idx);
    name_idx = 0; params_idx = 1; body_idx = 3;
  } else if (argc == 3) {
    name_idx = 0; params_idx = 1; body_idx = 2;
  } else return false;

  AstNode* name_node = args[name_idx];
  AstNode* params    = args[params_idx];
  AstNode* body      = args[body_idx];
  if (name_node->type != AST_LIT_STRING) return false;
  if (body->type != AST_BLOCK) return false;

  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pshape[TYPER_MAX_PROC_PARAMS];
  uint32_t pcount = typer__parse_params(tc, params, &pn, &pt, &ps, &pshape);

  /* Generator detection: yielding body without declared return type
   * → returns TYPE_STREAM. Mirrors the pre-pass detection in
   * typer__register_procs (handle_proc updates the entry, so we
   * detect again here to avoid clobbering the pre-pass). */
  if (return_type == TYPE_DYN && typer__body_yields(body)) {
    return_type = TYPE_STREAM;
  }

  /* Register (idempotent) so nested procs are visible to subsequent
   * calls in the same scope. */
  typer__register_proc(tc, name_node, return_type, return_struct_idx,
                       return_key_struct_idx, &pn, &pt, pcount);

  typer__scope_push(tc);
  tc->proc_depth++;
  bool is_generator = (return_type == TYPE_STREAM) || typer__body_yields(body);
  for (uint32_t i = 0; i < pcount; i++) {
    if (pt[i] == TYPE_BUF && pshape[i] != UINT32_MAX &&
        typer__is_shape_idx(tc, pshape[i]) &&
        tc->shared_reg->shapes[pshape[i]].kind == TYPE_SHAPE_BUF) {
      uint32_t bytes = typer__elem_byte_size(tc, pshape[i]);
      if (bytes > 256) {
        char err[192];
        snprintf(err, sizeof(err),
                 "by-value size %u bytes exceeds 256-byte cap for [Buf ...] param '%.*s'",
                 (unsigned)bytes,
                 (int)pn[i]->data.lit_string.length, pn[i]->data.lit_string.value);
        typer__error(tc, pn[i]->start.line, pn[i]->start.column, err);
      }
    }
    typer__scope_add(tc, pn[i]->data.lit_string.value,
                     pn[i]->data.lit_string.length,
                     pn[i]->scope_mark, (uint8_t)pt[i], ps[i]);
    if (tc->binding_count > 0) {
      tc->bindings[tc->binding_count - 1].is_param = true;
      if (pt[i] == TYPE_BUF && pshape[i] != UINT32_MAX &&
          typer__is_shape_idx(tc, pshape[i]) &&
          tc->shared_reg->shapes[pshape[i]].kind == TYPE_SHAPE_BUF) {
        tc->bindings[tc->binding_count - 1].buf_len =
            tc->shared_reg->shapes[pshape[i]].u.buf.len;
      }
    }
    /* A typed-map param ([Map K V]) carries its KEY only in the interned shape
     * (parse_params' single struct_idx slot holds the value). Decode the key
     * from the param's shape idx and patch the binding so a body `[map-get $m
     * k]` types the key literal `k` with the map's actual key type (else it
     * defaults to i32 and a value-kind i64 key hash-misses at runtime). */
    if (pt[i] == TYPE_TYPED_MAP && pshape[i] != UINT32_MAX &&
        tc->binding_count > 0) {
      uint32_t vkey = UINT32_MAX;
      typer__buf_elem_decode(tc, pshape[i], NULL, &vkey);
      if (vkey != UINT32_MAX)
        tc->bindings[tc->binding_count - 1].key_struct_idx = vkey;
    }
    /* Phase B3a: a [Proc …] closure param carries a shape idx — decode it onto
     * the binding so a body call `[f …]` narrows to the declared return (via
     * the typed-closure bound_proxy at the call dispatch). */
    if (pt[i] == TYPE_CLOSURE && ps[i] != UINT32_MAX && tc->binding_count > 0) {
      TyperBinding* b = &tc->bindings[tc->binding_count - 1];
      uint8_t pc2, rt2; uint8_t ptypes2[TYPER_MAX_PROC_PARAMS];
      uint32_t psi2[TYPER_MAX_PROC_PARAMS], rsi2 = UINT32_MAX;
      if (typer__decode_proc_shape_ex(tc, ps[i], &pc2, ptypes2, &rt2,
                                      psi2, &rsi2)) {
        b->is_typed_closure = true;
        b->proc_param_count = pc2;
        for (uint8_t k = 0; k < pc2 && k < TYPER_MAX_PROC_PARAMS; k++)
          b->proc_param_types[k] = ptypes2[k];
        b->proc_return_type = rt2;
        /* Preserve the return's idx (struct idx, or element idx for a compound
         * return) so a body call `[f …]` narrows the result fully — e.g.
         * `[vec-get [f 5] 0]` on a [Proc [i64] [Vec i64]] param. For a [Map K V]
         * return also carry the KEY so `[map-get [f 5] k]` types k. */
        b->proc_return_struct_idx = rsi2;
        b->proc_return_key_struct_idx = typer__proc_shape_return_key(tc, ps[i]);
      }
    }
  }

  /* Stash the enclosing generator's stream-element idx so [yield X] in
   * this body can type-check X against the declared element type.
   * UINT32_MAX for non-generators or [Stream dyn] — yields stay lenient. */
  uint32_t saved_yield_idx = tc->yield_elem_struct_idx;
  bool     saved_in_gen    = tc->in_generator;
  bool     saved_in_susp   = tc->in_suspending_proc;
  tc->yield_elem_struct_idx =
      (return_type == TYPE_STREAM) ? return_struct_idx : UINT32_MAX;
  tc->in_generator = is_generator;
  tc->in_suspending_proc = is_generator || typer__body_suspends(body);

  /* Walk body. For the last statement, push return_type as expected_type
   * so int/float literals at the tail position get narrowed (mirrors
   * compiler.c:3851-3853). */
  uint32_t body_count = body->data.block.count;
  if (body_count == 0) {
    body->inferred_type = TYPE_NIL;
  } else {
    for (uint32_t i = 0; i + 1 < body_count; i++) {
      typer__infer_node(tc, body->data.block.commands[i]);
    }
    JaclType saved_et = tc->expected_type;
    if (return_type != TYPE_DYN) tc->expected_type = return_type;
    AstNode* tail_stmt = body->data.block.commands[body_count - 1];
    /* Phase B3b: a [Proc …]-returning proc whose body tail is an inline proc
     * literal monomorphizes that literal against the declared return signature
     * (so the returned closure's body types with the declared params — captures
     * resolve from the enclosing scope). */
    bool tail_mono = false;
    if (return_type == TYPE_CLOSURE && return_struct_idx != UINT32_MAX &&
        tail_stmt->type == AST_COMMAND &&
        tail_stmt->data.command.head_id == HEAD_PROC) {
      uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
      uint32_t psi2[TYPER_MAX_PROC_PARAMS], rsi2;
      if (typer__decode_proc_shape_ex(tc, return_struct_idx, &pc2, pts2, &rt2,
                                      psi2, &rsi2)) {
        typer__monomorphize_proc_literal(tc, tail_stmt, pts2, psi2, pc2, rt2, rsi2);
        tail_stmt->inferred_struct_idx = return_struct_idx;
        tail_mono = true;
      }
    }
    if (!tail_mono) typer__infer_node(tc, tail_stmt);
    tc->expected_type = saved_et;
    if (!tail_mono && return_type != TYPE_DYN && tail_stmt)
      (void)typer__retype_literal(tc, tail_stmt, return_type);
    if (!body->data.block.trailing_semi) {
      AstNode* last = body->data.block.commands[body_count - 1];
      body->inferred_type = last->inferred_type;
      body->inferred_struct_idx = last->inferred_struct_idx;
    } else {
      body->inferred_type = TYPE_NIL;
    }
  }

  /* Check declared return type vs body's tail type. Mirrors
   * compiler.c:7272-7293: peek through a tail-position AST_RETURN to
   * the returned value's type, then compare. Skipped for procs with
   * no declared return and for generators (return_type synthesized to
   * TYPE_STREAM).
   *
   * Two error cases:
   *  - Concrete-mismatch: declared and body tail are both concrete
   *    but different — long-standing rule.
   *  - Dyn-into-typed-return: body tail is dyn, declared is concrete.
   *    Per decision 2's commitment-site rule, an explicit
   *    `[to T $val]` cast is required at the tail. */
  if (return_type != TYPE_DYN && return_type != TYPE_STREAM &&
      body->type == AST_BLOCK && body->data.block.count > 0 &&
      !body->data.block.trailing_semi) {
    AstNode* tail = body->data.block.commands[body->data.block.count - 1];
    JaclType body_t = TYPE_DYN;
    AstNode* tail_value = NULL;
    if (tail->type == AST_RETURN && tail->data.return_stmt.value) {
      tail_value = tail->data.return_stmt.value;
      body_t = (JaclType)tail_value->inferred_type;
    } else if (tail->type != AST_RETURN) {
      tail_value = tail;
      body_t = (JaclType)tail->inferred_type;
    }
    if (body_t == TYPE_DYN && tail_value) {
      char err[224];
      jacl_format_proc_return_dyn(err, sizeof(err),
          name_node->data.lit_string.value,
          name_node->data.lit_string.length,
          return_type);
      typer__error(tc, tail_value->start.line, tail_value->start.column, err);
    } else if (body_t != TYPE_DYN && body_t != return_type &&
        !(return_type == TYPE_STRUCT && body_t == TYPE_STRUCT)) {
      char err[200];
      jacl_format_proc_return_mismatch(err, sizeof(err),
          name_node->data.lit_string.value,
          name_node->data.lit_string.length,
          return_type, body_t);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    } else if (return_type == TYPE_CLOSURE && body_t == TYPE_CLOSURE &&
               return_struct_idx != UINT32_MAX && tail_value &&
               tail_value->inferred_struct_idx != UINT32_MAX &&
               !typer__proc_shapes_conform(tc, return_struct_idx,
                                           tail_value->inferred_struct_idx)) {
      /* A [Proc …]-returning proc whose tail returns a closure VALUE verbatim
       * (a param `$f`, a named proc `$dbl`, or a closure binding `$g`) must have
       * that closure conform to the declared return signature. An inline-literal
       * tail is already monomorphized to the declared shape above (so its idx
       * matches); only a non-literal verbatim closure reaches here. Lenient when
       * the tail has no known shape (a bare-dyn closure). */
      char err[208];
      snprintf(err, sizeof(err),
          "type error: proc %.*s declared a [Proc …] return type, but the tail "
          "returns a closure of a different signature",
          (int)name_node->data.lit_string.length,
          name_node->data.lit_string.value);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    }
  } else if (return_type == TYPE_DYN && !is_generator &&
             name_node->data.lit_string.length > 0 &&
             body->type == AST_BLOCK && body->data.block.count > 0 &&
             !body->data.block.trailing_semi) {
    AstNode* tail = body->data.block.commands[body->data.block.count - 1];
    JaclType body_t = TYPE_DYN;
    if (tail->type == AST_RETURN && tail->data.return_stmt.value) {
      body_t = (JaclType)tail->data.return_stmt.value->inferred_type;
    } else if (tail->type != AST_RETURN) {
      body_t = (JaclType)tail->inferred_type;
    }
    if (body_t == TYPE_STRUCT) {
      char err[208];
      snprintf(err, sizeof(err),
               "proc %.*s returns a struct but has no return type; add a return type annotation",
               (int)name_node->data.lit_string.length,
               name_node->data.lit_string.value);
      typer__error(tc, name_node->start.line, name_node->start.column, err);
    }
  }

  if (is_generator && body->type == AST_BLOCK &&
      body->data.block.count > 0 && !body->data.block.trailing_semi) {
    typer__check_gen_tail(tc, body->data.block.commands[body->data.block.count - 1]);
  }

  tc->in_generator = saved_in_gen;
  tc->in_suspending_proc = saved_in_susp;
  tc->proc_depth--;
  typer__scope_pop(tc);
  tc->yield_elem_struct_idx = saved_yield_idx;
  node->inferred_type = TYPE_CLOSURE; /* proc def emits a closure value */
  return true;
}

/* Pre-pass: collect AST_CTX_DECL nodes and populate a synthetic
 * "ctx" entry in the typer's struct registry. Mirrors the compiler's
 * CtxFieldList: each `ctx Type field_name = default` declaration adds
 * one field. After this runs, the `ctx` binding (added by typer_infer)
 * can be retargeted to point at the synthetic struct so `$ctx.field`
 * resolves the field's type via the existing HEAD_DOT path. Returns
 * the struct index of the ctx entry, or UINT32_MAX if no ctx fields
 * were declared. */
static uint32_t typer__register_ctx_struct(TyperCtx* tc,
                                            AstNode** nodes, uint32_t count,
                                            StructTypeRegistry* seed) {
  /* Ctx always has at least the built-in `pwd` field (see compiler.c
   * ctx_field_list__init), so always register the ctx struct in the
   * pre-reserved slot 1. User AST_CTX_DECL nodes append more fields. */
  uint32_t ctx_idx = 1;
  TyperStruct* s = &tc->structs[ctx_idx];
  s->name = "ctx";
  s->name_len = 3;
  s->field_count = 0;

  /* Built-in: mut str pwd */
  s->field_types[s->field_count]      = (uint8_t)TYPE_STR;
  s->field_names[s->field_count]      = "pwd";
  s->field_name_lens[s->field_count]  = 3;
  s->field_struct_idxs[s->field_count] = UINT32_MAX;
  s->field_is_mut[s->field_count]     = true;
  s->field_count++;

  /* Seed from prior-compile ctx fields. The persistent struct
   * registry's ctx StructTypeDef has every field declared by a
   * `ctx <type> <name>` in any prior jacl_eval; without this, eval
   * #2's `$ctx->name` fails the typer with "no field 'name' on
   * ctx" even though the runtime ctx struct still holds it. */
  if (seed && seed->ctx_type_idx < seed->count && seed->defs[seed->ctx_type_idx]) {
    StructTypeDef* csd = seed->defs[seed->ctx_type_idx];
    for (uint32_t fi = 0; fi < csd->field_count &&
                       s->field_count < TYPER_MAX_STRUCT_FIELDS; fi++) {
      const char* fn  = csd->fields[fi].name;
      uint32_t    fnl = csd->fields[fi].name_len;
      bool exists = false;
      for (uint32_t exf = 0; exf < s->field_count; exf++) {
        if (s->field_name_lens[exf] == fnl &&
            memcmp(s->field_names[exf], fn, fnl) == 0) {
          exists = true; break;
        }
      }
      if (exists) continue;
      s->field_types[s->field_count]       = (uint8_t)csd->fields[fi].type;
      s->field_names[s->field_count]       = fn;
      s->field_name_lens[s->field_count]   = fnl;
      s->field_struct_idxs[s->field_count] = csd->fields[fi].struct_type_idx;
      s->field_is_mut[s->field_count]      = csd->fields[fi].is_mutable;
      s->field_count++;
    }
  }

  for (uint32_t ni = 0; ni < count && s->field_count < TYPER_MAX_STRUCT_FIELDS; ni++) {
    AstNode* node = nodes[ni];
    if (node->type != AST_CTX_DECL) continue;
    const char* fn  = node->data.ctx_decl.field_name;
    uint32_t    fnl = node->data.ctx_decl.field_name_len;
    bool dup = false;
    for (uint32_t exf = 0; exf < s->field_count; exf++) {
      if (s->field_name_lens[exf] == fnl &&
          memcmp(s->field_names[exf], fn, fnl) == 0) {
        dup = true;
        break;
      }
    }
    if (dup) {
      char err[192];
      snprintf(err, sizeof(err), "ctx field '%.*s' already declared", (int)fnl, fn);
      typer__error(tc, node->start.line, node->start.column, err);
      continue;
    }
    const char* tn = node->data.ctx_decl.type_name;
    uint32_t    tl = node->data.ctx_decl.type_name_len;
    JaclType ft = TYPE_DYN;
    uint32_t f_struct_idx = UINT32_MAX;
    if (tn && is_type_keyword(tn, tl)) {
      ft = type_from_keyword(tn, tl);
    } else if (tn) {
      ft = TYPE_STRUCT;
      const TyperStruct* found = typer__find_struct(tc, tn, tl);
      if (found) f_struct_idx = (uint32_t)(found - tc->structs);
    }
    s->field_types[s->field_count]       = (uint8_t)ft;
    s->field_names[s->field_count]       = fn;
    s->field_name_lens[s->field_count]   = fnl;
    s->field_struct_idxs[s->field_count] = f_struct_idx;
    s->field_is_mut[s->field_count]      = (node->data.ctx_decl.is_mutable != 0);
    s->field_count++;
  }
  return ctx_idx;
}

/* Pre-pass: collect struct definitions so struct constructor calls
 * (which propagate field types to args) can resolve. */
/* Register an anonymous inline struct from a canonical string like
 * "struct{x:i32,y:i32}". Mirrors compiler__register_inline_struct so
 * the typer's struct_idx for each anonymous struct aligns with the
 * compiler's (both register on demand in source order during defstruct
 * walk). Returns the typer idx, or UINT32_MAX on parse error. */
static uint32_t typer__register_inline_struct(TyperCtx* tc,
                                               const char* spec, uint32_t spec_len) {
  /* Already registered? Look up by canonical string. */
  uint32_t i = typer__struct_index(tc, spec, spec_len);
  if (i != UINT32_MAX) return i;
  /* Validate "struct{...}" wrapper */
  if (spec_len < 9 || memcmp(spec, "struct{", 7) != 0 || spec[spec_len - 1] != '}')
    return UINT32_MAX;
  if (tc->struct_count >= TYPER_MAX_STRUCTS) return UINT32_MAX;

  /* Reserve slot and parse fields. */
  uint32_t idx = tc->struct_count++;
  TyperStruct* s = &tc->structs[idx];
  s->name        = spec;
  s->name_len    = spec_len;
  s->field_count = 0;

  const char* p   = spec + 7;
  const char* end = spec + spec_len - 1;
  while (p < end && s->field_count < TYPER_MAX_STRUCT_FIELDS) {
    /* Field name up to ':' */
    const char* colon = p;
    while (colon < end && *colon != ':') colon++;
    if (colon >= end) return UINT32_MAX;
    uint32_t fname_len = (uint32_t)(colon - p);
    const char* fname = p;

    /* Field type up to ',' or end (handle nested struct{} braces) */
    const char* tstart = colon + 1;
    const char* tp = tstart;
    int depth = 0;
    while (tp < end) {
      if (*tp == '{') depth++;
      else if (*tp == '}') { if (depth == 0) break; depth--; }
      else if (*tp == ',' && depth == 0) break;
      tp++;
    }
    uint32_t tlen = (uint32_t)(tp - tstart);

    JaclType ftype = TYPE_DYN;
    uint32_t f_struct_idx = UINT32_MAX;
    if (is_type_keyword(tstart, tlen)) {
      ftype = type_from_keyword(tstart, tlen);
    } else if (tlen > 7 && memcmp(tstart, "struct{", 7) == 0) {
      uint32_t nested = typer__register_inline_struct(tc, tstart, tlen);
      if (nested == UINT32_MAX) return UINT32_MAX;
      ftype = TYPE_STRUCT;
      f_struct_idx = nested;
      /* re-fetch: recursive registration may have moved tc->structs base
       * (no — fixed-size array), but reassign s in case. */
      s = &tc->structs[idx];
    } else {
      /* Named struct — resolve in pass 2 (or now if already registered) */
      const TyperStruct* found = typer__find_struct(tc, tstart, tlen);
      if (found) {
        ftype = TYPE_STRUCT;
        f_struct_idx = (uint32_t)(found - tc->structs);
      }
    }
    uint32_t fi = s->field_count++;
    s->field_types[fi]       = (uint8_t)ftype;
    s->field_names[fi]       = fname;
    s->field_name_lens[fi]   = fname_len;
    s->field_struct_idxs[fi] = f_struct_idx;
    s->field_is_mut[fi]      = false;

    p = tp;
    if (p < end && *p == ',') p++;
  }
  return idx;
}

static bool typer__type_is_gc_ref(JaclType t) {
  return t == TYPE_DYN || t == TYPE_STR || t == TYPE_VEC || t == TYPE_TYPED_VEC ||
         t == TYPE_ARR || t == TYPE_TYPED_ARR || t == TYPE_MAP || t == TYPE_TYPED_MAP ||
         t == TYPE_CLOSURE || t == TYPE_STREAM || t == TYPE_BOX || t == TYPE_FUTURE;
}

static uint32_t typer__struct_count_slots(const TyperCtx* tc, const TyperStruct* s,
                                          uint32_t base_slot, uint32_t* first_bad_ref,
                                          int depth) {
  if (!s || depth > 16) return base_slot;
  uint32_t slot = base_slot;
  for (uint32_t i = 0; i < s->field_count; i++) {
    JaclType ft = (JaclType)s->field_types[i];
    if (ft == TYPE_BUF) {
      uint32_t n = s->field_buf_lens[i];
      uint32_t enc = s->field_struct_idxs[i];
      if (JACL_IS_SCALAR_TYPE_IDX(enc)) {
        JaclType et = JACL_TYPE_IDX_TO_SCALAR(enc);
        if (typer__type_is_gc_ref(et)) {
          if (n > 0 && slot + n - 1 >= 256 && *first_bad_ref == UINT32_MAX) {
            *first_bad_ref = (slot >= 256) ? slot : 256;
          }
          slot += n;
        } else {
          uint32_t esz = 8;
          if (et == TYPE_I8 || et == TYPE_U8 || et == TYPE_BOOL) esz = 1;
          else if (et == TYPE_I16 || et == TYPE_U16) esz = 2;
          else if (et == TYPE_I32 || et == TYPE_U32 || et == TYPE_F32) esz = 4;
          uint32_t bytes = n * esz;
          slot += (bytes + 7u) / 8u;
        }
      } else if (enc < tc->struct_count) {
        for (uint32_t k = 0; k < n; k++) {
          slot = typer__struct_count_slots(tc, &tc->structs[enc], slot, first_bad_ref, depth + 1);
          if (*first_bad_ref != UINT32_MAX) break;
        }
      } else {
        slot += n;
      }
    } else if (ft == TYPE_STRUCT && s->field_struct_idxs[i] < tc->struct_count) {
      slot = typer__struct_count_slots(tc, &tc->structs[s->field_struct_idxs[i]],
                                       slot, first_bad_ref, depth + 1);
    } else {
      if (typer__type_is_gc_ref(ft) && slot >= 256 && *first_bad_ref == UINT32_MAX) {
        *first_bad_ref = slot;
      }
      slot += 1;
    }
  }
  return slot;
}

static void typer__register_structs(TyperCtx* tc, AstNode** nodes, uint32_t count) {
  /* Pass 1: register names and primitive field types. Defer struct-
   * typed field idx resolution to pass 2 so forward references work
   * (struct A with field of type B, where B is defined after A). */
  uint32_t first_added = tc->struct_count;
  for (uint32_t ni = 0; ni < count; ni++) {
    AstNode* node = nodes[ni];
    if (node->type != AST_DEFSTRUCT) continue;
    if (tc->struct_count >= TYPER_MAX_STRUCTS) break;
    TyperStruct* s = &tc->structs[tc->struct_count++];
    s->name     = node->data.defstruct.name;
    s->name_len = node->data.defstruct.name_len;
    /* The declaration carries the index its name has here, so codegen can tell which struct a
     * node's `inferred_struct_idx` names (`def {..}`, #280). That is this slot, unless the name
     * came first as a `use` import's placeholder (or an earlier declaration of it). */
    node->inferred_struct_idx = typer__struct_index(tc, s->name, s->name_len);
    uint32_t fc = node->data.defstruct.field_count;
    if (fc > TYPER_MAX_STRUCT_FIELDS) fc = TYPER_MAX_STRUCT_FIELDS;
    s->field_count = (uint8_t)fc;
    for (uint32_t i = 0; i < fc; i++) {
      const char* tn = node->data.defstruct.field_types[i];
      uint32_t    tl = node->data.defstruct.field_type_lens[i];
      JaclType ft;
      uint32_t f_sidx = UINT32_MAX;
      uint32_t f_buflen = 0;
      if (is_type_keyword(tn, tl)) {
        ft = type_from_keyword(tn, tl);
      } else if (tl > 4 && memcmp(tn, "Buf{", 4) == 0 &&
                 tn[tl - 1] == '}') {
        /* Buf field (M4.3): canonical "Buf{N,T}". Decode element
         * encoding now; T must be a scalar keyword or already-
         * registered struct (pass-2 resolution NYI for buf elem). */
        ft = TYPE_BUF;
        const char* p = tn + 4;
        const char* end = tn + tl - 1;
        while (p < end && *p >= '0' && *p <= '9') { f_buflen = f_buflen * 10 + (uint32_t)(*p - '0'); p++; }
        if (p < end && *p == ',') {
          p++;
          uint32_t elen = (uint32_t)(end - p);
          if (is_type_keyword(p, elen)) {
            f_sidx = JACL_SCALAR_TYPE_IDX(type_from_keyword(p, elen));
          } else {
            const TyperStruct* found = typer__find_struct(tc, p, elen);
            if (found) f_sidx = (uint32_t)(found - tc->structs);
          }
        }
      } else {
        /* Nested struct — type set to TYPE_STRUCT here; struct_idx
         * resolved in pass 2 below. */
        ft = TYPE_STRUCT;
      }
      s->field_types[i]        = (uint8_t)ft;
      s->field_names[i]        = node->data.defstruct.field_names[i];
      s->field_name_lens[i]    = node->data.defstruct.field_name_lens[i];
      s->field_struct_idxs[i]  = f_sidx;
      s->field_buf_lens[i]     = f_buflen;
      s->field_is_mut[i]       = node->data.defstruct.field_mutable
                                     ? (node->data.defstruct.field_mutable[i] != 0)
                                     : false;
    }
  }
  /* Pass 2: for each struct registered in pass 1, resolve struct-
   * typed field indices by looking up the field's type-name in the
   * (now complete) registry. Enables `$x.field.subfield` chains. */
  for (uint32_t ni = 0; ni < count; ni++) {
    AstNode* node = nodes[ni];
    if (node->type != AST_DEFSTRUCT) continue;
    /* Find the matching TyperStruct entry. */
    TyperStruct* s = NULL;
    for (uint32_t si = first_added; si < tc->struct_count; si++) {
      if (tc->structs[si].name_len == node->data.defstruct.name_len &&
          memcmp(tc->structs[si].name, node->data.defstruct.name,
                 node->data.defstruct.name_len) == 0) {
        s = &tc->structs[si];
        break;
      }
    }
    if (!s) continue;
    for (uint32_t i = 0; i < s->field_count; i++) {
      if (s->field_types[i] != TYPE_STRUCT) continue;
      const char* tn = node->data.defstruct.field_types[i];
      uint32_t    tl = node->data.defstruct.field_type_lens[i];
      if (tl > 7 && memcmp(tn, "struct{", 7) == 0) {
        /* Anonymous inline struct field — register on demand so the
         * typer's struct_idx aligns with the compiler's (which calls
         * compiler__register_inline_struct in the same defstruct walk). */
        uint32_t nested = typer__register_inline_struct(tc, tn, tl);
        /* Re-fetch s in case TyperStruct array layout shifts (it
         * doesn't — fixed-size — but defensive). */
        s = &tc->structs[(uint32_t)(s - tc->structs)];
        if (nested != UINT32_MAX) s->field_struct_idxs[i] = nested;
      } else {
        const TyperStruct* found = typer__find_struct(tc, tn, tl);
        if (found) {
          s->field_struct_idxs[i] = (uint32_t)(found - tc->structs);
        }
      }
    }
    /* Guard the 256-slot GC ref-map cache (slot_ref_bitmap[32]). */
    uint32_t bad_ref = UINT32_MAX;
    (void)typer__struct_count_slots(tc, s, 0, &bad_ref, 0);
    if (bad_ref != UINT32_MAX) {
      char err[224];
      snprintf(err, sizeof(err),
               "struct '%.*s': reference-typed slot %u exceeds the 256-slot GC ref-map cache",
               (int)s->name_len, s->name, (unsigned)bad_ref);
      typer__error(tc, node->start.line, node->start.column, err);
    }
  }
}

static const TyperStruct* typer__find_struct(TyperCtx* tc,
                                              const char* name, uint32_t name_len) {
  uint32_t i = typer__struct_index(tc, name, name_len);
  return i == UINT32_MAX ? NULL : &tc->structs[i];
}

/* Pre-pass: collect proc signatures from top-level so calls can look
 * them up regardless of definition order. Matches compiler.c's
 * Phase 1 proc registration behavior. */
/* Returns true if the AST subtree contains an AST_COMMAND with HEAD_YIELD,
 * not crossing into nested proc bodies. Used to detect generator procs. */
static bool typer__body_yields(AstNode* node) {
  if (!node) return false;
  if (node->type == AST_COMMAND) {
    AstNode* h = node->data.command.head;
    if (h && h->type == AST_LIT_STRING &&
        node->data.command.head_id == HEAD_YIELD) {
      return true;
    }
    /* Don't descend into nested proc bodies — their yield belongs to them. */
    if (h && h->type == AST_LIT_STRING &&
        node->data.command.head_id == HEAD_PROC) {
      return false;
    }
    if (h && typer__body_yields(h)) return true;
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
      if (typer__body_yields(node->data.command.args[i])) return true;
    }
    return false;
  }
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) {
      if (typer__body_yields(node->data.block.commands[i])) return true;
    }
  }
  return false;
}

static bool typer__body_suspends(AstNode* node) {
  if (!node) return false;
  if (node->type == AST_COMMAND) {
    AstNode* h = node->data.command.head;
    if (h && h->type == AST_LIT_STRING) {
      uint8_t hid = node->data.command.head_id;
      if (hid == HEAD_YIELD || hid == HEAD_AWAIT || hid == HEAD_SLEEP) return true;
      if (hid == HEAD_PROC) return false;
    }
    if (h && typer__body_suspends(h)) return true;
    for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
      if (typer__body_suspends(node->data.command.args[i])) return true;
    }
    return false;
  }
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++) {
      if (typer__body_suspends(node->data.block.commands[i])) return true;
    }
  }
  return false;
}

static void typer__register_procs(TyperCtx* tc, AstNode** nodes, uint32_t count) {
  for (uint32_t ni = 0; ni < count; ni++) {
    AstNode* node = nodes[ni];
    if (node->type != AST_COMMAND) continue;
    AstNode* head = node->data.command.head;
    if (!head || head->type != AST_LIT_STRING) continue;
    bool is_proc =
        head->data.lit_string.length == 4 &&
        memcmp(head->data.lit_string.value, "proc", 4) == 0;
    bool is_extern =
        head->data.lit_string.length == 6 &&
        memcmp(head->data.lit_string.value, "extern", 6) == 0;
    if (!is_proc && !is_extern) continue;

    AstNode** args = node->data.command.args;
    uint32_t  argc = node->data.command.arg_count;
    uint32_t  name_idx, params_idx;
    JaclType  return_type = TYPE_DYN;
    uint32_t  return_struct_idx = UINT32_MAX;
    uint32_t  return_key_struct_idx = UINT32_MAX;
    /* Layout (June 2026 redesign §4):
     *   proc   name params (TYPE)? body     (argc==3 or 4; TYPE at [2])
     *   extern name params (TYPE)?          (argc==2 or 3; TYPE at [2]) */
    if (is_extern) {
      if (argc == 3) {
        typer__resolve_return_type(tc, args[2], &return_type, &return_struct_idx,
                                   &return_key_struct_idx);
        name_idx = 0; params_idx = 1;
      } else if (argc == 2) {
        name_idx = 0; params_idx = 1;
      } else continue;
    } else {
      if (argc == 4) {
        typer__resolve_return_type(tc, args[2], &return_type, &return_struct_idx,
                                   &return_key_struct_idx);
        name_idx = 0; params_idx = 1;
      } else if (argc == 3) {
        name_idx = 0; params_idx = 1;
      } else continue;
    }

    AstNode* name_node = args[name_idx];
    if (name_node->type != AST_LIT_STRING) continue;

    if (tc->proc_count >= TYPER_MAX_PROCS) break;
    TyperProc* p = &tc->procs[tc->proc_count++];
    p->name        = name_node->data.lit_string.value;
    p->name_len    = name_node->data.lit_string.length;

    /* Generator detection: only meaningful for procs with a body —
     * externs are host-provided so we trust the declared return type. */
    if (!is_extern && return_type == TYPE_DYN) {
      uint32_t body_idx = (argc == 4) ? 3 : 2;
      if (body_idx < argc && typer__body_yields(args[body_idx])) {
        return_type = TYPE_STREAM;
      }
    }
    p->return_type = (uint8_t)return_type;
    p->return_struct_idx = return_struct_idx;
    p->return_key_struct_idx = return_key_struct_idx;

    AstNode* pn[TYPER_MAX_PROC_PARAMS];
    JaclType pt[TYPER_MAX_PROC_PARAMS];
    uint32_t ps[TYPER_MAX_PROC_PARAMS];
    uint32_t pshape[TYPER_MAX_PROC_PARAMS];
    uint32_t pcount = typer__parse_params(tc, args[params_idx], &pn, &pt, &ps, &pshape);
    if (pcount > TYPER_MAX_PROC_PARAMS) pcount = TYPER_MAX_PROC_PARAMS;
    p->param_count = (uint8_t)pcount;
    for (uint32_t i = 0; i < pcount; i++) {
      p->param_types[i] = (uint8_t)pt[i];
      p->param_struct_idxs[i] = ps[i];
      p->param_shape_idxs[i] = pshape[i];
    }

    /* Nested procs: recurse into the proc body so inner `proc`
     * declarations are visible from sibling positions inside the
     * same scope. The typer's proc registry is flat, so a nested
     * proc with a name colliding with a top-level proc would shadow
     * the top-level one — same behavior as the runtime, which
     * resolves names lexically. Externs have no body, skip them. */
    if (!is_extern) {
      uint32_t body_idx = (argc == 4) ? 3 : 2;
      if (body_idx < argc && args[body_idx]->type == AST_BLOCK) {
        AstNode* body = args[body_idx];
        typer__register_procs(tc, body->data.block.commands,
                              body->data.block.count);
      }
    }
  }
}

static const TyperProc* typer__find_proc(TyperCtx* tc,
                                         const char* name, uint32_t name_len) {
  for (uint32_t i = 0; i < tc->proc_count; i++) {
    if (tc->procs[i].name_len == name_len &&
        memcmp(tc->procs[i].name, name, name_len) == 0) {
      return &tc->procs[i];
    }
  }
  return NULL;
}

/* Intern a registered global proc's signature as a portable TYPE_SHAPE_PROC in
 * the typer's shape registry, so a `$procname` value reference can narrow to a
 * typed closure. Returns UINT32_MAX if any param/return is a non-portable
 * compound type (collection / closure param / ptr / etc.) — such a proc stays
 * dyn-valued (conservative, same as before). */
/* Encode one proc param/return slot (as the proc registry stores it: a JaclType
 * + an element/struct/shape idx) into a portable proc-pool idx. Scalars →
 * sentinel; structs → struct idx; a [Vec T] (value-kind) reconstructs its
 * typed-vec shape from the element idx; a nested [Proc …] is already a shape
 * idx. Other compounds (maps, ref-kind vecs, arrs) aren't reconstructable from
 * the registry's single-idx slot → UINT32_MAX (decline). Portable since 2b. */
static uint32_t typer__encode_proc_slot(TyperCtx* tc, JaclType t, uint32_t idx) {
  if (t == TYPE_STRUCT)    return (idx != UINT32_MAX) ? idx : UINT32_MAX;
  if (t == TYPE_TYPED_VEC && idx != UINT32_MAX)
    return type_shape_intern_typed_vec(tc->shared_reg, idx);
  if (t == TYPE_TYPED_ARR && idx != UINT32_MAX)
    return type_shape_intern_typed_arr(tc->shared_reg, idx);
  if (t == TYPE_CLOSURE)   return (idx != UINT32_MAX) ? idx : UINT32_MAX;
  if (typer__proc_shape_portable_scalar(t)) return JACL_SCALAR_TYPE_IDX(t);
  return UINT32_MAX;
}

static uint32_t typer__intern_global_proc_shape(TyperCtx* tc,
                                                const TyperProc* p) {
  uint8_t pc = p->param_count;
  if (pc > TYPER_MAX_PROC_PARAMS) return UINT32_MAX;
  uint32_t pool[TYPER_MAX_PROC_PARAMS];
  for (uint8_t k = 0; k < pc; k++) {
    /* Prefer the precomputed full shape idx (carries a map's key+value); fall
     * back to reconstructing from (type, element idx) for any param the parse
     * didn't stamp. */
    pool[k] = (p->param_shape_idxs[k] != UINT32_MAX)
                ? p->param_shape_idxs[k]
                : typer__encode_proc_slot(tc, (JaclType)p->param_types[k],
                                          p->param_struct_idxs[k]);
    if (pool[k] == UINT32_MAX) return UINT32_MAX;  /* unsupported compound slot */
  }
  /* A typed-map return needs both key and value to rebuild its shape (the
   * single-idx encode_proc_slot can't), so intern it here from the proc's
   * return_key_struct_idx + return_struct_idx (value). */
  uint32_t ret_enc;
  if ((JaclType)p->return_type == TYPE_TYPED_MAP &&
      p->return_struct_idx != UINT32_MAX) {
    ret_enc = type_shape_intern_typed_map(tc->shared_reg,
                                          p->return_key_struct_idx,
                                          p->return_struct_idx);
  } else {
    ret_enc = typer__encode_proc_slot(tc, (JaclType)p->return_type,
                                      p->return_struct_idx);
  }
  if (ret_enc == UINT32_MAX) return UINT32_MAX;
  return type_shape_intern_proc(tc->shared_reg, pool, pc, ret_enc);
}

/* Look up an imported export reached through a module binding
 * (`use "lib" m` → `[$m->fn args]` or `$m->field`). Returns NULL
 * if no entry matches both the binding name and the field name.
 * Procs and values share this lookup; the caller uses `arity` to
 * tell them apart (>= 0 → proc, < 0 → value).
 *
 * The compiler stuffs all imports (top-level destructuring and
 * module-binding) into the same flat array; the binding column
 * disambiguates which form an entry belongs to. */
static const TyperImportProc* typer__find_bound_export(TyperCtx* tc,
                                                       const char* binding, uint32_t binding_len,
                                                       const char* name, uint32_t name_len) {
  if (!tc->imports) return NULL;
  for (uint32_t i = 0; i < tc->import_count; i++) {
    TyperImportProc* imp = &tc->imports[i];
    if (!imp->binding) continue;
    if (imp->binding_len != binding_len) continue;
    if (memcmp(imp->binding, binding, binding_len) != 0) continue;
    if (imp->name_len != name_len) continue;
    if (memcmp(imp->name, name, name_len) != 0) continue;
    return imp;
  }
  return NULL;
}

/* Scratch storage for normalizing an implicit-`it` lambda; see below. Stack-
 * allocated by the caller, never an arena — the probe only *reads* these
 * wrappers. */
typedef struct {
  AstNode  params;          /* synthetic `{it}` params command */
  AstNode  name;            /* synthetic `it` param name */
  AstNode  body;            /* synthetic body command */
  AstNode* body_stmts[1];
} TyperInlineScratch;

/* Normalize an inline callable to (params, body statements) for the call-site
 * probe below. Returns false when `n` is not one.
 *
 * Three spellings reach here, and the second and third are the reason jacl
 * #117's stream half stayed broken. In the **emit-only** build — which is the
 * TEMEN codegen path — prelude macros are deliberately *not* expanded
 * (`jacl_expand_skip_prelude`, emit_jacl.c): they are name-handled by codegen
 * instead. So a `[\ …]` lambda reaches the typer **unexpanded**, as a command
 * whose head is the bare word `\` and whose head_id is therefore HEAD_NONE.
 * `typer__proc_result_enc` accepted only HEAD_PROC, so every `transform`/
 * `filter` mapper looked like an unknown command, the probe bailed on its first
 * line, and the output element type fell back to `dyn` — which is why a typed
 * stream pipeline needed a redundant `[to "i64" …]` on its `for` binding.
 *
 * (A doc comment describing this exact normalization, HEAD_NONE detail and all,
 * sat above `typer__proc_result_enc` with no function under it — the diagnosis
 * was written down in the tree; the code implementing it was not. That comment
 * is folded in here.)
 *
 *   [proc NAME {params} (ret)? {body}]   the expanded / hand-written form
 *   [\ {params} {body}]                  explicit-params lambda
 *   [\ <head> <arg>…]                    implicit-`it` lambda: the body is that
 *                                        command, and the param list is `{it}`
 *
 * The shapes match `compile_closure`'s call site in codegen.c, which is the
 * property that matters: both sides must agree on what a lambda is. The
 * implicit form has no params node and no body *block* in the AST, so it is
 * rebuilt into `sc`. That is sound because the nodes the probe *stamps* are the
 * real children (`args[0]`, `args[1..]`) — exactly the ones codegen later
 * compiles — while the synthetic wrappers are discarded.
 *
 * `"it"` is spelled out here because codegen spells it out too; the knowledge
 * lives in the two places that have to agree, and the `\` prelude macro stays
 * pure sugar for every other consumer. */
static bool typer__inline_callable(AstNode* n, TyperInlineScratch* sc,
                                   AstNode** out_params, AstNode*** out_stmts,
                                   uint32_t* out_count) {
  if (!n || n->type != AST_COMMAND) return false;

  if (n->data.command.head_id == HEAD_PROC) {
    uint32_t ac = n->data.command.arg_count;
    if (ac != 3 && ac != 4) return false;
    AstNode* body = n->data.command.args[ac == 4 ? 3 : 2];
    if (!body || body->type != AST_BLOCK || body->data.block.count == 0) return false;
    *out_params = n->data.command.args[1];
    *out_stmts  = body->data.block.commands;
    *out_count  = body->data.block.count;
    return true;
  }

  AstNode* h = n->data.command.head;
  if (!h || h->type != AST_LIT_STRING || h->data.lit_string.length != 1 ||
      h->data.lit_string.value[0] != '\\') return false;
  uint32_t ac = n->data.command.arg_count;
  if (ac == 0) return false;

  if (ac == 2 && n->data.command.args[0]->type == AST_BLOCK &&
                 n->data.command.args[1]->type == AST_BLOCK) {
    /* `[\\ {n} {body}]`: the params arrive wrapped in a BLOCK (codegen calls
     * `compile_closure` with `in_block=1` here, and `closure_param_names`
     * unwraps it the same way). `typer__parse_params` wants the command inside.
     * A multi-command param block is not a shape either side supports, so bail
     * to dyn rather than guess. */
    AstNode* pblk = n->data.command.args[0];
    AstNode* body = n->data.command.args[1];
    if (body->data.block.count == 0) return false;
    if (pblk->data.block.count != 1 ||
        pblk->data.block.commands[0]->type != AST_COMMAND) return false;
    *out_params = pblk->data.block.commands[0];
    *out_stmts  = body->data.block.commands;
    *out_count  = body->data.block.count;
    return true;
  }
  if (n->data.command.args[0]->type == AST_BLOCK) return false;  /* malformed */

  memset(sc, 0, sizeof *sc);
  sc->name.type                    = AST_LIT_STRING;
  sc->name.data.lit_string.value   = "it";
  sc->name.data.lit_string.length  = 2;
  sc->params.type                      = AST_COMMAND;
  sc->params.data.command.head         = &sc->name;
  sc->params.data.command.args         = NULL;
  sc->params.data.command.arg_count    = 0;
  sc->params.data.command.head_id      = HEAD_NONE;
  sc->body.type                        = AST_COMMAND;
  sc->body.data.command.head           = n->data.command.args[0];
  sc->body.data.command.args           = n->data.command.args + 1;
  sc->body.data.command.arg_count      = ac - 1;
  sc->body.data.command.head_id        = ast__compute_head_id(n->data.command.args[0]);
  sc->body.start                       = n->start;
  sc->body.scope_mark                  = n->scope_mark;
  sc->body_stmts[0] = &sc->body;
  *out_params = &sc->params;
  *out_stmts  = sc->body_stmts;
  *out_count  = 1;
  return true;
}

static uint32_t typer__proc_result_enc(TyperCtx* tc, AstNode* proc,
                                       const uint32_t* arg_encs,
                                       uint32_t argc, bool* out_param_wide) {
  /* Infer the result-type encoding of applying an inline proc to arguments
   * of known type at a call site. `proc` is a proc command (head HEAD_PROC;
   * layout [name params (rettype)? body]); `arg_encs[i]` is the type encoding
   * of the i-th call-site argument (JACL_SCALAR_TYPE_IDX sentinel / struct
   * registry idx / UINT32_MAX = dyn). Binds the proc's OWN params to those
   * arg types and returns the body tail's type encoding (UINT32_MAX = dyn).
   *
   * `out_param_wide` (nullable): set true iff a param was bound to a wide
   * scalar (i64/u64/f64) AND the body typed cleanly with that binding — i.e.
   * the body was monomorphized and reads the param wide. Callers use this to
   * decide whether the runtime can hand the value over wide (no box). false
   * when the body fell back to dyn (see rollback below) or no param is wide.
   *
   * General, not lambda-specific: it reads real param names via
   * typer__parse_params, so a hand-written inline `proc {^x} { … }` gets the
   * same inference as a `[\ … ]` lambda. The `\` prelude macro stays pure
   * sugar — the typer has no knowledge of its expansion (no hardcoded `it`). */
  if (out_param_wide) *out_param_wide = false;
  /* Accepts a `[\\ …]` lambda as well as `[proc …]` — in the emit-only build the
   * prelude's `\\` is never expanded, so the mapper of a `transform`/`filter`
   * arrives as a bare `\\` command (jacl #117). */
  TyperInlineScratch sc;
  AstNode*  params;
  AstNode** stmts;
  uint32_t  bc;
  if (!typer__inline_callable(proc, &sc, &params, &stmts, &bc)) return UINT32_MAX;

  AstNode* pn[TYPER_MAX_PROC_PARAMS];
  JaclType pt[TYPER_MAX_PROC_PARAMS];
  uint32_t ps[TYPER_MAX_PROC_PARAMS];
  uint32_t pcount = typer__parse_params(tc, params, &pn, &pt, &ps, NULL);

  /* Snapshot error state so a failed wide probe can be rolled back. Binding a
   * param wide can surface a strict-numeric error the dyn body never hits
   * (e.g. `== i32-literal i64-expr` — the typer rejects mixed unboxed
   * comparison, but the runtime is permissive). In that case we do NOT commit
   * the wide typing: roll the errors back and fall to a dyn body (the value is
   * boxed at the boundary), preserving the lenient runtime semantics. Only a
   * clean wide probe is monomorphized. */
  bool have_result = (tc->result != NULL);
  uint32_t saved_errc = have_result ? tc->result->error_count : 0;
  bool saved_first_empty = have_result ? (tc->result->first_error[0] == '\0')
                                       : true;

  /* Probe: bind each param to the call-site arg type when the param is
   * untyped (dyn — the lambda case) and an arg type was supplied; otherwise
   * keep its declared type. Type the body; the tail's type is the result. */
  typer__scope_push(tc);
  tc->proc_depth++;
  bool body_bound = false; /* a param was bound to a call-site arg type */
  for (uint32_t i = 0; i < pcount; i++) {
    uint8_t  bt = (uint8_t)pt[i];
    uint32_t bs = ps[i];
    if (i < argc && arg_encs[i] != UINT32_MAX && pt[i] == TYPE_DYN) {
      if (JACL_IS_SCALAR_TYPE_IDX(arg_encs[i])) {
        bt = (uint8_t)JACL_TYPE_IDX_TO_SCALAR(arg_encs[i]);
        bs = UINT32_MAX;
        if (bt != TYPE_DYN) body_bound = true; /* dyn element: no binding */
      } else {
        bt = (uint8_t)TYPE_STRUCT;
        bs = arg_encs[i];
        body_bound = true;
      }
    }
    typer__scope_add(tc, pn[i]->data.lit_string.value,
                     pn[i]->data.lit_string.length,
                     pn[i]->scope_mark, bt, bs);
    if (tc->binding_count > 0) tc->bindings[tc->binding_count - 1].is_param = true;
  }
  for (uint32_t i = 0; i < bc; i++)
    typer__infer_node(tc, stmts[i]);
  AstNode* tail = stmts[bc - 1];
  JaclType rt = (JaclType)tail->inferred_type;
  uint32_t rsidx = tail->inferred_struct_idx;
  tc->proc_depth--;
  typer__scope_pop(tc);

  bool probe_errored = have_result && tc->result->error_count > saved_errc;
  if (probe_errored) {
    tc->result->error_count = saved_errc;
    if (saved_first_empty) tc->result->first_error[0] = '\0';
  }

  /* Keep the element-typed body whenever a param was bound to a call-site
   * type AND the probe typed cleanly. The rep the runtime delivers matches
   * what the typed body expects for EVERY bindable element type:
   *  - wide scalar (i64/u64/f64): the producer-wide flip yields wide and
   *    the HOF pushes it straight into the wide-compiled body.
   *  - struct: the multi-slot channel + by-value struct param convention
   *    deliver the element as N inline slots (struct HOF monomorphization).
   *  - tagged-fit scalars (i32/u32/f32/bool/str): tagged on both sides —
   *    a typed body read of a non-unboxed type IS a tagged read, so the
   *    bytecode is unchanged; keeping the typed body fixes body-internal
   *    static typing (assert-type, propagation) and kills the double-walk.
   * The restore pass below survives ONLY as the rollback for a failed
   * probe (mixed-type bodies degrade to the lenient dyn path). */
  bool keep_typed = body_bound && !probe_errored;
  if (!keep_typed) {
    typer__scope_push(tc);
    tc->proc_depth++;
    for (uint32_t i = 0; i < pcount; i++) {
      typer__scope_add(tc, pn[i]->data.lit_string.value,
                       pn[i]->data.lit_string.length,
                       pn[i]->scope_mark, (uint8_t)pt[i], ps[i]);
      if (tc->binding_count > 0) tc->bindings[tc->binding_count - 1].is_param = true;
    }
    for (uint32_t i = 0; i < bc; i++)
      typer__infer_node(tc, stmts[i]);
    tc->proc_depth--;
    typer__scope_pop(tc);
  }

  if (probe_errored) return UINT32_MAX;  /* dyn output; not monomorphized */
  if (out_param_wide) *out_param_wide = keep_typed;

  if (rt == TYPE_STRUCT && rsidx != UINT32_MAX) return rsidx;
  if (rt != TYPE_DYN && rt != TYPE_NIL) return JACL_SCALAR_TYPE_IDX(rt);
  return UINT32_MAX;
}

/* --- Generic walkers --- */

static void typer__infer_command_inner(TyperCtx* tc, AstNode* node);

/* B3c follow-up: resolve the typer-side element proc-shape idx of a
 * `[Vec/Arr [Proc …]]` receiver expression — a var-ref binding, or a
 * vec-push/arr-push expression (which preserves its receiver's element type;
 * recurse). UINT32_MAX otherwise. Mirrors compiler__coll_receiver_proc_shape so
 * a closure literal pushed onto a NESTED push monomorphizes on both sides. */
static uint32_t typer__coll_receiver_proc_shape(TyperCtx* tc, AstNode* recv) {
  if (!recv) return UINT32_MAX;
  if (recv->type == AST_COMMAND &&
      (recv->data.command.head_id == HEAD_VEC_PUSH ||
       recv->data.command.head_id == HEAD_ARR_PUSH) &&
      recv->data.command.arg_count >= 1)
    return typer__coll_receiver_proc_shape(tc, recv->data.command.args[0]);
  if (recv->type == AST_VAR_REF) {
    const TyperBinding* pb = typer__scope_resolve(tc,
        recv->data.var_ref.name, recv->data.var_ref.length, recv->scope_mark);
    if (pb && (pb->type == TYPE_VEC || pb->type == TYPE_ARR) &&
        typer__is_shape_idx(tc, pb->struct_idx))
      return pb->struct_idx;
  }
  return UINT32_MAX;
}

/* Unification 2c/2d (step 1 — consolidation): the portable element/value SHAPE
 * idx of a collection RECEIVER, for narrowing a get/for on it. Reads the AST
 * stamp when it already carries a nested shape; for a var-ref whose nested-
 * element stamp is suppressed (the cross-registry rule), falls back to the
 * binding's shape. UINT32_MAX when the receiver carries no nested shape (scalar/
 * ref-kind elements are handled by their own branches). This puts the var-ref
 * re-resolution that every nested-collection narrowing site used to hand-roll in
 * ONE place — so the convention can't be forgotten at a new site, and the
 * eventual un-suppress (2c) is a single change here (the stamp read already
 * comes first). */
static uint32_t typer__receiver_coll_shape(TyperCtx* tc, AstNode* recv) {
  if (!recv) return UINT32_MAX;
  if (recv->inferred_struct_idx != UINT32_MAX &&
      typer__is_shape_idx(tc, recv->inferred_struct_idx))
    return recv->inferred_struct_idx;
  if (recv->type == AST_VAR_REF) {
    const TyperBinding* b = typer__scope_resolve(tc,
        recv->data.var_ref.name, recv->data.var_ref.length, recv->scope_mark);
    if (b && typer__is_shape_idx(tc, b->struct_idx))
      return b->struct_idx;
  }
  return UINT32_MAX;
}

/* Decode a portable type idx (a scalar sentinel, or a struct registry idx) to a
 * for-loop binding's (type, struct_idx). Used for a map key/value binding in
 * `for $map [k] v`. A scalar sentinel narrows to its scalar; a struct idx →
 * TYPE_STRUCT; UINT32_MAX (dyn key/value) and nested-shape values stay dyn (the
 * latter is a v1 carve-out — a nested-compound map value binding isn't narrowed
 * in the loop yet). */
static void typer__idx_to_for_binding(TyperCtx* tc, uint32_t idx,
                                      JaclType* bt, uint32_t* bsi) {
  *bt = TYPE_DYN; *bsi = UINT32_MAX;
  if (idx == UINT32_MAX) return;
  if (JACL_IS_SCALAR_TYPE_IDX(idx)) {
    *bt = JACL_TYPE_IDX_TO_SCALAR(idx);
  } else if (!typer__is_shape_idx(tc, idx) && idx < tc->struct_count) {
    *bt = TYPE_STRUCT; *bsi = idx;
  }
}

/* Is this head a *selecting* form — one whose value is one of its branch tails rather than
 * something it computes? `[if c { 2 } { 3 }]` in an i32 position is an i32 position for each
 * branch; the form itself contributes no arithmetic of its own, so clearing the expectation
 * across it would make `proc f {} i32 { if $c { 2 } { 3 } }` return dyn now that a bare
 * literal is dyn. A *computing* form is the opposite and keeps the reset: it evaluates at
 * its own operand types, the way C computes `double x = 1 / 2;` in int. */
static bool typer__head_selects(uint8_t hid) {
  return hid == HEAD_IF || hid == HEAD_TRY || hid == HEAD_RACE || hid == HEAD_WITH_CTX;
}

static void typer__infer_command(TyperCtx* tc, AstNode* node) {
  /* Reset expected_type at command boundaries so sub-expressions don't
   * inherit parent context. Individual handlers (typed def/mut, set,
   * binary ops, proc calls) re-establish it for their own arguments.
   * Restored on exit so the caller's expected_type is preserved.
   * Mirrors compiler.c:5199. Selecting forms are the exception — see above.
   * (A selecting form's *condition* inherits the expectation too; it is only ever tested
   * for truthiness, so nothing reads the type it picks up.) */
  JaclType outer_et = tc->expected_type;
  if (!typer__head_selects(node->data.command.head_id)) tc->expected_type = TYPE_DYN;
  typer__infer_command_inner(tc, node);
  tc->expected_type = outer_et;
}

static bool typer__is_wide_scalar(JaclType t) {
  return t == TYPE_I64 || t == TYPE_U64 || t == TYPE_F64;
}

/* Effective concrete type of an argument when checking against a non-int
 * target (e.g. `str`): bare integer literals stay `TYPE_DYN` under `#119` so
 * they can narrow to any integer width, but they are still integers and must
 * not slip past `str`/`struct` element checks as `dyn`. */
static JaclType typer__concrete_arg_type(const AstNode* arg, JaclType want) {
  JaclType t = (JaclType)arg->inferred_type;
  if (t == TYPE_DYN && arg->type == AST_LIT_INT && !typer__is_int_width(want))
    return TYPE_I32;
  return t;
}

/* The named-command arm of `typer__infer_command_inner`, split out of it so each emitted function
 * stays under the browser host's per-function optimizer limit (temen#1384: TurboFan zone-OOMs the
 * renderer on the ~1 MB inline body, and the playground's 512 KB cap otherwise keeps the whole
 * dispatch interpreted — the typer's hot path). Pure extraction: the body is byte-for-byte what it
 * was inline, `return`s included (both functions are void). Reached when the command's head is a
 * string literal and no proc / struct / closure-call shape matched earlier. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_named(TyperCtx* tc, AstNode* node, AstNode* head) {
  HeadId hid = (HeadId)node->data.command.head_id;
  const char* hn = head->data.lit_string.value;
  uint32_t    hl = head->data.lit_string.length;

  /* Pipe operator: the compiler's compile_pipe_op rewrites
   * `[| lhs rhs]` into a synthetic command that prepends lhs as
   * the first arg of rhs (or wraps rhs as head with lhs as the
   * arg). The result type matches that synthetic call.
   *
   * Special case: rhs is a 1-arg binary-op call like `[* 3]` —
   * after pipe rewrite this becomes `[* lhs 3]` (a binary op).
   * The typer's binary-op rule only fires for arg_count==2, so
   * we replay it here using lhs and rhs's single arg. */
  if (hid == HEAD_PIPE && node->data.command.arg_count == 2) {
    AstNode* lhs = node->data.command.args[0];
    AstNode* rhs = node->data.command.args[1];
    JaclType lhs_t = (JaclType)lhs->inferred_type;
    if (rhs->type == AST_COMMAND && rhs->data.command.arg_count == 1 &&
        rhs->data.command.head &&
        rhs->data.command.head->type == AST_LIT_STRING) {
      const char* hn2 = rhs->data.command.head->data.lit_string.value;
      uint32_t    hl2 = rhs->data.command.head->data.lit_string.length;
      bool is_arith2 = (hl2 == 1 && (hn2[0] == '+' || hn2[0] == '-' ||
                                     hn2[0] == '*' || hn2[0] == '/' ||
                                     hn2[0] == '%')) ||
                       (hl2 == 2 && hn2[1] == '%' &&
                        (hn2[0] == '+' || hn2[0] == '-' || hn2[0] == '*'));
      bool is_cmp2 = (hl2 == 1 && (hn2[0] == '<' || hn2[0] == '>')) ||
                     (hl2 == 2 && (memcmp(hn2, "<=", 2) == 0 ||
                                   memcmp(hn2, ">=", 2) == 0 ||
                                   memcmp(hn2, "==", 2) == 0));
      if (is_arith2 || is_cmp2) {
        AstNode* arg = rhs->data.command.args[0];
        JaclType arg_t = (JaclType)arg->inferred_type;
        if (is_cmp2) {
          node->inferred_type = TYPE_BOOL;
        } else if (lhs_t == arg_t && lhs_t != TYPE_DYN) {
          node->inferred_type = lhs_t;
        } else {
          node->inferred_type = TYPE_DYN;
        }
        return;
      }
    }
    node->inferred_type = rhs->inferred_type;
    node->inferred_struct_idx = rhs->inferred_struct_idx;
    return;
  }

  /* Receiver-preserving vec/map builtins. Result depends on whether
   * the typer knows the receiver type:
   *   typed vec/map → typed result (with elem-type idx propagated)
   *   plain vec/map → plain result
   *   DYN          → DYN (compiler's c->last_expr_type fallback wins)
   * Annotating DYN as VEC/MAP would mask a typed receiver that the
   * compiler tracks but the typer does not, leading to silent miscompile. */
  if (node->data.command.arg_count >= 1) {
    AstNode*  recv = node->data.command.args[0];
    JaclType  recv_t = (JaclType)recv->inferred_type;
    switch (hid) {
      case HEAD_VEC_PUSH:   case HEAD_VEC_SET:
      case HEAD_VEC_CONCAT: case HEAD_VEC_SLICE: {
        AstNode* val = NULL;
        if (hid == HEAD_VEC_PUSH && node->data.command.arg_count >= 2)
          val = node->data.command.args[1];
        else if (hid == HEAD_VEC_SET && node->data.command.arg_count >= 3)
          val = node->data.command.args[2];
        if (recv_t == TYPE_TYPED_VEC) {
          if (val && recv->inferred_struct_idx != UINT32_MAX) {
            uint32_t eidx = recv->inferred_struct_idx;
            bool ok = true;
            if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
              JaclType et = JACL_TYPE_IDX_TO_SCALAR(eidx);
              JaclType vt = typer__concrete_arg_type(val, et);
              if (vt != TYPE_DYN && vt != et) ok = false;
            } else if (eidx < tc->struct_count) {
              JaclType vt = typer__concrete_arg_type(val, TYPE_STRUCT);
              if (vt != TYPE_DYN &&
                  !(vt == TYPE_STRUCT && val->inferred_struct_idx == eidx))
                ok = false;
            }
            if (!ok) {
              typer__error(tc, val->start.line, val->start.column,
                           "vec-push: element type does not match typed vec");
            }
          }
          node->inferred_type = TYPE_TYPED_VEC;
          node->inferred_struct_idx = recv->inferred_struct_idx;
        } else if (recv_t == TYPE_VEC) {
          if (val) {
            uint32_t eidx = recv->inferred_struct_idx;
            if (eidx != UINT32_MAX && JACL_IS_SCALAR_TYPE_IDX(eidx)) {
              JaclType et = JACL_TYPE_IDX_TO_SCALAR(eidx);
              JaclType vt = typer__concrete_arg_type(val, et);
              if (vt != TYPE_DYN && vt != et) {
                char err[192];
                snprintf(err, sizeof(err),
                         "%s: element type %s does not match the declared %s element",
                         (hid == HEAD_VEC_PUSH) ? "vec-push" : "vec-set",
                         type_name(vt), type_name(et));
                typer__error(tc, val->start.line, val->start.column, err);
              }
            } else if (eidx == UINT32_MAX) {
              JaclType vt = (JaclType)val->inferred_type;
              if (vt == TYPE_STRUCT) {
                typer__error(tc, val->start.line, val->start.column,
                             "cannot store bare struct in dyn vec; use [box ...] to box it");
              } else if (typer__is_wide_scalar(vt)) {
                char err[160];
                snprintf(err, sizeof(err),
                         "cannot store unboxed %s in dyn vec; use [box ...] to box it",
                         type_name(vt));
                typer__error(tc, val->start.line, val->start.column, err);
              }
            }
          }
          node->inferred_type = TYPE_VEC;
          node->inferred_struct_idx = recv->inferred_struct_idx;
        } else if (recv_t == TYPE_DYN && val) {
          JaclType vt = (JaclType)val->inferred_type;
          if (vt == TYPE_STRUCT) {
            typer__error(tc, val->start.line, val->start.column,
                         "cannot store bare struct in dyn vec; use [box ...] to box it");
          } else if (typer__is_wide_scalar(vt)) {
            char err[160];
            snprintf(err, sizeof(err),
                     "cannot store unboxed %s in dyn vec; use [box ...] to box it",
                     type_name(vt));
            typer__error(tc, val->start.line, val->start.column, err);
          }
        }
        return;
      }
      case HEAD_MAP_SET: case HEAD_MAP_REMOVE: {
        AstNode* key = (hid == HEAD_MAP_SET && node->data.command.arg_count >= 2)
                           ? node->data.command.args[1] : NULL;
        AstNode* val = (hid == HEAD_MAP_SET && node->data.command.arg_count >= 3)
                           ? node->data.command.args[2] : NULL;
        if (recv_t == TYPE_TYPED_MAP) {
          if (val && recv->inferred_struct_idx != UINT32_MAX) {
            uint32_t eidx = recv->inferred_struct_idx;
            if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
              JaclType et = JACL_TYPE_IDX_TO_SCALAR(eidx);
              JaclType vt = typer__concrete_arg_type(val, et);
              if (vt != TYPE_DYN && vt != et) {
                char err[192];
                snprintf(err, sizeof(err),
                         "map-set: value type %s does not match the declared %s value",
                         type_name(vt), type_name(et));
                typer__error(tc, val->start.line, val->start.column, err);
              }
            } else if (eidx < tc->struct_count) {
              JaclType vt = typer__concrete_arg_type(val, TYPE_STRUCT);
              if (vt != TYPE_DYN &&
                  !(vt == TYPE_STRUCT && val->inferred_struct_idx == eidx)) {
                typer__error(tc, val->start.line, val->start.column,
                             "map-set: value type does not match typed map");
              }
            }
          }
          if (key && recv->inferred_key_struct_idx != UINT32_MAX &&
              JACL_IS_SCALAR_TYPE_IDX(recv->inferred_key_struct_idx)) {
            JaclType ket = JACL_TYPE_IDX_TO_SCALAR(recv->inferred_key_struct_idx);
            JaclType kt  = typer__concrete_arg_type(key, ket);
            if (kt != TYPE_DYN && kt != ket) {
              char err[192];
              snprintf(err, sizeof(err),
                       "map-set: key type %s does not match the declared %s key",
                       type_name(kt), type_name(ket));
              typer__error(tc, key->start.line, key->start.column, err);
            }
          }
          node->inferred_type = TYPE_TYPED_MAP;
          node->inferred_struct_idx = recv->inferred_struct_idx;
          node->inferred_key_struct_idx = recv->inferred_key_struct_idx;
        } else if (recv_t == TYPE_MAP) {
          if (val) {
            uint32_t eidx = recv->inferred_struct_idx;
            if (eidx != UINT32_MAX && JACL_IS_SCALAR_TYPE_IDX(eidx)) {
              JaclType et = JACL_TYPE_IDX_TO_SCALAR(eidx);
              JaclType vt = typer__concrete_arg_type(val, et);
              if (vt != TYPE_DYN && vt != et) {
                char err[192];
                snprintf(err, sizeof(err),
                         "map-set: value type %s does not match the declared %s value",
                         type_name(vt), type_name(et));
                typer__error(tc, val->start.line, val->start.column, err);
              }
            } else if (eidx == UINT32_MAX) {
              JaclType vt = (JaclType)val->inferred_type;
              if (vt == TYPE_STRUCT) {
                typer__error(tc, val->start.line, val->start.column,
                             "cannot store bare struct in dyn map; use [box ...] to box it");
              } else if (typer__is_wide_scalar(vt)) {
                char err[160];
                snprintf(err, sizeof(err),
                         "cannot store unboxed %s in dyn map; use [box ...] to box it",
                         type_name(vt));
                typer__error(tc, val->start.line, val->start.column, err);
              }
            }
          }
          if (key && recv->inferred_key_struct_idx != UINT32_MAX &&
              JACL_IS_SCALAR_TYPE_IDX(recv->inferred_key_struct_idx)) {
            JaclType ket = JACL_TYPE_IDX_TO_SCALAR(recv->inferred_key_struct_idx);
            JaclType kt  = typer__concrete_arg_type(key, ket);
            if (kt != TYPE_DYN && kt != ket) {
              char err[192];
              snprintf(err, sizeof(err),
                       "map-set: key type %s does not match the declared %s key",
                       type_name(kt), type_name(ket));
              typer__error(tc, key->start.line, key->start.column, err);
            }
          }
          /* Stamped ref-kind maps keep their static key/value types
           * through set/remove (the result is the same plain map rep). */
          node->inferred_type = TYPE_MAP;
          node->inferred_struct_idx = recv->inferred_struct_idx;
          node->inferred_key_struct_idx = recv->inferred_key_struct_idx;
        } else if (recv_t == TYPE_DYN && val) {
          JaclType vt = (JaclType)val->inferred_type;
          if (vt == TYPE_STRUCT) {
            typer__error(tc, val->start.line, val->start.column,
                         "cannot store bare struct in dyn map; use [box ...] to box it");
          } else if (typer__is_wide_scalar(vt)) {
            char err[160];
            snprintf(err, sizeof(err),
                     "cannot store unboxed %s in dyn map; use [box ...] to box it",
                     type_name(vt));
            typer__error(tc, val->start.line, val->start.column, err);
          }
        }
        return;
      }
      case HEAD_MAP_KEYS: case HEAD_MAP_VALS:
        if (recv_t == TYPE_TYPED_MAP) {
          /* keys: dyn-keyed maps return a plain vec (matches the
           * runtime path in OP_TYPED_MAP_KEYS keyed on
           * key_type_idx == 0xFFFF); str keys return a PLAIN vec too
           * (str can't live in GC-opaque typed-vec storage) but carry
           * the [Vec str] stamp. Struct/numeric keys yield a typed
           * vec. vals on a TYPE_TYPED_MAP always have a declared
           * value type, so they're always typed-vec. */
          if (hid == HEAD_MAP_KEYS &&
              recv->inferred_key_struct_idx == UINT32_MAX) {
            node->inferred_type = TYPE_VEC;
          } else if (hid == HEAD_MAP_KEYS &&
                     recv->inferred_key_struct_idx ==
                         JACL_SCALAR_TYPE_IDX(TYPE_STR)) {
            node->inferred_type = TYPE_VEC;
            node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_STR);
          } else {
            node->inferred_type = TYPE_TYPED_VEC;
            node->inferred_struct_idx =
                (hid == HEAD_MAP_KEYS) ? recv->inferred_key_struct_idx
                                       : recv->inferred_struct_idx;
          }
        } else if (recv_t == TYPE_MAP) {
          /* Plain rep: result is a plain vec; a str stamp on the
           * relevant side ([Map str V] keys / [Map K str] vals)
           * propagates as [Vec str]. Other stamps (numeric plain-rep
           * keys) stay unstamped — the vec holds tagged values. */
          node->inferred_type = TYPE_VEC;
          uint32_t side_idx =
              (hid == HEAD_MAP_KEYS) ? recv->inferred_key_struct_idx
                                     : recv->inferred_struct_idx;
          if (side_idx == JACL_SCALAR_TYPE_IDX(TYPE_STR))
            node->inferred_struct_idx = side_idx;
        }
        return;
      case HEAD_VEC_GET:
        if (recv_t == TYPE_STREAM) {
          typer__error(tc, recv->start.line, recv->start.column,
                       "vec-get requires a vector; got stream (use collect to materialize)");
          return;
        }
        /* Element narrowing: typed-vec elem_idx is either a real struct
         * registry index (→ TYPE_STRUCT) or a JACL_SCALAR_TYPE_IDX
         * sentinel (→ that scalar JaclType). */
        if (recv_t == TYPE_TYPED_VEC &&
            recv->inferred_struct_idx != UINT32_MAX) {
          uint32_t eidx = recv->inferred_struct_idx;
          if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
            node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(eidx);
          } else if (eidx < tc->struct_count) {
            node->inferred_type = TYPE_STRUCT;
            node->inferred_struct_idx = eidx;
          }
        } else if (recv_t == TYPE_VEC &&
                   recv->inferred_struct_idx != UINT32_MAX &&
                   JACL_IS_SCALAR_TYPE_IDX(recv->inferred_struct_idx)) {
          /* Stamped ref-element vec ([Vec str]): element narrows. */
          node->inferred_type =
              JACL_TYPE_IDX_TO_SCALAR(recv->inferred_struct_idx);
        } else if (recv_t == TYPE_VEC) {
          /* Nested-element vec ([Vec [Vec i64]] …): the AST stamp is
           * suppressed by the cross-registry rule, so the element SHAPE comes
           * from the receiver via the consolidated helper (binding for a
           * var-ref today; the stamp directly once 2c un-suppresses). Decode
           * it to a PORTABLE result encoding, mirroring HEAD_FOR. A depth-3+
           * inner shape stays suppressed on the AST (the def handler
           * re-derives it into the new binding). */
          uint32_t vsh = typer__receiver_coll_shape(tc, recv);
          if (vsh != UINT32_MAX) {
            uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
            JaclType ek = typer__buf_elem_decode(tc, vsh, &iv, &ik);
            if (ek == TYPE_TYPED_VEC) {
              bool inner_ref = JACL_IS_SCALAR_TYPE_IDX(iv) &&
                               (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                                JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN);
              bool inner_shape = typer__is_shape_idx(tc, iv);
              if (inner_ref) {
                node->inferred_type = TYPE_VEC;
                if (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR)
                  node->inferred_struct_idx = iv;
              } else if (inner_shape) {
                node->inferred_type = TYPE_VEC;  /* stamp stays suppressed */
              } else {
                node->inferred_type = TYPE_TYPED_VEC;
                node->inferred_struct_idx = iv;
              }
            } else if (ek == TYPE_TYPED_MAP) {
              JaclType mt; uint32_t msi, mki;
              typer__decode_map_shape(iv, ik, &mt, &msi, &mki);
              node->inferred_type = mt;
              node->inferred_struct_idx = msi;
              node->inferred_key_struct_idx = mki;
            } else if (ek == TYPE_CLOSURE) {
              /* B3c follow-up: [Vec [Proc …]] element — vec-get narrows to a
               * typed closure carrying the element signature (typer-side
               * shape), so a `def g [vec-get $fns 0]` binding stamps as a
               * typed closure and `[g …]` is a typed call. Mirrors HEAD_FOR. */
              node->inferred_type = TYPE_CLOSURE;
              node->inferred_struct_idx = vsh;
              /* Step 2b: portable stamp so the compiler can type a DIRECT call
               * of the get result — `[[vec-get $fns 0] 5]` — where there's no
               * binding to re-derive from. */
              node->inferred_proc_shape_idx =
                  typer__portable_proc_shape(tc, vsh);
            }
          }
        }
        return;
      /* arr ops mirror vec: get narrows to the element type for a typed
       * receiver; set returns the (reference) arr. See ARR_DESIGN.md M4c. */
      case HEAD_ARR_GET:
      case HEAD_ARR_POP:
        /* Both narrow to the element type for a typed receiver. arr-pop on a
         * struct array pushes inline struct slots, so the result type MUST
         * be TYPE_STRUCT or the compiler under-counts the stack. */
        if (recv_t == TYPE_TYPED_ARR &&
            recv->inferred_struct_idx != UINT32_MAX) {
          uint32_t eidx = recv->inferred_struct_idx;
          if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
            /* Narrow to the element scalar for ALL scalars. i64/u64/f64 come
             * back as unboxed wide bits (vm__arr_scalar_load), matching
             * typed-vec; OP_TO_DYN bridges them at dyn sinks. */
            node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(eidx);
          } else if (eidx < tc->struct_count) {
            node->inferred_type = TYPE_STRUCT;
            node->inferred_struct_idx = eidx;
          }
        } else if (recv_t == TYPE_ARR &&
                   recv->inferred_struct_idx != UINT32_MAX &&
                   JACL_IS_SCALAR_TYPE_IDX(recv->inferred_struct_idx)) {
          /* Stamped ref-element arr ([Arr str]): element narrows. */
          node->inferred_type =
              JACL_TYPE_IDX_TO_SCALAR(recv->inferred_struct_idx);
        } else if (recv_t == TYPE_ARR) {
          /* B3c follow-up: [Arr [Proc …]] element — the proc-shape elem rides
           * the receiver (AST stamp suppressed by the cross-registry rule), so
           * recover it via the consolidated helper and narrow arr-get/arr-pop
           * to a typed closure. Mirrors the vec-get arm and HEAD_FOR. */
          uint32_t ash = typer__receiver_coll_shape(tc, recv);
          if (ash != UINT32_MAX) {
            uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
            if (typer__decode_proc_shape(tc, ash, &pc2, pts2, &rt2)) {
              node->inferred_type = TYPE_CLOSURE;
              node->inferred_struct_idx = ash;
              /* Step 2b: portable stamp for a DIRECT call of the get result. */
              node->inferred_proc_shape_idx =
                  typer__portable_proc_shape(tc, ash);
            }
          }
        }
        return;
      case HEAD_ARR_PUSH:
      case HEAD_ARR_SET: {
        AstNode* val = NULL;
        if (hid == HEAD_ARR_PUSH && node->data.command.arg_count >= 2)
          val = node->data.command.args[1];
        else if (hid == HEAD_ARR_SET && node->data.command.arg_count >= 3)
          val = node->data.command.args[2];
        if (val) {
          if (recv_t == TYPE_TYPED_ARR && recv->inferred_struct_idx != UINT32_MAX) {
            uint32_t eidx = recv->inferred_struct_idx;
            bool ok = true;
            if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
              JaclType et = JACL_TYPE_IDX_TO_SCALAR(eidx);
              JaclType vt = typer__concrete_arg_type(val, et);
              if (vt != TYPE_DYN && vt != et) ok = false;
            } else if (eidx < tc->struct_count) {
              JaclType vt = typer__concrete_arg_type(val, TYPE_STRUCT);
              if (vt != TYPE_DYN &&
                  !(vt == TYPE_STRUCT && val->inferred_struct_idx == eidx))
                ok = false;
            }
            if (!ok) {
              typer__error(tc, val->start.line, val->start.column,
                           hid == HEAD_ARR_PUSH
                               ? "arr-push: element type does not match typed arr"
                               : "arr-set: element type does not match typed arr");
            }
          } else if (recv_t == TYPE_ARR && recv->inferred_struct_idx != UINT32_MAX &&
                     JACL_IS_SCALAR_TYPE_IDX(recv->inferred_struct_idx)) {
            JaclType et = JACL_TYPE_IDX_TO_SCALAR(recv->inferred_struct_idx);
            JaclType vt = typer__concrete_arg_type(val, et);
            if (vt != TYPE_DYN && vt != et) {
              char err[192];
              snprintf(err, sizeof(err),
                       "%s: element type %s does not match the declared %s element",
                       (hid == HEAD_ARR_PUSH) ? "arr-push" : "arr-set",
                       type_name(vt), type_name(et));
              typer__error(tc, val->start.line, val->start.column, err);
            }
          } else if (recv_t == TYPE_DYN ||
                     (recv_t == TYPE_ARR && recv->inferred_struct_idx == UINT32_MAX)) {
            JaclType vt = (JaclType)val->inferred_type;
            if (vt == TYPE_STRUCT) {
              typer__error(tc, val->start.line, val->start.column,
                           "cannot store bare struct in dyn arr; use [box ...] to box it");
            } else if (typer__is_wide_scalar(vt)) {
              char err[160];
              snprintf(err, sizeof(err),
                       "cannot store unboxed %s in dyn arr; use [box ...] to box it",
                       type_name(vt));
              typer__error(tc, val->start.line, val->start.column, err);
            }
          }
        }
        if (hid == HEAD_ARR_PUSH) break; /* fall through to fixed_returns for TYPE_I32 */
        if (recv_t == TYPE_TYPED_ARR) {
          node->inferred_type = TYPE_TYPED_ARR;
          node->inferred_struct_idx = recv->inferred_struct_idx;
        } else if (recv_t == TYPE_ARR) {
          /* Stamped ref-element arrs keep their element type. */
          node->inferred_type = TYPE_ARR;
          node->inferred_struct_idx = recv->inferred_struct_idx;
        }
        return;
      }
      case HEAD_BUF_SET:
      case HEAD_BUF_USET:
        /* [buf-set $b $i $v] / [buf-unchecked-set $b $i $v]:
         * compile-time type check on $v against the buf's element
         * type. Result type (TYPE_NIL) comes from fixed_returns
         * below; we just emit any mismatch error here. */
        if (recv_t == TYPE_BUF &&
            recv->inferred_struct_idx != UINT32_MAX &&
            node->data.command.arg_count == 3) {
          typer__check_buf_set_value(tc, recv->inferred_struct_idx,
                                      node->data.command.args[2]);
        }
        break;  /* fall through to fixed_returns for TYPE_NIL */
      case HEAD_BUF_GET:
      case HEAD_BUF_UGET:
        /* Result type of [buf-get $b $i] / [buf-unchecked-get $b $i].
         * Decode via the typer's shape registry: scalar elements
         * surface as their JaclType (small ints widen to i32 at the
         * dyn boundary); typed-vec / typed-map elements propagate
         * V (and K for maps) to the result AST so chained map-get /
         * vec-get / arrow chains narrow correctly. */
        if (recv_t == TYPE_BUF && recv->inferred_struct_idx != UINT32_MAX) {
          uint32_t inner_v = UINT32_MAX, inner_k = UINT32_MAX;
          JaclType elem = typer__buf_elem_decode(tc,
              recv->inferred_struct_idx, &inner_v, &inner_k);
          switch (elem) {
            case TYPE_I8: case TYPE_U8:
            case TYPE_I16: case TYPE_U16:
              node->inferred_type = TYPE_I32; break;
            case TYPE_TYPED_VEC:
              node->inferred_type = TYPE_TYPED_VEC;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_TYPED_MAP:
              node->inferred_type = TYPE_TYPED_MAP;
              node->inferred_struct_idx = inner_v;
              node->inferred_key_struct_idx = inner_k;
              break;
            case TYPE_PTR:
              node->inferred_type = TYPE_PTR;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_FUTURE:
              node->inferred_type = TYPE_FUTURE;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_STRUCT:
              node->inferred_type = TYPE_STRUCT;
              node->inferred_struct_idx = recv->inferred_struct_idx;
              break;
            default:
              node->inferred_type = elem; break;
          }
        }
        return;
      case HEAD_MAP_GET:
        if (recv_t == TYPE_TYPED_MAP &&
            recv->inferred_struct_idx != UINT32_MAX) {
          uint32_t eidx = recv->inferred_struct_idx;
          if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
            node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(eidx);
          } else if (eidx < tc->struct_count) {
            node->inferred_type = TYPE_STRUCT;
            node->inferred_struct_idx = eidx;
          }
        } else if (recv_t == TYPE_MAP &&
                   recv->inferred_struct_idx ==
                       JACL_SCALAR_TYPE_IDX(TYPE_STR)) {
          /* Stamped ref-value map ([Map K str]): the value narrows. */
          node->inferred_type = TYPE_STR;
        } else if (recv_t == TYPE_MAP) {
          /* Nested compound VALUE map ([Map str [Vec i64]]): recover the
           * typer-side value shape from the receiver via the consolidated
           * helper and decode to a PORTABLE result encoding (mirrors vec-get
           * on shape-carried vec bindings). */
          uint32_t msh = typer__receiver_coll_shape(tc, recv);
          if (msh != UINT32_MAX) {
            uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
            JaclType ek = typer__buf_elem_decode(tc, msh, &iv, &ik);
            if (ek == TYPE_TYPED_VEC) {
              bool inner_ref = JACL_IS_SCALAR_TYPE_IDX(iv) &&
                               (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                                JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN);
              bool inner_shape = typer__is_shape_idx(tc, iv);
              if (inner_ref) {
                node->inferred_type = TYPE_VEC;
                if (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR)
                  node->inferred_struct_idx = iv;
              } else if (inner_shape) {
                node->inferred_type = TYPE_VEC;  /* stamp suppressed */
              } else {
                node->inferred_type = TYPE_TYPED_VEC;
                node->inferred_struct_idx = iv;
              }
            } else if (ek == TYPE_TYPED_MAP) {
              JaclType mt; uint32_t msi, mki;
              typer__decode_map_shape(iv, ik, &mt, &msi, &mki);
              node->inferred_type = mt;
              node->inferred_struct_idx = msi;
              node->inferred_key_struct_idx = mki;
            }
          }
        }
        return;
      case HEAD_RESET:
        /* reset on struct-box → returns the new struct bytes (TOS).
         * reset on plain box → returns NIL. */
        if (node->data.command.arg_count == 2) {
          AstNode* val = node->data.command.args[1];
          if ((JaclType)val->inferred_type == TYPE_STRUCT &&
              val->inferred_struct_idx != UINT32_MAX) {
            node->inferred_type = TYPE_STRUCT;
            node->inferred_struct_idx = val->inferred_struct_idx;
          } else {
            node->inferred_type = TYPE_NIL;
          }
        } else {
          node->inferred_type = TYPE_NIL;
        }
        return;
      case HEAD_FILTER:
        /* filter preserves the receiver's collection type, including
         * elem (and key) struct_idx. Mirrors compiler__compile_hof_builtin:
         * typed receiver → typed result; plain → plain; stream → stream. */
        if (recv_t == TYPE_TYPED_VEC || recv_t == TYPE_TYPED_MAP ||
            recv_t == TYPE_VEC || recv_t == TYPE_MAP ||
            recv_t == TYPE_STREAM) {
          node->inferred_type = recv_t;
          node->inferred_struct_idx = recv->inferred_struct_idx;
          node->inferred_key_struct_idx = recv->inferred_key_struct_idx;
          /* Typed-closure predicate (TYPED_CLOSURES_DESIGN.md Phase A): over a
           * typed stream, type the predicate body with its param bound to the
           * source element type (the truthiness return is discarded, so we
           * ignore the result enc — we just want the body typed). For a wide
           * element this leaves the body compiled to read the param wide, so
           * the filter pull can skip the box-for-call. Only inline procs are
           * affected; typer__proc_result_enc no-ops on a var-ref predicate. */
          if (recv_t == TYPE_STREAM &&
              node->data.command.arg_count == 2 &&
              recv->inferred_struct_idx != UINT32_MAX) {
            uint32_t arg_enc = recv->inferred_struct_idx;
            bool is_struct_stream =
                !JACL_IS_SCALAR_TYPE_IDX(arg_enc) && arg_enc < tc->struct_count;
            if (is_struct_stream &&
                !(node->data.command.args[1]->type == AST_COMMAND &&
                  (node->data.command.args[1]->data.command.head_id == HEAD_PROC ||
                   (node->data.command.args[1]->data.command.head &&
                    node->data.command.args[1]->data.command.head->type == AST_LIT_STRING &&
                    node->data.command.args[1]->data.command.head->data.lit_string.length == 1 &&
                    node->data.command.args[1]->data.command.head->data.lit_string.value[0] == '\\')))) {
              typer__error(tc, node->data.command.args[1]->start.line,
                           node->data.command.args[1]->start.column,
                           "stream HOF over struct stream requires an inline callback");
            }
            bool pred_typed = false;
            (void)typer__proc_result_enc(
                tc, node->data.command.args[1], &arg_enc, 1, &pred_typed);
            /* Stamp the predicate proc node so the compiler bakes the
             * param rep onto OP_FILTER iff the body was actually typed
             * against the element (a clean probe). On fallback/non-proc it
             * stays dyn → the pull boxes a wide element for the call.
             * An inline proc skipped the generic pre-walk (type-once), so
             * also give it the TYPE_CLOSURE stamp handle_proc would have. */
            node->data.command.args[1]->inferred_struct_idx =
                pred_typed ? arg_enc : UINT32_MAX;
            if (node->data.command.args[1]->type == AST_COMMAND &&
                node->data.command.args[1]->data.command.head_id == HEAD_PROC)
              node->data.command.args[1]->inferred_type = TYPE_CLOSURE;
          }
        }
        return;
      case HEAD_TRANSFORM:
        /* transform on typed_vec → plain TYPE_VEC (loses elem typing).
         * On plain receivers preserves the receiver type (vec/stream).
         * Mirrors compiler__compile_hof_builtin. */
        if (recv_t == TYPE_TYPED_VEC || recv_t == TYPE_TYPED_MAP) {
          node->inferred_type = TYPE_VEC;
        } else if (recv_t == TYPE_VEC || recv_t == TYPE_MAP ||
                   recv_t == TYPE_STREAM) {
          node->inferred_type = recv_t;
          /* transform over a typed stream → a stream of the mapper's return
           * type: bind the mapper proc's param to the source element type
           * and infer its body. Works for any inline proc, not just `\`
           * lambdas. (Output element falls back to dyn when the return type
           * can't be inferred.) */
          if (recv_t == TYPE_STREAM &&
              node->data.command.arg_count == 2 &&
              recv->inferred_struct_idx != UINT32_MAX) {
            uint32_t arg_enc = recv->inferred_struct_idx;
            bool is_struct_stream =
                !JACL_IS_SCALAR_TYPE_IDX(arg_enc) && arg_enc < tc->struct_count;
            if (is_struct_stream &&
                !(node->data.command.args[1]->type == AST_COMMAND &&
                  (node->data.command.args[1]->data.command.head_id == HEAD_PROC ||
                   (node->data.command.args[1]->data.command.head &&
                    node->data.command.args[1]->data.command.head->type == AST_LIT_STRING &&
                    node->data.command.args[1]->data.command.head->data.lit_string.length == 1 &&
                    node->data.command.args[1]->data.command.head->data.lit_string.value[0] == '\\')))) {
              typer__error(tc, node->data.command.args[1]->start.line,
                           node->data.command.args[1]->start.column,
                           "stream HOF over struct stream requires an inline callback");
            }
            bool mapper_typed = false;
            node->inferred_struct_idx = typer__proc_result_enc(
                tc, node->data.command.args[1], &arg_enc, 1, &mapper_typed);
            /* Stamp the mapper node with the element enc iff its body was
             * monomorphized (typed against the element). The compiler
             * requires this for struct-element streams: only a
             * monomorphized inline mapper can take the N-slot element.
             * An inline proc skipped the generic pre-walk (type-once), so
             * also give it the TYPE_CLOSURE stamp handle_proc would have. */
            node->data.command.args[1]->inferred_struct_idx =
                mapper_typed ? arg_enc : UINT32_MAX;
            if (node->data.command.args[1]->type == AST_COMMAND &&
                node->data.command.args[1]->data.command.head_id == HEAD_PROC)
              node->data.command.args[1]->inferred_type = TYPE_CLOSURE;
          }
        }
        return;
      case HEAD_TAKE:
        /* take preserves the receiver's collection kind:
         * vec → vec, typed_vec → typed_vec (slice keeps element types),
         * stream → stream. Mirrors vm.c:OP_TAKE branches. */
        if (recv_t == TYPE_TYPED_VEC) {
          node->inferred_type = TYPE_TYPED_VEC;
          node->inferred_struct_idx = recv->inferred_struct_idx;
        } else if (recv_t == TYPE_VEC || recv_t == TYPE_STREAM) {
          node->inferred_type = recv_t;
          /* Preserve the element type for typed streams/vecs so a for-loop
           * over `take N <typed stream>` still narrows. Mirrors filter. */
          node->inferred_struct_idx = recv->inferred_struct_idx;
        }
        return;
      case HEAD_FIRST:
        /* first returns the receiver's first element. Narrow when
         * the receiver is a typed-vec with a knowable element type
         * (same encoding as vec-get / map-get). Plain vec / map /
         * stream → DYN since elements are heterogeneously typed. */
        if (recv_t == TYPE_TYPED_VEC &&
            recv->inferred_struct_idx != UINT32_MAX) {
          uint32_t eidx = recv->inferred_struct_idx;
          if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
            node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(eidx);
          } else if (eidx < tc->struct_count) {
            node->inferred_type = TYPE_STRUCT;
            node->inferred_struct_idx = eidx;
          }
        }
        return;
      default: break;
    }
  }

  /* Fixed-return table: builtins where the compiler's typed and untyped
   * paths agree on the result. Vec/map mutations on typed receivers are
   * handled above; the entries below cover the dyn-receiver path. */
  static const struct { HeadId hid; uint8_t ret; } fixed_returns[] = {
    /* Predicates and short-circuit logicals — always bool. */
    { HEAD_ATOM_Q,      TYPE_BOOL   },
    { HEAD_FUTURE_Q,    TYPE_BOOL   },
    { HEAD_ERROR_Q,     TYPE_BOOL   },
    { HEAD_TAINTED_Q,   TYPE_BOOL   },
    { HEAD_SECRET_Q,    TYPE_BOOL   },
    { HEAD_BOX_Q,       TYPE_BOOL   },
    { HEAD_MAP_HAS,     TYPE_BOOL   },
    { HEAD_AMP_AMP,     TYPE_BOOL   },
    { HEAD_PIPE_PIPE,   TYPE_BOOL   },
    { HEAD_TILDE,       TYPE_BOOL   },
    /* Length-style builtins — always i32 (typed and untyped). */
    { HEAD_LENGTH,      TYPE_I32    },
    { HEAD_BYTE_LENGTH, TYPE_I32    },
    { HEAD_COUNT,       TYPE_I32    },
    { HEAD_VEC_LEN,     TYPE_I32    },
    { HEAD_MAP_LEN,     TYPE_I32    },
    { HEAD_BUF_LEN,     TYPE_I32    },
    { HEAD_ARR_LEN,     TYPE_I32    },
    /* arr-push mutates in place and returns the new length (i32). */
    { HEAD_ARR_PUSH,    TYPE_I32    },
    /* Hash — OP_HASH always pushes an i32 (vm.c:6859). */
    { HEAD_HASH,        TYPE_I32    },
    /* String results. */
    { HEAD_TO_STRING,   TYPE_STR    },
    { HEAD_SLICE,       TYPE_STR    },
    { HEAD_CONCAT,      TYPE_STR    },
    { HEAD_REPLACE,     TYPE_STR    },
    { HEAD_STARTS_WITH, TYPE_BOOL   },
    { HEAD_ENDS_WITH,   TYPE_BOOL   },
    { HEAD_SPLIT,       TYPE_VEC    },
    /* Stream constructors. */
    { HEAD_RANGE,            TYPE_STREAM },
    { HEAD_RANGE_INCLUSIVE,  TYPE_STREAM },
    { HEAD_LINES,       TYPE_STREAM },
    /* Constructors that always produce dyn collections. */
    { HEAD_VEC,         TYPE_VEC    },
    { HEAD_MAP,         TYPE_MAP    },
    { HEAD_COLLECT,     TYPE_VEC    },
    /* Mutable arr: constructor + in-place set (returns the arr). arr-get
     * and arr-pop stay dyn (fall through to the default). See ARR_DESIGN.md. */
    { HEAD_ARR,         TYPE_ARR    },
    { HEAD_ARR_SET,     TYPE_ARR    },
    /* Side-effecting — always nil. */
    { HEAD_PRINT,       TYPE_NIL    },
    { HEAD_BUF_SET,     TYPE_NIL    },
    { HEAD_BUF_USET,    TYPE_NIL    },
    /* File I/O — write/append produce nil on success, error value on
     * failure (catchable via try/catch).  read-file produces a string. */
    { HEAD_READ_FILE,   TYPE_STR    },
    { HEAD_WRITE_FILE,  TYPE_NIL    },
    { HEAD_APPEND_FILE, TYPE_NIL    },
    { HEAD_DELETE_FILE, TYPE_NIL    },
    /* Channels: [channel] is a [w r] vec; write/close return nil (or an error value);
     * read is a [Buf n u8] or nil at end of stream, so it stays dyn. */
    { HEAD_CHANNEL,     TYPE_VEC    },
    { HEAD_WRITE,       TYPE_NIL    },
    { HEAD_CLOSE,       TYPE_NIL    },
    /* [emit V]: V as the next message of the enclosing output: nil, or an error value. */
    { HEAD_EMIT,        TYPE_NIL    },
    /* [args] is a vec of values; [stdin] a read channel or nil, so it stays dyn. */
    { HEAD_ARGS,        TYPE_VEC    },
    { HEAD_FILE_EXISTS, TYPE_BOOL   },
    { HEAD_LIST_DIR,    TYPE_VEC    },
    { HEAD_FILE_INFO,   TYPE_MAP    },
    /* Atom watchers — both side-effecting, return nil. */
    { HEAD_WATCH,       TYPE_NIL    },
    { HEAD_UNWATCH,     TYPE_NIL    },
    /* Loop forms — emit OP_NIL at normal exit. break-with-value
     * paths could carry a different type but are conservatively
     * unified to nil here; refine in a later commit if needed. */
    { HEAD_WHILE,       TYPE_NIL    },
    { HEAD_FOR,         TYPE_NIL    },
    /* Yield — pushes nil after resume in current SM compilation. */
    { HEAD_YIELD,       TYPE_NIL    },
    /* Sleep — always evaluates to nil (after wake or after nanosleep). */
    { HEAD_SLEEP,       TYPE_NIL    },
    /* Job control — bool indicates delivered/cancelled. */
    { HEAD_SIGNAL,      TYPE_BOOL   },
    { HEAD_CANCEL,      TYPE_BOOL   },
    { HEAD_SUSPEND,     TYPE_BOOL   },
    { HEAD_DONE_Q,      TYPE_BOOL   },
    { HEAD_RESUME,      TYPE_BOOL   },
    /* Concurrency: parallel resolves N futures and pushes a vec of
     * results in input order (vm.c:5066 — `cont_arg = jacl_vector_ptr(vec)`).
     * spawn/await/race stay DYN: spawn returns a future (no
     * TYPE_FUTURE in the type system today), await unwraps the
     * future to whatever type the body produced, race returns the
     * winner's value — all dynamically determined. */
    { HEAD_PARALLEL,    TYPE_VEC    },
    /* Syntax-object introspection (US-015) — fixed result types. */
    { HEAD_SYNTAX_KIND,     TYPE_STR },
    { HEAD_SYNTAX_ARGS,     TYPE_VEC },
    { HEAD_SYNTAX_COMMANDS, TYPE_VEC },
    { HEAD_SYNTAX_POS,      TYPE_MAP },
    { HEAD_SYNTAX_STR,      TYPE_STR },
  };
  bool matched = false;
  for (size_t fi = 0; fi < sizeof(fixed_returns)/sizeof(fixed_returns[0]); fi++) {
    if (hid == fixed_returns[fi].hid) {
      node->inferred_type = fixed_returns[fi].ret;
      matched = true;
      break;
    }
  }
  if (matched) {
    /* Stream constructors: stamp the element-type idx so `for x in s`
     * narrows the loop binding (parallel to TYPE_TYPED_VEC's idx).
     * `range` / `range-inclusive` yield i64 (vm.c OP_RANGE produces
     * i64 via jacl_i64), `lines` yields str. */
    if (hid == HEAD_RANGE || hid == HEAD_RANGE_INCLUSIVE) {
      node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_I64);
    } else if (hid == HEAD_LINES) {
      node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_STR);
    } else if (hid == HEAD_COLLECT && node->data.command.arg_count == 1) {
      /* Typed collect: collecting a TYPED
       * stream materializes a typed vec [Vec T] — wide elements stored
       * flat (no i32-for-small box-back), struct elements stored as
       * inline bytes. Dyn streams (and vec identity) keep TYPE_VEC.
       * The VM keys the same decision off the stream's runtime elem_idx,
       * so dyn-flow and typed-flow agree. */
      AstNode* recv = node->data.command.args[0];
      if ((JaclType)recv->inferred_type == TYPE_STREAM &&
          recv->inferred_struct_idx != UINT32_MAX) {
        uint32_t ce = recv->inferred_struct_idx;
        /* Value-type elements only — same rule as the [Vec T] constructor:
         * typed-vec storage is GC-OPAQUE raw bytes, so str (a heap
         * pointer) must stay in a plain (traced) vec. dyn streams keep
         * the plain vec too. */
        bool ce_ok = !JACL_IS_SCALAR_TYPE_IDX(ce) /* struct */ ||
                     (JACL_TYPE_IDX_TO_SCALAR(ce) != TYPE_DYN &&
                      JACL_TYPE_IDX_TO_SCALAR(ce) != TYPE_STR);
        if (ce_ok) {
          node->inferred_type = TYPE_TYPED_VEC;
          node->inferred_struct_idx = ce;
          node->inferred_key_struct_idx = UINT32_MAX;
        } else if (JACL_IS_SCALAR_TYPE_IDX(ce) &&
                   JACL_TYPE_IDX_TO_SCALAR(ce) == TYPE_STR) {
          /* str elements: ref-element [Vec str] — plain traced vec REP
           * (the VM keeps the plain-vec collect path), element type
           * carried statically so for-loops over the result narrow. */
          node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_STR);
          node->inferred_key_struct_idx = UINT32_MAX;
        }
      }
    } else if (hid == HEAD_VEC) {
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        AstNode* a = node->data.command.args[i];
        JaclType at = (JaclType)a->inferred_type;
        if (at == TYPE_STRUCT) {
          typer__error(tc, a->start.line, a->start.column,
                       "cannot store bare struct in dyn vec; use [box ...] to box it");
          break;
        } else if (typer__is_wide_scalar(at)) {
          char err[160];
          snprintf(err, sizeof(err),
                   "cannot store unboxed %s in dyn vec; use [box ...] to box it",
                   type_name(at));
          typer__error(tc, a->start.line, a->start.column, err);
          break;
        }
      }
    } else if (hid == HEAD_ARR) {
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        AstNode* a = node->data.command.args[i];
        JaclType at = (JaclType)a->inferred_type;
        if (at == TYPE_STRUCT) {
          typer__error(tc, a->start.line, a->start.column,
                       "cannot store bare struct in dyn arr; use [box ...] to box it");
          break;
        } else if (typer__is_wide_scalar(at)) {
          char err[160];
          snprintf(err, sizeof(err),
                   "cannot store unboxed %s in dyn arr; use [box ...] to box it",
                   type_name(at));
          typer__error(tc, a->start.line, a->start.column, err);
          break;
        }
      }
    } else if (hid == HEAD_MAP) {
      for (uint32_t i = 1; i < node->data.command.arg_count; i += 2) {
        AstNode* a = node->data.command.args[i];
        JaclType at = (JaclType)a->inferred_type;
        if (at == TYPE_STRUCT) {
          typer__error(tc, a->start.line, a->start.column,
                       "cannot store bare struct in dyn map; use [box ...] to box it");
          break;
        } else if (typer__is_wide_scalar(at)) {
          char err[160];
          snprintf(err, sizeof(err),
                   "cannot store unboxed %s in dyn map; use [box ...] to box it",
                   type_name(at));
          typer__error(tc, a->start.line, a->start.column, err);
          break;
        }
      }
    }
  } else if (hid == HEAD_BOX && node->data.command.arg_count == 1) {
    /* [box $val]: runtime returns a box wrapping the value. The
     * box's element type is the value's static type, encoded the
     * same way as TYPE_FUTURE / TYPE_TYPED_VEC — scalar sentinel
     * for scalar elements, real struct idx for struct elements. */
    AstNode* val = node->data.command.args[0];
    JaclType vt = (JaclType)val->inferred_type;
    node->inferred_type = TYPE_BOX;
    if (vt == TYPE_STRUCT) {
      node->inferred_struct_idx = val->inferred_struct_idx;
    } else if (vt != TYPE_DYN) {
      node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(vt);
    }
  } else if (hid == HEAD_DEREF && node->data.command.arg_count == 1) {
    /* [deref $box]: narrow to the box's element type. Scalar
     * elements use the JACL_SCALAR_TYPE_IDX sentinel encoding;
     * struct elements use the registry idx and the compiler
     * emits OP_DEREF_INLINE to materialize inline struct bytes
     * (parallel to the unbox path's struct-box handling). */
    AstNode* recv = node->data.command.args[0];
    JaclType rt = (JaclType)recv->inferred_type;
    uint32_t e_idx = recv->inferred_struct_idx;
    if (rt == TYPE_BOX && e_idx != UINT32_MAX) {
      if (JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
        node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(e_idx);
      } else {
        node->inferred_type = TYPE_STRUCT;
        node->inferred_struct_idx = e_idx;
      }
    } else {
      node->inferred_type = TYPE_DYN;
    }
  } else if (hid == HEAD_SWAP && node->data.command.arg_count == 2) {
    /* [swap $box $fn]: scalar-element narrowing only. Struct
     * elements stay dyn — swap's fn-return path doesn't have an
     * inline-struct opcode yet (would need OP_SWAP_INLINE). */
    AstNode* recv = node->data.command.args[0];
    JaclType rt = (JaclType)recv->inferred_type;
    uint32_t e_idx = recv->inferred_struct_idx;
    if (rt == TYPE_BOX && e_idx != UINT32_MAX &&
        JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
      node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(e_idx);
    } else {
      node->inferred_type = TYPE_DYN;
    }
  } else if (hid == HEAD_SPAWN && node->data.command.arg_count == 1 &&
             node->data.command.args[0]->type == AST_BLOCK) {
    /* spawn: runtime returns a future (vm.c:4763). Element type is
     * the body's tail type when concrete, dyn otherwise. The body
     * was already typed by the args walk; its inferred_type is the
     * type of the last expression (or NIL if trailing semi). */
    AstNode* body = node->data.command.args[0];
    node->inferred_type = TYPE_FUTURE;
    JaclType body_t = (JaclType)body->inferred_type;
    if (body_t == TYPE_STRUCT) {
      node->inferred_struct_idx = body->inferred_struct_idx;
    } else if (body_t != TYPE_DYN) {
      node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(body_t);
    }
  } else if (hid == HEAD_RACE && node->data.command.arg_count >= 2) {
    /* race: returns the first body's result to complete. If every
     * body has the same concrete tail type, narrow the result to
     * that type; otherwise dyn. Mirrors parallel's body-walk shape
     * but returns a single value (the winner) instead of a vec. */
    AstNode** as = node->data.command.args;
    uint32_t n = node->data.command.arg_count;
    JaclType  unified_t    = TYPE_DYN;
    uint32_t  unified_sidx = UINT32_MAX;
    bool      all_same     = true;
    for (uint32_t i = 0; i < n; i++) {
      AstNode* body = as[i];
      if (body->type != AST_BLOCK) { all_same = false; break; }
      JaclType bt = (JaclType)body->inferred_type;
      if (bt == TYPE_DYN) { all_same = false; break; }
      if (i == 0) {
        unified_t = bt;
        unified_sidx = body->inferred_struct_idx;
      } else if (bt != unified_t ||
                 (bt == TYPE_STRUCT &&
                  body->inferred_struct_idx != unified_sidx)) {
        all_same = false;
        break;
      }
    }
    if (all_same) {
      node->inferred_type = unified_t;
      if (unified_t == TYPE_STRUCT) {
        node->inferred_struct_idx = unified_sidx;
      }
    } else {
      node->inferred_type = TYPE_DYN;
    }
  } else if (hid == HEAD_AWAIT && node->data.command.arg_count == 1) {
    /* await: unwraps a future. If the operand is a TYPE_FUTURE with
     * a known element type, narrow the result to that element type.
     * If the operand has a known concrete non-future type, that's a
     * compile-time type error (await is only meaningful on futures).
     * Dyn operands are permitted; the runtime tag check catches
     * non-future values at await time. */
    AstNode* arg = node->data.command.args[0];
    JaclType arg_t = (JaclType)arg->inferred_type;
    if (arg_t == TYPE_FUTURE) {
      uint32_t e_idx = arg->inferred_struct_idx;
      if (e_idx == UINT32_MAX) {
        node->inferred_type = TYPE_DYN;
      } else if (JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
        node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(e_idx);
      } else {
        node->inferred_type = TYPE_STRUCT;
        node->inferred_struct_idx = e_idx;
      }
    } else if (arg_t == TYPE_DYN) {
      node->inferred_type = TYPE_DYN;
    } else {
      char err[256];
      jacl_format_await_non_future(err, sizeof(err), arg_t);
      typer__error(tc, arg->start.line, arg->start.column, err);
      node->inferred_type = TYPE_DYN;
    }
  } else if (hid == HEAD_PTR_NULL && node->data.command.arg_count == 1) {
    /* [ptr-null [Ptr T]]: typed null pointer literal. Pure
     * compile-time op — at runtime a null pointer is u64(0).
     * The annotation supplies pointee identity. */
    AstNode* type_node = node->data.command.args[0];
    uint32_t pointee_sidx = UINT32_MAX;
    if (!typer__ptr_type(tc, type_node, &pointee_sidx)) {
      char err[128];
      jacl_format_ptr_null_bad_arg(err, sizeof(err));
      typer__error(tc, type_node->start.line, type_node->start.column, err);
      node->inferred_type = TYPE_DYN;
    } else {
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = pointee_sidx;
    }
  } else if (hid == HEAD_PTR_CAST && node->data.command.arg_count == 2) {
    /* [ptr-cast [Ptr T] $u64_value]: re-tag a u64 address as a typed
     * pointer. The annotation supplies pointee identity; the value
     * must be u64 (or dyn — the cast is the explicit boundary). */
    AstNode* type_node = node->data.command.args[0];
    AstNode* val_node  = node->data.command.args[1];
    uint32_t pointee_sidx = UINT32_MAX;
    if (!typer__ptr_type(tc, type_node, &pointee_sidx)) {
      char err[128];
      jacl_format_ptr_cast_bad_first_arg(err, sizeof(err));
      typer__error(tc, type_node->start.line, type_node->start.column, err);
      node->inferred_type = TYPE_DYN;
    } else {
      JaclType val_t = (JaclType)val_node->inferred_type;
      if (val_t != TYPE_U64 && val_t != TYPE_DYN) {
        char err[128];
        jacl_format_ptr_cast_value_not_u64(err, sizeof(err), val_t);
        typer__error(tc, val_node->start.line, val_node->start.column, err);
      }
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = pointee_sidx;
    }
  } else if (hid == HEAD_PTR_ADDR && node->data.command.arg_count == 1) {
    /* [ptr-addr $p]: typed pointer → raw u64. Dyn is permitted; any
     * other concrete type is a compile-time error. */
    AstNode* arg = node->data.command.args[0];
    JaclType arg_t = (JaclType)arg->inferred_type;
    if (arg_t != TYPE_PTR && arg_t != TYPE_DYN) {
      char err[128];
      jacl_format_ptr_op_expects_ptr(err, sizeof(err), "ptr-addr", arg_t);
      typer__error(tc, arg->start.line, arg->start.column, err);
    }
    node->inferred_type = TYPE_U64;
  } else if (hid == HEAD_ADDR && node->data.command.arg_count == 1) {
    /* [addr $p->field->...]: result is [Ptr T] where T is the
     * accessed field's type. The typer trusts the typer-set
     * inferred_type/struct_idx on the inner chain expression. */
    AstNode* inner = node->data.command.args[0];

    /* [addr $buf->N] / [addr $p->N]: result is [Ptr ElemType] using
     * the buf or pointer's *declared* element/pointee type (not the
     * widened i32 surfaced by the arrow-read). Detect
     * `[. $varref $intlit]` whose receiver is a TYPE_BUF or TYPE_PTR
     * binding. See BUFFER_DESIGN.md M3 / M3.7. */
    if (inner->type == AST_COMMAND &&
        inner->data.command.head_id == HEAD_DOT &&
        inner->data.command.arg_count == 2 &&
        inner->data.command.args[0]->type == AST_VAR_REF &&
        inner->data.command.args[1]->type == AST_LIT_INT) {
      AstNode* recv = inner->data.command.args[0];
      const TyperBinding* b = typer__scope_resolve(tc,
          recv->data.var_ref.name, recv->data.var_ref.length,
          recv->scope_mark);
      if (b && (b->type == TYPE_BUF || b->type == TYPE_PTR) &&
          b->struct_idx != UINT32_MAX) {
        /* For nested bufs (Phase 5b: struct_idx is a TYPE_SHAPE_BUF
         * idx), walk the shape chain to the leaf element so the
         * resulting [Ptr T_leaf] points at scalar / struct bytes the
         * compiler can interpret. Without this peel, [addr $cube->0]
         * propagates a typer-side shape idx as the pointee, which the
         * compiler reads as a struct idx and either segfaults or
         * mis-typed-errors. */
        uint32_t pointee = b->struct_idx;
        if (b->type == TYPE_BUF) {
          uint32_t walk = pointee;
          while (typer__is_shape_idx(tc, walk) &&
                 tc->shared_reg->shapes[walk].kind == TYPE_SHAPE_BUF) {
            walk = tc->shared_reg->shapes[walk].u.buf.elem_idx;
          }
          pointee = walk;
        }
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = pointee;
        return;
      }
    }

    /* [addr EXPR->N] where EXPR has inferred_type TYPE_PTR (covers
     * chained field access like `[addr $h->magic->0]`). The receiver
     * isn't a bare var-ref here; the pointee idx must come from
     * EXPR.inferred_struct_idx (the *un-widened* pointee), since
     * inner->inferred_type is the widened scalar (i32 for u8/i16/etc.).
     * See BUFFER_DESIGN.md "Receiver-shape generalization". */
    if (inner->type == AST_COMMAND &&
        inner->data.command.head_id == HEAD_DOT &&
        inner->data.command.arg_count == 2 &&
        inner->data.command.args[0]->type != AST_VAR_REF &&
        inner->data.command.args[1]->type == AST_LIT_INT) {
      AstNode* recv = inner->data.command.args[0];
      if ((JaclType)recv->inferred_type == TYPE_PTR &&
          recv->inferred_struct_idx != UINT32_MAX) {
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = recv->inferred_struct_idx;
        return;
      }
    }

    JaclType inner_t = (JaclType)inner->inferred_type;
    uint32_t inner_sidx = inner->inferred_struct_idx;
    if (inner_t == TYPE_STRUCT && inner_sidx != UINT32_MAX) {
      /* addr of an embedded struct field → [Ptr InnerStruct] */
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = inner_sidx;
    } else if (inner_t != TYPE_DYN && inner_t != TYPE_STRUCT) {
      /* Scalar leaf → [Ptr <scalar>] */
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(inner_t);
    } else {
      /* Unknown / dyn — fall back to dyn-pointer (caller-checked
       * at runtime via the chain walker's compile-time error if
       * the chain doesn't resolve). */
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = UINT32_MAX;
    }
  } else if (hid == HEAD_PTR_OFFSET && node->data.command.arg_count == 2) {
    /* [ptr-offset $p $n]: typed pointer arithmetic. Result preserves
     * the operand's pointee type. The integer offset must be a
     * concrete numeric (or dyn). */
    AstNode* p   = node->data.command.args[0];
    AstNode* n   = node->data.command.args[1];
    JaclType p_t = (JaclType)p->inferred_type;
    JaclType n_t = (JaclType)n->inferred_type;
    if (p_t != TYPE_PTR && p_t != TYPE_DYN) {
      char err[160];
      jacl_format_ptr_op_expects_ptr(err, sizeof(err), "ptr-offset", p_t);
      typer__error(tc, p->start.line, p->start.column, err);
      node->inferred_type = TYPE_DYN;
    } else if (n_t != TYPE_DYN && !is_numeric_type(n_t)) {
      char err[160];
      jacl_format_ptr_offset_non_numeric(err, sizeof(err), n_t);
      typer__error(tc, n->start.line, n->start.column, err);
      node->inferred_type = TYPE_DYN;
    } else {
      node->inferred_type       = TYPE_PTR;
      node->inferred_struct_idx = p->inferred_struct_idx;
    }
  } else if (hid == HEAD_PTR_DIFF && node->data.command.arg_count == 2) {
    /* [ptr-diff $a $b]: subtract two pointers of the same pointee.
     * Result is i64 (signed element count). */
    AstNode* a = node->data.command.args[0];
    AstNode* b = node->data.command.args[1];
    JaclType a_t = (JaclType)a->inferred_type;
    JaclType b_t = (JaclType)b->inferred_type;
    if (a_t != TYPE_PTR || b_t != TYPE_PTR) {
      if (a_t != TYPE_DYN && b_t != TYPE_DYN) {
        char err[160];
        jacl_format_ptr_diff_expects_two(err, sizeof(err), a_t, b_t);
        typer__error(tc, a->start.line, a->start.column, err);
      }
    } else if (a->inferred_struct_idx != b->inferred_struct_idx &&
               a->inferred_struct_idx != UINT32_MAX &&
               b->inferred_struct_idx != UINT32_MAX) {
      char err[160];
      jacl_format_ptr_diff_pointee_mismatch(err, sizeof(err));
      typer__error(tc, a->start.line, a->start.column, err);
    }
    node->inferred_type = TYPE_I64;
  } else if (hid == HEAD_PTR_DEREF && node->data.command.arg_count == 1) {
    /* [ptr-deref $p]: load the value at *p. For [Ptr T] with a
     * scalar pointee, the result narrows to T. Struct pointees
     * route through $p->field; this builtin errors on them. */
    AstNode* arg = node->data.command.args[0];
    JaclType arg_t = (JaclType)arg->inferred_type;
    uint32_t arg_sidx = arg->inferred_struct_idx;
    if (arg_t == TYPE_PTR) {
      if (JACL_IS_SCALAR_TYPE_IDX(arg_sidx)) {
        node->inferred_type = JACL_TYPE_IDX_TO_SCALAR(arg_sidx);
      } else if (arg_sidx != UINT32_MAX) {
        char err[160];
        jacl_format_ptr_deref_struct(err, sizeof(err));
        typer__error(tc, arg->start.line, arg->start.column, err);
        node->inferred_type = TYPE_DYN;
      } else {
        /* Pointee unknown — fall through to dyn. */
        node->inferred_type = TYPE_DYN;
      }
    } else if (arg_t == TYPE_DYN) {
      node->inferred_type = TYPE_DYN;
    } else {
      char err[128];
      jacl_format_ptr_op_expects_ptr(err, sizeof(err), "ptr-deref", arg_t);
      typer__error(tc, arg->start.line, arg->start.column, err);
      node->inferred_type = TYPE_DYN;
    }
  } else if (hl == 4 && memcmp(hn, "puts", 4) == 0) {
    /* "puts" is not in the HeadId table — keep the memcmp here. */
    node->inferred_type = TYPE_NIL;
  } else if (hid == HEAD_TO &&
             node->data.command.arg_count >= 1 &&
             node->data.command.args[0]->type == AST_LIT_STRING &&
             is_type_keyword(node->data.command.args[0]->data.lit_string.value,
                             node->data.command.args[0]->data.lit_string.length)) {
    /* [to TYPE expr] — the result type is the keyword. */
    JaclType target_t =
        type_from_keyword(node->data.command.args[0]->data.lit_string.value,
                          node->data.command.args[0]->data.lit_string.length);
    if (node->data.command.arg_count >= 2) {
      AstNode* src = node->data.command.args[1];
      if ((JaclType)src->inferred_type == TYPE_STR &&
          (typer__is_int_width(target_t) || target_t == TYPE_F32 || target_t == TYPE_F64)) {
        char err[160];
        snprintf(err, sizeof(err), "type error: cannot convert str to %s", type_name(target_t));
        typer__error(tc, src->start.line, src->start.column, err);
      }
    }
    node->inferred_type = target_t;
  } else if (hid == HEAD_DOT &&
             node->data.command.arg_count == 3) {
    /* [. struct field new_value] field-set — emits OP_HEAP_RECORD_SET,
     * leaves nil. Mirrors compiler.c's set path. Also enforces the
     * field-type / value-type rule via the shared formatters
     * (compiler.c:9722-9738). */
    AstNode* tgt = node->data.command.args[0];
    AstNode* fld = node->data.command.args[1];
    AstNode* val = node->data.command.args[2];
    JaclType tgt_t    = (JaclType)tgt->inferred_type;
    uint32_t tgt_sidx = tgt->inferred_struct_idx;
    if (tgt_t != TYPE_STRUCT && tgt->type == AST_LIT_STRING &&
        tgt->data.lit_string.length > 0) {
      const TyperBinding* b = typer__scope_resolve(tc,
          tgt->data.lit_string.value,
          tgt->data.lit_string.length,
          tgt->scope_mark);
      if (b && b->type == TYPE_STRUCT) {
        tgt_t = TYPE_STRUCT;
        tgt_sidx = b->struct_idx;
      }
    }
    /* Stage 5b: auto-deref a [Ptr Struct] receiver. The field-set
     * then resolves against the pointee struct identically to a
     * direct struct receiver — the compiler emits OP_PTR_STORE
     * instead of OP_HEAP_RECORD_SET. Scalar pointees ([Ptr i32])
     * have no field surface and fall through to TYPE_DYN. */
    if (tgt_t == TYPE_PTR && tgt_sidx != UINT32_MAX &&
        !JACL_IS_SCALAR_TYPE_IDX(tgt_sidx)) {
      tgt_t = TYPE_STRUCT;
    }
    if (tgt_t == TYPE_STRUCT && tgt_sidx < tc->struct_count &&
        fld->type == AST_LIT_STRING) {
      const TyperStruct* sd = &tc->structs[tgt_sidx];
      const char* fn  = fld->data.lit_string.value;
      uint32_t    fnl = fld->data.lit_string.length;
      for (uint32_t fi = 0; fi < sd->field_count; fi++) {
        if (sd->field_name_lens[fi] != fnl ||
            memcmp(sd->field_names[fi], fn, fnl) != 0) continue;
        if (!sd->field_is_mut[fi]) {
          char err[192];
          snprintf(err, sizeof(err),
                   "cannot mutate immutable field '%.*s' on struct '%.*s'",
                   (int)fnl, fn, (int)sd->name_len, sd->name);
          typer__error(tc, fld->start.line, fld->start.column, err);
        }
        JaclType field_t = (JaclType)sd->field_types[fi];
        JaclType val_t   = typer__retype_literal(tc, val, field_t);
        if (field_t != TYPE_DYN && val_t != TYPE_DYN &&
            val_t != field_t &&
            !(field_t == TYPE_STRUCT && val_t == TYPE_STRUCT)) {
          char err[224];
          jacl_format_field_mismatch(err, sizeof(err),
              sd->name, sd->name_len, fn, fnl, field_t, val_t);
          typer__error(tc, val->start.line, val->start.column, err);
        } else if (field_t != TYPE_DYN && val_t == TYPE_DYN) {
          char err[256];
          jacl_format_field_dyn_assign(err, sizeof(err),
              sd->name, sd->name_len, fn, fnl, field_t);
          typer__error(tc, val->start.line, val->start.column, err);
        }
        break;
      }
    }
    node->inferred_type = TYPE_NIL;
  } else if (hid == HEAD_DOT &&
             node->data.command.arg_count == 2) {
    /* [. struct field] arrow access — result type is the accessed
     * field's declared type. For struct-typed fields, propagate
     * inferred_struct_idx so chained access (`$x.field.subfield`)
     * resolves the subfield's type. */
    AstNode* tgt = node->data.command.args[0];
    AstNode* fld = node->data.command.args[1];

    /* Module-binding value access: `$mod->field` where mod is a
     * `use "path" mod` binding. Narrow to the export's declared
     * type. Procs reached this way (not as a call head) are
     * closure values — narrow to TYPE_CLOSURE. Resolution falls
     * through if a local binding shadows the module name. */
    if (tgt->type == AST_VAR_REF && fld->type == AST_LIT_STRING) {
      const TyperBinding* shadow = typer__scope_resolve(tc,
          tgt->data.var_ref.name, tgt->data.var_ref.length,
          tgt->scope_mark);
      if (!shadow) {
        const TyperImportProc* bound = typer__find_bound_export(tc,
            tgt->data.var_ref.name, tgt->data.var_ref.length,
            fld->data.lit_string.value, fld->data.lit_string.length);
        if (bound) {
          node->inferred_type = (bound->arity >= 0)
                                ? (uint8_t)TYPE_CLOSURE
                                : bound->return_type;
          return;
        }
      }
    }

    /* Nested-buf chain at depth >= 3, or any depth-N chain rooted at
     * a TYPE_PTR-with-buf-shape binding (decomposed chains). Walks
     * the arrow chain inside-out and yields the chain's result type;
     * bails on depth <= 2 TYPE_BUF receivers so the existing
     * per-arrow handlers continue to drive those. */
    if (fld->type == AST_LIT_INT) {
      JaclType chain_t = TYPE_DYN;
      uint32_t chain_sidx = UINT32_MAX;
      if (typer__nested_buf_chain_result(tc, tgt, fld,
                                         &chain_t, &chain_sidx, NULL, NULL)) {
        node->inferred_type       = chain_t;
        node->inferred_struct_idx = chain_sidx;
        return;
      }
    }
    /* A dynamic index into a nested-buf dimension (`$cube->$j`): stamp the dimension's
     * static size on the node (as inferred_buf_len — a plain length, not a shape idx, so
     * it may cross to the compiler) so the codegen can emit a runtime bounds check. The
     * node's inferred type is left to the existing dynamic-dot handling below. */
    if (fld->type != AST_LIT_INT && fld->type != AST_LIT_STRING) {
      JaclType chain_t = TYPE_DYN;
      uint32_t chain_sidx = UINT32_MAX, index_dim = 0;
      if (typer__nested_buf_chain_result(tc, tgt, fld,
                                         &chain_t, &chain_sidx, NULL, &index_dim) &&
          index_dim > 0) {
        node->inferred_buf_len = index_dim;
      }
    }

    /* Buf or Ptr element access: `$x->N` parses as `[. $x N]` where
     * the field is an AST_LIT_INT.
     *   TYPE_BUF: bounds-checked at typer (N must be < buf_len).
     *   TYPE_PTR: no bounds check (pointer can target anything);
     *             pointee must be scalar.
     * Result narrows to the element scalar, widening small ints to
     * i32 (mirrors HEAD_BUF_GET / OP_PTR_LOAD widening). See
     * BUFFER_DESIGN.md M3. */
    if (tgt->type == AST_VAR_REF && fld->type == AST_LIT_INT) {
      const TyperBinding* b = typer__scope_resolve(tc,
          tgt->data.var_ref.name, tgt->data.var_ref.length,
          tgt->scope_mark);
      if (b && (b->type == TYPE_BUF || b->type == TYPE_PTR) &&
          b->struct_idx != UINT32_MAX) {
        int64_t idx_lit = fld->data.lit_int.value;
        if (b->type == TYPE_BUF &&
            (idx_lit < 0 || (uint64_t)idx_lit >= (uint64_t)b->buf_len)) {
          char buf_ty[96];
          /* Nested form [Buf N [Buf M T]] (Phase 5b: registry-encoded).
           * b->struct_idx points at a TYPE_SHAPE_BUF entry; read M
           * and T from the shape. */
          if (typer__is_shape_idx(tc, b->struct_idx) &&
              tc->shared_reg->shapes[b->struct_idx].kind == TYPE_SHAPE_BUF) {
            TypeShape* inner = &tc->shared_reg->shapes[b->struct_idx];
            uint32_t inner_M = inner->u.buf.len;
            uint32_t inner_t_enc = inner->u.buf.elem_idx;
            if (JACL_IS_SCALAR_TYPE_IDX(inner_t_enc)) {
              const char* en = type_name(JACL_TYPE_IDX_TO_SCALAR(inner_t_enc));
              snprintf(buf_ty, sizeof(buf_ty),
                       "[Buf %u [Buf %u %s]]",
                       (unsigned)b->buf_len, (unsigned)inner_M, en);
            } else if (inner_t_enc < tc->struct_count) {
              const TyperStruct* sd = &tc->structs[inner_t_enc];
              snprintf(buf_ty, sizeof(buf_ty),
                       "[Buf %u [Buf %u %.*s]]",
                       (unsigned)b->buf_len, (unsigned)inner_M,
                       (int)sd->name_len, sd->name);
            } else {
              snprintf(buf_ty, sizeof(buf_ty),
                       "[Buf %u [Buf %u ...]]",
                       (unsigned)b->buf_len, (unsigned)inner_M);
            }
          } else if (JACL_IS_SCALAR_TYPE_IDX(b->struct_idx)) {
            const char* en = type_name(
                JACL_TYPE_IDX_TO_SCALAR(b->struct_idx));
            jacl_format_buf_type(buf_ty, sizeof(buf_ty),
                                 b->buf_len, en, (uint32_t)strlen(en));
          } else if (b->struct_idx < tc->struct_count) {
            const TyperStruct* sd = &tc->structs[b->struct_idx];
            jacl_format_buf_type(buf_ty, sizeof(buf_ty),
                                 b->buf_len, sd->name, sd->name_len);
          } else {
            jacl_format_buf_type(buf_ty, sizeof(buf_ty),
                                 b->buf_len, "T", 1);
          }
          char err[192];
          snprintf(err, sizeof(err),
              "type error: buf index %lld out of bounds for %s",
              (long long)idx_lit, buf_ty);
          typer__error(tc, fld->start.line, fld->start.column, err);
          node->inferred_type = TYPE_DYN;
          return;
        }
        if (b->type == TYPE_BUF) {
          uint32_t inner_v = UINT32_MAX, inner_k = UINT32_MAX;
          JaclType elem = typer__buf_elem_decode(tc, b->struct_idx,
                                                 &inner_v, &inner_k);
          /* Nested buf [Buf N [Buf M T]]: $matrix->i yields [Ptr T]
           * (decay-style). Phase 5b moved the inner-M / T encoding
           * into a TYPE_SHAPE_BUF registry entry; decode to spot
           * the nested case via TYPE_BUF kind. For depth-3+, the
           * leaf T isn't directly addressable through a single
           * [Ptr T] decay -- error and point at the workaround. */
          if (elem == TYPE_BUF) {
            uint32_t leaf_inner_v = UINT32_MAX;
            JaclType leaf_kind = typer__buf_elem_decode(tc, inner_v,
                                                        &leaf_inner_v, NULL);
            if (leaf_kind == TYPE_BUF) {
              /* depth-3+ arrow chain: codegen isn't ready, but [addr]
               * intercepts before this path (see HEAD_ADDR handler).
               * Stay quiet here -- the compiler will catch any real
               * misuse (e.g. `$cube->i->j->k`) with a clearer error
               * at codegen time. Leaving as TYPE_DYN propagates to a
               * compile-time error rather than a typer error. */
              node->inferred_type = TYPE_DYN;
              return;
            }
            /* depth-2: yield [Ptr T_leaf] (existing semantic). */
            node->inferred_type       = TYPE_PTR;
            node->inferred_struct_idx = inner_v;
            return;
          }
          switch (elem) {
            case TYPE_I8: case TYPE_U8:
            case TYPE_I16: case TYPE_U16:
              node->inferred_type = TYPE_I32; break;
            case TYPE_TYPED_VEC:
              node->inferred_type = TYPE_TYPED_VEC;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_TYPED_MAP:
              node->inferred_type = TYPE_TYPED_MAP;
              node->inferred_struct_idx = inner_v;
              node->inferred_key_struct_idx = inner_k;
              break;
            case TYPE_PTR:
              node->inferred_type = TYPE_PTR;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_FUTURE:
              node->inferred_type = TYPE_FUTURE;
              node->inferred_struct_idx = inner_v;
              break;
            case TYPE_STRUCT:
              node->inferred_type = TYPE_STRUCT;
              node->inferred_struct_idx = b->struct_idx;
              break;
            default:
              node->inferred_type = elem;
              break;
          }
        } else if (JACL_IS_SCALAR_TYPE_IDX(b->struct_idx)) {
          /* TYPE_PTR branch: scalar pointee. */
          JaclType elem = JACL_TYPE_IDX_TO_SCALAR(b->struct_idx);
          switch (elem) {
            case TYPE_I8: case TYPE_U8:
            case TYPE_I16: case TYPE_U16:
              node->inferred_type = TYPE_I32; break;
            default:
              node->inferred_type = elem; break;
          }
        } else {
          /* TYPE_PTR struct pointee: result is the inline struct value. */
          node->inferred_type       = TYPE_STRUCT;
          node->inferred_struct_idx = b->struct_idx;
        }
        return;
      }
    }

    /* Same shape but receiver is an arbitrary expression with
     * inferred_type TYPE_PTR — covers field-access chains like
     * `$h->magic->0` where `$h->magic` returns [Ptr u8]. Bufs
     * aren't expression-result types in JACL, so only TYPE_PTR
     * needs the generalization. No bounds check (TYPE_PTR
     * branch above is also bounds-check-free). For struct pointee
     * (`$grid->i->j` against `[Buf N [Buf M Point]]`), the result
     * is the inline struct value -- M4.2.2. See
     * BUFFER_DESIGN.md "Receiver-shape generalization". */
    if (fld->type == AST_LIT_INT &&
        (JaclType)tgt->inferred_type == TYPE_PTR &&
        tgt->inferred_struct_idx != UINT32_MAX) {
      if (JACL_IS_SCALAR_TYPE_IDX(tgt->inferred_struct_idx)) {
        JaclType elem = JACL_TYPE_IDX_TO_SCALAR(tgt->inferred_struct_idx);
        switch (elem) {
          case TYPE_I8: case TYPE_U8:
          case TYPE_I16: case TYPE_U16:
            node->inferred_type = TYPE_I32; break;
          default:
            node->inferred_type = elem; break;
        }
        return;
      }
      if (tgt->inferred_struct_idx < tc->struct_count) {
        node->inferred_type       = TYPE_STRUCT;
        node->inferred_struct_idx = tgt->inferred_struct_idx;
        return;
      }
    }

    /* Resolve target struct type. Two shapes:
     *   - tgt was already typed as STRUCT (e.g. $ln var-ref or a
     *     nested dot expression).
     *   - tgt is a bare LIT_STRING name on the LHS of a `set` chain
     *     (e.g. `set ln->start->x 77` parses with bare `ln`). The
     *     compiler's HEAD_SET rewrite later converts it to a
     *     VAR_REF; we look up the binding here so the typer's
     *     annotation matches what the rewrite produces. */
    JaclType    tgt_t = (JaclType)tgt->inferred_type;
    uint32_t    tgt_sidx = tgt->inferred_struct_idx;
    if (tgt_t != TYPE_STRUCT && tgt->type == AST_LIT_STRING &&
        tgt->data.lit_string.length > 0) {
      const TyperBinding* b = typer__scope_resolve(tc,
          tgt->data.lit_string.value,
          tgt->data.lit_string.length,
          tgt->scope_mark);
      if (b && b->type == TYPE_STRUCT) {
        tgt_t = TYPE_STRUCT;
        tgt_sidx = b->struct_idx;
      }
    }
    /* Stage 5b: auto-deref [Ptr Struct] receiver to its pointee for
     * field resolution. The compiler emits OP_PTR_LOAD with the
     * field's offset and type. Scalar pointees fall through. */
    if (tgt_t == TYPE_PTR && tgt_sidx != UINT32_MAX &&
        !JACL_IS_SCALAR_TYPE_IDX(tgt_sidx)) {
      tgt_t = TYPE_STRUCT;
    }
    if (tgt_t == TYPE_STRUCT &&
        tgt_sidx < tc->struct_count &&
        fld->type == AST_LIT_STRING) {
      const TyperStruct* sd = &tc->structs[tgt_sidx];
      const char* fn = fld->data.lit_string.value;
      uint32_t    fnl = fld->data.lit_string.length;
      node->inferred_type = TYPE_DYN;
      bool found_field = false;
      for (uint32_t fi = 0; fi < sd->field_count; fi++) {
        if (sd->field_name_lens[fi] == fnl &&
            memcmp(sd->field_names[fi], fn, fnl) == 0) {
          found_field = true;
          JaclType ft = (JaclType)sd->field_types[fi];
          if (ft == TYPE_BUF) {
            /* Buf field access: $h->field returns [Ptr ElemType]
             * pointing at the field's first byte. See
             * BUFFER_DESIGN.md M4.3. The field's fixed length rides
             * along as inferred_buf_len so `[buf-get $h->field $i]`
             * can bounds-check the index at runtime. */
            node->inferred_type       = TYPE_PTR;
            node->inferred_struct_idx = sd->field_struct_idxs[fi];
            node->inferred_buf_len    = sd->field_buf_lens[fi];
          } else {
            node->inferred_type = (uint8_t)ft;
            if (ft == TYPE_STRUCT) {
              node->inferred_struct_idx = sd->field_struct_idxs[fi];
            }
          }
          break;
        }
      }
      if (!found_field && tgt_sidx == 1) {
        char err[192];
        snprintf(err, sizeof(err), "no field '%.*s' on ctx", (int)fnl, fn);
        typer__error(tc, fld->start.line, fld->start.column, err);
      }
    } else {
      node->inferred_type = TYPE_DYN;
    }
  } else if (hid == HEAD_QDOT && node->data.command.arg_count == 2) {
    AstNode* tgt = node->data.command.args[0];
    if ((JaclType)tgt->inferred_type == TYPE_STRUCT &&
        tgt->inferred_struct_idx < tc->struct_count) {
      const TyperStruct* sd = &tc->structs[tgt->inferred_struct_idx];
      char err[224];
      snprintf(err, sizeof(err),
               "?. cannot be used on struct '%.*s'; use -> for struct field access",
               (int)sd->name_len, sd->name);
      typer__error(tc, node->start.line, node->start.column, err);
    }
    node->inferred_type = TYPE_DYN;
  } else {
    node->inferred_type = TYPE_DYN;
  }
}

/* The prefix/binding forms of `typer__infer_command_inner` — def/mut, set, proc, and the
 * `if`-with-`box?` flow-typing narrowing — split out of it so each emitted function stays under the
 * browser host's per-function optimizer limit (temen#1384). Pure extraction apart from the return
 * convention: 1 = this group typed the node (it would have `return`ed inline), 0 = fall through to
 * the generic dispatch. */
/* The `for` arm of `typer__infer_cmd_prefix`, split off for the same reason the prefix group
 * itself was (temen#1384) — it alone pushed that function over the size band the shipped card
 * proves safe. Byte-for-byte the inline body; 1 = typed the node, 0 = fall through. */
__attribute__((noinline))
static int typer__infer_cmd_for(TyperCtx* tc, AstNode* node, AstNode* head) {
  /* for [coll] { body }  /  for [coll] name { body } — narrow the loop
   * binding to the collection's element type so typed body operations
   * (typed arithmetic, assigning to a typed local, assert-type) see the
   * right type. Currently only typed arr narrows; dyn arr / vec / stream
   * keep a dyn binding (stream/vec for-binding narrowing is deferred —
   * NOT_IMPLEMENTED §4 wide-cell note), preserving existing behavior.
   * The callback/each form (args[1] is a var-ref or command) and any
   * malformed shape fall through to the generic walker. */
  AstNode** as = node->data.command.args;
  uint32_t  ac = node->data.command.arg_count;
  /* `bn` is the VALUE binding (the LAST name); `en` (NULL = none) is the
   * ENUMERATOR binding (the optional FIRST name — the index for vec/arr, the
   * key for maps). See SYNTAX.md §"`for` — unified iteration". */
  const char* bn = "it"; uint32_t bnl = 2;
  const char* en = NULL; uint32_t enl = 0; uint32_t emark = 0;
  AstNode* body = NULL; uint32_t bmark = 0;
  if (ac == 2 && as[1]->type == AST_BLOCK) {
    body = as[1]; bmark = as[1]->scope_mark;
  } else if (ac == 3 && as[1]->type == AST_LIT_STRING &&
             as[2]->type == AST_BLOCK) {
    bn = as[1]->data.lit_string.value;
    bnl = as[1]->data.lit_string.length;
    body = as[2]; bmark = as[1]->scope_mark;
  } else if (ac == 4 && as[1]->type == AST_LIT_STRING &&
             as[2]->type == AST_LIT_STRING && as[3]->type == AST_BLOCK) {
    en = as[1]->data.lit_string.value;
    enl = as[1]->data.lit_string.length; emark = as[1]->scope_mark;
    bn = as[2]->data.lit_string.value;
    bnl = as[2]->data.lit_string.length; bmark = as[2]->scope_mark;
    body = as[3];
  }
  if (body) {
    typer__infer_node(tc, as[0]);
    JaclType bt = TYPE_DYN; uint32_t bsi = UINT32_MAX;
    uint32_t for_bind_key_idx = UINT32_MAX;
    JaclType coll_t = (JaclType)as[0]->inferred_type;
    if ((coll_t == TYPE_TYPED_ARR || coll_t == TYPE_TYPED_VEC ||
         coll_t == TYPE_STREAM ||
         /* Ref-element [Vec T] / [Arr T] (e.g. [Vec str], [Arr str]):
          * plain (dyn) rep with a static element stamp — narrow the
          * binding like any typed collection. Only tagged-fit ref
          * elements can be stamped on TYPE_VEC/TYPE_ARR, so the tagged
          * binding rep is always correct. */
         coll_t == TYPE_VEC || coll_t == TYPE_ARR)) {
      uint32_t eidx = as[0]->inferred_struct_idx;
      /* Nested-element vec ([Vec [Vec i64]] …): the AST stamp is
       * suppressed by the cross-registry rule, so resolve the TYPER-SIDE
       * shape idx directly — from the binding for a var-ref receiver, or
       * re-derived from the ctor head for a literal receiver. */
      if ((coll_t == TYPE_VEC || coll_t == TYPE_ARR) &&
          eidx == UINT32_MAX) {
        /* var-ref receiver → the consolidated helper (binding shape today,
         * the stamp once 2c un-suppresses). */
        eidx = typer__receiver_coll_shape(tc, as[0]);
        if (eidx == UINT32_MAX && as[0]->type == AST_COMMAND &&
                   as[0]->data.command.head &&
                   as[0]->data.command.head->type == AST_COMMAND &&
                   as[0]->data.command.head->data.command.head &&
                   as[0]->data.command.head->data.command.head->type ==
                       AST_LIT_STRING &&
                   as[0]->data.command.head->data.command.head
                       ->data.lit_string.length == 3 &&
                   (memcmp(as[0]->data.command.head->data.command.head
                              ->data.lit_string.value, "Vec", 3) == 0 ||
                    memcmp(as[0]->data.command.head->data.command.head
                              ->data.lit_string.value, "Arr", 3) == 0) &&
                   as[0]->data.command.head->data.command.arg_count == 1 &&
                   as[0]->data.command.head->data.command.args[0]->type ==
                       AST_COMMAND) {
          eidx = typer__nested_elem_shape(
              tc, as[0]->data.command.head->data.command.args[0]);
        }
      }
      if (eidx == UINT32_MAX) {
        /* untyped element — binding stays dyn */
      } else if (typer__is_shape_idx(tc, eidx)) {
        /* Typer-side shape: decode to PORTABLE inner encodings for the
         * loop binding (scalar sentinel / aligned struct idx). Inner
         * ref-kinds ([Vec str]/[Vec dyn] elements) are plain-rep'd. */
        uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
        JaclType ek = typer__buf_elem_decode(tc, eidx, &iv, &ik);
        (void)ik;
        if (ek == TYPE_TYPED_VEC) {
          bool inner_ref = JACL_IS_SCALAR_TYPE_IDX(iv) &&
                           (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                            JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN);
          bool inner_shape = typer__is_shape_idx(tc, iv);
          if (inner_ref) {
            bt = TYPE_VEC;
            bsi = (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR)
                      ? iv : UINT32_MAX;
          } else if (inner_shape) {
            /* Element is itself a nested-element vec: bind as a
             * ref-element TYPE_VEC carrying the inner shape idx — the
             * next loop level resolves it from this binding (the
             * recursion point for depth-N narrowing). */
            bt = TYPE_VEC; bsi = iv;
          } else {
            bt = TYPE_TYPED_VEC; bsi = iv;
          }
        } else if (ek == TYPE_TYPED_MAP) {
          uint32_t bki;
          typer__decode_map_shape(iv, ik, &bt, &bsi, &bki);
          /* scope_add below has no key slot — patch it in after. */
          for_bind_key_idx = bki;
        } else if (ek == TYPE_CLOSURE) {
          /* B3c: [Vec [Proc …]] element — bind the loop var as a typed
           * closure carrying the element signature (stamped after
           * scope_add) so `[f …]` in the body is a typed call. */
          bt = TYPE_CLOSURE; bsi = eidx;
        }
      } else if (JACL_IS_SCALAR_TYPE_IDX(eidx)) {
        /* Narrow to the element scalar — all scalars, including wide
         * i64/u64/f64. Non-SM loops store the wide binding in a typed
         * local; SM loops store it boxed in a state field and the
         * var-ref read unboxes via the node's inferred_type. Applies to
         * [Arr T], [Vec T], and [Stream T] element bindings. */
        bt = JACL_TYPE_IDX_TO_SCALAR(eidx);
      } else if (eidx < tc->struct_count) {
        /* Struct-element narrowing: arr/vec, and now streams too — the
         * multi-slot stream channel (OP_STREAM_NEXT_INLINE) delivers the
         * element as inline value bytes and the for-loop binds it in an
         * N-slot inline local (NOT_IMPLEMENTED.md §4.1b). */
        bt = TYPE_STRUCT; bsi = eidx;
      }
    }
    /* The ENUMERATOR (first name of the two-name form) defaults to the i32
     * index for sequences. For a MAP the VALUE binding is V and the
     * enumerator is the KEY K — narrow both from the map's value/key idxs.
     * (Single-name over a map binds the value; see SYNTAX.md.) */
    JaclType et = TYPE_I32; uint32_t esi = UINT32_MAX;
    if (coll_t == TYPE_MAP || coll_t == TYPE_TYPED_MAP) {
      if (coll_t == TYPE_TYPED_MAP) {
        uint32_t vsi = as[0]->inferred_struct_idx;
        uint32_t ksi = as[0]->inferred_key_struct_idx;
        bool val_is_struct =
            (vsi != UINT32_MAX && !JACL_IS_SCALAR_TYPE_IDX(vsi) && vsi < tc->struct_count);
        bool key_is_struct =
            (ksi != UINT32_MAX && !JACL_IS_SCALAR_TYPE_IDX(ksi) && ksi < tc->struct_count);
        if (val_is_struct || key_is_struct) {
          typer__error(tc, as[0]->start.line, as[0]->start.column,
                       "for over typed map with struct key/value is not yet supported");
        }
      }
      typer__idx_to_for_binding(tc, as[0]->inferred_struct_idx, &bt, &bsi);
      typer__idx_to_for_binding(tc, as[0]->inferred_key_struct_idx, &et, &esi);
    }
    typer__scope_push(tc);
    /* Two-name form: add the enumerator binding first (index/key). */
    if (en) typer__scope_add(tc, en, enl, emark, (uint8_t)et, esi);
    typer__scope_add(tc, bn, bnl, bmark, (uint8_t)bt, bsi);
    /* Map-element bindings carry the key idx too (scope_add has no
     * key slot — patch in place, like the def handler). */
    if (for_bind_key_idx != UINT32_MAX && tc->binding_count > 0) {
      tc->bindings[tc->binding_count - 1].key_struct_idx =
          for_bind_key_idx;
    }
    /* B3c: a closure-element loop binding decodes its proc shape onto the
     * binding so a body call `[f …]` narrows (via the bound_proxy). */
    if (bt == TYPE_CLOSURE && bsi != UINT32_MAX && tc->binding_count > 0) {
      uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
      if (typer__decode_proc_shape(tc, bsi, &pc2, pts2, &rt2)) {
        TyperBinding* b = &tc->bindings[tc->binding_count - 1];
        b->is_typed_closure = true;
        b->proc_param_count = pc2;
        for (uint8_t k = 0; k < pc2 && k < TYPER_MAX_PROC_PARAMS; k++)
          b->proc_param_types[k] = pts2[k];
        b->proc_return_type = rt2;
        b->proc_return_struct_idx = UINT32_MAX;
      }
    }
    typer__infer_node(tc, body);
    typer__scope_pop(tc);
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  /* Callback/each form: [for $coll [\ body]] / [for $coll $cb]. Type the
   * collection and the callback; for an inline lambda over a typed wide
   * stream, monomorphize the callback body (type its param wide) and stamp
   * it so the compiler bakes the wide param rep onto OP_EACH (the pull then
   * hands the element over wide, no box). Mirrors HEAD_FILTER. A var-ref
   * callback or a fallback (mixed-type) body stays dyn → boxed. */
  if (ac == 2 && (as[1]->type == AST_COMMAND ||
                  as[1]->type == AST_VAR_REF)) {
    typer__infer_node(tc, as[0]);
    /* Type-once: an inline callback over a typed stream is typed ONLY
     * via proc_result_enc below (param bound to the element type) —
     * a generic walk first would type the body with the param unbound
     * and record spurious sticky errors. Mirrors the transform/filter
     * pre-walk skip. */
    bool cb_inline_typed_stream =
        (as[1]->type == AST_COMMAND &&
         as[1]->data.command.head_id == HEAD_PROC &&
         (JaclType)as[0]->inferred_type == TYPE_STREAM &&
         as[0]->inferred_struct_idx != UINT32_MAX);
    if (!cb_inline_typed_stream) typer__infer_node(tc, as[1]);
    if (as[1]->type == AST_COMMAND) {
      uint32_t cb_enc = UINT32_MAX;
      if (cb_inline_typed_stream) {
        uint32_t arg_enc = as[0]->inferred_struct_idx;
        bool cb_typed = false;
        (void)typer__proc_result_enc(tc, as[1], &arg_enc, 1, &cb_typed);
        if (cb_typed) cb_enc = arg_enc;
        /* The skipped pre-walk would have stamped this (handle_proc). */
        as[1]->inferred_type = TYPE_CLOSURE;
      }
      as[1]->inferred_struct_idx = cb_enc;
    }
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  /* else: malformed — fall through to generic. */
  return 0;
}

/* `noinline`: see above. */
__attribute__((noinline))
/* Split out of `typer__infer_cmd_prefix` so every emitted function stays inside the size band
 * the shipped card already proves safe under the browser host's optimizer (temen#1384).
 * Byte-for-byte the inline body; 1 = typed the node, 0 = fall through. */
__attribute__((noinline))
static int typer__infer_cmd_if_narrow(TyperCtx* tc, AstNode* node) {
  /* if [cond] {then} {else?} — detect [box? Type $var] for flow
   * typing. Mirrors compiler.c:7651-7708. */
  AstNode** as = node->data.command.args;
  AstNode* cond = as[0];
  bool pushed = false;
  if (cond->type == AST_COMMAND &&
      cond->data.command.head_id == HEAD_BOX_Q &&
      cond->data.command.arg_count == 2 &&
      cond->data.command.args[1]->type == AST_VAR_REF &&
      tc->narrowing_count < TYPER_MAX_NARROWINGS) {
    AstNode* type_arg = cond->data.command.args[0];
    AstNode* var_node = cond->data.command.args[1];
    JaclType bt = TYPE_DYN;
    uint32_t bsidx = UINT32_MAX;
    if (type_arg->type == AST_LIT_STRING) {
      if (is_type_keyword(type_arg->data.lit_string.value,
                          type_arg->data.lit_string.length)) {
        bt = type_from_keyword(type_arg->data.lit_string.value,
                               type_arg->data.lit_string.length);
      } else {
        uint32_t si = typer__struct_index(tc, type_arg->data.lit_string.value,
                                          type_arg->data.lit_string.length);
        if (si != UINT32_MAX) {
          bt = TYPE_STRUCT;
          bsidx = si;
        }
      }
    } else if (type_arg->type == AST_COMMAND) {
      /* [box? [Vec T] $x] / [box? [Map K V] $x] — narrow to typed
       * collection. Look up element struct_idx so post-narrow
       * vec-get/map-get can narrow further to the elem type. */
      int tcoll = typer__typed_collection_kind(type_arg);
      if (tcoll == 1) bt = TYPE_TYPED_VEC;
      else if (tcoll == 2 || tcoll == 3) bt = TYPE_TYPED_MAP;
      if (tcoll == 1 || tcoll == 2 || tcoll == 3) {
        AstNode* elem_node = (tcoll == 3)
            ? type_arg->data.command.args[1]
            : type_arg->data.command.args[0];
        if (elem_node && elem_node->type == AST_LIT_STRING &&
            !is_type_keyword(elem_node->data.lit_string.value,
                             elem_node->data.lit_string.length)) {
          uint32_t si = typer__struct_index(tc, elem_node->data.lit_string.value,
                                            elem_node->data.lit_string.length);
          if (si != UINT32_MAX) bsidx = si;
        }
      }
    }
    if (bt != TYPE_DYN) {
      tc->narrowings[tc->narrowing_count].name       = var_node->data.var_ref.name;
      tc->narrowings[tc->narrowing_count].name_len   = var_node->data.var_ref.length;
      tc->narrowings[tc->narrowing_count].scope_mark = var_node->scope_mark;
      tc->narrowings[tc->narrowing_count].box_type   = (uint8_t)bt;
      tc->narrowings[tc->narrowing_count].box_struct_idx = bsidx;
      tc->narrowing_count++;
      pushed = true;
    }
  }
  typer__infer_node(tc, cond);
  typer__infer_node(tc, as[1]);
  if (pushed) tc->narrowing_count--;
  if (node->data.command.arg_count == 3) {
    typer__infer_node(tc, as[2]);
  }
  /* Block-result unification: if both branches agree, propagate. */
  JaclType then_t = (JaclType)as[1]->inferred_type;
  JaclType else_t = (node->data.command.arg_count == 3)
                      ? (JaclType)as[2]->inferred_type : TYPE_NIL;
  if (then_t == else_t) {
    node->inferred_type = then_t;
    node->inferred_struct_idx = as[1]->inferred_struct_idx;
  } else {
    node->inferred_type = TYPE_DYN;
  }
  return 1;
  return 0;
}

/* Split out of `typer__infer_cmd_prefix` so every emitted function stays inside the size band
 * the shipped card already proves safe under the browser host's optimizer (temen#1384).
 * Byte-for-byte the inline body; 1 = typed the node, 0 = fall through. */
__attribute__((noinline))
static int typer__infer_cmd_assert_type(TyperCtx* tc, AstNode* node) {
  /* [assert-type EXPR TYPE] — compile-time static type assertion.
   * EXPR is typer-walked so its inferred_type lands on the node;
   * the result is compared to TYPE (a bare type-keyword or a
   * registered struct name). No runtime evaluation: the compiler
   * emits a single OP_NIL and discards EXPR. Whole form has
   * static type nil. */
  AstNode** as = node->data.command.args;
  uint32_t  ac = node->data.command.arg_count;
  if (ac != 2) {
    typer__error(tc, node->start.line, node->start.column,
                 "assert-type expects 2 arguments");
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  AstNode* expr_node = as[0];
  AstNode* type_node = as[1];
  JaclType saved_et = tc->expected_type;
  tc->expected_type = TYPE_DYN;
  typer__infer_node(tc, expr_node);
  tc->expected_type = saved_et;
  if (type_node->type != AST_LIT_STRING) {
    typer__error(tc, type_node->start.line, type_node->start.column,
                 "assert-type: second argument must be a type name");
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  const char* tname = type_node->data.lit_string.value;
  uint32_t    tlen  = type_node->data.lit_string.length;
  JaclType actual_t = (JaclType)expr_node->inferred_type;
  JaclType expected_t = TYPE_DYN;
  bool expected_known = false;
  uint32_t expected_struct_idx = UINT32_MAX;
  if (is_type_keyword(tname, tlen)) {
    expected_t = type_from_keyword(tname, tlen);
    expected_known = true;
  } else {
    uint32_t si = typer__struct_index(tc, tname, tlen);
    if (si != UINT32_MAX) {
      expected_t = TYPE_STRUCT;
      expected_struct_idx = si;
      expected_known = true;
    }
  }
  if (!expected_known) {
    char err[160];
    snprintf(err, sizeof(err),
             "assert-type: unknown type '%.*s'", (int)tlen, tname);
    typer__error(tc, type_node->start.line, type_node->start.column, err);
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  bool match = (actual_t == expected_t);
  if (match && expected_t == TYPE_STRUCT &&
      expected_struct_idx != UINT32_MAX) {
    match = (expr_node->inferred_struct_idx == expected_struct_idx);
  }
  if (!match) {
    char err[224];
    const char* actual_name =
        (actual_t == TYPE_STRUCT &&
         expr_node->inferred_struct_idx < tc->struct_count)
        ? tc->structs[expr_node->inferred_struct_idx].name
        : type_name(actual_t);
    snprintf(err, sizeof(err),
             "assert-type failed: expected %.*s, got %s",
             (int)tlen, tname, actual_name);
    typer__error(tc, node->start.line, node->start.column, err);
  }
  node->inferred_type = TYPE_NIL;
  return 1;
  return 0;
}

static int typer__infer_cmd_prefix(TyperCtx* tc, AstNode* node, AstNode* head) {
  HeadId hid = (HeadId)node->data.command.head_id;
  if (hid == HEAD_DEF || hid == HEAD_MUT) {
    if (typer__handle_def_or_mut(tc, node)) return 1;
    /* Even if the def/mut shape didn't match a typed handler (e.g.,
     * destructure with non-LIT_STRING name), all def/mut commands
     * return NIL at runtime. Type as NIL here so the typer agrees
     * with the compiler's HEAD_DEF/HEAD_MUT pin. */
    node->inferred_type = TYPE_NIL;
    return 1;
  } else if (hid == HEAD_SET) {
    if (typer__handle_set(tc, node)) return 1;
    node->inferred_type = TYPE_NIL;
    return 1;
  } else if (hid == HEAD_PROC) {
    if (typer__handle_proc(tc, node)) return 1;
    /* proc def emits a closure value regardless of which shape was
     * recognized. Pin closure for shapes handle_proc bailed on. */
    node->inferred_type = TYPE_CLOSURE;
    return 1;
  } else if (hid == HEAD_IF &&
             (node->data.command.arg_count == 2 || node->data.command.arg_count == 3)) {
    if (typer__infer_cmd_if_narrow(tc, node)) return 1;
  } else if (hid == HEAD_TRY &&
             node->data.command.arg_count == 3 &&
             node->data.command.args[0]->type == AST_BLOCK &&
             node->data.command.args[1]->type == AST_LIT_STRING &&
             node->data.command.args[2]->type == AST_BLOCK) {
    /* try body err handler — result is body's tail value (no error)
     * or handler's tail value (error). Unify the two; if they agree,
     * propagate the type. The error binding (args[1]) is the local
     * the handler scope binds the trapped error to — typed as DYN
     * since we don't track error tag types. Push a scope with the
     * binding before walking the handler so var-refs to the err
     * name resolve correctly. */
    AstNode** as = node->data.command.args;
    typer__infer_node(tc, as[0]);
    typer__scope_push(tc);
    typer__scope_add(tc, as[1]->data.lit_string.value,
                     as[1]->data.lit_string.length,
                     as[1]->scope_mark,
                     (uint8_t)TYPE_DYN, UINT32_MAX);
    typer__infer_node(tc, as[2]);
    typer__scope_pop(tc);
    JaclType body_t    = (JaclType)as[0]->inferred_type;
    JaclType handler_t = (JaclType)as[2]->inferred_type;
    if (body_t == handler_t) {
      node->inferred_type = body_t;
      node->inferred_struct_idx = as[0]->inferred_struct_idx;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return 1;
  } else if (hid == HEAD_WITH_CTX &&
             node->data.command.arg_count == 2 &&
             node->data.command.args[0]->type == AST_BLOCK &&
             node->data.command.args[1]->type == AST_BLOCK) {
    /* with-ctx overrides body — result is the body's tail value
     * (overrides block produces nil). Validate override field names and
     * value types against the registered ctx struct (slot 1). */
    AstNode** as = node->data.command.args;
    AstNode* ov = as[0];
    const TyperStruct* csd = (tc->struct_count > 1) ? &tc->structs[1] : NULL;
    for (uint32_t oi = 0; oi < ov->data.block.count; oi++) {
      AstNode* cmd = ov->data.block.commands[oi];
      if (cmd->type == AST_COMMAND && cmd->data.command.head &&
          cmd->data.command.head->type == AST_LIT_STRING &&
          cmd->data.command.arg_count == 1) {
        const char* fn  = cmd->data.command.head->data.lit_string.value;
        uint32_t    fnl = cmd->data.command.head->data.lit_string.length;
        AstNode*    val = cmd->data.command.args[0];
        bool found_f = false;
        JaclType field_t = TYPE_DYN;
        if (csd) {
          for (uint32_t fi = 0; fi < csd->field_count; fi++) {
            if (csd->field_name_lens[fi] == fnl &&
                memcmp(csd->field_names[fi], fn, fnl) == 0) {
              found_f = true;
              field_t = (JaclType)csd->field_types[fi];
              break;
            }
          }
        }
        if (!found_f) {
          char err[192];
          snprintf(err, sizeof(err), "no field '%.*s' on ctx", (int)fnl, fn);
          typer__error(tc, cmd->data.command.head->start.line,
                       cmd->data.command.head->start.column, err);
          typer__infer_node(tc, val);
        } else {
          JaclType saved_et = tc->expected_type;
          if (field_t != TYPE_DYN) tc->expected_type = field_t;
          typer__infer_node(tc, val);
          tc->expected_type = saved_et;
          JaclType val_t = typer__retype_literal(tc, val, field_t);
          if (field_t != TYPE_DYN && val_t != TYPE_DYN && val_t != field_t &&
              !(field_t == TYPE_STRUCT && val_t == TYPE_STRUCT)) {
            char err[224];
            jacl_format_field_mismatch(err, sizeof(err),
                "ctx", 3, fn, fnl, field_t, val_t);
            typer__error(tc, val->start.line, val->start.column, err);
          } else if (field_t != TYPE_DYN && val_t == TYPE_DYN) {
            char err[256];
            jacl_format_field_dyn_assign(err, sizeof(err),
                "ctx", 3, fn, fnl, field_t);
            typer__error(tc, val->start.line, val->start.column, err);
          }
        }
      } else {
        typer__infer_node(tc, cmd);
      }
    }
    ov->inferred_type = TYPE_NIL;
    typer__infer_node(tc, as[1]);
    node->inferred_type = as[1]->inferred_type;
    node->inferred_struct_idx = as[1]->inferred_struct_idx;
    return 1;
  } else if (hid == HEAD_UNBOX &&
             node->data.command.arg_count == 1 &&
             node->data.command.args[0]->type == AST_VAR_REF) {
    /* [unbox $var] inside a box?-guarded branch — look up the
     * narrowing and adopt its type. */
    AstNode* var_node = node->data.command.args[0];
    typer__infer_node(tc, var_node);
    for (uint32_t ni = 0; ni < tc->narrowing_count; ni++) {
      if (tc->narrowings[ni].name_len == var_node->data.var_ref.length &&
          memcmp(tc->narrowings[ni].name, var_node->data.var_ref.name,
                 var_node->data.var_ref.length) == 0) {
        node->inferred_type = tc->narrowings[ni].box_type;
        node->inferred_struct_idx = tc->narrowings[ni].box_struct_idx;
        return 1;
      }
    }
    node->inferred_type = TYPE_DYN;
    return 1;
  } else if (hid == HEAD_ASSERT_TYPE) {
    if (typer__infer_cmd_assert_type(tc, node)) return 1;
  } else if (hid == HEAD_FOR &&
             (node->data.command.arg_count == 2 ||
              node->data.command.arg_count == 3 ||
              node->data.command.arg_count == 4)) {
    if (typer__infer_cmd_for(tc, node, head)) return 1;
  } else if (hid == HEAD_RETURN) {
    if (node->data.command.arg_count > 0) {
      if (tc->in_generator) {
        typer__error(tc, node->start.line, node->start.column,
                     "cannot return a value from a generator");
      }
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        typer__infer_node(tc, node->data.command.args[i]);
      }
    }
    node->inferred_type = TYPE_NIL;
    return 1;
  }
  return 0;
}

/* The command-headed arm of `typer__infer_command_inner` (typed-collection constructors
 * `[[Vec T] …]` / `[[Map K V] …]` and the command-as-head call shapes), split out for the same
 * reason as `typer__infer_cmd_prefix`. Pure extraction — byte-for-byte the inline body. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_cmdhead(TyperCtx* tc, AstNode* node, AstNode* head) {
  /* Typed-collection constructor: [[Vec T] e1 ...] / [[Map K V] ...].
   * Mirrors compiler__compile_command's typed-vec/typed-map branch.
   * Element struct_idx is propagated via inferred_struct_idx so
   * vec-get/map-get can narrow the result type. Scalar element types
   * (i32/i64/etc.) use the shared JACL_SCALAR_TYPE_IDX sentinel
   * encoding so the compiler can read the same idx. */
  if (typer__map_v_form(head)) {
    typer__error(tc, node->start.line, node->start.column,
                 TYPER_MAP_V_REMOVED_MSG);
    node->inferred_type = TYPE_MAP;
    return;
  }
  /* Nested compound VALUE map ctor ([[Map str [Vec i64]] ...]): the
   * value is a collection — a tagged heap value, i.e. a REF kind — so
   * the map uses the PLAIN traced rep. The key type stamps as usual;
   * the value SHAPE is interned TYPER-SIDE and lives in bindings only
   * (def re-derives it; the AST value stamp stays UINT32_MAX per the
   * cross-registry rule). Mirrors the [Vec [Vec T]] ctor. */
  if (head->data.command.head &&
      head->data.command.head->type == AST_LIT_STRING &&
      head->data.command.head->data.lit_string.length == 3 &&
      memcmp(head->data.command.head->data.lit_string.value, "Map", 3)
          == 0 &&
      head->data.command.arg_count == 2 &&
      head->data.command.args[0]->type == AST_LIT_STRING &&
      head->data.command.args[1]->type == AST_COMMAND) {
    uint32_t vsh = typer__nested_elem_shape(tc, head->data.command.args[1]);
    if (vsh != UINT32_MAX) {
      node->inferred_type = TYPE_MAP;
      node->inferred_struct_idx = UINT32_MAX;  /* shape: binding-only */
      AstNode* kn = head->data.command.args[0];
      JaclType ref_kt = TYPE_DYN;
      if (is_type_keyword(kn->data.lit_string.value,
                          kn->data.lit_string.length)) {
        ref_kt = type_from_keyword(kn->data.lit_string.value,
                                   kn->data.lit_string.length);
        if (ref_kt != TYPE_DYN)
          node->inferred_key_struct_idx = JACL_SCALAR_TYPE_IDX(ref_kt);
      }
      /* Decode the value shape to the PORTABLE expected kind. */
      uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
      JaclType ekind = typer__buf_elem_decode(tc, vsh, &iv, &ik);
      JaclType want = TYPE_DYN;
      uint32_t want_idx = UINT32_MAX;
      if (ekind == TYPE_TYPED_VEC) {
        bool inner_ref = JACL_IS_SCALAR_TYPE_IDX(iv) &&
                         (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                          JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN);
        bool inner_shape = typer__is_shape_idx(tc, iv);
        if (inner_ref) {
          want = TYPE_VEC;
          if (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR) want_idx = iv;
        } else if (inner_shape) {
          want = TYPE_VEC;  /* inner shape: no idx compare */
        } else {
          want = TYPE_TYPED_VEC;
          want_idx = iv;
        }
      } else if (ekind == TYPE_TYPED_MAP) {
        uint32_t mki;
        typer__decode_map_shape(iv, ik, &want, &want_idx, &mki);
        (void)mki;
      }
      for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
        bool is_key = (ei % 2 == 0);
        AstNode* av = node->data.command.args[ei];
        JaclType at = (JaclType)av->inferred_type;
        if (at == TYPE_DYN) continue;
        bool ok = true;
        if (is_key) {
          if (ref_kt != TYPE_DYN) ok = (at == ref_kt);
        } else {
          ok = (at == want);
          if (ok && want_idx != UINT32_MAX &&
              av->inferred_struct_idx != UINT32_MAX &&
              av->inferred_struct_idx != want_idx)
            ok = false;
        }
        if (!ok) {
          char err[192];
          snprintf(err, sizeof(err),
                   "type error: [Map ...] %s %u does not match the "
                   "declared nested %s type",
                   is_key ? "key" : "value", ei / 2,
                   is_key ? "key" : "value");
          typer__error(tc, av->start.line, av->start.column, err);
          break;
        }
      }
      return;
    }
  }
  int tc_kind = typer__typed_collection_kind(head);
  /* [[Arr T] ...] constructor: element semantics are identical to vec
   * (single element type, one element per arg), so reuse the kind==1
   * machinery below but stamp TYPE_TYPED_ARR. See ARR_DESIGN.md M4c. */
  uint32_t arr_ctor_ei;
  bool is_arr_ctor = (tc_kind == 0) && typer__arr_type(tc, head, &arr_ctor_ei);
  if (is_arr_ctor) tc_kind = 1;
  /* Nested compound element ctor ([[Vec [Vec i64]] ...], [[Arr [Proc …]] …]):
   * typer__typed_collection_kind / typer__arr_type require a LIT_STRING
   * element and return 0/false — recognize the compound-element form
   * directly so the ref-element branch below handles it. An Arr compound
   * element also flips is_arr_ctor so the branch stamps TYPE_ARR. */
  if (tc_kind == 0 && !is_arr_ctor && head->data.command.head &&
      head->data.command.head->type == AST_LIT_STRING &&
      head->data.command.head->data.lit_string.length == 3 &&
      (memcmp(head->data.command.head->data.lit_string.value, "Vec", 3)
          == 0 ||
       memcmp(head->data.command.head->data.lit_string.value, "Arr", 3)
          == 0) &&
      head->data.command.arg_count == 1 &&
      head->data.command.args[0]->type == AST_COMMAND) {
    tc_kind = 1;
    if (memcmp(head->data.command.head->data.lit_string.value, "Arr", 3)
            == 0)
      is_arr_ctor = true;
  }
  if (tc_kind == 1 || tc_kind == 2 || tc_kind == 3) {
    /* Ref-element [Vec T] (T = str or dyn): `vec` is shorthand for
     * [Vec dyn] — the whole family is legal. Ref elements share the
     * plain traced vec REP (no strided rep win exists for tagged heap
     * values); the element type lives statically as TYPE_VEC + elem
     * stamp, exactly the scheme typed streams use. [Vec dyn] IS the
     * plain vec (no stamp). Through a dyn slot the element type widens
     * to dyn — same as scalars. */
    if (tc_kind == 1) {
      AstNode* en = head->data.command.args[0];
      /* Nested compound element ([Vec [Vec i64]], [Vec [Map K V]],
       * [Vec [Proc …]] — and the [Arr …] variants): also a REF element
       * (collections / closures are tagged heap values) → plain traced
       * vec/arr rep. The element shape is interned TYPER-SIDE for
       * binding-level narrowing (def re-derives it; see the def handler);
       * the AST stamp stays UINT32_MAX per the cross-registry rule. */
      if (en && en->type == AST_COMMAND) {
        uint32_t esh = typer__nested_elem_shape(tc, en);
        if (esh != UINT32_MAX) {
          node->inferred_type = is_arr_ctor ? TYPE_ARR : TYPE_VEC;
          node->inferred_struct_idx = UINT32_MAX;
          uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
          JaclType ekind = typer__buf_elem_decode(tc, esh, &iv, &ik);
          /* Inner ref-kinds ([Vec str]/[Vec dyn] elements) are themselves
           * plain-rep'd vecs. */
          bool inner_ref = (ekind == TYPE_TYPED_VEC &&
                            JACL_IS_SCALAR_TYPE_IDX(iv) &&
                            (JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_STR ||
                             JACL_TYPE_IDX_TO_SCALAR(iv) == TYPE_DYN));
          /* A nested element whose OWN element is a shape ([Vec [Vec T]]
           * elements of a depth-3 ctor) is itself plain-rep'd, and its AST
           * stamp is suppressed — expect TYPE_VEC with no idx compare. */
          bool inner_shape = (ekind == TYPE_TYPED_VEC &&
                              typer__is_shape_idx(tc, iv));
          if (inner_shape) { inner_ref = true; iv = UINT32_MAX; }
          JaclType want;
          if (inner_ref) {
            want = TYPE_VEC;
          } else if (ekind == TYPE_TYPED_MAP) {
            /* Rep rule for inner maps: ref-kind VALUES → plain TYPE_MAP
             * (compare against the decoded value stamp); value kinds →
             * typed rep. */
            uint32_t mki;
            typer__decode_map_shape(iv, ik, &want, &iv, &mki);
            (void)mki;
          } else if (ekind == TYPE_CLOSURE) {
            /* B3c: [Vec/Arr [Proc …]] — closure element (ref-kind, plain rep).
             * An inline closure-literal element is monomorphized to the
             * element signature here (mirrors the def/arg/return walk); a
             * named closure stays TYPE_CLOSURE (compiler enforces conformance).
             * No idx compare — proc shapes are typer-side only. */
            want = TYPE_CLOSURE;
            inner_ref = true;  /* suppress the idx compare below */
            uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
            uint32_t psi2[TYPER_MAX_PROC_PARAMS], rsi2;
            bool dec = typer__decode_proc_shape_ex(tc, esh, &pc2, pts2, &rt2,
                                                   psi2, &rsi2);
            for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
              AstNode* av = node->data.command.args[ei];
              if (dec && av->type == AST_COMMAND &&
                  av->data.command.head_id == HEAD_PROC) {
                typer__monomorphize_proc_literal(tc, av, pts2, psi2, pc2, rt2, rsi2);
              } else if ((JaclType)av->inferred_type == TYPE_CLOSURE &&
                         av->inferred_struct_idx != UINT32_MAX &&
                         !typer__proc_shapes_conform(tc, esh, av->inferred_struct_idx)) {
                char err[224];
                snprintf(err, sizeof(err),
                         "type error: %s element %u is not a closure conforming to the [Proc …] signature",
                         is_arr_ctor ? "[Arr …]" : "[Vec …]", (unsigned)ei);
                typer__error(tc, av->start.line, av->start.column, err);
              }
            }
          } else {
            want = TYPE_TYPED_VEC;
          }
          for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
            AstNode* av = node->data.command.args[ei];
            JaclType at = (JaclType)av->inferred_type;
            bool ok = (at == TYPE_DYN) || (at == want);
            if (ok && !inner_ref && at == want &&
                av->inferred_struct_idx != UINT32_MAX && iv != UINT32_MAX &&
                av->inferred_struct_idx != iv)
              ok = false;
            if (!ok) {
              char err[192];
              snprintf(err, sizeof(err),
                       "type error: %s element %u does not match "
                       "the declared nested element type",
                       is_arr_ctor ? "[Arr ...]" : "[Vec ...]", ei);
              typer__error(tc, node->start.line, node->start.column, err);
            }
          }
          return;
        }
      }
      if (!is_arr_ctor && en && en->type == AST_LIT_STRING &&
          is_type_keyword(en->data.lit_string.value,
                          en->data.lit_string.length)) {
        JaclType ref_et = type_from_keyword(en->data.lit_string.value,
                                            en->data.lit_string.length);
        if (ref_et == TYPE_DYN || ref_et == TYPE_STR) {
          node->inferred_type = TYPE_VEC;
          node->inferred_struct_idx = (ref_et == TYPE_STR)
              ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
          if (ref_et == TYPE_STR) {
            for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
              JaclType at = typer__concrete_arg_type(
                  node->data.command.args[ei], TYPE_STR);
              if (at != TYPE_STR && at != TYPE_DYN) {
                char err[160];
                jacl_format_typed_vec_elem(err, sizeof(err),
                    en->data.lit_string.value, en->data.lit_string.length,
                    ei, true, at);
                typer__error(tc, node->start.line, node->start.column, err);
              }
            }
          }
          return;
        }
      }
    }
    /* Ref-element [Arr T] (T = str or dyn): `arr` is shorthand for
     * [Arr dyn]. Ref elements use the DYN arr rep (tagged traced slots,
     * elem_size 8) — no flat-bytes rep win exists for tagged heap
     * values; the element type lives statically as TYPE_ARR + stamp.
     * [Arr dyn] IS the plain arr (no stamp). Mirrors [Vec str]. */
    if (tc_kind == 1 && is_arr_ctor) {
      AstNode* en = head->data.command.args[0];
      if (en && en->type == AST_LIT_STRING &&
          is_type_keyword(en->data.lit_string.value,
                          en->data.lit_string.length)) {
        JaclType ref_et = type_from_keyword(en->data.lit_string.value,
                                            en->data.lit_string.length);
        if (ref_et == TYPE_DYN || ref_et == TYPE_STR) {
          node->inferred_type = TYPE_ARR;
          node->inferred_struct_idx = (ref_et == TYPE_STR)
              ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
          if (ref_et == TYPE_STR) {
            for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
              JaclType at = typer__concrete_arg_type(
                  node->data.command.args[ei], TYPE_STR);
              if (at != TYPE_STR && at != TYPE_DYN) {
                char err[160];
                jacl_format_typed_arr_elem(err, sizeof(err),
                    en->data.lit_string.value, en->data.lit_string.length,
                    ei, true, at);
                typer__error(tc, node->start.line, node->start.column, err);
              }
            }
          }
          return;
        }
      }
    }
    /* Ref-kind VALUE [Map K V] forms ([Map K str] / [Map K dyn]):
     * plain traced map rep; the key/value types live statically as
     * TYPE_MAP + stamps (value on inferred_struct_idx, key on
     * inferred_key_struct_idx) — the [Vec str] scheme. [Map dyn dyn] IS
     * the plain map (no stamps). Mirrors the compiler's plain-rep route. */
    if (tc_kind == 3) {
      AstNode* vn = head->data.command.args[1];
      AstNode* kn = head->data.command.args[0];
      if (vn && vn->type == AST_LIT_STRING &&
          is_type_keyword(vn->data.lit_string.value,
                          vn->data.lit_string.length)) {
        JaclType ref_vt = type_from_keyword(vn->data.lit_string.value,
                                            vn->data.lit_string.length);
        if (ref_vt == TYPE_STR || ref_vt == TYPE_DYN) {
          node->inferred_type = TYPE_MAP;
          node->inferred_struct_idx = (ref_vt == TYPE_STR)
              ? JACL_SCALAR_TYPE_IDX(TYPE_STR) : UINT32_MAX;
          JaclType ref_kt = TYPE_DYN;
          if (kn && kn->type == AST_LIT_STRING &&
              is_type_keyword(kn->data.lit_string.value,
                              kn->data.lit_string.length)) {
            ref_kt = type_from_keyword(kn->data.lit_string.value,
                                       kn->data.lit_string.length);
            if (ref_kt != TYPE_DYN)
              node->inferred_key_struct_idx = JACL_SCALAR_TYPE_IDX(ref_kt);
          }
          /* Per-pair checks (dyn flow-in left to the compiler's mirror). */
          for (uint32_t ei = 0; ei < node->data.command.arg_count; ei++) {
            bool is_key = (ei % 2 == 0);
            JaclType want_slot = is_key ? ref_kt : ref_vt;
            JaclType at = typer__concrete_arg_type(
                node->data.command.args[ei], want_slot);
            if (at == TYPE_DYN) continue;
            bool ok = true;
            if (is_key) {
              if (ref_kt != TYPE_DYN) ok = (at == ref_kt);
            } else {
              if (ref_vt == TYPE_STR) ok = (at == TYPE_STR);
            }
            if (!ok) {
              char err[224];
              jacl_format_typed_map_kv(err, sizeof(err),
                  kn->data.lit_string.value, kn->data.lit_string.length,
                  vn->data.lit_string.value, vn->data.lit_string.length,
                  ei / 2, !is_key);
              typer__error(tc, node->data.command.args[ei]->start.line,
                           node->data.command.args[ei]->start.column, err);
              break;
            }
          }
          return;
        }
      }
    }
    node->inferred_type = is_arr_ctor ? TYPE_TYPED_ARR
                        : (tc_kind == 1) ? TYPE_TYPED_VEC : TYPE_TYPED_MAP;
    AstNode* elem_node = (tc_kind == 3)
        ? head->data.command.args[1]
        : head->data.command.args[0];
    if (elem_node && elem_node->type == AST_LIT_STRING) {
      const char* nm = elem_node->data.lit_string.value;
      uint32_t    nl = elem_node->data.lit_string.length;
      if (is_type_keyword(nm, nl)) {
        node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(type_from_keyword(nm, nl));
      } else {
        uint32_t si = typer__struct_index(tc, nm, nl);
        if (si != UINT32_MAX) node->inferred_struct_idx = si;
      }
    }
    /* For [Map K V] (kind=3), also propagate the key type idx. */
    AstNode* key_node = NULL;
    if (tc_kind == 3) {
      key_node = head->data.command.args[0];
      if (key_node && key_node->type == AST_LIT_STRING) {
        const char* nm = key_node->data.lit_string.value;
        uint32_t    nl = key_node->data.lit_string.length;
        if (is_type_keyword(nm, nl)) {
          /* Explicit dyn keys ([Map dyn V]) are the [Map V] dyn-key form:
           * no key stamp (UINT32_MAX ≡ the VM's 0xFFFF convention). */
          JaclType kkw = type_from_keyword(nm, nl);
          if (kkw != TYPE_DYN)
            node->inferred_key_struct_idx = JACL_SCALAR_TYPE_IDX(kkw);
        } else {
          uint32_t si = typer__struct_index(tc, nm, nl);
          if (si != UINT32_MAX) node->inferred_key_struct_idx = si;
        }
      }
    }
    /* Element-type checks: each arg's typer-inferred type must match
     * the declared element (and key, for kind=3) type. Mirrors the
     * compiler's per-element check in compiler__compile_command's
     * typed-vec/typed-map branches; uses the same shared formatters
     * so wording stays in sync. We skip when the declared scalar is
     * not a supported typed-collection scalar (compiler reports the
     * "only value-type scalars supported" error first), and skip
     * struct checks for unknown struct names (compiler backstops
     * unknown-type errors). */
    if (elem_node && elem_node->type == AST_LIT_STRING) {
      const char* elem_nm = elem_node->data.lit_string.value;
      uint32_t    elem_nl = elem_node->data.lit_string.length;
      bool elem_is_scalar = is_type_keyword(elem_nm, elem_nl);
      JaclType elem_t = elem_is_scalar
                        ? type_from_keyword(elem_nm, elem_nl) : TYPE_DYN;
      uint32_t elem_sidx = node->inferred_struct_idx;
      bool elem_known = elem_is_scalar
          ? typer__is_typed_collection_scalar(elem_t)
          : (elem_sidx != UINT32_MAX &&
             !JACL_IS_SCALAR_TYPE_IDX(elem_sidx));

      const char* key_nm = NULL;
      uint32_t    key_nl = 0;
      bool key_is_scalar = false;
      JaclType key_t = TYPE_DYN;
      uint32_t key_sidx = UINT32_MAX;
      bool key_known = false;
      if (tc_kind == 3 && key_node && key_node->type == AST_LIT_STRING) {
        key_nm = key_node->data.lit_string.value;
        key_nl = key_node->data.lit_string.length;
        key_is_scalar = is_type_keyword(key_nm, key_nl);
        key_t = key_is_scalar
                ? type_from_keyword(key_nm, key_nl) : TYPE_DYN;
        key_sidx = node->inferred_key_struct_idx;
        /* str keys are first-class on the typed rep (1 tagged traced
         * slot) — include them in the static key checks. Explicit dyn
         * keys have no stamp and skip checks. */
        key_known = key_is_scalar
            ? (typer__is_typed_collection_scalar(key_t) ||
               key_t == TYPE_STR)
            : (key_sidx != UINT32_MAX &&
               !JACL_IS_SCALAR_TYPE_IDX(key_sidx));
      }

      uint32_t argc = node->data.command.arg_count;
      AstNode** as = node->data.command.args;
      for (uint32_t i = 0; i < argc; i++) {
        /* For Map kinds, even idx → key, odd idx → value.
         * For Vec, every idx → element. */
        bool is_map = (tc_kind == 2 || tc_kind == 3);
        bool is_value_slot = !is_map || (i % 2 == 1);
        /* kind=2 keys are dyn — skip key slots. */
        if (tc_kind == 2 && !is_value_slot) continue;
        /* kind=3 key slot uses key_t/key_sidx; otherwise elem. */
        bool slot_is_key = (tc_kind == 3 && !is_value_slot);
        bool       slot_known      = slot_is_key ? key_known      : elem_known;
        bool       slot_is_scalar  = slot_is_key ? key_is_scalar  : elem_is_scalar;
        JaclType   slot_t          = slot_is_key ? key_t          : elem_t;
        uint32_t   slot_sidx       = slot_is_key ? key_sidx       : elem_sidx;
        if (!slot_known) continue;
        AstNode* arg = as[i];
        JaclType arg_t = (JaclType)arg->inferred_type;
        if (arg_t == TYPE_DYN) continue;  /* dyn flow-in: compiler handles */
        bool ok;
        if (slot_is_scalar) {
          ok = (arg_t == slot_t);
        } else {
          ok = (arg_t == TYPE_STRUCT && arg->inferred_struct_idx == slot_sidx);
        }
        if (ok) continue;
        char err[224];
        uint32_t pair_or_elem_idx = is_map ? (i / 2) : i;
        if (tc_kind == 1) {
          if (is_arr_ctor)
            jacl_format_typed_arr_elem(err, sizeof(err),
                elem_nm, elem_nl, pair_or_elem_idx, slot_is_scalar, arg_t);
          else
            jacl_format_typed_vec_elem(err, sizeof(err),
                elem_nm, elem_nl, pair_or_elem_idx, slot_is_scalar, arg_t);
        } else if (tc_kind == 2) {
          jacl_format_typed_map_value(err, sizeof(err),
              elem_nm, elem_nl, pair_or_elem_idx, slot_is_scalar, arg_t);
        } else {
          jacl_format_typed_map_kv(err, sizeof(err),
              key_nm, key_nl, elem_nm, elem_nl,
              pair_or_elem_idx, is_value_slot);
        }
        typer__error(tc, arg->start.line, arg->start.column, err);
        break;
      }
    }
  } else {
    /* [[Buf N T] v0 v1 ...] constructor — same shape as the typed-
     * vec/map constructors above but with a value (N) in the head's
     * second slot. The compiler integrates with the def site for
     * codegen; the typer just stamps TYPE_BUF + element/len so the
     * def-site type check sees a matching RHS. Nested form
     * `[[Buf N [Buf M T]] ...]` also tracked via inner_len (M4.2). */
    uint32_t buf_sidx_ctor;
    uint32_t buf_len_ctor;
    uint32_t buf_inner_len_ctor = 0;
    if (typer__buf_type_full(tc, head, &buf_sidx_ctor, &buf_len_ctor,
                             &buf_inner_len_ctor, NULL) &&
        buf_len_ctor > 0 && buf_sidx_ctor != UINT32_MAX) {
      uint32_t argc = node->data.command.arg_count;
      if (argc > buf_len_ctor) {
        char err[160];
        snprintf(err, sizeof(err),
                 "Buf literal overflow: %u values provided, max %u",
                 (unsigned)argc, (unsigned)buf_len_ctor);
        typer__error(tc, node->start.line, node->start.column, err);
      } else if (JACL_IS_SCALAR_TYPE_IDX(buf_sidx_ctor)) {
        JaclType elem_t = JACL_TYPE_IDX_TO_SCALAR(buf_sidx_ctor);
        int64_t lo = 0; uint64_t hi = 0;
        if (typer__int_range(elem_t, &lo, &hi)) {
          for (uint32_t i = 0; i < argc; i++) {
            AstNode* a = node->data.command.args[i];
            if (!a || a->type != AST_LIT_INT) continue;
            bool oob = false;
            if (a->data.lit_int.big != NULL) {
              uint64_t u = 0;
              if (elem_t != TYPE_U64 || !typer__big_lit_u64(a, &u)) oob = true;
            } else {
              int64_t v = a->data.lit_int.value;
              if (v < lo || (v >= 0 && (uint64_t)v > hi)) oob = true;
            }
            if (oob) {
              char err[192];
              if (a->data.lit_int.big != NULL) {
                snprintf(err, sizeof(err),
                         "Buf literal element %u value %.*s out of range for %s",
                         (unsigned)i, (int)a->data.lit_int.big_len, a->data.lit_int.big,
                         type_name(elem_t));
              } else {
                snprintf(err, sizeof(err),
                         "Buf literal element %u value %lld out of range for %s",
                         (unsigned)i, (long long)a->data.lit_int.value,
                         type_name(elem_t));
              }
              typer__error(tc, a->start.line, a->start.column, err);
              break;
            }
          }
        }
      }
      node->inferred_type           = TYPE_BUF;
      node->inferred_struct_idx     = buf_sidx_ctor;
      node->inferred_buf_len        = buf_len_ctor;
      node->inferred_buf_inner_len  = buf_inner_len_ctor;
      return;
    }
    node->inferred_type = TYPE_DYN;
  }
}

/* Split out of `typer__infer_command_inner` so each emitted function stays under the browser
 * host's per-function optimizer limit (temen#1384). Pure extraction: the body is byte-for-byte
 * what it was inline, and every outer local it needs is passed by value under its own name
 * (all read-only inline, so nothing is passed back). Built-in binary ops whose LHS type propagates to the RHS; 1 = typed, 0 = fall through. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static int typer__infer_cmd_binop(TyperCtx* tc, AstNode* node, AstNode* head) {
  const char* hname = head->data.lit_string.value;
  uint32_t    hlen  = head->data.lit_string.length;
  /* `+% -% *%` infer exactly like `+ - *` — same operand rules, same result type; only
   * the overflow behavior differs, which is a codegen/runtime matter (docs/TEMEN_NUMERICS.md). */
  bool is_arith = (hlen == 1 && (hname[0] == '+' || hname[0] == '-' ||
                                  hname[0] == '*' || hname[0] == '/' ||
                                  hname[0] == '%')) ||
                  (hlen == 2 && hname[1] == '%' &&
                   (hname[0] == '+' || hname[0] == '-' || hname[0] == '*'));
  bool is_cmp = false;
  if (!is_arith) {
    if ((hlen == 1 && (hname[0] == '<' || hname[0] == '>')) ||
        (hlen == 2 && (memcmp(hname, "<=", 2) == 0 ||
                       memcmp(hname, ">=", 2) == 0 ||
                       memcmp(hname, "==", 2) == 0))) {
      is_cmp = true;
    }
  }
  if ((is_arith || is_cmp) && node->data.command.arg_count == 2) {
    AstNode* lhs = node->data.command.args[0];
    AstNode* rhs = node->data.command.args[1];
    typer__infer_node(tc, lhs);
    JaclType lhs_t = (JaclType)lhs->inferred_type;
    JaclType saved_et = tc->expected_type;
    if (lhs_t != TYPE_DYN) tc->expected_type = lhs_t;
    typer__infer_node(tc, rhs);
    tc->expected_type = saved_et;
    JaclType rhs_t = (JaclType)rhs->inferred_type;
    /* A bare integer literal is `dyn`, so a literal on the *left* would drag the whole
     * node to dyn and lose the typed lowering `[+ $n 1]` gets — `[+ 1 $n]` and `[+ $n 1]`
     * would then disagree about whether overflow promotes or errors. Operands can't simply
     * be inferred in the other order (one may contain a `def` the other reads), but a
     * literal is a leaf with no scope effects, so it is safe to retype after the fact. */
    lhs_t = typer__retype_literal(tc, lhs, rhs_t);
    rhs_t = typer__retype_literal(tc, rhs, lhs_t);
    /* Concrete-mismatch (both sides non-DYN, different types):
     *  - Arithmetic (+ - * / %): always error per decision 1
     *    (no implicit widening; explicit cast required).
     *  - Comparison (== < > etc.) of unboxed scalars (i64/u64/f64):
     *    error to mirror the compiler at compiler.c:3859-3868
     *    (unboxed values can't go through dynamic dispatch).
     *  - Comparison of tagged scalars: still allowed; cross-type
     *    equality is meaningful (always false) and tests rely on it.
     *  - Mixed dyn/typed: stays permissive (decision 2 deferred). */
    /* TYPE_PTR-specific rules (Stage 5a):
     *  - Arithmetic with any pointer operand → error (use [ptr-offset]).
     *  - Comparison of two TYPE_PTR values → require matching pointee
     *    idx; otherwise it's a type error.
     *  - Comparison of TYPE_PTR with a non-pointer concrete type
     *    falls through to the generic concrete-mismatch check below. */
    if ((lhs_t == TYPE_PTR || rhs_t == TYPE_PTR) && is_arith) {
      char err[160];
      jacl_format_ptr_arithmetic(err, sizeof(err));
      typer__error(tc, lhs->start.line, lhs->start.column, err);
    } else if (lhs_t == TYPE_PTR && rhs_t == TYPE_PTR && is_cmp &&
               lhs->inferred_struct_idx != rhs->inferred_struct_idx &&
               lhs->inferred_struct_idx != UINT32_MAX &&
               rhs->inferred_struct_idx != UINT32_MAX) {
      char err[160];
      jacl_format_ptr_compare_pointee_mismatch(err, sizeof(err));
      typer__error(tc, lhs->start.line, lhs->start.column, err);
    }
    bool concrete_mismatch = (lhs_t != rhs_t &&
                              lhs_t != TYPE_DYN && rhs_t != TYPE_DYN);
    bool unboxed_either = is_unboxed_type(lhs_t) || is_unboxed_type(rhs_t);
    /* Two different static integer *widths* is a type error on comparison too, not just on
     * arithmetic (jacl #115). We take C's widths and deliberately not C's conversion
     * ranking, under which `-1 < 1u` is false because the signed operand converts to
     * unsigned — the footgun bites hardest exactly here. Cross-*kind* comparison stays
     * permissive: `[== $n "s"]` is meaningfully false and tests rely on it. */
    bool int_width_mismatch = concrete_mismatch &&
                              typer__is_int_width(lhs_t) && typer__is_int_width(rhs_t);
    if (concrete_mismatch && (is_arith || unboxed_either || int_width_mismatch)) {
      const char* verb = is_cmp ? "compare" :
                         (hname[0] == '+' ? "add" :
                          hname[0] == '-' ? "subtract" :
                          hname[0] == '*' ? "multiply" :
                          hname[0] == '/' ? "divide" : "compute");
      char err[160];
      snprintf(err, sizeof(err),
               "type error: cannot %s %s and %s",
               verb, type_name(lhs_t), type_name(rhs_t));
      typer__error(tc, lhs->start.line, lhs->start.column, err);
    }
    if (is_cmp) {
      node->inferred_type = TYPE_BOOL;
    } else if (lhs_t == rhs_t && lhs_t != TYPE_DYN) {
      /* Tagged or unboxed arithmetic, both sides same type — preserve. */
      node->inferred_type = lhs_t;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return 1;
  }
  /* Unary minus: `[- $x]` — result preserves operand's numeric type. */
  if (is_arith && hlen == 1 && hname[0] == '-' &&
      node->data.command.arg_count == 1) {
    AstNode* arg = node->data.command.args[0];
    typer__infer_node(tc, arg);
    JaclType t = (JaclType)arg->inferred_type;
    if (t == TYPE_I32 || t == TYPE_I64 ||
        t == TYPE_F32 || t == TYPE_F64 ||
        t == TYPE_U32 || t == TYPE_U64) {
      node->inferred_type = t;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return 1;
  }
  return 0;
}

/* Split out of `typer__infer_command_inner` so each emitted function stays under the browser
 * host's per-function optimizer limit (temen#1384). Pure extraction: the body is byte-for-byte
 * what it was inline, and every outer local it needs is passed by value under its own name
 * (all read-only inline, so nothing is passed back). The per-argument walk: types each arg and narrows it against the callee's signature. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_arg_walk(TyperCtx* tc, AstNode* node, AstNode* head,
                                      const TyperProc* proc, const TyperStruct* sdef,
                                      int ctor_kind, JaclType ctor_elem_t, JaclType ctor_key_t,
                                      bool ctor_is_arr, HeadId mutator_hid, uint8_t head_clos_pc,
                                      const uint8_t* head_clos_pts, bool head_is_closure_call) {
for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
  AstNode* arg = node->data.command.args[i];
  /* Type-once for monomorphized HOF callbacks: an inline proc passed to
   * transform/filter over a typed stream is typed by the HOF case below
   * (typer__proc_result_enc, with its param bound to the element type).
   * Skip it here — this generic walk would type the body with the param
   * UNBOUND (dyn), recording spurious sticky errors (e.g. an in-body
   * assert-type) and paying an extra body walk. The skip condition
   * mirrors the HOF case's exactly (args[0] is typed before i==1, so its
   * stream/elem verdict is available). */
  if (i == 1 && node->data.command.arg_count == 2 &&
      (mutator_hid == HEAD_TRANSFORM || mutator_hid == HEAD_FILTER) &&
      (JaclType)node->data.command.args[0]->inferred_type == TYPE_STREAM &&
      node->data.command.args[0]->inferred_struct_idx != UINT32_MAX &&
      arg->type == AST_COMMAND &&
      arg->data.command.head_id == HEAD_PROC) {
    continue;
  }
  JaclType saved_et = tc->expected_type;
  if (proc && i < proc->param_count) {
    tc->expected_type = (JaclType)proc->param_types[i];
  } else if (head_is_closure_call && i < head_clos_pc) {
    tc->expected_type = (JaclType)head_clos_pts[i];  /* step 2b */
  } else if (sdef) {
    /* Named struct constructor: args are field/value pairs. The
     * value position is at odd `i`; the preceding even-position arg
     * carries the field name. Look up the field and push its type
     * so literal narrowing fires. Positional struct constructors
     * are no longer accepted — only the named form. */
    if ((i & 1u) == 1) {
      AstNode* fname_node = node->data.command.args[i - 1];
      if (fname_node->type == AST_LIT_STRING) {
        for (uint32_t fi = 0; fi < sdef->field_count; fi++) {
          if (sdef->field_name_lens[fi] == fname_node->data.lit_string.length &&
              memcmp(sdef->field_names[fi], fname_node->data.lit_string.value,
                     fname_node->data.lit_string.length) == 0) {
            tc->expected_type = (JaclType)sdef->field_types[fi];
            break;
          }
        }
      }
    }
  } else if ((ctor_kind == 1 || ctor_is_arr) && ctor_elem_t != TYPE_DYN) {
    tc->expected_type = ctor_elem_t;
  } else if ((ctor_kind == 2 || ctor_kind == 3) &&
             (ctor_elem_t != TYPE_DYN || ctor_key_t != TYPE_DYN)) {
    /* Map ctor: alternating key/value pairs. Even idx → key, odd → val. */
    tc->expected_type = (i % 2 == 0) ? ctor_key_t : ctor_elem_t;
  } else if (i > 0 && (mutator_hid == HEAD_VEC_PUSH ||
                       mutator_hid == HEAD_VEC_SET ||
                       mutator_hid == HEAD_ARR_PUSH ||
                       mutator_hid == HEAD_ARR_SET ||
                       mutator_hid == HEAD_MAP_SET ||
                       mutator_hid == HEAD_MAP_REMOVE ||
                       mutator_hid == HEAD_MAP_GET ||
                       mutator_hid == HEAD_MAP_HAS)) {
    AstNode* recv = node->data.command.args[0];
    JaclType recv_t = (JaclType)recv->inferred_type;
    uint32_t e_idx = recv->inferred_struct_idx;
    uint32_t k_idx = recv->inferred_key_struct_idx;
    JaclType target = TYPE_DYN;
    /* arr-push i=1 → elem; arr-set i=1 → idx (dyn), i=2 → elem.
     * TYPE_ARR with a stamp = ref-element [Arr str]: same narrowing. */
    if (recv_t == TYPE_TYPED_ARR || recv_t == TYPE_ARR) {
      if (mutator_hid == HEAD_ARR_PUSH ||
          (mutator_hid == HEAD_ARR_SET && i == 2)) {
        if (e_idx != UINT32_MAX && JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
          target = JACL_TYPE_IDX_TO_SCALAR(e_idx);
        }
      }
    }
    /* Pick the right slot:
     *   vec-push i=1 → elem
     *   vec-set  i=1 → idx (DYN), i=2 → elem
     *   map-set  i=1 → key, i=2 → val
     *   map-remove/get/has i=1 → key
     */
    if (recv_t == TYPE_VEC && e_idx != UINT32_MAX &&
        JACL_IS_SCALAR_TYPE_IDX(e_idx) &&
        (mutator_hid == HEAD_VEC_PUSH ||
         (mutator_hid == HEAD_VEC_SET && i == 2))) {
      /* Stamped ref-element vec ([Vec str]): pushed/assigned values take
       * the element type as expected_type (literals narrow; mismatched
       * concrete values surface through the generic checks). */
      target = JACL_TYPE_IDX_TO_SCALAR(e_idx);
    }
    if (recv_t == TYPE_TYPED_VEC) {
      if (mutator_hid == HEAD_VEC_PUSH ||
          (mutator_hid == HEAD_VEC_SET && i == 2)) {
        if (e_idx != UINT32_MAX && JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
          target = JACL_TYPE_IDX_TO_SCALAR(e_idx);
        }
      }
    } else if (recv_t == TYPE_TYPED_MAP || recv_t == TYPE_MAP) {
      /* TYPE_MAP with stamps = ref-kind [Map ...] form on the plain rep
       * ([Map str], [Map i64 str]): same static key/value narrowing as
       * the typed rep. Unstamped plain maps have UINT32_MAX idxs and
       * fall through to dyn. */
      bool is_key_slot =
          (mutator_hid == HEAD_MAP_REMOVE ||
           mutator_hid == HEAD_MAP_GET ||
           mutator_hid == HEAD_MAP_HAS ||
           (mutator_hid == HEAD_MAP_SET && i == 1));
      bool is_val_slot = (mutator_hid == HEAD_MAP_SET && i == 2);
      if (is_key_slot && k_idx != UINT32_MAX &&
          JACL_IS_SCALAR_TYPE_IDX(k_idx)) {
        target = JACL_TYPE_IDX_TO_SCALAR(k_idx);
      } else if (is_val_slot && e_idx != UINT32_MAX &&
                 JACL_IS_SCALAR_TYPE_IDX(e_idx)) {
        target = JACL_TYPE_IDX_TO_SCALAR(e_idx);
      }
    }
    tc->expected_type = target;
  } else if (mutator_hid == HEAD_YIELD && i == 0 &&
             tc->yield_elem_struct_idx != UINT32_MAX &&
             JACL_IS_SCALAR_TYPE_IDX(tc->yield_elem_struct_idx)) {
    /* yield X in a [Stream T] generator: narrow a numeric literal X to the
     * element type T (yield 1.5 in [Stream f64] -> f64; yield 100 in
     * [Stream i64] -> i64). Mirrors typed def/mut/push expected_type
     * propagation. The yield codegen boxes a wide tail before OP_YIELD_SM. */
    tc->expected_type = JACL_TYPE_IDX_TO_SCALAR(tc->yield_elem_struct_idx);
  } else {
    tc->expected_type = TYPE_DYN;
  }
  /* Phase B3a: an inline closure literal passed to a [Proc …] closure param
   * is monomorphized against the param's signature, so its body types with
   * the declared param/return (mirrors the def-site walk). Otherwise the body
   * stays dyn and the typed call at the callee reads a tagged param. */
  if (proc && i < proc->param_count &&
      (JaclType)proc->param_types[i] == TYPE_CLOSURE &&
      proc->param_struct_idxs[i] != UINT32_MAX &&
      arg->type == AST_COMMAND && arg->data.command.head_id == HEAD_PROC) {
    uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
    uint32_t psi2[TYPER_MAX_PROC_PARAMS], rsi2;
    if (typer__decode_proc_shape_ex(tc, proc->param_struct_idxs[i],
                                    &pc2, pts2, &rt2, psi2, &rsi2)) {
      typer__monomorphize_proc_literal(tc, arg, pts2, psi2, pc2, rt2, rsi2);
      tc->expected_type = saved_et;
      continue;
    }
  }
  /* B3c follow-up: an inline closure literal pushed to a [Vec/Arr [Proc …]]
   * is monomorphized against the element signature (mirrors the ctor walk),
   * so its body types with the declared param/return instead of staying dyn.
   * The element proc shape rides the receiver BINDING (AST stamp suppressed
   * by the cross-registry rule), so resolve it from the var-ref. */
  if (i == 1 &&
      (mutator_hid == HEAD_VEC_PUSH || mutator_hid == HEAD_ARR_PUSH) &&
      arg->type == AST_COMMAND && arg->data.command.head_id == HEAD_PROC) {
    uint32_t esh =
        typer__coll_receiver_proc_shape(tc, node->data.command.args[0]);
    if (esh != UINT32_MAX) {
      uint8_t pc2 = 0, rt2 = (uint8_t)TYPE_DYN, pts2[TYPER_MAX_PROC_PARAMS];
      uint32_t psi2[TYPER_MAX_PROC_PARAMS], rsi2;
      if (typer__decode_proc_shape_ex(tc, esh, &pc2, pts2, &rt2, psi2, &rsi2)) {
        typer__monomorphize_proc_literal(tc, arg, pts2, psi2, pc2, rt2, rsi2);
        tc->expected_type = saved_et;
        continue;
      }
    }
  }
  /* An inline closure literal ELEMENT of a typed [[Vec/Arr [Proc …]] …]
   * constructor: skip the generic walk — the ctor branch below monomorphizes
   * it to the element signature (binding an untyped `{q}` param to the
   * declared struct). The generic walk would type the body with the literal's
   * own (dyn) params and raise a premature "body returns dyn" when the literal
   * declares a return but a param needs the annotation's struct type. */
  if (head && head->type == AST_COMMAND && head->data.command.head &&
      head->data.command.head->type == AST_LIT_STRING &&
      head->data.command.head->data.lit_string.length == 3 &&
      (memcmp(head->data.command.head->data.lit_string.value, "Vec", 3) == 0 ||
       memcmp(head->data.command.head->data.lit_string.value, "Arr", 3) == 0) &&
      head->data.command.arg_count == 1 &&
      head->data.command.args[0]->type == AST_COMMAND &&
      arg->type == AST_COMMAND && arg->data.command.head_id == HEAD_PROC) {
    uint32_t esh = typer__nested_elem_shape(tc, head->data.command.args[0]);
    uint32_t iv = UINT32_MAX, ik = UINT32_MAX;
    if (esh != UINT32_MAX &&
        typer__buf_elem_decode(tc, esh, &iv, &ik) == TYPE_CLOSURE) {
      tc->expected_type = saved_et;
      continue;  /* ctor branch monomorphizes this element */
    }
  }
  JaclType arg_et = tc->expected_type;
  typer__infer_node(tc, arg);
  tc->expected_type = saved_et;
  if (arg_et != TYPE_DYN && arg) (void)typer__retype_literal(tc, arg, arg_et);
}
}

/* Split out of `typer__infer_command_inner` so each emitted function stays under the browser
 * host's per-function optimizer limit (temen#1384). Pure extraction: the body is byte-for-byte
 * what it was inline, and every outer local it needs is passed by value under its own name
 * (all read-only inline, so nothing is passed back). The `[yield V]` forms. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_yield(TyperCtx* tc, AstNode* node, const TyperProc* proc,
                                   HeadId mutator_hid) {
if (mutator_hid == HEAD_YIELD && node->data.command.arg_count == 1 &&
    tc->yield_elem_struct_idx == UINT32_MAX) {
  AstNode* arg = node->data.command.args[0];
  bool is_literal = (arg->type == AST_LIT_INT ||
                     arg->type == AST_LIT_FLOAT ||
                     arg->type == AST_LIT_STRING);
  JaclType arg_t = (JaclType)arg->inferred_type;
  if (!is_literal && arg_t != TYPE_DYN && arg_t != TYPE_NIL) {
    char err[224];
    snprintf(err, sizeof(err),
             "type error: yield of typed value (%s) in an unannotated "
             "generator; annotate the proc with `[Stream %s]` or "
             "convert the value to dyn",
             type_name(arg_t), type_name(arg_t));
    typer__error(tc, arg->start.line, arg->start.column, err);
  }
}
/* [yield X] inside `[Stream T]` (T != dyn): verify the yielded
 * expression's type matches T. Yield-into-[Stream dyn] stays lenient
 * (typed→dyn widens implicitly, parallel to proc returns/dyn args).
 * Only the first arg matters — yield has arity 1. */
if (mutator_hid == HEAD_YIELD && node->data.command.arg_count == 1 &&
    tc->yield_elem_struct_idx != UINT32_MAX) {
  AstNode* arg = node->data.command.args[0];
  JaclType arg_t = (JaclType)arg->inferred_type;
  uint32_t elem_idx = tc->yield_elem_struct_idx;
  /* Integer / float literals have flex type — accepted into any
   * numeric stream element. Note: literal stays at its default
   * (i32 / f32) at codegen time. The wide-typed-i64 unboxed yield
   * path has an unrelated bug (see NOT_IMPLEMENTED.md), so we
   * deliberately don't push expected_type onto the arg upstream. */
  bool literal_flex = false;
  if (JACL_IS_SCALAR_TYPE_IDX(elem_idx)) {
    JaclType elem_t = JACL_TYPE_IDX_TO_SCALAR(elem_idx);
    if (arg->type == AST_LIT_INT && is_numeric_type(elem_t)) literal_flex = true;
    if (arg->type == AST_LIT_FLOAT && (elem_t == TYPE_F32 || elem_t == TYPE_F64))
      literal_flex = true;
    if (literal_flex) {
      /* No-op: literal is accepted. */
    } else if (arg_t != elem_t && arg_t != TYPE_DYN) {
      char err[224];
      snprintf(err, sizeof(err),
               "type error: yield expected %s, got %s",
               type_name(elem_t), type_name(arg_t));
      typer__error(tc, arg->start.line, arg->start.column, err);
    } else if (arg_t == TYPE_DYN) {
      char err[224];
      snprintf(err, sizeof(err),
               "type error: yield expected %s, got dyn (use [to %s $val])",
               type_name(elem_t), type_name(elem_t));
      typer__error(tc, arg->start.line, arg->start.column, err);
    }
  } else {
    /* Struct element type: compare via struct registry idx. The
     * typer's struct-idx alignment with the compiler holds for
     * locally-defined structs (pre-pass sets indices); imported
     * structs are still placeholder entries, in which case the
     * arg's struct_idx may be UINT32_MAX even on a real Struct
     * value. Skip the check in that case rather than false-positive. */
    if (arg_t == TYPE_DYN) {
      char err[224];
      const TyperStruct* s = (elem_idx < tc->struct_count) ? &tc->structs[elem_idx] : NULL;
      if (s) {
        snprintf(err, sizeof(err),
                 "type error: yield expected %.*s, got dyn (use [to %.*s $val])",
                 (int)s->name_len, s->name, (int)s->name_len, s->name);
      } else {
        snprintf(err, sizeof(err),
                 "type error: yield expected struct, got dyn");
      }
      typer__error(tc, arg->start.line, arg->start.column, err);
    } else if (arg_t != TYPE_STRUCT) {
      char err[224];
      const TyperStruct* s = (elem_idx < tc->struct_count) ? &tc->structs[elem_idx] : NULL;
      if (s) {
        snprintf(err, sizeof(err),
                 "type error: yield expected %.*s, got %s",
                 (int)s->name_len, s->name, type_name(arg_t));
      } else {
        snprintf(err, sizeof(err),
                 "type error: yield expected struct, got %s", type_name(arg_t));
      }
      typer__error(tc, arg->start.line, arg->start.column, err);
    } else if (arg->inferred_struct_idx != UINT32_MAX &&
               arg->inferred_struct_idx != elem_idx) {
      const TyperStruct* expected = (elem_idx < tc->struct_count) ? &tc->structs[elem_idx] : NULL;
      const TyperStruct* got = (arg->inferred_struct_idx < tc->struct_count) ? &tc->structs[arg->inferred_struct_idx] : NULL;
      char err[224];
      snprintf(err, sizeof(err),
               "type error: yield expected %.*s, got %.*s",
               expected ? (int)expected->name_len : 6,
               expected ? expected->name : "struct",
               got ? (int)got->name_len : 6,
               got ? got->name : "struct");
      typer__error(tc, arg->start.line, arg->start.column, err);
    }
  }
}
}

/* Split out of `typer__infer_command_inner` so each emitted function stays under the browser
 * host's per-function optimizer limit (temen#1384). Pure extraction: the body is byte-for-byte
 * what it was inline, and every outer local it needs is passed by value under its own name
 * (all read-only inline, so nothing is passed back). Types a call to a user-declared proc. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_proc_call(TyperCtx* tc, AstNode* node, AstNode* head,
                                       const TyperProc* proc) {
  node->inferred_type = proc->return_type;
  node->inferred_struct_idx = proc->return_struct_idx;
  /* [Map K V] return: carry the KEY so a binding `def [Map K V] m [f …]` and
   * map-get on the call result type the key (not just the value). */
  node->inferred_key_struct_idx = proc->return_key_struct_idx;
  /* Step 2b (proc-first): a call returning a closure with a known signature
   * gets a portable proc-shape stamp so the compiler reads it directly from
   * the AST instead of re-deriving via GlobalArity. Lazy intern at the stamp;
   * dedup makes this the same idx the compiler would produce. */
  if ((JaclType)proc->return_type == TYPE_CLOSURE &&
      proc->return_struct_idx != UINT32_MAX)
    node->inferred_proc_shape_idx =
        typer__portable_proc_shape(tc, proc->return_struct_idx);
  /* Check positional arg types against declared param types. Mirrors
   * the compiler's typed-call check (compiler.c:10359-10378). Both
   * concrete-mismatch and dyn-into-typed (decision 2: no implicit
   * coercion) fire; struct-to-struct stays compiler-owned (typer's
   * struct-idx tracking is not fully aligned across modules). */
  uint32_t argc = node->data.command.arg_count;
  AstNode** as = node->data.command.args;
  uint32_t check_n = argc < proc->param_count ? argc : proc->param_count;
  for (uint32_t i = 0; i < check_n; i++) {
    JaclType param_t = (JaclType)proc->param_types[i];
    if (param_t == TYPE_DYN) continue;
    JaclType arg_t = (JaclType)as[i]->inferred_type;
    if (arg_t == param_t) {
      if (param_t == TYPE_CLOSURE &&
          proc->param_struct_idxs[i] != UINT32_MAX &&
          !(as[i]->type == AST_COMMAND && as[i]->data.command.head_id == HEAD_PROC)) {
        uint32_t arg_sh = as[i]->inferred_struct_idx;
        if (arg_sh != UINT32_MAX &&
            !typer__proc_shapes_conform(tc, proc->param_struct_idxs[i], arg_sh)) {
          char err[224];
          snprintf(err, sizeof(err),
                   "type error: argument %u of %.*s is not a closure conforming to the [Proc …] signature",
                   i + 1, (int)proc->name_len, proc->name);
          typer__error(tc, as[i]->start.line, as[i]->start.column, err);
          break;
        }
      }
      continue;
    }
    if (param_t == TYPE_STRUCT && arg_t == TYPE_STRUCT) continue;
    /* Plain-rep collection params accept their typed siblings (a typed
     * vec/map/arr IS a vec/map/arr value through dyn; mirrors the
     * def-annotation acceptance). */
    if ((param_t == TYPE_VEC && arg_t == TYPE_TYPED_VEC) ||
        (param_t == TYPE_MAP && arg_t == TYPE_TYPED_MAP) ||
        (param_t == TYPE_ARR && arg_t == TYPE_TYPED_ARR)) continue;
    /* [Buf N T] → [Ptr T] implicit decay at call sites. The buf's
     * element type must match the param's pointee type exactly, and
     * the element must be C-ABI compatible: scalars, value-structs,
     * [Ptr U]. Ref-element bufs (M4.4: dyn/str/vec/map/closure/stream)
     * hold tagged JaclVals and are rejected -- nothing C-side
     * understands the encoding. Use [addr $b->0] explicitly if you
     * need a raw pointer into a tagged-slot buf. See BUFFER_DESIGN.md
     * M3 / M4.4. */
    if (param_t == TYPE_PTR && arg_t == TYPE_BUF) {
      uint32_t arg_elem = as[i]->inferred_struct_idx;
      if (JACL_IS_SCALAR_TYPE_IDX(arg_elem)) {
        JaclType et = JACL_TYPE_IDX_TO_SCALAR(arg_elem);
        if (et == TYPE_DYN || et == TYPE_STR || et == TYPE_VEC ||
            et == TYPE_MAP || et == TYPE_CLOSURE || et == TYPE_STREAM) {
          char err[224];
          snprintf(err, sizeof(err),
              "type error: argument %u of %.*s: [Buf N %s] cannot decay "
              "to [Ptr %s] -- reference-element bufs are not C-ABI "
              "compatible; use [addr $b->0] for an explicit raw pointer",
              i + 1, (int)proc->name_len, proc->name,
              type_name(et), type_name(et));
          typer__error(tc, as[i]->start.line, as[i]->start.column, err);
          break;
        }
      }
      uint32_t param_pointee = proc->param_struct_idxs[i];
      if (param_pointee == arg_elem ||
          param_pointee == UINT32_MAX) {
        /* Either the param doesn't constrain pointee (rare) or the
         * encoded element matches. Accept the decay; the compiler
         * emits address-of at the call site. */
        continue;
      }
    }
    char err[224];
    /* Read name from `proc` rather than `head`: for module-binding
     * calls (`[$mod->fn args]`) the head is an AST_COMMAND, not the
     * literal proc name. The name was stamped on the proxy. */
    if (arg_t == TYPE_DYN) {
      snprintf(err, sizeof(err),
               "type error: argument %u of %.*s expected %s, got dyn (use [to %s $val])",
               i + 1,
               (int)proc->name_len, proc->name,
               type_name(param_t), type_name(param_t));
    } else {
      snprintf(err, sizeof(err),
               "type error: argument %u of %.*s expected %s, got %s",
               i + 1,
               (int)proc->name_len, proc->name,
               type_name(param_t), type_name(arg_t));
    }
    typer__error(tc, as[i]->start.line, as[i]->start.column, err);
    break;
  }
}

/* Split out of `typer__infer_command_inner` so each emitted function stays under the browser
 * host's per-function optimizer limit (temen#1384). Pure extraction: the body is byte-for-byte
 * what it was inline, and every outer local it needs is passed by value under its own name
 * (all read-only inline, so nothing is passed back). Types a struct-constructor call. */
/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static void typer__infer_cmd_struct_ctor(TyperCtx* tc, AstNode* node,
                                         const TyperStruct* sdef, uint32_t sdef_idx) {
  node->inferred_type = TYPE_STRUCT;
  node->inferred_struct_idx = sdef_idx;
  /* Named struct constructor: args are field/value pairs. The
   * compiler enforces uniqueness, unknown-name, and buf-vs-value
   * arity errors; the typer's job here is to type-check each
   * provided value against the declared field type so call-site
   * narrowing produces the right diagnostics. */
  uint32_t argc = node->data.command.arg_count;
  AstNode** as = node->data.command.args;
  if ((argc & 1u) == 0) {
    uint32_t pair_count = argc / 2;
    for (uint32_t p = 0; p < pair_count; p++) {
      AstNode* name_node = as[p * 2];
      AstNode* val_node  = as[p * 2 + 1];
      if (name_node->type != AST_LIT_STRING) continue;
      const char* fname = name_node->data.lit_string.value;
      uint32_t    fname_len = name_node->data.lit_string.length;
      uint32_t found = UINT32_MAX;
      for (uint32_t fi = 0; fi < sdef->field_count; fi++) {
        if (sdef->field_name_lens[fi] == fname_len &&
            memcmp(sdef->field_names[fi], fname, fname_len) == 0) {
          found = fi;
          break;
        }
      }
      if (found == UINT32_MAX) continue;  /* compiler reports */
      JaclType field_t = (JaclType)sdef->field_types[found];
      if (field_t == TYPE_DYN) continue;
      JaclType arg_t = (JaclType)val_node->inferred_type;
      if (arg_t == field_t) continue;
      if (field_t == TYPE_STRUCT && arg_t == TYPE_STRUCT) continue;
      if (arg_t == TYPE_DYN) {
        char err[224];
        snprintf(err, sizeof(err),
                 "type error: field '%.*s' of struct '%.*s' expected %s, got dyn",
                 (int)sdef->field_name_lens[found], sdef->field_names[found],
                 (int)sdef->name_len, sdef->name,
                 type_name(field_t));
        typer__error(tc, val_node->start.line, val_node->start.column, err);
      } else {
        char err[224];
        jacl_format_field_mismatch(err, sizeof(err),
            sdef->name, sdef->name_len,
            sdef->field_names[found], sdef->field_name_lens[found],
            field_t, arg_t);
        typer__error(tc, val_node->start.line, val_node->start.column, err);
      }
      break;
    }
  }
}

static void typer__infer_command_inner(TyperCtx* tc, AstNode* node) {
  AstNode* head = node->data.command.head;

  /* Recognize a few common command shapes. Bindings are the prefix
   * commands def/mut/set; anything not handled falls through to generic
   * call dispatch. */
  if (head && head->type == AST_LIT_STRING) {
    if (typer__infer_cmd_prefix(tc, node, head)) return;
  }

  /* Recognize built-in binary ops where LHS type propagates to RHS
   * (mirrors compiler.c:4097-4100). For + - * / %, < > <= >= == ,
   * the compiler narrows literals on the RHS to match the LHS's type.
   * Result type follows compile_binary: same as operand for arithmetic,
   * BOOL for comparisons. */
  if (head && head->type == AST_LIT_STRING) {
    if (typer__infer_cmd_binop(tc, node, head)) return;
  }

  /* Generic call/constructor dispatch: head may be a known proc name
   * or a registered struct name. In both cases we propagate declared
   * arg types as expected_type for literals to narrow. */
  const TyperProc*   proc   = NULL;
  const TyperStruct* sdef   = NULL;
  uint32_t           sdef_idx = UINT32_MAX;
  /* Stack-allocated proxy for module-binding-resolved imports. The
   * generic dispatch below reads through `proc`, and an imported
   * proc reached via `[$mod->fn args]` has the same downstream
   * shape as a local proc — so we copy the resolved
   * TyperImportProc into this proxy and point `proc` at it. The
   * proxy's lifetime spans this function, which is sufficient. */
  TyperProc bound_proxy;
  if (head && head->type == AST_LIT_STRING) {
    proc = typer__find_proc(tc,
        head->data.lit_string.value, head->data.lit_string.length);
    if (!proc) {
      /* Phase B: a typed-closure binding (`def [Proc …] f …`) called by name
       * narrows to its declared signature via a proxy, exactly like a named
       * proc. A plain (untyped) closure binding has is_typed_closure=false and
       * falls through to the dyn path (status quo). */
      const TyperBinding* cb = typer__scope_resolve(tc,
          head->data.lit_string.value, head->data.lit_string.length,
          head->scope_mark);
      if (cb && cb->is_typed_closure) {
        bound_proxy.name              = cb->name;
        bound_proxy.name_len          = cb->name_len;
        bound_proxy.return_type       = cb->proc_return_type;
        bound_proxy.return_struct_idx = cb->proc_return_struct_idx;
        bound_proxy.return_key_struct_idx = cb->proc_return_key_struct_idx;
        bound_proxy.param_count       = cb->proc_param_count;
        for (uint32_t i = 0; i < cb->proc_param_count &&
                             i < TYPER_MAX_PROC_PARAMS; i++) {
          bound_proxy.param_types[i]       = cb->proc_param_types[i];
          bound_proxy.param_struct_idxs[i] = UINT32_MAX;
        }
        proc = &bound_proxy;
      }
    }
    if (!proc) {
      uint32_t i = typer__struct_index(tc, head->data.lit_string.value,
                                       head->data.lit_string.length);
      if (i != UINT32_MAX) {
        sdef = &tc->structs[i];
        sdef_idx = i;
      }
    }
  } else if (head && head->type == AST_COMMAND &&
             head->data.command.head_id == HEAD_DOT &&
             head->data.command.arg_count == 2 &&
             head->data.command.args[0]->type == AST_VAR_REF &&
             head->data.command.args[1]->type == AST_LIT_STRING) {
    /* Module-binding call: `[$mod->fn args]` parses as an outer
     * command whose head is a HEAD_DOT command with a var-ref
     * receiver and a literal field name. Resolve via the imports
     * array if `$mod` doesn't shadow a local binding. */
    AstNode* recv = head->data.command.args[0];
    AstNode* fld  = head->data.command.args[1];
    const TyperBinding* shadow = typer__scope_resolve(tc,
        recv->data.var_ref.name, recv->data.var_ref.length,
        recv->scope_mark);
    if (!shadow) {
      const TyperImportProc* bound = typer__find_bound_export(tc,
          recv->data.var_ref.name, recv->data.var_ref.length,
          fld->data.lit_string.value, fld->data.lit_string.length);
      /* Only callable exports (arity >= 0) drive the call dispatch;
       * value imports reached through `[$mod->VALUE]` (which is rare
       * and runtime-erroneous anyway) fall through to dyn here. */
      if (bound && bound->arity >= 0) {
        bound_proxy.name              = bound->name;
        bound_proxy.name_len          = bound->name_len;
        bound_proxy.return_type       = bound->return_type;
        bound_proxy.return_struct_idx = UINT32_MAX;
        bound_proxy.param_count       = bound->param_count;
        for (uint32_t i = 0; i < bound->param_count && i < TYPER_MAX_PROC_PARAMS; i++) {
          bound_proxy.param_types[i] = bound->param_types[i];
        }
        proc = &bound_proxy;
      }
    }
  }
  if (head) typer__infer_node(tc, head);

  /* Typed-collection ctor: propagate elem (and key) types as expected_type
   * so int/float literal args narrow to the declared element type.
   * Mirrors the compiler's c->expected_type = elem_t / key_t before
   * each compile_node call. */
  int ctor_kind = (head && head->type == AST_COMMAND)
                  ? typer__typed_collection_kind(head) : 0;
  JaclType ctor_elem_t = TYPE_DYN;
  JaclType ctor_key_t  = TYPE_DYN;
  /* [[Arr T] ...] flexes element literals just like [[Vec T] ...]; detect it
   * separately since typed_collection_kind only knows vec/map. */
  bool ctor_is_arr = false;
  if (ctor_kind == 0 && head && head->type == AST_COMMAND) {
    uint32_t arr_ctor_ei;
    if (typer__arr_type(tc, head, &arr_ctor_ei)) {
      ctor_is_arr = true;
      AstNode* elem_node = head->data.command.args[0];
      if (elem_node && elem_node->type == AST_LIT_STRING &&
          is_type_keyword(elem_node->data.lit_string.value,
                          elem_node->data.lit_string.length)) {
        ctor_elem_t = type_from_keyword(elem_node->data.lit_string.value,
                                        elem_node->data.lit_string.length);
      }
    }
  }
  if (ctor_kind == 1 || ctor_kind == 2 || ctor_kind == 3) {
    AstNode* elem_node = (ctor_kind == 3)
        ? head->data.command.args[1]
        : head->data.command.args[0];
    if (elem_node && elem_node->type == AST_LIT_STRING &&
        is_type_keyword(elem_node->data.lit_string.value,
                        elem_node->data.lit_string.length)) {
      ctor_elem_t = type_from_keyword(elem_node->data.lit_string.value,
                                      elem_node->data.lit_string.length);
    }
    if (ctor_kind == 3) {
      AstNode* key_node = head->data.command.args[0];
      if (key_node && key_node->type == AST_LIT_STRING &&
          is_type_keyword(key_node->data.lit_string.value,
                          key_node->data.lit_string.length)) {
        ctor_key_t = type_from_keyword(key_node->data.lit_string.value,
                                       key_node->data.lit_string.length);
      }
    }
  }
  /* Compound-VALUE map ctor ([[Map i64 [Vec i64]] k v …]): the kind
   * recognizer needs LIT_STRING args and returns 0 — derive the key
   * expectation directly so key literals narrow to the declared type
   * (values are collections; they need no literal flexing). */
  if (ctor_kind == 0 && head && head->type == AST_COMMAND &&
      head->data.command.head &&
      head->data.command.head->type == AST_LIT_STRING &&
      head->data.command.head->data.lit_string.length == 3 &&
      memcmp(head->data.command.head->data.lit_string.value, "Map", 3)
          == 0 &&
      head->data.command.arg_count == 2 &&
      head->data.command.args[0]->type == AST_LIT_STRING &&
      head->data.command.args[1]->type == AST_COMMAND &&
      is_type_keyword(head->data.command.args[0]->data.lit_string.value,
                      head->data.command.args[0]->data.lit_string.length)) {
    ctor_kind = 3;  /* reuse the even/odd key/value expected-type split */
    ctor_key_t = type_from_keyword(
        head->data.command.args[0]->data.lit_string.value,
        head->data.command.args[0]->data.lit_string.length);
  }

  /* For typed-collection mutators (vec-push/-set, map-set/-remove/-get/-has),
   * once args[0] (the receiver) is typed, derive elem_t / key_t from its
   * inferred_struct_idx / inferred_key_struct_idx so subsequent value/key
   * args narrow correctly. Scalar idx → scalar JaclType; struct idx →
   * TYPE_STRUCT. */
  HeadId mutator_hid = (head && head->type == AST_LIT_STRING)
                       ? (HeadId)node->data.command.head_id : HEAD_NONE;

  /* Step 2b: a DIRECT call of a closure-valued command head — e.g.
   * `[[vec-get $fns 0] 6]`. Decode the head closure's signature (typed
   * TYPE_CLOSURE with a typer-side proc shape) so each arg narrows to its param
   * type (int/float literals promote), mirroring the named-proc path. */
  /* DIRECT call of an inline proc-literal head (`[[proc {Point q} i32 …] $p]`,
   * `[[proc {i32 a} Point …] 3]->x`): handle_proc typed the head TYPE_CLOSURE
   * but didn't intern its shape, so it misses the typed-call path. Intern the
   * literal's signature and stamp it on the head — the typer-side idx drives
   * head_is_closure_call (arg narrowing + result typing) and the portable idx
   * lets the compiler pass/return a struct inline. Scalar-only literals already
   * work via the boxed convention; the stamp is what makes a struct work. */
  if (head && head->type == AST_COMMAND &&
      head->data.command.head_id == HEAD_PROC &&
      (JaclType)head->inferred_type == TYPE_CLOSURE &&
      head->inferred_struct_idx == UINT32_MAX) {
    uint32_t lsh = typer__intern_proc_literal_shape(tc, head);
    if (lsh != UINT32_MAX) {
      head->inferred_struct_idx = lsh;
      head->inferred_proc_shape_idx = typer__portable_proc_shape(tc, lsh);
    }
  }

  uint8_t head_clos_pc = 0, head_clos_rt = 0;
  uint8_t head_clos_pts[TYPER_MAX_PROC_PARAMS];
  uint32_t head_clos_psi[TYPER_MAX_PROC_PARAMS], head_clos_rsi = UINT32_MAX;
  bool head_is_closure_call =
      head && head->type == AST_COMMAND &&
      (JaclType)head->inferred_type == TYPE_CLOSURE &&
      head->inferred_struct_idx != UINT32_MAX &&
      typer__decode_proc_shape_ex(tc, head->inferred_struct_idx,
                                  &head_clos_pc, head_clos_pts, &head_clos_rt,
                                  head_clos_psi, &head_clos_rsi);

  typer__infer_cmd_arg_walk(tc, node, head, proc, sdef, ctor_kind, ctor_elem_t, ctor_key_t,
                            ctor_is_arr, mutator_hid, head_clos_pc, head_clos_pts,
                            head_is_closure_call);
  /* §4 Phase 2: `yield $typed` in an unannotated generator (proc
   * has no `[Stream T]` return type, so the stream is implicitly
   * `[Stream dyn]`) is a compile error. Literals stay flex/dyn and
   * are allowed. The user must annotate the proc with `[Stream T]`
   * to yield typed values — no inference, mirroring proc return
   * types. */
  typer__infer_cmd_yield(tc, node, proc, mutator_hid);
  if (proc) {
    typer__infer_cmd_proc_call(tc, node, head, proc);
  } else if (sdef) {
    typer__infer_cmd_struct_ctor(tc, node, sdef, sdef_idx);
  } else if (head_is_closure_call) {
    /* Step 2b: a DIRECT call of a closure-valued command head — the result is
     * the closure's return type (mirrors the named-proc `if (proc)` arm).
     * Without this the call types dyn and a proc returning it fails its return
     * check. A struct return also carries its idx so `[…]->field` resolves. */
    node->inferred_type = (JaclType)head_clos_rt;
    if ((JaclType)head_clos_rt == TYPE_STRUCT)
      node->inferred_struct_idx = head_clos_rsi;
  } else if (head && head->type == AST_COMMAND) {
    typer__infer_cmd_cmdhead(tc, node, head);
  } else if (head && head->type == AST_LIT_STRING) {
    typer__infer_cmd_named(tc, node, head);
  } else {
    node->inferred_type = TYPE_DYN;
  }
}

static void typer__infer_block(TyperCtx* tc, AstNode* node) {
  typer__scope_push(tc);
  /* A block's value is its tail, so an expectation on the block is an expectation on that
   * one statement — everything before it is evaluated for effect and inherits nothing. */
  JaclType saved_et = tc->expected_type;
  uint32_t nstmt = node->data.block.count;
  uint32_t tail = (nstmt > 0 && !node->data.block.trailing_semi) ? nstmt - 1 : nstmt;
  for (uint32_t i = 0; i < nstmt; i++) {
    tc->expected_type = (i == tail) ? saved_et : TYPE_DYN;
    typer__infer_node(tc, node->data.block.commands[i]);
  }
  tc->expected_type = saved_et;
  if (node->data.block.count > 0 && !node->data.block.trailing_semi) {
    AstNode* last = node->data.block.commands[node->data.block.count - 1];
    node->inferred_type = last->inferred_type;
    node->inferred_struct_idx = last->inferred_struct_idx;
  } else {
    node->inferred_type = TYPE_NIL;
  }
  typer__scope_pop(tc);
}

static void typer__infer_var_ref(TyperCtx* tc, AstNode* node) {
  const TyperBinding* b = typer__scope_resolve(tc,
      node->data.var_ref.name,
      node->data.var_ref.length,
      node->scope_mark);
  if (b) {
    if (b->type == TYPE_STRUCT && b->scope_depth > 0 &&
        b->proc_depth < tc->proc_depth) {
      char err[224];
      snprintf(err, sizeof(err),
               "cannot capture bare struct '%.*s' in closure; use [box ...] to box it first",
               (int)node->data.var_ref.length, node->data.var_ref.name);
      typer__error(tc, node->start.line, node->start.column, err);
    }
    node->inferred_type = b->type;
    node->inferred_struct_idx = b->struct_idx;
    node->inferred_key_struct_idx = b->key_struct_idx;
    node->inferred_buf_len = b->buf_len;
    /* Unification 2c: a TYPE_VEC/TYPE_ARR/TYPE_MAP binding may carry a shape idx
     * for a nested element ([Vec [Vec i64]], [Arr [Proc …]]). Since 2b the typer
     * interns into the SHARED registry, so that idx is PORTABLE and now reaches
     * the AST stamp directly — narrowing sites read it via
     * typer__receiver_coll_shape (no more re-resolving the binding for the common
     * case). The lone exception is a NON-portable registry: the `syntax.c`
     * prelude/macro typer pass runs with the embedded `tc.shape_reg` fallback
     * (offset-banded idxs the compiler can't read), so a shape idx is suppressed
     * there. The prelude uses no nested-collection types today, so this guards a
     * future regression rather than a live path. Scalar-sentinel stamps
     * ([Arr str]) are NOT shape idxs and stay regardless. */
    if ((b->type == TYPE_VEC || b->type == TYPE_ARR || b->type == TYPE_MAP) &&
        typer__is_shape_idx(tc, b->struct_idx) &&
        tc->shared_reg == &tc->shape_reg)
      node->inferred_struct_idx = UINT32_MAX;
  } else {
    /* No binding shadows the name — a bare reference to a global proc
     * (`$dbl`) is a first-class closure value carrying the proc's signature.
     * Narrow it (instead of falling back to dyn) so it conforms to a
     * [Proc …] binding / param sink. The typer-side shape idx drives closure
     * conformance; the portable stamp lets the compiler conformance-check the
     * value at a [Proc …] sink (the var-ref compiles to OP_GET_GLOBAL, which
     * already yields the closure at runtime). Procs with a non-portable
     * (compound) param/return stay dyn-valued — conservative. */
    const TyperProc* p = typer__find_proc(tc, node->data.var_ref.name,
                                          node->data.var_ref.length);
    uint32_t sh;
    if (p && (sh = typer__intern_global_proc_shape(tc, p)) != UINT32_MAX) {
      node->inferred_type = TYPE_CLOSURE;
      node->inferred_struct_idx = sh;
      node->inferred_proc_shape_idx = typer__portable_proc_shape(tc, sh);
    } else {
      node->inferred_type = TYPE_DYN;
    }
  }
}

/* Is `t` one of the static integer widths? (`dyn` is not — it is an integer of arbitrary
 * precision, and mixing it with a width is decision 1's permissive case, not a mismatch.) */
static bool typer__is_int_width(JaclType t) {
  return t == TYPE_I8  || t == TYPE_U8  || t == TYPE_I16 || t == TYPE_U16 ||
         t == TYPE_I32 || t == TYPE_U32 || t == TYPE_I64 || t == TYPE_U64;
}

/* The inclusive range of an integer type, or false if `t` is not an integer width.
 * u64's upper bound does not fit an int64_t; the lexer already caps a literal at INT64_MAX,
 * so a literal can never exceed it and the bound is reported as INT64_MAX. */
/* The inclusive range a declared integer width holds. `hi` is a `uint64_t` because `u64`'s
 * upper bound is `UINT64_MAX`, which no `int64_t` holds — that cap used to be `INT64_MAX`, and
 * it was load-bearing while `u64` was a *tagged* type computed with signed ops (jacl #119: it
 * was the only thing keeping the wrong `/ % < >` answers unreachable). `u64` is a static raw
 * type with its own unsigned lowering now, so the cap has nothing left to protect. `lo` stays
 * signed because every lower bound is <= 0. */
static bool typer__int_range(JaclType t, int64_t* lo, uint64_t* hi) {
  switch (t) {
    case TYPE_I8:  *lo = INT8_MIN;   *hi = INT8_MAX;   return true;
    case TYPE_U8:  *lo = 0;          *hi = UINT8_MAX;  return true;
    case TYPE_I16: *lo = INT16_MIN;  *hi = INT16_MAX;  return true;
    case TYPE_U16: *lo = 0;          *hi = UINT16_MAX; return true;
    case TYPE_I32: *lo = INT32_MIN;  *hi = INT32_MAX;  return true;
    case TYPE_U32: *lo = 0;          *hi = UINT32_MAX; return true;
    case TYPE_I64: *lo = INT64_MIN;  *hi = INT64_MAX;  return true;
    case TYPE_U64: *lo = 0;          *hi = UINT64_MAX; return true;
    default: return false;
  }
}

/* A literal past `INT64_MAX` reaches the parser as its **digit span**, not a value (the lexer's
 * `is_big`, because a `dyn` integer has no width at which writing one stops working). `u64` is
 * the one static width that can hold such a literal, so it is the one width that has to read
 * the digits. Returns false on a non-numeric digit or anything past `UINT64_MAX`. */
static bool typer__big_lit_u64(const AstNode* n, uint64_t* out) {
  const char* d = n->data.lit_int.big;
  uint32_t len = n->data.lit_int.big_len;
  if (!d || len == 0 || len > 20) return false;      /* UINT64_MAX is 20 digits */
  uint64_t u = 0;
  for (uint32_t i = 0; i < len; i++) {
    if (d[i] < '0' || d[i] > '9') return false;
    uint64_t t = u * 10u + (uint64_t)(d[i] - '0');
    if (t / 10u != u) return false;                  /* overflowed 64 bits */
    u = t;
  }
  *out = u;
  return true;
}

/* A declared width holds exactly the values it says it holds, so a literal outside it is a
 * type error — not a truncation, and not a silent widening of the binding. The float widths
 * are deliberately unchecked: a literal too large for an f32 loses precision, which is a
 * different question from not fitting at all. */
/* A bare numeric literal takes its width from context, but the context is not always known
 * until after the value has been walked — a struct field's declared type is found by name,
 * after the fact, and a binop's unifying type is whatever the *other* operand turned out to
 * be. Operands cannot simply be walked in a different order (one may contain a `def` another
 * reads), but a literal is a leaf with no scope effects, so it is safe to retype in place.
 * Returns the node's type, updated or not. */
/* Is this a compile-time integer constant — a literal, or `+ - *` over such? A constant
 * subtree has no width of its own any more than a bare literal does, so it takes one from
 * context: `proc f {i32 n} i32 { + $n [* 2 3] }` stays on the typed path instead of falling
 * to dyn at the inner command's boundary.
 *
 * Deliberately *integer* targets only, and deliberately not `/` or `%`. Letting a constant
 * subtree adopt a float width would make `def f64 x [/ 1 2]` evaluate as 0.5, where C — and
 * every other language that types `1 / 2` by its operands — gives 0.0. The width a constant
 * adopts may change the range it must fit; it must never change the operation performed. */
static bool typer__is_int_const_expr(AstNode* n) {
  if (n->type == AST_LIT_INT) return true;
  if (n->type != AST_COMMAND) return false;
  uint8_t hid = n->data.command.head_id;
  if (hid != HEAD_PLUS && hid != HEAD_MINUS && hid != HEAD_STAR) return false;
  if (n->data.command.arg_count == 0) return false;
  for (uint32_t i = 0; i < n->data.command.arg_count; i++)
    if (!typer__is_int_const_expr(n->data.command.args[i])) return false;
  return true;
}

static bool typer__check_lit_range(TyperCtx* tc, AstNode* node, JaclType want);

static bool typer__eval_retype_int_const(TyperCtx* tc, AstNode* n, JaclType want,
                                         int64_t lo, uint64_t hi,
                                         int64_t* out_s, uint64_t* out_u) {
  n->inferred_type = want;
  if (n->type == AST_LIT_INT) {
    if (!typer__check_lit_range(tc, n, want)) return false;
    if (lo < 0) {
      *out_s = n->data.lit_int.value;
    } else if (n->data.lit_int.big) {
      uint64_t u = 0;
      if (!typer__big_lit_u64(n, &u)) return false;
      *out_u = u;
    } else {
      *out_u = (uint64_t)n->data.lit_int.value;
    }
    return true;
  }
  uint8_t hid = n->data.command.head_id;
  uint32_t argc = n->data.command.arg_count;
  int64_t acc_s = 0;
  uint64_t acc_u = 0;
  bool ok = true;
  for (uint32_t i = 0; i < argc; i++) {
    int64_t cs = 0;
    uint64_t cu = 0;
    bool cok = typer__eval_retype_int_const(tc, n->data.command.args[i], want, lo, hi, &cs, &cu);
    if (!cok) { ok = false; continue; }
    if (!ok) continue;
    if (i == 0) {
      if (argc == 1 && hid == HEAD_MINUS) {
        if (lo < 0) {
          int64_t r = 0;
          if (__builtin_sub_overflow((int64_t)0, cs, &r) || r < lo || r > (int64_t)hi) {
            ok = false;
            char err[160];
            snprintf(err, sizeof(err),
                     "type error: integer constant expression out of range for %s",
                     type_name(want));
            typer__error(tc, n->start.line, n->start.column, err);
          } else {
            acc_s = r;
          }
        } else {
          if (cu != 0) {
            ok = false;
            char err[160];
            snprintf(err, sizeof(err),
                     "type error: integer constant expression out of range for %s",
                     type_name(want));
            typer__error(tc, n->start.line, n->start.column, err);
          } else {
            acc_u = 0;
          }
        }
      } else {
        acc_s = cs;
        acc_u = cu;
      }
      continue;
    }
    bool ovf = false;
    if (lo < 0) {
      int64_t r = 0;
      if (hid == HEAD_PLUS) ovf = __builtin_add_overflow(acc_s, cs, &r);
      else if (hid == HEAD_MINUS) ovf = __builtin_sub_overflow(acc_s, cs, &r);
      else ovf = __builtin_mul_overflow(acc_s, cs, &r);
      if (!ovf && (r < lo || r > (int64_t)hi)) ovf = true;
      acc_s = r;
    } else {
      uint64_t r = 0;
      if (hid == HEAD_PLUS) ovf = __builtin_add_overflow(acc_u, cu, &r);
      else if (hid == HEAD_MINUS) ovf = __builtin_sub_overflow(acc_u, cu, &r);
      else ovf = __builtin_mul_overflow(acc_u, cu, &r);
      if (!ovf && r > hi) ovf = true;
      acc_u = r;
    }
    if (ovf) {
      ok = false;
      char err[160];
      snprintf(err, sizeof(err),
               "type error: integer constant expression out of range for %s",
               type_name(want));
      typer__error(tc, n->start.line, n->start.column, err);
    }
  }
  if (ok) {
    *out_s = acc_s;
    *out_u = acc_u;
  }
  return ok;
}

static void typer__retype_int_const(TyperCtx* tc, AstNode* n, JaclType want) {
  int64_t lo = 0;
  uint64_t hi = 0;
  if (!typer__int_range(want, &lo, &hi)) return;
  int64_t s = 0;
  uint64_t u = 0;
  (void)typer__eval_retype_int_const(tc, n, want, lo, hi, &s, &u);
}

static JaclType typer__retype_literal(TyperCtx* tc, AstNode* v, JaclType want) {
  JaclType have = (JaclType)v->inferred_type;
  if (have != TYPE_DYN || want == TYPE_DYN || !is_numeric_type(want)) return have;
  int64_t lo; uint64_t hi;
  bool int_want = typer__int_range(want, &lo, &hi);
  if (v->type == AST_LIT_INT) {
    if (int_want) (void)typer__check_lit_range(tc, v, want);  /* a width that cannot hold it errors */
    v->inferred_type = want;
    return want;
  }
  if (v->type == AST_LIT_FLOAT) {
    if (want != TYPE_F32 && want != TYPE_F64) return have;  /* 1.5 is not an i32, ever */
    v->inferred_type = want;
    return want;
  }
  if (int_want && typer__is_int_const_expr(v)) { typer__retype_int_const(tc, v, want); return want; }
  /* A selecting form commits its *branches*, not itself. `set $p->x [if c { 4 } { 5 }]` is
   * two literals under a declared i32 field, exactly like `def i32 x [if c { 4 } { 5 }]` —
   * which already works, because the `def` path establishes the expectation *before*
   * inferring the value. The sites that check *after* inference cannot do that (a
   * struct/ctx field-set only learns the declared type once the receiver resolves), so they
   * come through here, and without this the two spellings disagreed: one compiled, the other
   * demanded a cast for the same two literals. Adopt only when every branch adopts — a
   * partial adoption would leave the node claiming a type one arm does not have. */
  if (v->type == AST_COMMAND && typer__head_selects(v->data.command.head_id)) {
    AstNode **args = v->data.command.args;
    uint32_t argc = v->data.command.arg_count;
    uint32_t blocks = 0;
    for (uint32_t i = 0; i < argc; i++) {
      AstNode *b = args[i];
      if (!b || b->type != AST_BLOCK) continue;
      uint32_t n = b->data.block.count;
      if (n == 0 || b->data.block.trailing_semi) return have;   /* no value to commit */
      blocks++;
      if (typer__retype_literal(tc, b->data.block.commands[n - 1], want) != want) return have;
      b->inferred_type = want;
    }
    if (blocks == 0) return have;
    v->inferred_type = want;
    return want;
  }
  return have;
}

static bool typer__check_lit_range(TyperCtx* tc, AstNode* node, JaclType want) {
  int64_t lo; uint64_t hi;
  if (!typer__int_range(want, &lo, &hi)) return true;
  char err[160];
  if (node->data.lit_int.big) {
    /* A digit-span literal, so `value` is 0 and means nothing. Only a width whose top is
     * `UINT64_MAX` can hold one, and only up to it. */
    uint64_t u;
    if (hi == UINT64_MAX && typer__big_lit_u64(node, &u)) return true;
    snprintf(err, sizeof(err), "type error: integer literal %.*s out of range for %s",
             (int)node->data.lit_int.big_len, node->data.lit_int.big, type_name(want));
    typer__error(tc, node->start.line, node->start.column, err);
    return false;
  }
  int64_t v = node->data.lit_int.value;
  if (v >= lo && (v < 0 || (uint64_t)v <= hi)) return true;
  snprintf(err, sizeof(err), "type error: integer literal %lld out of range for %s",
           (long long)v, type_name(want));
  typer__error(tc, node->start.line, node->start.column, err);
  return false;
}

static void typer__infer_node(TyperCtx* tc, AstNode* node) {
  if (!node) return;
  switch (node->type) {
    case AST_LIT_INT: {
      /* The integer model (docs/TEMEN_NUMERICS.md): an unannotated integer literal is
       * `dyn` — an integer, conceptually of arbitrary precision. Under an expectation of
       * a concrete numeric width it *is* that width exactly, and a literal the width
       * cannot hold is a type error rather than a truncation. */
      JaclType want = tc->expected_type;
      if (is_numeric_type(want) && want != TYPE_DYN) {
        node->inferred_type = want;
        typer__check_lit_range(tc, node, want);
      } else {
        node->inferred_type = TYPE_DYN;
      }
      break;
    }
    case AST_LIT_FLOAT:
      /* Mirror compiler.c:11122-11138: expected_type can promote f32 → f64. */
      node->inferred_type = (tc->expected_type == TYPE_F64) ? TYPE_F64 : TYPE_F32;
      break;
    case AST_LIT_STRING:
      node->inferred_type = TYPE_STR;
      break;
    case AST_VAR_REF:
      typer__infer_var_ref(tc, node);
      break;
    case AST_BLOCK:
      typer__infer_block(tc, node);
      break;
    case AST_COMMAND:
      typer__infer_command(tc, node);
      break;
    case AST_INTERP_STRING:
      for (uint32_t i = 0; i < node->data.interp_string.count; i++) {
        typer__infer_node(tc, node->data.interp_string.segments[i]);
      }
      node->inferred_type = TYPE_STR;
      break;
    case AST_BREAK:
      if (node->data.break_stmt.value) typer__infer_node(tc, node->data.break_stmt.value);
      node->inferred_type = TYPE_NIL;
      break;
    case AST_RETURN:
      if (node->data.return_stmt.value) {
        if (tc->in_generator) {
          typer__error(tc, node->start.line, node->start.column,
                       "cannot return a value from a generator");
        }
        JaclType ret_et = tc->expected_type;
        typer__infer_node(tc, node->data.return_stmt.value);
        if (ret_et != TYPE_DYN)
          (void)typer__retype_literal(tc, node->data.return_stmt.value, ret_et);
      }
      node->inferred_type = TYPE_NIL;
      break;
    case AST_QUOTE:
      if (node->data.quote.child) typer__infer_node(tc, node->data.quote.child);
      node->inferred_type = TYPE_DYN;
      break;
    case AST_SYNTAX_QUOTE:
      if (node->data.syntax_quote.child) typer__infer_node(tc, node->data.syntax_quote.child);
      node->inferred_type = TYPE_DYN;
      break;
    case AST_UNQUOTE:
      if (node->data.unquote.child) typer__infer_node(tc, node->data.unquote.child);
      node->inferred_type = TYPE_DYN;
      break;
    case AST_UNQUOTE_SPLICING:
      if (node->data.unquote_splicing.child) typer__infer_node(tc, node->data.unquote_splicing.child);
      node->inferred_type = TYPE_DYN;
      break;
    case AST_SPREAD:
      if (node->data.spread.expr) typer__infer_node(tc, node->data.spread.expr);
      node->inferred_type = TYPE_DYN;
      break;
    case AST_SHELL_CMD:
      if (node->data.shell_cmd.head) typer__infer_node(tc, node->data.shell_cmd.head);
      for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) {
        typer__infer_node(tc, node->data.shell_cmd.args[i]);
      }
      /* `!cmd`'s value is its exit record, or, feeding a JACL stage, its output as a
       * channel read end (docs/UNIR_PIPELINES.md): dyn either way. */
      node->inferred_type = TYPE_DYN;
      break;
    case AST_CTX_DECL: {
      /* ctx [mut] Type name = default_expr — recurse into default_expr
       * with declared type as expected_type so int/float literals
       * narrow correctly (mirrors compiler.c's ctx-decl handling).
       * The compiler leaves last_expr_type as the value's type after
       * emitting, so propagate that here for dual-track agreement. */
      JaclType declared = TYPE_DYN;
      if (node->data.ctx_decl.type_name) {
        declared = type_from_keyword(node->data.ctx_decl.type_name,
                                     node->data.ctx_decl.type_name_len);
      }
      if (node->data.ctx_decl.default_expr) {
        JaclType saved_et = tc->expected_type;
        tc->expected_type = declared;
        typer__infer_node(tc, node->data.ctx_decl.default_expr);
        tc->expected_type = saved_et;
        if (declared != TYPE_DYN)
          (void)typer__retype_literal(tc, node->data.ctx_decl.default_expr, declared);
        node->inferred_type = node->data.ctx_decl.default_expr->inferred_type;
        node->inferred_struct_idx = node->data.ctx_decl.default_expr->inferred_struct_idx;
      } else {
        node->inferred_type = TYPE_NIL;
      }
      break;
    }
    case AST_DEFMACRO:
      /* Recurse into the body so any literals/var-refs inside get
       * default types. The typer doesn't otherwise track macro semantics. */
      if (node->data.defmacro.body) {
        typer__infer_node(tc, node->data.defmacro.body);
      }
      node->inferred_type = TYPE_DYN;
      break;
    case AST_CONTINUE:
      /* continue is non-returning control flow; its compiled form
       * leaves nothing meaningful on stack. The compiler reports nil. */
      node->inferred_type = TYPE_NIL;
      break;
    case AST_USE:
    case AST_DEFSTRUCT:
    case AST_DESTRUCTURE_VEC:
    case AST_DESTRUCTURE_NAMED:
    case AST_ERROR:
    default:
      node->inferred_type = TYPE_DYN;
      break;
  }
}

void typer_infer(AstNode** nodes, uint32_t count, TyperResult* result_or_null,
                 TyperImportProc* imports, uint32_t import_count,
                 StructTypeRegistry* seed_registry, uint32_t seed_struct_count) {
  TyperCtx tc;
  tc.binding_count = 0;
  tc.scope_depth   = 0;
  tc.proc_count    = 0;
  tc.imports       = imports;
  tc.import_count  = import_count;
  tc.result        = result_or_null;
  if (result_or_null) {
    result_or_null->error_count       = 0;
    result_or_null->first_error_line  = 0;
    result_or_null->first_error_col   = 0;
    result_or_null->first_error[0]    = '\0';
  }
  /* Reserve struct indices 0 and 1 so typer indices align with the
   * compiler's StructTypeRegistry: slot 0 is "dyn placeholder", slot
   * 1 is reserved for the ctx struct (see compiler.c
   * struct_registry__init). User structs start at slot 2.
   * Without this alignment, typer would report different struct_idx
   * values than the compiler for the same Point/Line/etc. */
  tc.struct_count  = 2;
  memset(&tc.structs[0], 0, sizeof(tc.structs[0]) * 2);

  /* Seed user structs from the persistent registry so cross-eval
   * references to structs declared in a prior jacl_eval type-check
   * (the runtime / compiler side already resolves them; without this
   * the typer reports "unknown type Pt" or stamps DYN, which then
   * trips downstream type checks). Mirrors what
   * typer__register_structs does for AST_DEFSTRUCT, but populates
   * from the registry's StructTypeDef instead of the AST. Slot
   * indices are preserved 1:1 with the compiler's registry so
   * struct_idx values stamped on AST nodes agree across passes. */
  if (seed_registry) {
    /* Seed only the structs that existed BEFORE this compile registered its own
     * (seed_struct_count = a snapshot of the registry's struct count taken
     * before any struct pre-pass / codegen registration). The current program's
     * structs are appended below by typer__register_structs from the AST, so
     * bounding here keeps tc.structs[] identical whether or not a pre-pass has
     * already added them to the shared registry. Step 2a. */
    uint32_t seed_lim = seed_struct_count < seed_registry->count
                          ? seed_struct_count : seed_registry->count;
    for (uint32_t i = 2; i < seed_lim && i < TYPER_MAX_STRUCTS; i++) {
      StructTypeDef* sd = seed_registry->defs[i];
      while (tc.struct_count < i && tc.struct_count < TYPER_MAX_STRUCTS) {
        memset(&tc.structs[tc.struct_count++], 0, sizeof(tc.structs[0]));
      }
      if (tc.struct_count >= TYPER_MAX_STRUCTS) break;
      if (!sd) {  /* shape-only slot (e.g. [Vec T] interned shape) */
        memset(&tc.structs[tc.struct_count++], 0, sizeof(tc.structs[0]));
        continue;
      }
      TyperStruct* s = &tc.structs[tc.struct_count++];
      s->name     = sd->name;
      s->name_len = sd->name_len;
      uint32_t fc = sd->field_count;
      if (fc > TYPER_MAX_STRUCT_FIELDS) fc = TYPER_MAX_STRUCT_FIELDS;
      s->field_count = (uint8_t)fc;
      for (uint32_t fi = 0; fi < fc; fi++) {
        s->field_types[fi]       = (uint8_t)sd->fields[fi].type;
        s->field_names[fi]       = sd->fields[fi].name;
        s->field_name_lens[fi]   = sd->fields[fi].name_len;
        s->field_struct_idxs[fi] = sd->fields[fi].struct_type_idx;
      }
    }
  }
  tc.expected_type = TYPE_DYN;
  tc.yield_elem_struct_idx = UINT32_MAX;
  tc.narrowing_count = 0;
  /* Typer-side shape registry. Indices start at TYPER_MAX_STRUCTS so
   * they don't collide with struct indices in tc.structs[]. Decoders
   * tell struct-vs-shape apart from the value alone (struct idx <
   * TYPER_MAX_STRUCTS; shape idx >= TYPER_MAX_STRUCTS; scalar sentinel
   * >= JACL_SCALAR_VEC_BASE = 0xFF00). NULL arena because no
   * StructTypeDef allocations happen on the typer side. Freed below. */
  struct_registry__init_at_offset(&tc.shape_reg, TYPER_MAX_STRUCTS);
  /* Step 2b (registry unification): the typer interns/decodes ALL shapes in the
   * shared compile-context registry — the same instance the compiler builds and
   * ships to runtime — so shape idxs are portable across passes (no offset-256
   * private band, no re-intern bridge). The embedded tc.shape_reg is only a
   * fallback for paths with no shared registry (the syntax.c prelude/macro
   * pre-passes, which don't use typed-closure/compound shapes). Struct
   * registration already runs before the typer (step 2a), so shapes appended
   * here never collide with this program's struct idxs. */
  tc.shared_reg = seed_registry ? seed_registry : &tc.shape_reg;

  /* Pre-pass: register top-level struct definitions, the synthetic
   * ctx struct, and proc signatures so constructor calls and proc
   * calls (which may appear before the definition) resolve correctly.
   *
   * Imported names from `use "path" {Name1, Name2}` are registered as
   * placeholder structs (no fields) so `[Name ...]` constructor calls
   * type as TYPE_STRUCT. Field access and proc-call narrowing for
   * imported names stay DYN (we don't load the imported file), but
   * the compiler's own struct registry has the real fields, so field
   * access compiles correctly via the compiler's path. */
  for (uint32_t ni = 0; ni < count; ni++) {
    AstNode* node = nodes[ni];
    if (node->type != AST_USE) continue;
    for (uint32_t i = 0; i < node->data.use_decl.name_count; i++) {
      if (tc.struct_count >= TYPER_MAX_STRUCTS) break;
      const char* nm = node->data.use_decl.names[i];
      uint32_t    nl = node->data.use_decl.name_lens[i];
      /* Heuristic: only CapitalCase names are likely struct types.
       * lowercase imports are treated as procs (typer leaves DYN; the
       * compiler resolves them via its own proc registry). */
      if (nl == 0 || !(nm[0] >= 'A' && nm[0] <= 'Z')) continue;
      bool dup = false;
      for (uint32_t si = 0; si < tc.struct_count; si++) {
        if (tc.structs[si].name_len == nl &&
            memcmp(tc.structs[si].name, nm, nl) == 0) { dup = true; break; }
      }
      if (dup) continue;
      TyperStruct* s = &tc.structs[tc.struct_count++];
      s->name        = nm;
      s->name_len    = nl;
      s->field_count = 0;
    }
  }
  typer__register_structs(&tc, nodes, count);
  uint32_t ctx_struct_idx = typer__register_ctx_struct(&tc, nodes, count, seed_registry);

  /* Builtin: $ctx is always a struct (the ctx record). Bind it after
   * the ctx struct is registered so $ctx.field resolves through the
   * existing HEAD_DOT field-type path. If no ctx fields were declared,
   * fall back to UINT32_MAX (no struct registry entry). */
  typer__scope_add(&tc, "ctx", 3, 0, TYPE_STRUCT, ctx_struct_idx);

  typer__register_procs(&tc, nodes, count);

  /* Imports pre-pass: register top-level destructuring imports
   * (`binding == NULL`). Callable procs (arity >= 0) go into
   * tc.procs; value imports (arity < 0) go into the binding scope
   * so `$x` var-ref narrows to the declared type. Module-binding
   * entries (`binding != NULL`, e.g. `use "lib" m` → `[$m->fn]`
   * or `$m->field`) stay in tc.imports and are looked up at use
   * sites by typer__find_bound_export.
   *
   * Skipped if a same-name proc/binding is already registered (a
   * local def/proc shadows the import — matches runtime lexical
   * resolution). Struct constructors are filtered out by the
   * compiler before the array reaches the typer. */
  for (uint32_t i = 0; i < import_count; i++) {
    TyperImportProc* imp = &imports[i];
    if (imp->binding) continue;  /* module-binding form: deferred to use site */
    if (imp->arity < 0) {
      /* Value import: register as a top-level TyperBinding. */
      if (typer__scope_resolve(&tc, imp->name, imp->name_len, 0)) continue;
      typer__scope_add(&tc, imp->name, imp->name_len, 0,
                       imp->return_type, UINT32_MAX);
      continue;
    }
    if (tc.proc_count >= TYPER_MAX_PROCS) break;
    if (typer__find_proc(&tc, imp->name, imp->name_len)) continue;
    TyperProc* p = &tc.procs[tc.proc_count++];
    p->name              = imp->name;
    p->name_len          = imp->name_len;
    p->return_type       = imp->return_type;
    p->return_struct_idx = UINT32_MAX;
    uint32_t pc = imp->param_count;
    if (pc > TYPER_MAX_PROC_PARAMS) pc = TYPER_MAX_PROC_PARAMS;
    p->param_count = (uint8_t)pc;
    for (uint32_t pi = 0; pi < pc; pi++) {
      p->param_types[pi] = imp->param_types[pi];
    }
  }

  for (uint32_t i = 0; i < count; i++) {
    typer__infer_node(&tc, nodes[i]);
  }

  struct_registry__destroy(&tc.shape_reg);
}

#endif /* TYPER_C */
