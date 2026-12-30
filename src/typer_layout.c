/*
 * JACL Type System v2 — Context, Type Parsing, LP64 LE Layout & Const-Range Helpers
 *
 * Included into the unity build (src/jacl.c) between shapes.c and typer.c.
 * Implements the frozen Type System v2 layout rules (docs/TYPE_SYSTEM_V2.md):
 *   - Clean 2-world model: dynamic GC `dyn` vs static C-ABI LP64 LE flat types
 *   - Zero erased types: `[Vec T]`, `[Map K V]`, `[Proc ...]`, `[Box T]`, `[Future T]`
 *     produce explicit compile-time migration diagnostics
 *   - Exact LP64 little-endian `sizeof`, `alignof`, and field `offset` computation
 *     matching C11 and Unir Invariant 6 (with cycle & dynamic-field rejection)
 */

#ifndef TYPER_LAYOUT_C
#define TYPER_LAYOUT_C

#define TYPER_MAX_BINDINGS      1024
#define TYPER_MAX_PROCS          256
#define TYPER_MAX_PROC_PARAMS     32
#define TYPER_MAX_STRUCTS        256
#define TYPER_MAX_STRUCT_FIELDS   64

typedef struct TyperResult {
  uint32_t error_count;
  uint32_t first_error_line;
  uint32_t first_error_col;
  char     first_error[256];
} TyperResult;

typedef struct {
  JaclType type;
  uint32_t idx;           /* struct idx, scalar sentinel, or shape_reg idx; UINT32_MAX if none */
  uint32_t buf_len;       /* N for TYPE_BUF; 0 otherwise */
  uint32_t buf_inner_len; /* M for nested [Buf N [Buf M T]]; 0 otherwise */
} TypeSpec;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint32_t    scope_mark;
  uint8_t     type;           /* JaclType */
  uint32_t    struct_idx;     /* UINT32_MAX if none */
  uint32_t    buf_len;        /* N for TYPE_BUF */
  uint32_t    buf_inner_len;  /* M for nested [Buf N [Buf M T]] */
  uint32_t    scope_depth;
  uint32_t    proc_depth;
  bool        is_param;
  bool        is_mut;
} TyperBinding;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint8_t     return_type;
  uint32_t    return_struct_idx;
  uint32_t    return_buf_len;
  uint8_t     param_count;
  uint8_t     fixed_param_count;
  bool        is_variadic;
  bool        is_extern;
  bool        is_generator;
  uint8_t     param_types[TYPER_MAX_PROC_PARAMS];
  uint32_t    param_struct_idxs[TYPER_MAX_PROC_PARAMS];
  uint32_t    param_buf_lens[TYPER_MAX_PROC_PARAMS];
} TyperProc;

typedef struct {
  const char* name;
  uint32_t    name_len;
  uint8_t     field_count;
  bool        is_ctx;
  bool        layout_done;
  bool        layout_visiting;
  uint32_t    total_size;
  uint32_t    alignment;
  uint8_t     field_types[TYPER_MAX_STRUCT_FIELDS];
  const char* field_names[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_name_lens[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_struct_idxs[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_buf_lens[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_offsets[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_sizes[TYPER_MAX_STRUCT_FIELDS];
  uint32_t    field_aligns[TYPER_MAX_STRUCT_FIELDS];
  bool        field_is_mut[TYPER_MAX_STRUCT_FIELDS];
} TyperStruct;

typedef struct TyperImportProc {
  const char* name;
  uint32_t    name_len;
  uint8_t     return_type;
  uint8_t     param_types[TYPER_MAX_PROC_PARAMS];
  uint8_t     param_count;
  int16_t     arity;          /* >= 0: callable proc; < 0: static value */
  const char* binding;        /* NULL for destructuring imports */
  uint32_t    binding_len;
} TyperImportProc;

typedef struct {
  TyperBinding       bindings[TYPER_MAX_BINDINGS];
  uint32_t           binding_count;
  uint32_t           scope_depth;
  uint32_t           proc_depth;
  bool               in_generator;
  bool               in_suspending_proc;
  uint32_t           pipe_implicit_arg;
  uint32_t           yield_elem_idx;
  JaclType           cur_proc_ret_type;
  uint32_t           cur_proc_ret_idx;
  const char*        cur_proc_name;
  uint32_t           cur_proc_name_len;
  TyperProc          procs[TYPER_MAX_PROCS];
  uint32_t           proc_count;
  TyperStruct        structs[TYPER_MAX_STRUCTS];
  uint32_t           struct_count;
  JaclType           expected_type;
  uint32_t           expected_idx;
  uint32_t           output_struct_idx; /* #210 declared output schema (UINT32_MAX if none) */
  TyperImportProc*   imports;
  uint32_t           import_count;
  TyperResult*       result;
  StructTypeRegistry shape_reg;
  StructTypeRegistry* shared_reg;
  SchemaRegistry     schema_reg;
} TyperCtx;

/* --- Error reporting --- */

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

static void typer__errorf(TyperCtx* tc, SourcePos pos, const char* fmt, ...) {
  if (!tc->result) return;
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  typer__error(tc, pos.line, pos.column, buf);
}

static inline bool typer__word_eq(const AstNode* n, const char* lit, uint32_t len) {
  return n && n->type == AST_LIT_STRING &&
         n->data.lit_string.length == len &&
         memcmp(n->data.lit_string.value, lit, len) == 0;
}

/* --- Lookup & scope helpers --- */

static uint32_t typer__struct_index(const TyperCtx* tc, const char* name, uint32_t len) {
  if (!name || len == 0) return UINT32_MAX;
  for (uint32_t i = 2; i < tc->struct_count; i++) {
    if (tc->structs[i].name_len == len &&
        memcmp(tc->structs[i].name, name, len) == 0) {
      return i;
    }
  }
  return UINT32_MAX;
}

static const TyperStruct* typer__find_struct(const TyperCtx* tc, const char* name, uint32_t len) {
  uint32_t idx = typer__struct_index(tc, name, len);
  return idx != UINT32_MAX ? &tc->structs[idx] : NULL;
}

static const TyperProc* typer__find_proc(const TyperCtx* tc, const char* name, uint32_t len) {
  if (!name || len == 0) return NULL;
  for (uint32_t i = 0; i < tc->proc_count; i++) {
    if (tc->procs[i].name_len == len &&
        memcmp(tc->procs[i].name, name, len) == 0) {
      return &tc->procs[i];
    }
  }
  return NULL;
}

static const TyperImportProc* typer__find_bound_export(const TyperCtx* tc,
                                                       const char* binding, uint32_t blen,
                                                       const char* name, uint32_t nlen) {
  for (uint32_t i = 0; i < tc->import_count; i++) {
    const TyperImportProc* imp = &tc->imports[i];
    if (!imp->binding) continue;
    if (imp->binding_len == blen && memcmp(imp->binding, binding, blen) == 0 &&
        imp->name_len == nlen && memcmp(imp->name, name, nlen) == 0) {
      return imp;
    }
  }
  return NULL;
}

static void typer__scope_push(TyperCtx* tc) { tc->scope_depth++; }

static void typer__scope_pop(TyperCtx* tc) {
  while (tc->binding_count > 0 &&
         tc->bindings[tc->binding_count - 1].scope_depth == tc->scope_depth) {
    tc->binding_count--;
  }
  if (tc->scope_depth > 0) tc->scope_depth--;
}

static TyperBinding* typer__scope_add_full(TyperCtx* tc, const char* name, uint32_t len,
                                           uint32_t scope_mark, JaclType type,
                                           uint32_t struct_idx, uint32_t buf_len,
                                           uint32_t buf_inner_len, bool is_mut, bool is_param) {
  if (tc->binding_count >= TYPER_MAX_BINDINGS) return NULL;
  TyperBinding* b = &tc->bindings[tc->binding_count++];
  memset(b, 0, sizeof(*b));
  b->name          = name;
  b->name_len      = len;
  b->scope_mark    = scope_mark;
  b->type          = (uint8_t)type;
  b->struct_idx    = struct_idx;
  b->buf_len       = buf_len;
  b->buf_inner_len = buf_inner_len;
  b->scope_depth   = tc->scope_depth;
  b->proc_depth    = tc->proc_depth;
  b->is_mut        = is_mut;
  b->is_param      = is_param;
  return b;
}

static const TyperBinding* typer__scope_resolve(const TyperCtx* tc, const char* name,
                                                uint32_t len, uint32_t scope_mark) {
  if (!name || len == 0) return NULL;
  for (int i = (int)tc->binding_count - 1; i >= 0; i--) {
    const TyperBinding* b = &tc->bindings[i];
    if (b->name_len != len || memcmp(b->name, name, len) != 0) continue;
    if (b->scope_mark == scope_mark || b->scope_mark == 0) return b;
  }
  return NULL;
}

static const TyperBinding* typer__scope_resolve_cur(const TyperCtx* tc, const char* name,
                                                    uint32_t len, uint32_t scope_mark) {
  if (!name || len == 0) return NULL;
  for (int i = (int)tc->binding_count - 1; i >= 0; i--) {
    const TyperBinding* b = &tc->bindings[i];
    if (b->scope_depth < tc->scope_depth) break;
    if (b->name_len == len && memcmp(b->name, name, len) == 0 &&
        b->scope_mark == scope_mark) {
      return b;
    }
  }
  return NULL;
}

/* --- Shape encoding helpers --- */

static uint32_t typer__encode_spec(TyperCtx* tc, TypeSpec sp) {
  if (sp.type == TYPE_STRUCT) return sp.idx;
  if (sp.type == TYPE_BUF) return type_shape_intern_buf(tc->shared_reg, sp.buf_len, sp.idx);
  if (sp.type == TYPE_PTR) return type_shape_intern_ptr(tc->shared_reg, sp.idx);
  if (sp.type == TYPE_SLICE) return type_shape_intern_slice(tc->shared_reg, sp.idx);
  if (sp.type == TYPE_TYPED_ARR) return type_shape_intern_typed_arr(tc->shared_reg, sp.idx);
  if (sp.type == TYPE_FNPTR) return sp.idx;
  return JACL_SCALAR_TYPE_IDX(sp.type);
}

static TypeSpec typer__decode_idx(const TyperCtx* tc, uint32_t idx) {
  TypeSpec sp = { TYPE_DYN, UINT32_MAX, 0, 0 };
  if (idx == UINT32_MAX) return sp;
  if (JACL_IS_SCALAR_TYPE_IDX(idx)) {
    sp.type = JACL_TYPE_IDX_TO_SCALAR(idx);
    return sp;
  }
  if (idx < tc->struct_count && idx >= 2 && tc->structs[idx].name_len > 0) {
    sp.type = TYPE_STRUCT;
    sp.idx = idx;
    return sp;
  }
  if (tc->shared_reg && idx < tc->shared_reg->count) {
    const TypeShape* sh = &tc->shared_reg->shapes[idx];
    switch (sh->kind) {
      case TYPE_SHAPE_BUF:
        sp.type = TYPE_BUF;
        sp.idx = sh->u.buf.elem_idx;
        sp.buf_len = sh->u.buf.len;
        if (sh->u.buf.elem_idx < tc->shared_reg->count &&
            tc->shared_reg->shapes[sh->u.buf.elem_idx].kind == TYPE_SHAPE_BUF) {
          sp.buf_inner_len = tc->shared_reg->shapes[sh->u.buf.elem_idx].u.buf.len;
        }
        return sp;
      case TYPE_SHAPE_PTR:
        sp.type = TYPE_PTR;
        sp.idx = sh->u.ptr.pointee_idx;
        return sp;
      case TYPE_SHAPE_SLICE:
        sp.type = TYPE_SLICE;
        sp.idx = sh->u.slice.elem_idx;
        return sp;
      case TYPE_SHAPE_TYPED_ARR:
        sp.type = TYPE_TYPED_ARR;
        sp.idx = sh->u.tarr.elem_idx;
        return sp;
      case TYPE_SHAPE_FNPTR:
        sp.type = TYPE_FNPTR;
        sp.idx = idx;
        return sp;
      default: break;
    }
  }
  return sp;
}

/* --- Retired Type System v1 diagnostics --- */

static bool typer__check_retired_compound(TyperCtx* tc, const AstNode* node) {
  if (!node || node->type != AST_COMMAND || !node->data.command.head ||
      node->data.command.head->type != AST_LIT_STRING) return false;
  const char* h = node->data.command.head->data.lit_string.value;
  uint32_t hl = node->data.command.head->data.lit_string.length;
  if (hl == 3 && memcmp(h, "Vec", 3) == 0) {
    typer__errorf(tc, node->start,
                  "type error: [Vec T] was removed in Type System v2; use untyped [vec ...] or [Arr T] / [Buf N T] / [Slice T]");
    return true;
  }
  if (hl == 3 && memcmp(h, "Map", 3) == 0) {
    typer__errorf(tc, node->start,
                  "type error: [Map ...] was removed in Type System v2; use untyped [map ...] or a flat struct");
    return true;
  }
  if (hl == 4 && memcmp(h, "Proc", 4) == 0) {
    typer__errorf(tc, node->start,
                  "type error: [Proc ...] was removed in Type System v2; use untyped closures or [FnPtr {P...} R]");
    return true;
  }
  if (hl == 3 && memcmp(h, "Box", 3) == 0) {
    typer__errorf(tc, node->start,
                  "type error: [Box T] was removed in Type System v2; boxes hold dyn values");
    return true;
  }
  if (hl == 6 && memcmp(h, "Future", 6) == 0) {
    typer__errorf(tc, node->start,
                  "type error: [Future T] was removed in Type System v2; futures hold dyn values");
    return true;
  }
  return false;
}

/* --- Recursive Type System v2 specifier parser --- */

static bool typer__parse_type_node(TyperCtx* tc, AstNode* node, TypeSpec* out, bool report_err) {
  out->type = TYPE_DYN;
  out->idx = UINT32_MAX;
  out->buf_len = 0;
  out->buf_inner_len = 0;
  if (!node) return false;

  if (node->type == AST_LIT_STRING) {
    const char* s = node->data.lit_string.value;
    uint32_t l = node->data.lit_string.length;
    if (is_type_keyword(s, l)) {
      out->type = type_from_keyword(s, l);
      return true;
    }
    if (l == 3 && memcmp(s, "arr", 3) == 0) {
      out->type = TYPE_ARR;
      return true;
    }
    if (l == 3 && memcmp(s, "nil", 3) == 0) {
      out->type = TYPE_NIL;
      return true;
    }
    uint32_t sidx = typer__struct_index(tc, s, l);
    if (sidx != UINT32_MAX) {
      out->type = TYPE_STRUCT;
      out->idx = sidx;
      return true;
    }
    return false;
  }

  if (node->type != AST_COMMAND || !node->data.command.head ||
      node->data.command.head->type != AST_LIT_STRING) {
    return false;
  }

  if (typer__check_retired_compound(tc, node)) return false;

  const char* h = node->data.command.head->data.lit_string.value;
  uint32_t hl = node->data.command.head->data.lit_string.length;
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;

  /* [Buf N T] */
  if (hl == 3 && memcmp(h, "Buf", 3) == 0) {
    if (argc != 2 || args[0]->type != AST_LIT_INT || args[0]->data.lit_int.value <= 0) {
      if (report_err)
        typer__errorf(tc, node->start, "type error: [Buf N T] length must be a positive integer literal");
      return false;
    }
    TypeSpec elem;
    if (!typer__parse_type_node(tc, args[1], &elem, report_err)) {
      if (report_err && (!tc->result || tc->result->error_count == 0))
        typer__errorf(tc, args[1]->start, "type error: invalid element type in [Buf N T]");
      return false;
    }
    if (!is_static_type(elem.type)) {
      if (report_err)
        typer__errorf(tc, args[1]->start,
                      "type error: [Buf N %s] cannot hold dynamic/GC element type; use a flat static type",
                      type_name(elem.type));
      return false;
    }
    out->type = TYPE_BUF;
    out->buf_len = (uint32_t)args[0]->data.lit_int.value;
    out->idx = typer__encode_spec(tc, elem);
    if (elem.type == TYPE_BUF) out->buf_inner_len = elem.buf_len;
    return true;
  }

  /* [Ptr T] */
  if (hl == 3 && memcmp(h, "Ptr", 3) == 0) {
    if (argc != 1) {
      if (report_err) typer__errorf(tc, node->start, "type error: [Ptr T] expects 1 type argument");
      return false;
    }
    TypeSpec pt;
    if (!typer__parse_type_node(tc, args[0], &pt, report_err)) return false;
    if (!is_static_type(pt.type)) {
      if (report_err)
        typer__errorf(tc, args[0]->start,
                      "type error: [Ptr %s] pointee must be a static C-ABI type",
                      type_name(pt.type));
      return false;
    }
    out->type = TYPE_PTR;
    out->idx = typer__encode_spec(tc, pt);
    return true;
  }

  /* [Slice T] */
  if (hl == 5 && memcmp(h, "Slice", 5) == 0) {
    if (argc != 1) {
      if (report_err) typer__errorf(tc, node->start, "type error: [Slice T] expects 1 type argument");
      return false;
    }
    TypeSpec el;
    if (!typer__parse_type_node(tc, args[0], &el, report_err)) return false;
    if (!is_static_type(el.type)) {
      if (report_err)
        typer__errorf(tc, args[0]->start,
                      "type error: [Slice %s] element must be a static C-ABI type",
                      type_name(el.type));
      return false;
    }
    out->type = TYPE_SLICE;
    out->idx = typer__encode_spec(tc, el);
    return true;
  }

  /* [Arr T] */
  if (hl == 3 && memcmp(h, "Arr", 3) == 0) {
    if (argc != 1) {
      if (report_err) typer__errorf(tc, node->start, "type error: [Arr T] expects 1 type argument");
      return false;
    }
    TypeSpec el;
    if (!typer__parse_type_node(tc, args[0], &el, report_err)) return false;
    if (!is_static_type(el.type)) {
      if (report_err)
        typer__errorf(tc, args[0]->start,
                      "type error: [Arr %s] element must be a static C-ABI type (use untyped [arr ...] for dyn)",
                      type_name(el.type));
      return false;
    }
    out->type = TYPE_TYPED_ARR;
    out->idx = typer__encode_spec(tc, el);
    return true;
  }

  /* [Stream T] */
  if (hl == 6 && memcmp(h, "Stream", 6) == 0) {
    if (argc != 1) {
      if (report_err) typer__errorf(tc, node->start, "type error: [Stream T] expects 1 type argument");
      return false;
    }
    TypeSpec el;
    if (!typer__parse_type_node(tc, args[0], &el, report_err)) return false;
    out->type = TYPE_STREAM;
    out->idx = (el.type == TYPE_DYN) ? UINT32_MAX : typer__encode_spec(tc, el);
    return true;
  }

  /* [FnPtr {P...} R] */
  if (hl == 5 && memcmp(h, "FnPtr", 5) == 0) {
    if (argc < 1 || argc > 2 || args[0]->type != AST_BLOCK) {
      if (report_err) typer__errorf(tc, node->start, "type error: [FnPtr {P...} R] expects param block and optional return type");
      return false;
    }
    uint32_t pidxs[TYPER_MAX_PROC_PARAMS];
    uint16_t pcnt = 0;
    AstNode* pb = args[0];
    for (uint32_t i = 0; i < pb->data.block.count; i++) {
      AstNode* item = pb->data.block.commands[i];
      /* A block item may be a single type or a command whose head+args are space-separated types */
      if (item->type == AST_COMMAND && item->data.command.head &&
          !typer__word_eq(item->data.command.head, "Buf", 3) &&
          !typer__word_eq(item->data.command.head, "Ptr", 3) &&
          !typer__word_eq(item->data.command.head, "Slice", 5) &&
          !typer__word_eq(item->data.command.head, "Arr", 3) &&
          !typer__word_eq(item->data.command.head, "FnPtr", 5)) {
        TypeSpec pt;
        if (!typer__parse_type_node(tc, item->data.command.head, &pt, report_err)) return false;
        if (!is_static_type(pt.type)) {
          if (report_err) typer__errorf(tc, item->start, "type error: [FnPtr] params must be static types");
          return false;
        }
        if (pcnt < TYPER_MAX_PROC_PARAMS) pidxs[pcnt++] = typer__encode_spec(tc, pt);
        for (uint32_t j = 0; j < item->data.command.arg_count; j++) {
          if (!typer__parse_type_node(tc, item->data.command.args[j], &pt, report_err)) return false;
          if (!is_static_type(pt.type)) {
            if (report_err) typer__errorf(tc, item->data.command.args[j]->start, "type error: [FnPtr] params must be static types");
            return false;
          }
          if (pcnt < TYPER_MAX_PROC_PARAMS) pidxs[pcnt++] = typer__encode_spec(tc, pt);
        }
      } else {
        TypeSpec pt;
        if (!typer__parse_type_node(tc, item, &pt, report_err)) return false;
        if (!is_static_type(pt.type)) {
          if (report_err) typer__errorf(tc, item->start, "type error: [FnPtr] params must be static types");
          return false;
        }
        if (pcnt < TYPER_MAX_PROC_PARAMS) pidxs[pcnt++] = typer__encode_spec(tc, pt);
      }
    }
    uint32_t ridx = JACL_SCALAR_TYPE_IDX(TYPE_NIL);
    if (argc == 2) {
      TypeSpec rt;
      if (!typer__parse_type_node(tc, args[1], &rt, report_err)) return false;
      if (!is_static_type(rt.type) && rt.type != TYPE_NIL) {
        if (report_err) typer__errorf(tc, args[1]->start, "type error: [FnPtr] return must be a static type or nil");
        return false;
      }
      ridx = typer__encode_spec(tc, rt);
    }
    out->type = TYPE_FNPTR;
    out->idx = type_shape_intern_fnptr(tc->shared_reg, pidxs, pcnt, ridx);
    return true;
  }

  return false;
}

/* --- Parse canonical struct field type strings ("i32", "Point", "Buf{4,u8}", "Ptr{Node}", ...) --- */

static bool typer__parse_field_type_str(TyperCtx* tc, const char* s, uint32_t len, TypeSpec* out) {
  out->type = TYPE_DYN;
  out->idx = UINT32_MAX;
  out->buf_len = 0;
  out->buf_inner_len = 0;
  if (!s || len == 0) return false;

  if (is_type_keyword(s, len)) {
    out->type = type_from_keyword(s, len);
    return true;
  }
  if (len == 3 && memcmp(s, "arr", 3) == 0) { out->type = TYPE_ARR; return true; }

  /* Buf{N,T} */
  if (len > 5 && memcmp(s, "Buf{", 4) == 0 && s[len - 1] == '}') {
    uint32_t i = 4, n = 0;
    while (i < len - 1 && s[i] >= '0' && s[i] <= '9') {
      n = n * 10 + (uint32_t)(s[i] - '0');
      i++;
    }
    if (n == 0 || i >= len - 1 || s[i] != ',') return false;
    TypeSpec elem;
    if (!typer__parse_field_type_str(tc, s + i + 1, (len - 1) - (i + 1), &elem)) return false;
    if (!is_static_type(elem.type)) return false;
    out->type = TYPE_BUF;
    out->buf_len = n;
    out->idx = typer__encode_spec(tc, elem);
    if (elem.type == TYPE_BUF) out->buf_inner_len = elem.buf_len;
    return true;
  }

  /* Ptr{T} */
  if (len > 5 && memcmp(s, "Ptr{", 4) == 0 && s[len - 1] == '}') {
    TypeSpec pt;
    if (!typer__parse_field_type_str(tc, s + 4, len - 5, &pt)) return false;
    if (!is_static_type(pt.type)) return false;
    out->type = TYPE_PTR;
    out->idx = typer__encode_spec(tc, pt);
    return true;
  }

  /* Slice{T} */
  if (len > 7 && memcmp(s, "Slice{", 6) == 0 && s[len - 1] == '}') {
    TypeSpec el;
    if (!typer__parse_field_type_str(tc, s + 6, len - 7, &el)) return false;
    if (!is_static_type(el.type)) return false;
    out->type = TYPE_SLICE;
    out->idx = typer__encode_spec(tc, el);
    return true;
  }

  /* Arr{T} */
  if (len > 5 && memcmp(s, "Arr{", 4) == 0 && s[len - 1] == '}') {
    TypeSpec el;
    if (!typer__parse_field_type_str(tc, s + 4, len - 5, &el)) return false;
    if (!is_static_type(el.type)) return false;
    out->type = TYPE_TYPED_ARR;
    out->idx = typer__encode_spec(tc, el);
    return true;
  }

  /* FnPtr{P1,P2->R} */
  if (len >= 7 && memcmp(s, "FnPtr{", 6) == 0 && s[len - 1] == '}') {
    const char* inner = s + 6;
    uint32_t ilen = len - 7;
    uint32_t arrow = ilen;
    int depth = 0;
    for (uint32_t i = 0; i + 1 < ilen; i++) {
      if (inner[i] == '{') depth++;
      else if (inner[i] == '}') depth--;
      else if (depth == 0 && inner[i] == '-' && inner[i + 1] == '>') { arrow = i; break; }
    }
    uint32_t pidxs[TYPER_MAX_PROC_PARAMS];
    uint8_t  pcnt = 0;
    uint32_t pstart = 0;
    depth = 0;
    for (uint32_t i = 0; i <= arrow; i++) {
      if (i < arrow && inner[i] == '{') depth++;
      else if (i < arrow && inner[i] == '}') depth--;
      else if ((i == arrow || (depth == 0 && inner[i] == ',')) && i > pstart) {
        uint32_t a = pstart, b = i;
        while (a < b && inner[a] == ' ') a++;
        while (b > a && inner[b - 1] == ' ') b--;
        if (b > a) {
          TypeSpec pt;
          if (!typer__parse_field_type_str(tc, inner + a, b - a, &pt)) return false;
          if (!is_static_type(pt.type)) return false;
          if (pcnt < TYPER_MAX_PROC_PARAMS) pidxs[pcnt++] = typer__encode_spec(tc, pt);
        }
        pstart = i + 1;
      } else if (i == pstart && i < arrow && inner[i] == ',') {
        pstart = i + 1;
      }
    }
    uint32_t ridx = JACL_SCALAR_TYPE_IDX(TYPE_NIL);
    if (arrow + 2 < ilen) {
      uint32_t a = arrow + 2, b = ilen;
      while (a < b && inner[a] == ' ') a++;
      while (b > a && inner[b - 1] == ' ') b--;
      if (b > a) {
        TypeSpec rt;
        if (!typer__parse_field_type_str(tc, inner + a, b - a, &rt)) return false;
        if (!is_static_type(rt.type) && rt.type != TYPE_NIL) return false;
        ridx = typer__encode_spec(tc, rt);
      }
    }
    out->type = TYPE_FNPTR;
    out->idx = type_shape_intern_fnptr(tc->shared_reg, pidxs, pcnt, ridx);
    return true;
  }

  uint32_t sidx = typer__struct_index(tc, s, len);
  if (sidx != UINT32_MAX) {
    out->type = TYPE_STRUCT;
    out->idx = sidx;
    return true;
  }
  return false;
}

/* --- Exact LP64 LE sizeof / alignof & struct layout computation --- */

static bool typer__compute_struct_layout(TyperCtx* tc, uint32_t sidx, SourcePos pos);

static void typer__type_layout(TyperCtx* tc, TypeSpec sp, SourcePos pos,
                               uint32_t* out_size, uint32_t* out_align) {
  switch (sp.type) {
    case TYPE_NIL:   *out_size = 0;  *out_align = 1; return;
    case TYPE_BOOL:
    case TYPE_I8:
    case TYPE_U8:    *out_size = 1;  *out_align = 1; return;
    case TYPE_I16:
    case TYPE_U16:   *out_size = 2;  *out_align = 2; return;
    case TYPE_I32:
    case TYPE_U32:
    case TYPE_F32:   *out_size = 4;  *out_align = 4; return;
    case TYPE_I64:
    case TYPE_U64:
    case TYPE_F64:
    case TYPE_PTR:
    case TYPE_FNPTR: *out_size = 8;  *out_align = 8; return;
    case TYPE_SLICE: *out_size = 16; *out_align = 8; return;
    case TYPE_TYPED_ARR: *out_size = 24; *out_align = 8; return;
    case TYPE_STRUCT:
      if (sp.idx < tc->struct_count && sp.idx >= 2) {
        typer__compute_struct_layout(tc, sp.idx, pos);
        *out_size  = tc->structs[sp.idx].total_size;
        *out_align = tc->structs[sp.idx].alignment;
        return;
      }
      *out_size = 8; *out_align = 8; return;
    case TYPE_BUF: {
      TypeSpec el = typer__decode_idx(tc, sp.idx);
      uint32_t esz = 8, eal = 8;
      typer__type_layout(tc, el, pos, &esz, &eal);
      *out_size = sp.buf_len * esz;
      *out_align = eal;
      return;
    }
    default:
      *out_size = 8; *out_align = 8; return;
  }
}

static bool typer__compute_struct_layout(TyperCtx* tc, uint32_t sidx, SourcePos pos) {
  if (sidx < 2 || sidx >= tc->struct_count) return false;
  TyperStruct* s = &tc->structs[sidx];
  if (s->layout_done) return true;
  if (s->layout_visiting) {
    typer__errorf(tc, pos,
                  "type error: recursive struct '%.*s' has infinite size; use [Ptr %.*s] for indirection",
                  (int)s->name_len, s->name, (int)s->name_len, s->name);
    s->total_size = 8;
    s->alignment = 8;
    s->layout_done = true;
    return false;
  }
  s->layout_visiting = true;
  uint32_t offset = 0;
  uint32_t max_align = 1;
  for (uint8_t i = 0; i < s->field_count; i++) {
    TypeSpec fsp = { (JaclType)s->field_types[i], s->field_struct_idxs[i], s->field_buf_lens[i], 0 };
    uint32_t fsz = 8, fal = 8;
    typer__type_layout(tc, fsp, pos, &fsz, &fal);
    if (fal == 0) fal = 1;
    offset = jacl_align_up(offset, fal);
    s->field_offsets[i] = offset;
    s->field_sizes[i]   = fsz;
    s->field_aligns[i]  = fal;
    offset += fsz;
    if (fal > max_align) max_align = fal;
  }
  s->alignment  = max_align;
  s->total_size = offset == 0 ? 1 : jacl_align_up(offset, max_align);
  s->layout_visiting = false;
  s->layout_done = true;
  return true;
}

/* --- Inline struct registration (from `struct Outer { [struct {i32 x}] inner }`) --- */

static uint32_t typer__register_inline_struct(TyperCtx* tc, const char* type_str,
                                              uint32_t type_len, SourcePos pos) {
  if (type_len < 8 || memcmp(type_str, "struct{", 7) != 0 || type_str[type_len - 1] != '}')
    return UINT32_MAX;
  if (tc->struct_count >= TYPER_MAX_STRUCTS) return UINT32_MAX;
  uint32_t sidx = tc->struct_count++;
  TyperStruct* s = &tc->structs[sidx];
  memset(s, 0, sizeof(*s));
  s->name = type_str;
  s->name_len = type_len;

  /* Format produced by parser__parse_inline_struct_type: "struct{name:type,name:type}" */
  uint32_t i = 7, end = type_len - 1;
  while (i < end && s->field_count < TYPER_MAX_STRUCT_FIELDS) {
    while (i < end && (type_str[i] == ',' || type_str[i] == ' ')) i++;
    if (i >= end) break;
    uint32_t ns = i;
    while (i < end && type_str[i] != ':' && type_str[i] != ',') i++;
    uint32_t nl = i - ns;
    if (i < end && type_str[i] == ':') i++;
    uint32_t ts = i;
    int depth = 0;
    while (i < end && (depth > 0 || type_str[i] != ',')) {
      if (type_str[i] == '{') depth++;
      else if (type_str[i] == '}') depth--;
      i++;
    }
    uint32_t tl = i - ts;
    TypeSpec fsp;
    if (tl >= 8 && memcmp(type_str + ts, "struct{", 7) == 0) {
      uint32_t isidx = typer__register_inline_struct(tc, type_str + ts, tl, pos);
      fsp.type = TYPE_STRUCT; fsp.idx = isidx; fsp.buf_len = 0;
    } else if (!typer__parse_field_type_str(tc, type_str + ts, tl, &fsp) || !is_static_type(fsp.type)) {
      typer__errorf(tc, pos,
                    "type error: struct field '%.*s' cannot have dynamic/GC type; use a flat static type",
                    (int)nl, type_str + ns);
      return UINT32_MAX;
    }
    uint8_t fi = s->field_count++;
    s->field_names[fi]       = type_str + ns;
    s->field_name_lens[fi]   = nl;
    s->field_types[fi]       = (uint8_t)fsp.type;
    s->field_struct_idxs[fi] = fsp.idx;
    s->field_buf_lens[fi]    = fsp.buf_len;
  }
  typer__compute_struct_layout(tc, sidx, pos);
  return sidx;
}

/* --- Pre-pass: register structs, ctx, procs, externs --- */

/* Rewrite `array{N,T}` to `Buf{N,T}` into a stack buffer for Type System v2 layout parsing. */
static void typer__schema_type_to_v2(const char* ft, uint32_t ftl, char* out, size_t cap,
                                     const char** res, uint32_t* res_len) {
  const char* inner = NULL; uint32_t ilen = 0;
  if (schema__split_wrapper(ft, ftl, "array", &inner, &ilen)) {
    uint32_t n = 0; const char* elem = NULL; uint32_t elen = 0;
    if (schema__split_array_args(inner, ilen, &n, &elem, &elen)) {
      char sub_buf[256];
      const char* sub = elem; uint32_t slen = elen;
      typer__schema_type_to_v2(elem, elen, sub_buf, sizeof(sub_buf), &sub, &slen);
      int r = snprintf(out, cap, "Buf{%u,%.*s}", n, (int)slen, sub);
      if (r > 0 && (size_t)r < cap) {
        *res = out;
        *res_len = (uint32_t)r;
        return;
      }
    }
  }
  *res = ft;
  *res_len = ftl;
}

static void typer__register_structs(TyperCtx* tc, AstNode** nodes, uint32_t count) {
  /* Collect all declared schemas and structs for cross-reference & flat checks (#371). */
  schema_reg_init(&tc->schema_reg);
  schema_reg_collect(&tc->schema_reg, nodes, count);

  /* Pass 1: register struct names (and all-flat schema structs) so forward / pointer self-references resolve. */
  uint32_t indices[TYPER_MAX_STRUCTS];
  uint32_t def_map_n = 0;
  AstNode* def_nodes[TYPER_MAX_STRUCTS];

  for (uint32_t i = 0; i < count; i++) {
    AstNode* n = nodes[i];
    if (!n) continue;
    const char* sname = NULL;
    uint32_t sname_len = 0;
    if (n->type == AST_DEFSTRUCT) {
      sname = n->data.defstruct.name;
      sname_len = n->data.defstruct.name_len;
    } else if (n->type == AST_DEFSCHEMA && schema_is_flat_struct(&tc->schema_reg, n)) {
      sname = n->data.defschema.name;
      sname_len = n->data.defschema.name_len;
      n->data.defschema.is_flat = 1;
    } else {
      continue;
    }
    uint32_t existing = typer__struct_index(tc, sname, sname_len);
    uint32_t sidx;
    if (existing != UINT32_MAX && tc->structs[existing].field_count == 0) {
      sidx = existing;
    } else {
      if (tc->struct_count >= TYPER_MAX_STRUCTS) continue;
      sidx = tc->struct_count++;
    }
    TyperStruct* s = &tc->structs[sidx];
    memset(s, 0, sizeof(*s));
    s->name     = sname;
    s->name_len = sname_len;
    n->inferred_type       = TYPE_STRUCT;
    n->inferred_struct_idx = sidx;
    if (def_map_n < TYPER_MAX_STRUCTS) {
      indices[def_map_n]   = sidx;
      def_nodes[def_map_n] = n;
      def_map_n++;
    }
  }

  /* Pass 2: resolve field types & reject non-static/GC fields. */
  for (uint32_t di = 0; di < def_map_n; di++) {
    AstNode* n = def_nodes[di];
    uint32_t sidx = indices[di];
    TyperStruct* s = &tc->structs[sidx];
    bool is_schema = (n->type == AST_DEFSCHEMA);
    uint32_t fc = is_schema ? n->data.defschema.entry_count : n->data.defstruct.field_count;
    if (fc > TYPER_MAX_STRUCT_FIELDS) fc = TYPER_MAX_STRUCT_FIELDS;
    s->field_count = (uint8_t)fc;
    for (uint32_t fi = 0; fi < fc; fi++) {
      const char* fn  = is_schema ? n->data.defschema.entry_names[fi] : n->data.defstruct.field_names[fi];
      uint32_t    fl  = is_schema ? n->data.defschema.entry_name_lens[fi] : n->data.defstruct.field_name_lens[fi];
      const char* ft  = is_schema ? n->data.defschema.entry_types[fi] : n->data.defstruct.field_types[fi];
      uint32_t    ftl = is_schema ? n->data.defschema.entry_type_lens[fi] : n->data.defstruct.field_type_lens[fi];
      char v2_buf[256];
      if (is_schema) {
        typer__schema_type_to_v2(ft, ftl, v2_buf, sizeof(v2_buf), &ft, &ftl);
      }
      s->field_names[fi]     = fn;
      s->field_name_lens[fi] = fl;
      s->field_is_mut[fi]    = (is_schema ? n->data.defschema.entry_mutable[fi] : n->data.defstruct.field_mutable[fi]) != 0;
      s->field_struct_idxs[fi] = UINT32_MAX;
      s->field_buf_lens[fi]    = 0;

      if (ftl >= 8 && memcmp(ft, "struct{", 7) == 0) {
        uint32_t isidx = typer__register_inline_struct(tc, ft, ftl, n->start);
        s->field_types[fi]       = TYPE_STRUCT;
        s->field_struct_idxs[fi] = isidx;
        continue;
      }

      TypeSpec fsp;
      if (!typer__parse_field_type_str(tc, ft, ftl, &fsp)) {
        typer__errorf(tc, n->start,
                      "type error: struct field '%.*s' has unknown or invalid static type '%.*s'",
                      (int)fl, fn, (int)ftl, ft);
        s->field_types[fi] = TYPE_I32;
        continue;
      }
      if (!is_static_type(fsp.type)) {
        typer__errorf(tc, n->start,
                      "type error: struct field '%.*s' cannot have dynamic/GC type '%s'; use a flat static type (or store a dyn map instead)",
                      (int)fl, fn, type_name(fsp.type));
        s->field_types[fi] = TYPE_I32;
        continue;
      }
      s->field_types[fi]       = (uint8_t)fsp.type;
      s->field_struct_idxs[fi] = fsp.idx;
      s->field_buf_lens[fi]    = fsp.buf_len;
    }
  }

  /* Pass 3: compute deterministic LP64 LE layout (detecting recursive cycles). */
  for (uint32_t di = 0; di < def_map_n; di++) {
    typer__compute_struct_layout(tc, indices[di], def_nodes[di]->start);
  }

  /* Pass 4: validate every `schema` declaration resolves to a valid Unir table (#371). */
  for (uint32_t i = 0; i < count; i++) {
    AstNode* n = nodes[i];
    if (!n || n->type != AST_DEFSCHEMA) continue;
    SchemaTable tbl;
    char err[192];
    err[0] = '\0';
    if (!schema_build_table(&tc->schema_reg, n->data.defschema.name, n->data.defschema.name_len,
                            &tbl, err, sizeof(err))) {
      typer__errorf(tc, n->start, "schema error: %s", err[0] ? err : "invalid schema");
    }
  }
}

static uint32_t typer__register_ctx_struct(TyperCtx* tc, AstNode** nodes, uint32_t count,
                                           StructTypeRegistry* seed_registry) {
  TyperStruct* ctx = &tc->structs[1];
  memset(ctx, 0, sizeof(*ctx));
  ctx->name     = "ctx";
  ctx->name_len = 3;
  ctx->is_ctx   = true;

  /* Pre-seed ambient ctx fields from seed_registry if provided. */
  if (seed_registry && seed_registry->ctx_type_idx < seed_registry->count &&
      seed_registry->defs[seed_registry->ctx_type_idx]) {
    StructTypeDef* cd = seed_registry->defs[seed_registry->ctx_type_idx];
    for (uint32_t i = 0; i < cd->field_count && ctx->field_count < TYPER_MAX_STRUCT_FIELDS; i++) {
      uint8_t fi = ctx->field_count++;
      ctx->field_names[fi]       = cd->fields[i].name;
      ctx->field_name_lens[fi]   = cd->fields[i].name_len;
      ctx->field_types[fi]       = (uint8_t)cd->fields[i].type;
      ctx->field_struct_idxs[fi] = cd->fields[i].struct_type_idx;
      ctx->field_is_mut[fi]      = cd->fields[i].is_mutable;
    }
  }

  /* Builtin ambient ctx fields: pwd (str, immut), env (map, immut). */
  bool has_pwd = false, has_env = false;
  for (uint8_t i = 0; i < ctx->field_count; i++) {
    if (ctx->field_name_lens[i] == 3 && memcmp(ctx->field_names[i], "pwd", 3) == 0) has_pwd = true;
    if (ctx->field_name_lens[i] == 3 && memcmp(ctx->field_names[i], "env", 3) == 0) has_env = true;
  }
  if (!has_pwd && ctx->field_count < TYPER_MAX_STRUCT_FIELDS) {
    uint8_t fi = ctx->field_count++;
    ctx->field_names[fi] = "pwd"; ctx->field_name_lens[fi] = 3;
    ctx->field_types[fi] = TYPE_STR; ctx->field_struct_idxs[fi] = UINT32_MAX;
    ctx->field_is_mut[fi] = true;
  }
  if (!has_env && ctx->field_count < TYPER_MAX_STRUCT_FIELDS) {
    uint8_t fi = ctx->field_count++;
    ctx->field_names[fi] = "env"; ctx->field_name_lens[fi] = 3;
    ctx->field_types[fi] = TYPE_MAP; ctx->field_struct_idxs[fi] = UINT32_MAX;
    ctx->field_is_mut[fi] = false;
  }

  /* Register user `ctx [mut] Type name = default` declarations. */
  for (uint32_t i = 0; i < count; i++) {
    AstNode* n = nodes[i];
    if (!n || n->type != AST_CTX_DECL) continue;
    const char* fn = n->data.ctx_decl.field_name;
    uint32_t    fl = n->data.ctx_decl.field_name_len;
    bool dup = false;
    for (uint8_t k = 0; k < ctx->field_count; k++) {
      if (ctx->field_name_lens[k] == fl && memcmp(ctx->field_names[k], fn, fl) == 0) {
        if (n->data.ctx_decl.default_expr != NULL) {
          typer__errorf(tc, n->start, "ctx field '%.*s' already declared", (int)fl, fn);
        }
        dup = true;
        break;
      }
    }
    if (dup || ctx->field_count >= TYPER_MAX_STRUCT_FIELDS) continue;
    TypeSpec fsp;
    if (!typer__parse_field_type_str(tc, n->data.ctx_decl.type_name, n->data.ctx_decl.type_name_len, &fsp)) {
      fsp.type = TYPE_DYN; fsp.idx = UINT32_MAX; fsp.buf_len = 0;
    }
    uint8_t fi = ctx->field_count++;
    ctx->field_names[fi]       = fn;
    ctx->field_name_lens[fi]   = fl;
    ctx->field_types[fi]       = (uint8_t)fsp.type;
    ctx->field_struct_idxs[fi] = fsp.idx;
    ctx->field_buf_lens[fi]    = fsp.buf_len;
    ctx->field_is_mut[fi]      = n->data.ctx_decl.is_mutable != 0;
  }

  /* Builtin host capability ctx fields (#369): always readable via $$name / $ctx->name and
   * overridable via with-ctx. Seeded after user ctx decls so explicit declarations still win. */
  static const char* const cap_fields[] = {
    "clock", "entropy", "fs", "exec", "bin", "resolver",
  };
  for (uint32_t ci = 0; ci < (uint32_t)(sizeof(cap_fields) / sizeof(cap_fields[0])); ci++) {
    const char* cn = cap_fields[ci];
    uint32_t cl = (uint32_t)strlen(cn);
    bool present = false;
    for (uint8_t k = 0; k < ctx->field_count; k++) {
      if (ctx->field_name_lens[k] == cl && memcmp(ctx->field_names[k], cn, cl) == 0) {
        present = true;
        break;
      }
    }
    if (!present && ctx->field_count < TYPER_MAX_STRUCT_FIELDS) {
      uint8_t fi = ctx->field_count++;
      ctx->field_names[fi]       = cn;
      ctx->field_name_lens[fi]   = cl;
      ctx->field_types[fi]       = TYPE_DYN;
      ctx->field_struct_idxs[fi] = UINT32_MAX;
      ctx->field_is_mut[fi]      = false;
    }
  }
  return 1;
}

/* --- Integer width ranges & constant expression evaluation / overflow checking --- */

static bool typer__int_range(JaclType t, int64_t* lo, uint64_t* hi) {
  switch (t) {
    case TYPE_I8:  *lo = INT8_MIN;  *hi = INT8_MAX;   return true;
    case TYPE_U8:  *lo = 0;         *hi = UINT8_MAX;  return true;
    case TYPE_I16: *lo = INT16_MIN; *hi = INT16_MAX;  return true;
    case TYPE_U16: *lo = 0;         *hi = UINT16_MAX; return true;
    case TYPE_I32: *lo = INT32_MIN; *hi = INT32_MAX;  return true;
    case TYPE_U32: *lo = 0;         *hi = UINT32_MAX; return true;
    case TYPE_I64: *lo = INT64_MIN; *hi = INT64_MAX;  return true;
    case TYPE_U64: *lo = 0;         *hi = UINT64_MAX; return true;
    default: return false;
  }
}

static bool typer__big_lit_u64(const AstNode* n, uint64_t* out) {
  if (!n || n->type != AST_LIT_INT) return false;
  if (!n->data.lit_int.big) {
    if (n->data.lit_int.value < 0) return false;
    *out = (uint64_t)n->data.lit_int.value;
    return true;
  }
  uint64_t v = 0;
  for (uint32_t i = 0; i < n->data.lit_int.big_len; i++) {
    char c = n->data.lit_int.big[i];
    if (c < '0' || c > '9') return false;
    uint64_t d = (uint64_t)(c - '0');
    if (v > (UINT64_MAX - d) / 10u) return false;
    v = v * 10u + d;
  }
  *out = v;
  return true;
}

static bool typer__check_lit_range(TyperCtx* tc, AstNode* node, JaclType want) {
  if (!node || node->type != AST_LIT_INT) return true;
  int64_t lo = 0; uint64_t hi = 0;
  if (!typer__int_range(want, &lo, &hi)) return true;
  if (node->data.lit_int.big) {
    uint64_t u = 0;
    if (want == TYPE_U64 && typer__big_lit_u64(node, &u) && u <= hi) return true;
    typer__errorf(tc, node->start, "integer literal out of range for %s", type_name(want));
    return false;
  }
  int64_t v = node->data.lit_int.value;
  if (v < lo || (v >= 0 && (uint64_t)v > hi)) {
    typer__errorf(tc, node->start, "integer literal %" PRId64 " out of range for %s", v, type_name(want));
    return false;
  }
  return true;
}

static bool typer__is_int_const_expr(const AstNode* n) {
  if (!n) return false;
  if (n->type == AST_LIT_INT) return true;
  if (n->type != AST_COMMAND) return false;
  uint16_t hid = n->data.command.head_id;
  if (hid != HEAD_PLUS && hid != HEAD_MINUS && hid != HEAD_STAR &&
      hid != HEAD_SLASH && hid != HEAD_PERCENT) return false;
  if (n->data.command.arg_count == 0) return false;
  for (uint32_t i = 0; i < n->data.command.arg_count; i++) {
    if (!typer__is_int_const_expr(n->data.command.args[i])) return false;
  }
  return true;
}

static bool typer__eval_int_const(TyperCtx* tc, AstNode* n, JaclType want,
                                  int64_t* out_s, uint64_t* out_u, bool* out_is_u) {
  int64_t lo = 0; uint64_t hi = 0;
  if (!typer__int_range(want, &lo, &hi)) return false;
  bool is_u = (want == TYPE_U8 || want == TYPE_U16 || want == TYPE_U32 || want == TYPE_U64);
  if (n->type == AST_LIT_INT) {
    if (!typer__check_lit_range(tc, n, want)) return false;
    n->inferred_type = (uint8_t)want;
    *out_is_u = is_u;
    if (is_u) {
      uint64_t uv = 0;
      if (!typer__big_lit_u64(n, &uv)) return false;
      *out_u = uv; *out_s = (int64_t)uv;
    } else {
      *out_s = n->data.lit_int.value; *out_u = (uint64_t)*out_s;
    }
    return true;
  }
  if (n->type != AST_COMMAND) return false;
  uint16_t hid = n->data.command.head_id;
  uint32_t argc = n->data.command.arg_count;
  if (hid == HEAD_MINUS && argc == 1) {
    int64_t s = 0; uint64_t u = 0; bool iu = false;
    if (!typer__eval_int_const(tc, n->data.command.args[0], want, &s, &u, &iu)) return false;
    if (is_u) {
      if (u != 0) {
        typer__errorf(tc, n->start, "out of range for %s", type_name(want));
        return false;
      }
      *out_u = 0; *out_s = 0; *out_is_u = true;
    } else {
      if (s == INT64_MIN || -s < lo || (-s >= 0 && (uint64_t)(-s) > hi)) {
        typer__errorf(tc, n->start, "out of range for %s", type_name(want));
        return false;
      }
      *out_s = -s; *out_u = (uint64_t)(-s); *out_is_u = false;
    }
    n->inferred_type = (uint8_t)want;
    return true;
  }
  if (argc < 2) return false;
  int64_t as = 0; uint64_t au = 0; bool aiu = false;
  if (!typer__eval_int_const(tc, n->data.command.args[0], want, &as, &au, &aiu)) return false;
  for (uint32_t i = 1; i < argc; i++) {
    int64_t bs = 0; uint64_t bu = 0; bool biu = false;
    if (!typer__eval_int_const(tc, n->data.command.args[i], want, &bs, &bu, &biu)) return false;
    if (is_u) {
      __uint128_t res = 0;
      if (hid == HEAD_PLUS) res = (__uint128_t)au + bu;
      else if (hid == HEAD_MINUS) {
        if (au < bu) {
          typer__errorf(tc, n->start, "out of range for %s", type_name(want));
          return false;
        }
        res = (__uint128_t)au - bu;
      } else if (hid == HEAD_STAR) res = (__uint128_t)au * bu;
      else if (hid == HEAD_SLASH) { if (bu == 0) return false; res = au / bu; }
      else if (hid == HEAD_PERCENT) { if (bu == 0) return false; res = au % bu; }
      if (res > (__uint128_t)hi) {
        typer__errorf(tc, n->start, "out of range for %s", type_name(want));
        return false;
      }
      au = (uint64_t)res; as = (int64_t)au;
    } else {
      __int128 res = 0;
      if (hid == HEAD_PLUS) res = (__int128)as + bs;
      else if (hid == HEAD_MINUS) res = (__int128)as - bs;
      else if (hid == HEAD_STAR) res = (__int128)as * bs;
      else if (hid == HEAD_SLASH) {
        if (bs == 0 || (as == INT64_MIN && bs == -1)) {
          typer__errorf(tc, n->start, "out of range for %s", type_name(want));
          return false;
        }
        res = (__int128)as / bs;
      } else if (hid == HEAD_PERCENT) {
        if (bs == 0) return false;
        res = (as == INT64_MIN && bs == -1) ? 0 : (__int128)as % bs;
      }
      if (res < (__int128)lo || res > (__int128)hi) {
        typer__errorf(tc, n->start, "out of range for %s", type_name(want));
        return false;
      }
      as = (int64_t)res; au = (uint64_t)as;
    }
  }
  *out_s = as; *out_u = au; *out_is_u = is_u;
  n->inferred_type = (uint8_t)want;
  return true;
}

static JaclType typer__retype_literal(TyperCtx* tc, AstNode* v, JaclType want) {
  if (!v) return TYPE_DYN;
  if (v->type == AST_LIT_INT && is_int_type(want)) {
    if (typer__check_lit_range(tc, v, want)) v->inferred_type = (uint8_t)want;
    return (JaclType)v->inferred_type;
  }
  if (v->type == AST_LIT_FLOAT && is_float_type(want)) {
    v->inferred_type = (uint8_t)want;
    return want;
  }
  if (is_int_type(want) && typer__is_int_const_expr(v)) {
    int64_t s = 0; uint64_t u = 0; bool iu = false;
    (void)typer__eval_int_const(tc, v, want, &s, &u, &iu);
    return (JaclType)v->inferred_type;
  }
  return (JaclType)v->inferred_type;
}

/* --- Generator yield detection --- */

static bool typer__body_yields(const AstNode* node) {
  if (!node) return false;
  switch (node->type) {
    case AST_BLOCK:
      for (uint32_t i = 0; i < node->data.block.count; i++)
        if (typer__body_yields(node->data.block.commands[i])) return true;
      return false;
    case AST_COMMAND:
      if (node->data.command.head_id == HEAD_PROC) return false; /* nested proc has its own scope */
      if (node->data.command.head_id == HEAD_YIELD) return true;
      if (typer__body_yields(node->data.command.head)) return true;
      for (uint32_t i = 0; i < node->data.command.arg_count; i++)
        if (typer__body_yields(node->data.command.args[i])) return true;
      return false;
    default: return false;
  }
}

static bool typer__body_suspends(const AstNode* node) {
  if (!node) return false;
  switch (node->type) {
    case AST_BLOCK:
      for (uint32_t i = 0; i < node->data.block.count; i++)
        if (typer__body_suspends(node->data.block.commands[i])) return true;
      return false;
    case AST_RETURN:
      return typer__body_suspends(node->data.return_stmt.value);
    case AST_COMMAND: {
      uint16_t hid = node->data.command.head_id;
      if (hid == HEAD_PROC) return false; /* nested proc has its own scope */
      if (hid == HEAD_YIELD || hid == HEAD_AWAIT || hid == HEAD_PARALLEL || hid == HEAD_RACE)
        return true;
      if (typer__body_suspends(node->data.command.head)) return true;
      for (uint32_t i = 0; i < node->data.command.arg_count; i++)
        if (typer__body_suspends(node->data.command.args[i])) return true;
      return false;
    }
    default: return false;
  }
}

#endif /* TYPER_LAYOUT_C */
