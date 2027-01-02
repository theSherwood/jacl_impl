/*
 * JACL Type System v2 — Clean-Sheet Type Checker & Inference Pass
 *
 * Replaces the 8.6k LOC v1 typer with a flat, orthogonal 2-world checker
 * matching docs/TYPE_SYSTEM_V2.md (#337, #210, #340, #94):
 *   - Dynamic world (`dyn`): tagged GC values (JaclVal), untyped vec/map/closures.
 *   - Static C-ABI flat world: scalars (i8..u64, f32, f64, bool), flat LP64 LE
 *     structs, [Buf N T], [Ptr T], [Slice T], [Arr T], [FnPtr {P...} R].
 *   - Explicit border: zero implicit boxing/unboxing; requires [box]/[unbox]/[to].
 *   - Zero erased types: [Vec T], [Map K V], [Proc ...], [Box T], [Future T] are
 *     rejected at compile time with clear migration diagnostics.
 */

#ifndef TYPER_C
#define TYPER_C

static void typer__infer_node(TyperCtx* tc, AstNode* node);

/* --- Struct field lookup helper --- */

static int typer__struct_find_field(const TyperStruct* s, const char* name, uint32_t len) {
  if (!s || !name || len == 0) return -1;
  for (uint8_t i = 0; i < s->field_count; i++) {
    if (s->field_name_lens[i] == len && memcmp(s->field_names[i], name, len) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static bool typer__is_wide_scalar(JaclType t) {
  return t == TYPE_I64 || t == TYPE_U64 || t == TYPE_F64;
}

static const char* typer__op_verb(uint16_t hid) {
  switch (hid) {
    case HEAD_PLUS: case HEAD_PLUS_PCT:   return "add";
    case HEAD_MINUS: case HEAD_MINUS_PCT: return "subtract";
    case HEAD_STAR: case HEAD_STAR_PCT:   return "multiply";
    case HEAD_SLASH:                      return "divide";
    case HEAD_PERCENT:                    return "modulo";
    default:                              return "compare";
  }
}

/* Format a short human-readable name for a TypeSpec (for diagnostics). */
static void typer__format_spec(const TyperCtx* tc, TypeSpec sp, char* buf, size_t cap) {
  if (sp.type == TYPE_STRUCT && sp.idx < tc->struct_count && sp.idx >= 2) {
    snprintf(buf, cap, "%.*s", (int)tc->structs[sp.idx].name_len, tc->structs[sp.idx].name);
  } else if (sp.type == TYPE_BUF) {
    char inner[64];
    typer__format_spec(tc, typer__decode_idx(tc, sp.idx), inner, sizeof(inner));
    snprintf(buf, cap, "[Buf %u %s]", sp.buf_len, inner);
  } else if (sp.type == TYPE_PTR) {
    char inner[64];
    typer__format_spec(tc, typer__decode_idx(tc, sp.idx), inner, sizeof(inner));
    snprintf(buf, cap, "[Ptr %s]", inner);
  } else if (sp.type == TYPE_SLICE) {
    char inner[64];
    typer__format_spec(tc, typer__decode_idx(tc, sp.idx), inner, sizeof(inner));
    snprintf(buf, cap, "[Slice %s]", inner);
  } else if (sp.type == TYPE_TYPED_ARR) {
    char inner[64];
    typer__format_spec(tc, typer__decode_idx(tc, sp.idx), inner, sizeof(inner));
    snprintf(buf, cap, "[Arr %s]", inner);
  } else {
    snprintf(buf, cap, "%s", type_name(sp.type));
  }
}

/* Check whether an expression `expr` (already inferred) can be assigned to `want`.
 * Retypes integer/float literals & int const exprs when `want` is a static numeric type. */
static bool typer__check_value_compat(TyperCtx* tc, TypeSpec want, AstNode* expr,
                                      const char* ctx_name, uint32_t ctx_name_len) {
  if (!expr || want.type == TYPE_DYN) return true;
  JaclType actual = typer__retype_literal(tc, expr, want.type);
  if (actual == TYPE_DYN) {
    /* Allow nil for pointer/dyn/optional contexts only when want is dyn; otherwise refuse dyn -> static. */
    char msg[256];
    if (ctx_name && ctx_name_len > 0) {
      jacl_format_assign_dyn_named(msg, sizeof(msg), want.type, ctx_name, ctx_name_len);
    } else {
      jacl_format_assign_dyn_unnamed(msg, sizeof(msg), want.type);
    }
    typer__error(tc, expr->start.line, expr->start.column, msg);
    return false;
  }
  if (actual != want.type) {
    /* C-style array-to-pointer decay: [Buf N T] decays to [Ptr T] when element == pointee. */
    if (want.type == TYPE_PTR && actual == TYPE_BUF) {
      if (want.idx != UINT32_MAX && expr->inferred_struct_idx != UINT32_MAX &&
          expr->inferred_struct_idx != want.idx) {
        char msg[256];
        jacl_format_ptr_assign_pointee_mismatch(msg, sizeof(msg),
                                                ctx_name ? ctx_name : "ptr",
                                                ctx_name ? ctx_name_len : 3);
        typer__error(tc, expr->start.line, expr->start.column, msg);
        return false;
      }
      return true;
    }
    /* Non-capturing top-level proc decays to [FnPtr {P...} R]. */
    if (want.type == TYPE_FNPTR && actual == TYPE_CLOSURE && expr->type == AST_VAR_REF) {
      const TyperProc* fp = typer__find_proc(tc, expr->data.var_ref.name,
                                             expr->data.var_ref.length);
      if (fp) {
        expr->inferred_type       = TYPE_FNPTR;
        expr->inferred_struct_idx = want.idx;
        return true;
      }
    }
    char msg[256];
    if (ctx_name && ctx_name_len > 0) {
      jacl_format_assign_mismatch(msg, sizeof(msg), want.type, actual, ctx_name, ctx_name_len);
    } else {
      snprintf(msg, sizeof(msg), "type error: cannot assign %s to %s",
               type_name(actual), type_name(want.type));
    }
    typer__error(tc, expr->start.line, expr->start.column, msg);
    return false;
  }
  if (want.type == TYPE_STRUCT && want.idx != UINT32_MAX &&
      expr->inferred_struct_idx != UINT32_MAX && expr->inferred_struct_idx != want.idx) {
    const TyperStruct* ws = &tc->structs[want.idx];
    const TyperStruct* gs = &tc->structs[expr->inferred_struct_idx];
    bool inline_match = false;
    if (ws->name_len >= 7 && memcmp(ws->name, "struct{", 7) == 0 &&
        ws->field_count == gs->field_count) {
      inline_match = true;
      for (uint8_t fi = 0; fi < ws->field_count; fi++) {
        if (ws->field_types[fi] != gs->field_types[fi] ||
            ws->field_name_lens[fi] != gs->field_name_lens[fi] ||
            memcmp(ws->field_names[fi], gs->field_names[fi], ws->field_name_lens[fi]) != 0) {
          inline_match = false; break;
        }
      }
    }
    if (!inline_match) {
      typer__errorf(tc, expr->start,
                    "type error: struct type mismatch (expected '%.*s', got '%.*s')",
                    (int)ws->name_len, ws->name, (int)gs->name_len, gs->name);
      return false;
    }
  }
  if (want.type == TYPE_PTR && want.idx != UINT32_MAX &&
      expr->inferred_struct_idx != UINT32_MAX && expr->inferred_struct_idx != want.idx) {
    char msg[256];
    jacl_format_ptr_assign_pointee_mismatch(msg, sizeof(msg),
                                            ctx_name ? ctx_name : "ptr",
                                            ctx_name ? ctx_name_len : 3);
    typer__error(tc, expr->start.line, expr->start.column, msg);
    return false;
  }
  if (want.type == TYPE_BUF) {
    if (want.buf_len > 0 && expr->inferred_buf_len > 0 && want.buf_len != expr->inferred_buf_len) {
      typer__errorf(tc, expr->start,
                    "type error: [Buf] constructor length must match (expected %u, got %u)",
                    want.buf_len, expr->inferred_buf_len);
      return false;
    }
    if (want.idx != UINT32_MAX && expr->inferred_struct_idx != UINT32_MAX &&
        want.idx != expr->inferred_struct_idx) {
      typer__errorf(tc, expr->start, "type error: [Buf] element type mismatch");
      return false;
    }
  }
  if ((want.type == TYPE_SLICE || want.type == TYPE_TYPED_ARR) &&
      want.idx != UINT32_MAX && expr->inferred_struct_idx != UINT32_MAX &&
      want.idx != expr->inferred_struct_idx) {
    typer__errorf(tc, expr->start, "type error: element type mismatch for %s", type_name(want.type));
    return false;
  }
  if (want.type == TYPE_FNPTR && want.idx != UINT32_MAX &&
      expr->inferred_struct_idx != UINT32_MAX && expr->inferred_struct_idx != want.idx) {
    typer__errorf(tc, expr->start, "type error: [FnPtr] signature mismatch");
    return false;
  }
  return true;
}

/* --- Parse proc parameter block `{i32 a, [Ptr Point] p, ..rest}` --- */

static uint32_t typer__parse_proc_params(TyperCtx* tc, AstNode* params_blk,
                                         const char** out_names, uint32_t* out_name_lens,
                                         TypeSpec* out_specs, bool* out_variadic,
                                         bool check_byval_cap, bool is_extern) {
  if (out_variadic) *out_variadic = false;
  if (!params_blk) return 0;

  /* Flatten parameter AST into a linear token/node array.
   * parser__parse_proc_params() returns an AST_COMMAND (with head == "" and
   * arg_count == 0 for empty `{}`), while bracketed/macro forms may pass an AST_BLOCK. */
  AstNode* parts[TYPER_MAX_PROC_PARAMS * 3];
  uint32_t nparts = 0;
  if (params_blk->type == AST_COMMAND) {
    AstNode* h = params_blk->data.command.head;
    if (h && !(h->type == AST_LIT_STRING && h->data.lit_string.length == 0 &&
               params_blk->data.command.arg_count == 0)) {
      parts[nparts++] = h;
    }
    for (uint32_t k = 0; k < params_blk->data.command.arg_count && nparts < TYPER_MAX_PROC_PARAMS * 3; k++) {
      parts[nparts++] = params_blk->data.command.args[k];
    }
  } else if (params_blk->type == AST_BLOCK) {
    for (uint32_t bi = 0; bi < params_blk->data.block.count && nparts < TYPER_MAX_PROC_PARAMS * 3; bi++) {
      AstNode* item = params_blk->data.block.commands[bi];
      if (!item) continue;
      if (item->type == AST_COMMAND) {
        if (item->data.command.head) parts[nparts++] = item->data.command.head;
        for (uint32_t k = 0; k < item->data.command.arg_count && nparts < TYPER_MAX_PROC_PARAMS * 3; k++)
          parts[nparts++] = item->data.command.args[k];
      } else {
        parts[nparts++] = item;
      }
    }
  } else {
    return 0;
  }

  uint32_t pcount = 0;
  uint32_t i = 0;
  while (i < nparts && pcount < TYPER_MAX_PROC_PARAMS) {
    AstNode* tok = parts[i];
    /* Rest parameter: ..rest (AST_SPREAD) */
    if (tok->type == AST_SPREAD && tok->data.spread.expr &&
        tok->data.spread.expr->type == AST_LIT_STRING) {
      if (out_variadic) *out_variadic = true;
      out_names[pcount]     = tok->data.spread.expr->data.lit_string.value;
      out_name_lens[pcount] = tok->data.spread.expr->data.lit_string.length;
      out_specs[pcount]     = (TypeSpec){ TYPE_VEC, UINT32_MAX, 0, 0 };
      pcount++;
      i++;
      continue;
    }
    if (tok->type == AST_LIT_STRING && tok->data.lit_string.length == 2 &&
        memcmp(tok->data.lit_string.value, "..", 2) == 0 && i + 1 < nparts &&
        parts[i + 1]->type == AST_LIT_STRING) {
      if (out_variadic) *out_variadic = true;
      out_names[pcount]     = parts[i + 1]->data.lit_string.value;
      out_name_lens[pcount] = parts[i + 1]->data.lit_string.length;
      out_specs[pcount]     = (TypeSpec){ TYPE_VEC, UINT32_MAX, 0, 0 };
      pcount++;
      i += 2;
      continue;
    }

    /* Skip optional '&' by-ref marker if present before name. */
    if (tok->type == AST_LIT_STRING && tok->data.lit_string.length == 1 &&
        tok->data.lit_string.value[0] == '&') {
      i++;
      continue;
    }

    /* Check if `tok` is a type specifier followed by a param name. */
    if (i + 1 < nparts && parts[i + 1]->type == AST_LIT_STRING) {
      if (tok->type == AST_COMMAND && typer__check_retired_compound(tc, tok)) {
        out_names[pcount]     = parts[i + 1]->data.lit_string.value;
        out_name_lens[pcount] = parts[i + 1]->data.lit_string.length;
        out_specs[pcount]     = (TypeSpec){ TYPE_DYN, UINT32_MAX, 0, 0 };
        pcount++;
        i += 2;
        continue;
      }
      TypeSpec sp;
      if (typer__parse_type_node(tc, tok, &sp, true)) {
        if (check_byval_cap && sp.type == TYPE_BUF) {
          uint32_t sz = 0, al = 0;
          typer__type_layout(tc, sp, tok->start, &sz, &al);
          if (sz > 256) {
            typer__errorf(tc, tok->start,
                          "type error: [Buf] parameter by-value size %u bytes exceeds 256-byte cap; pass [Ptr ...] or [Slice ...]",
                          sz);
          }
        }
        out_names[pcount]     = parts[i + 1]->data.lit_string.value;
        out_name_lens[pcount] = parts[i + 1]->data.lit_string.length;
        out_specs[pcount]     = sp;
        pcount++;
        i += 2;
        continue;
      }
    }

    /* Untyped parameter: bare name. */
    if (tok->type == AST_LIT_STRING && tok->data.lit_string.length > 0) {
      if (is_extern) {
        typer__errorf(tc, tok->start,
                      "extern: param '%.*s' needs the C type it crosses as",
                      (int)tok->data.lit_string.length, tok->data.lit_string.value);
      }
      out_names[pcount]     = tok->data.lit_string.value;
      out_name_lens[pcount] = tok->data.lit_string.length;
      out_specs[pcount]     = (TypeSpec){ TYPE_DYN, UINT32_MAX, 0, 0 };
      pcount++;
    }
    i++;
  }
  return pcount;
}

/* --- Pre-pass: register top-level procs & externs --- */

static bool typer__is_param_list_node(AstNode* n) {
  return n && (n->type == AST_COMMAND || n->type == AST_BLOCK);
}

static void typer__register_one_proc(TyperCtx* tc, AstNode* node) {
  if (!node || node->type != AST_COMMAND) return;
  uint16_t hid = node->data.command.head_id;
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;

  if (hid == HEAD_PROC) {
    /* Named proc: proc name {params} [RetType] {body} (argc == 3 or 4, name non-empty) */
    if (argc < 3 || argc > 4 || args[0]->type != AST_LIT_STRING ||
        args[0]->data.lit_string.length == 0 || !typer__is_param_list_node(args[1]))
      return;
    if (tc->proc_count >= TYPER_MAX_PROCS) return;
    TyperProc* p = &tc->procs[tc->proc_count++];
    memset(p, 0, sizeof(*p));
    p->name              = args[0]->data.lit_string.value;
    p->name_len          = args[0]->data.lit_string.length;
    p->return_type       = TYPE_DYN;
    p->return_struct_idx = UINT32_MAX;

    const char* pnames[TYPER_MAX_PROC_PARAMS];
    uint32_t    plens[TYPER_MAX_PROC_PARAMS];
    TypeSpec    pspecs[TYPER_MAX_PROC_PARAMS];
    bool        variadic = false;
    uint32_t    pc = typer__parse_proc_params(tc, args[1], pnames, plens, pspecs,
                                              &variadic, /*check_byval_cap=*/true, false);
    p->param_count       = (uint8_t)pc;
    p->is_variadic       = variadic;
    p->fixed_param_count = variadic && pc > 0 ? (uint8_t)(pc - 1) : (uint8_t)pc;
    for (uint32_t i = 0; i < pc; i++) {
      p->param_types[i]       = (uint8_t)pspecs[i].type;
      p->param_struct_idxs[i] = pspecs[i].idx;
      p->param_buf_lens[i]    = pspecs[i].buf_len;
    }

    AstNode* body = (argc == 4) ? args[3] : args[2];
    p->is_generator = typer__body_yields(body);
    if (argc == 4) {
      TypeSpec rspec;
      if (typer__parse_type_node(tc, args[2], &rspec, true)) {
        p->return_type       = (uint8_t)rspec.type;
        p->return_struct_idx = rspec.idx;
        p->return_buf_len    = rspec.buf_len;
      }
    } else if (p->is_generator) {
      p->return_type = TYPE_STREAM;
    }
    return;
  }

  if (hid == HEAD_EXTERN) {
    /* extern name {T1 p1, ...} [RetType] (argc == 2 or 3) */
    if (argc < 2 || argc > 3 || args[0]->type != AST_LIT_STRING ||
        !typer__is_param_list_node(args[1]))
      return;
    if (tc->proc_count >= TYPER_MAX_PROCS) return;
    TyperProc* p = &tc->procs[tc->proc_count++];
    memset(p, 0, sizeof(*p));
    p->name              = args[0]->data.lit_string.value;
    p->name_len          = args[0]->data.lit_string.length;
    p->return_type       = TYPE_I32;
    p->return_struct_idx = UINT32_MAX;
    p->is_extern         = true;

    const char* pnames[TYPER_MAX_PROC_PARAMS];
    uint32_t    plens[TYPER_MAX_PROC_PARAMS];
    TypeSpec    pspecs[TYPER_MAX_PROC_PARAMS];
    bool        variadic = false;
    uint32_t    pc = typer__parse_proc_params(tc, args[1], pnames, plens, pspecs,
                                              &variadic, false, /*is_extern=*/true);
    p->param_count       = (uint8_t)pc;
    p->fixed_param_count = (uint8_t)pc;
    for (uint32_t i = 0; i < pc; i++) {
      p->param_types[i]       = (uint8_t)pspecs[i].type;
      p->param_struct_idxs[i] = pspecs[i].idx;
      p->param_buf_lens[i]    = pspecs[i].buf_len;
    }
    if (argc == 3) {
      TypeSpec rspec;
      if (typer__parse_type_node(tc, args[2], &rspec, true)) {
        p->return_type       = (uint8_t)rspec.type;
        p->return_struct_idx = rspec.idx;
        p->return_buf_len    = rspec.buf_len;
      }
    }
  }
}

static void typer__register_procs(TyperCtx* tc, AstNode** nodes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    typer__register_one_proc(tc, nodes[i]);
  }
}

/* --- Generator tail validation --- */

static bool typer__stmt_is_control_or_void(const AstNode* stmt) {
  if (!stmt) return true;
  if (stmt->type == AST_BREAK || stmt->type == AST_CONTINUE || stmt->type == AST_RETURN ||
      stmt->type == AST_DEFSTRUCT || stmt->type == AST_DEFSCHEMA ||
      stmt->type == AST_DEFMACRO || stmt->type == AST_CTX_DECL)
    return true;
  if (stmt->type != AST_COMMAND) return false;
  uint16_t hid = stmt->data.command.head_id;
  return hid == HEAD_DEF || hid == HEAD_MUT || hid == HEAD_SET ||
         hid == HEAD_YIELD || hid == HEAD_WHILE || hid == HEAD_FOR ||
         hid == HEAD_PRINT || hid == HEAD_PROC || hid == HEAD_EXTERN ||
         hid == HEAD_OUTPUT || hid == HEAD_ASSERT_TYPE;
}

static void typer__check_gen_tail(TyperCtx* tc, const AstNode* stmt) {
  if (!stmt || typer__stmt_is_control_or_void(stmt)) return;
  if (stmt->type == AST_RETURN && stmt->data.return_stmt.value == NULL) return;
  if (stmt->type == AST_BLOCK) {
    if (stmt->data.block.count > 0 && !stmt->data.block.trailing_semi) {
      typer__check_gen_tail(tc, stmt->data.block.commands[stmt->data.block.count - 1]);
    }
    return;
  }
  if (stmt->type == AST_COMMAND) {
    uint16_t hid = stmt->data.command.head_id;
    uint32_t argc = stmt->data.command.arg_count;
    AstNode** args = stmt->data.command.args;
    if (hid == HEAD_RETURN && argc == 0) return;
    if (hid == HEAD_IF) {
      /* One-armed `if cond { body }` produces nil, so do not descend into its body. */
      bool has_else = (argc == 3 && args[1]->type == AST_BLOCK && args[2]->type == AST_BLOCK);
      for (uint32_t i = 0; i < argc; i++) {
        if (typer__word_eq(args[i], "else", 4)) has_else = true;
      }
      if (!has_else) return;
      for (uint32_t i = 1; i < argc; i++) {
        if (args[i]->type == AST_BLOCK) typer__check_gen_tail(tc, args[i]);
      }
      return;
    }
    if (hid == HEAD_TRY && argc >= 1) {
      typer__check_gen_tail(tc, args[0]);
      if (argc >= 3) typer__check_gen_tail(tc, args[2]);
      return;
    }
    if (hid == HEAD_WITH_CTX && argc >= 2) {
      typer__check_gen_tail(tc, args[argc - 1]);
      return;
    }
  }
  typer__errorf(tc, stmt->start, "generator tail expression produces a value");
}

/* --- Builtin arity check table --- */

static bool typer__has_spread_arg(const AstNode* node) {
  if (!node || node->type != AST_COMMAND) return false;
  for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
    if (node->data.command.args[i] && node->data.command.args[i]->type == AST_SPREAD) return true;
  }
  return false;
}

static bool typer__check_builtin_arity(TyperCtx* tc, AstNode* node, uint16_t hid, uint32_t argc) {
  if (typer__has_spread_arg(node)) return true;
  static const struct { uint16_t hid; const char* name; int8_t min; int8_t max; } table[] = {
    { HEAD_PLUS,        "+",          1, -1 },
    { HEAD_MINUS,       "-",          1, -1 },
    { HEAD_STAR,        "*",          1, -1 },
    { HEAD_SLASH,       "/",          2, -1 },
    { HEAD_PERCENT,     "%",          2,  2 },
    { HEAD_PLUS_PCT,    "+%",         2, -1 },
    { HEAD_MINUS_PCT,   "-%",         2, -1 },
    { HEAD_STAR_PCT,    "*%",         2, -1 },
    { HEAD_LT,          "<",          2,  2 },
    { HEAD_LE,          "<=",         2,  2 },
    { HEAD_GT,          ">",          2,  2 },
    { HEAD_GE,          ">=",         2,  2 },
    { HEAD_EQ_EQ,       "==",         2,  2 },
    { HEAD_BANG_EQ,     "!=",         2,  2 },
    { HEAD_VEC_GET,     "vec-get",    2,  2 },
    { HEAD_VEC_LEN,     "vec-len",    1,  1 },
    { HEAD_VEC_PUSH,    "vec-push",   2,  2 },
    { HEAD_VEC_SET,     "vec-set",    3,  3 },
    { HEAD_VEC_CONCAT,  "vec-concat", 2,  2 },
    { HEAD_VEC_SLICE,   "vec-slice",  3,  3 },
    { HEAD_MAP_GET,     "map-get",    2,  3 },
    { HEAD_MAP_HAS,     "map-has",    2,  2 },
    { HEAD_MAP_LEN,     "map-len",    1,  1 },
    { HEAD_MAP_SET,     "map-set",    3,  3 },
    { HEAD_MAP_REMOVE,  "map-remove", 2,  2 },
    { HEAD_MAP_KEYS,    "map-keys",   1,  1 },
    { HEAD_MAP_VALS,    "map-vals",   1,  1 },
    { HEAD_ARR_GET,     "arr-get",    2,  2 },
    { HEAD_ARR_SET,     "arr-set",    3,  3 },
    { HEAD_ARR_PUSH,    "arr-push",   2,  2 },
    { HEAD_ARR_POP,     "arr-pop",    1,  1 },
    { HEAD_ARR_LEN,     "arr-len",    1,  1 },
    { HEAD_BUF_LEN,     "buf-len",    1,  1 },
    { HEAD_BUF_GET,     "buf-get",    2,  2 },
    { HEAD_BUF_SET,     "buf-set",    3,  3 },
    { HEAD_BUF_UGET,    "buf-unchecked-get", 2, 2 },
    { HEAD_BUF_USET,    "buf-unchecked-set", 3, 3 },
    { HEAD_SLICE_LEN,   "slice-len",  1,  1 },
    { HEAD_SLICE_GET,   "slice-get",  2,  2 },
    { HEAD_SLICE_SET,   "slice-set",  3,  3 },
    { HEAD_AS_SLICE,    "as-slice",   1,  1 },
    { HEAD_SIZEOF,      "sizeof",     1,  1 },
    { HEAD_ALIGNOF,     "alignof",    1,  1 },
    { HEAD_OUTPUT,      "output",     1,  1 },
    { HEAD_FRAME_VIEW,  "frame-view", 2,  2 },
    { HEAD_SCHEMA_OF,   "schema-of",  1,  1 },
    { HEAD_SCHEMA_DESC, "schema-desc",1,  1 },
    { HEAD_SCHEMA_INFO, "schema-info",1,  1 },
    { HEAD_CAP_P,       "cap?",       1,  1 },
    { HEAD_TRANSFORM,   "transform",  2,  2 },
    { HEAD_FILTER,      "filter",     2,  2 },
    { HEAD_TRY,         "try",        3,  3 },
    { HEAD_DECIMAL,     "decimal",    1,  2 },
    { HEAD_DECIMAL64,   "decimal64",  1,  2 },
    { HEAD_DECIMAL128,  "decimal128", 1,  2 },
    { HEAD_DECIMAL_Q,   "decimal?",   1,  1 },
    { HEAD_DEC_SCALE,   "dec-scale",  1,  1 },
    { HEAD_DEC_WIDTH,   "dec-width",  1,  1 },
    { HEAD_DEC_UNSCALED,"dec-unscaled",1, 1 },
    { HEAD_DEC_BYTES,   "dec-bytes",  1,  1 },
    { HEAD_DEC_ADD,     "dec-add",    2,  2 },
    { HEAD_DEC_SUB,     "dec-sub",    2,  2 },
    { HEAD_DEC_MUL,     "dec-mul",    2,  2 },
    { HEAD_DEC_DIV,     "dec-div",    2,  3 },
    { HEAD_DEC_CMP,     "dec-cmp",    2,  2 },
    { HEAD_DD_SCOPE,            "dd-scope",            0,  0 },
    { HEAD_DD_CLOSE,            "dd-close",            1,  1 },
    { HEAD_DD_INPUT,            "dd-input",            1,  2 },
    { HEAD_DD_INPUT_SUMMARY,    "dd-input-summary",    2,  4 },
    { HEAD_DD_PUSH,             "dd-push",             4,  4 },
    { HEAD_DD_ARRANGE,          "dd-arrange",          4,  4 },
    { HEAD_DD_PROJECT,          "dd-project",          3,  4 },
    { HEAD_DD_DISTINCT,         "dd-distinct",         2,  2 },
    { HEAD_DD_CONCAT,           "dd-concat",           3,  3 },
    { HEAD_DD_JOIN,             "dd-join",             4,  5 },
    { HEAD_DD_ANTIJOIN,         "dd-antijoin",         5,  5 },
    { HEAD_DD_ITERATE,          "dd-iterate",          4,  5 },
    { HEAD_DD_REDUCE,           "dd-reduce",           4,  5 },
    { HEAD_DD_SINK_MAP,         "dd-sink-map",         2,  2 },
    { HEAD_DD_SINK_PINMAP,      "dd-sink-pinmap",      2,  3 },
    { HEAD_DD_SINK_ANNOTATIONS, "dd-sink-annotations", 2,  2 },
    { HEAD_DD_SINK_FORBID,      "dd-sink-forbid",      3,  3 },
    { HEAD_DD_STEP,             "dd-step",             3,  3 },
    { HEAD_DD_POLL,             "dd-poll",             2,  2 },
    { HEAD_DD_CURSOR,           "dd-cursor",           2,  2 },
    { HEAD_DD_PINMAP_ROW,       "dd-pinmap-row",       3,  3 },
    { HEAD_DD_ROW_VIEW,         "dd-row-view",         2,  2 },
    { HEAD_DD_SCHEMA_FIELDS,    "dd-schema-fields",    1,  1 },
    { HEAD_COMPOSITION,         "composition",         2,  2 },
    { HEAD_LOGIC,               "logic",               2,  2 },
    { HEAD_QUERY_AT,            "query-at",            2,  2 },
    { HEAD_WHY,                 "why",                 3,  3 },
    { HEAD_WHAT_IF,             "what-if",             2,  3 },
    { HEAD_SOLVE,               "solve",               1,  1 },
    { HEAD_COMPILE_DD_NODE,     "compile-dd-node",     2,  2 },
  };
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (table[i].hid != hid) continue;
    if ((int)argc < table[i].min || (table[i].max >= 0 && (int)argc > table[i].max)) {
      if (table[i].min == table[i].max) {
        typer__errorf(tc, node->start, "builtin '%s' expects %d argument%s but got %u",
                      table[i].name, (int)table[i].min, table[i].min == 1 ? "" : "s", argc);
      } else {
        typer__errorf(tc, node->start, "builtin '%s' expects %d arguments but got %u",
                      table[i].name, (int)table[i].min, argc);
      }
      return false;
    }
    return true;
  }
  if (hid == HEAD_MAP && (argc % 2) != 0) {
    typer__errorf(tc, node->start, "builtin 'map' expects an even number of arguments but got %u", argc);
    return false;
  }
  return true;
}

/* --- Check dyn-collection border (no bare structs or wide unboxed scalars in dyn vec/map/arr) --- */

static void typer__check_dyn_collection_elem(TyperCtx* tc, AstNode* elem, const char* kind) {
  if (!elem) return;
  JaclType t = (JaclType)elem->inferred_type;
  if (t == TYPE_STRUCT) {
    typer__errorf(tc, elem->start, "cannot store bare struct in dyn %s; use [box ...] to box it", kind);
  } else if (t == TYPE_BUF || t == TYPE_SLICE || t == TYPE_PTR ||
             t == TYPE_TYPED_ARR || t == TYPE_FNPTR) {
    typer__errorf(tc, elem->start, "cannot store static %s in dyn %s; use [box ...] to box it",
                  type_name(t), kind);
  } else if (typer__is_wide_scalar(t)) {
    typer__errorf(tc, elem->start, "cannot store unboxed %s in dyn %s; use [box ...] to box it",
                  type_name(t), kind);
  }
}

/* --- Handle def / mut --- */

static void typer__handle_def_mut(TyperCtx* tc, AstNode* node, bool is_mut) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  node->inferred_type = TYPE_NIL;
  if (argc < 2) return;

  /* Uninitialized buffer binding: `def [Buf N T] name` (argc == 2, args[0] is [Buf ...]). */
  if (argc == 2 && args[0]->type == AST_COMMAND && args[1]->type == AST_LIT_STRING) {
    AstNode* h = args[0]->data.command.head;
    if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 3 &&
        memcmp(h->data.lit_string.value, "Buf", 3) == 0) {
      TypeSpec decl = { TYPE_DYN, UINT32_MAX, 0, 0 };
      if (typer__parse_type_node(tc, args[0], &decl, true)) {
        args[1]->inferred_type          = (uint8_t)decl.type;
        args[1]->inferred_struct_idx    = decl.idx;
        args[1]->inferred_buf_len       = decl.buf_len;
        args[1]->inferred_buf_inner_len = decl.buf_inner_len;
        typer__scope_add_full(tc, args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                              args[1]->scope_mark, decl.type, decl.idx, decl.buf_len,
                              decl.buf_inner_len, is_mut, false);
      }
      return;
    }
  }

  /* Check whether args[0] is a type annotation (argc == 3). */
  bool has_type = (argc >= 3);
  TypeSpec decl = { TYPE_DYN, UINT32_MAX, 0, 0 };
  AstNode* name_node = has_type ? args[1] : args[0];
  AstNode* val_node  = has_type ? args[2] : args[1];

  if (has_type) {
    if (args[0]->type == AST_COMMAND && typer__check_retired_compound(tc, args[0])) {
      typer__infer_node(tc, val_node);
      return;
    }
    if (!typer__parse_type_node(tc, args[0], &decl, true)) {
      if (!tc->result || tc->result->error_count == 0) {
        typer__errorf(tc, args[0]->start, "type error: unknown type annotation in %s",
                      is_mut ? "mut" : "def");
      }
      typer__infer_node(tc, val_node);
      return;
    }
  }

  /* Destructuring binding: def [a b] expr or def {x y} expr */
  if (name_node->type == AST_DESTRUCTURE_VEC) {
    typer__infer_node(tc, val_node);
    for (uint32_t i = 0; i < name_node->data.destructure_vec.count; i++) {
      const char* nm = name_node->data.destructure_vec.names[i];
      uint32_t    nl = name_node->data.destructure_vec.name_lens[i];
      typer__scope_add_full(tc, nm, nl, name_node->scope_mark, TYPE_DYN, UINT32_MAX, 0, 0, is_mut, false);
    }
    if (name_node->data.destructure_vec.rest_name_len > 0) {
      typer__scope_add_full(tc, name_node->data.destructure_vec.rest_name,
                            name_node->data.destructure_vec.rest_name_len,
                            name_node->scope_mark, TYPE_VEC, UINT32_MAX, 0, 0, is_mut, false);
    }
    return;
  }
  if (name_node->type == AST_DESTRUCTURE_NAMED) {
    typer__infer_node(tc, val_node);
    const TyperStruct* src = (val_node->inferred_type == TYPE_STRUCT &&
                              val_node->inferred_struct_idx < tc->struct_count)
                             ? &tc->structs[val_node->inferred_struct_idx] : NULL;
    for (uint32_t i = 0; i < name_node->data.destructure_named.count; i++) {
      const char* nm = name_node->data.destructure_named.names[i];
      uint32_t    nl = name_node->data.destructure_named.name_lens[i];
      JaclType ft = TYPE_DYN; uint32_t fidx = UINT32_MAX; uint32_t fbl = 0;
      if (src) {
        int fi = typer__struct_find_field(src, nm, nl);
        if (fi >= 0) {
          ft = (JaclType)src->field_types[fi];
          fidx = src->field_struct_idxs[fi];
          fbl = src->field_buf_lens[fi];
        }
      }
      typer__scope_add_full(tc, nm, nl, name_node->scope_mark, ft, fidx, fbl, 0, is_mut, false);
    }
    if (name_node->data.destructure_named.spread_all && src) {
      for (uint8_t fi = 0; fi < src->field_count; fi++) {
        bool named = false;
        for (uint32_t i = 0; i < name_node->data.destructure_named.count; i++) {
          if (name_node->data.destructure_named.name_lens[i] == src->field_name_lens[fi] &&
              memcmp(name_node->data.destructure_named.names[i],
                     src->field_names[fi], src->field_name_lens[fi]) == 0) {
            named = true; break;
          }
        }
        if (!named) {
          typer__scope_add_full(tc, src->field_names[fi], src->field_name_lens[fi],
                                name_node->scope_mark, (JaclType)src->field_types[fi],
                                src->field_struct_idxs[fi], src->field_buf_lens[fi], 0, is_mut, false);
        }
      }
    } else if (name_node->data.destructure_named.rest_name_len > 0) {
      typer__scope_add_full(tc, name_node->data.destructure_named.rest_name,
                            name_node->data.destructure_named.rest_name_len,
                            name_node->scope_mark, TYPE_MAP, UINT32_MAX, 0, 0, is_mut, false);
    }
    return;
  }
  if (name_node->type == AST_BLOCK && val_node->type != AST_BLOCK) {
    typer__infer_node(tc, val_node);
    const TyperStruct* src = (val_node->inferred_type == TYPE_STRUCT &&
                              val_node->inferred_struct_idx < tc->struct_count)
                             ? &tc->structs[val_node->inferred_struct_idx] : NULL;
    AstNode* toks[TYPER_MAX_STRUCT_FIELDS + 4];
    uint32_t nt = 0;
    bool all_fields = false;
    bool ok = true;
    for (uint32_t i = 0; i < name_node->data.block.count; i++) {
      AstNode* cmd = name_node->data.block.commands[i];
      if (typer__word_eq(cmd, "..", 2)) { all_fields = true; continue; }
      if (cmd->type != AST_COMMAND) { ok = false; break; }
      if (cmd->data.command.head && nt < TYPER_MAX_STRUCT_FIELDS + 4)
        toks[nt++] = cmd->data.command.head;
      for (uint32_t j = 0; j < cmd->data.command.arg_count && nt < TYPER_MAX_STRUCT_FIELDS + 4; j++)
        toks[nt++] = cmd->data.command.args[j];
    }
    if (ok && nt > 0 && typer__word_eq(toks[nt - 1], "..", 2)) {
      all_fields = true;
      nt--;
    }
    if (ok && (nt > 0 || all_fields)) {
      for (uint32_t k = 0; k < nt; k++) {
        AstNode* tk = toks[k];
        if (tk->type == AST_SPREAD && tk->data.spread.expr &&
            tk->data.spread.expr->type == AST_LIT_STRING) {
          typer__scope_add_full(tc, tk->data.spread.expr->data.lit_string.value,
                                tk->data.spread.expr->data.lit_string.length,
                                tk->scope_mark, src ? TYPE_MAP : TYPE_VEC,
                                UINT32_MAX, 0, 0, is_mut, false);
          break;
        }
        if (typer__word_eq(tk, "..", 2) && k + 1 < nt && toks[k + 1]->type == AST_LIT_STRING) {
          typer__scope_add_full(tc, toks[k + 1]->data.lit_string.value,
                                toks[k + 1]->data.lit_string.length,
                                toks[k + 1]->scope_mark, src ? TYPE_MAP : TYPE_VEC,
                                UINT32_MAX, 0, 0, is_mut, false);
          break;
        }
        if (tk->type == AST_LIT_STRING) {
          const char* nm = tk->data.lit_string.value;
          uint32_t    nl = tk->data.lit_string.length;
          JaclType ft = TYPE_DYN; uint32_t fidx = UINT32_MAX; uint32_t fbl = 0;
          if (src) {
            int fi = typer__struct_find_field(src, nm, nl);
            if (fi >= 0) {
              ft   = (JaclType)src->field_types[fi];
              fidx = src->field_struct_idxs[fi];
              fbl  = src->field_buf_lens[fi];
            }
          }
          typer__scope_add_full(tc, nm, nl, tk->scope_mark, ft, fidx, fbl, 0, is_mut, false);
        }
      }
      if (all_fields && src) {
        for (uint8_t fi = 0; fi < src->field_count; fi++) {
          bool named = false;
          for (uint32_t k = 0; k < nt; k++) {
            if (toks[k]->type == AST_LIT_STRING &&
                toks[k]->data.lit_string.length == src->field_name_lens[fi] &&
                memcmp(toks[k]->data.lit_string.value,
                       src->field_names[fi], src->field_name_lens[fi]) == 0) {
              named = true; break;
            }
          }
          if (!named) {
            typer__scope_add_full(tc, src->field_names[fi], src->field_name_lens[fi],
                                  name_node->scope_mark, (JaclType)src->field_types[fi],
                                  src->field_struct_idxs[fi], src->field_buf_lens[fi],
                                  0, is_mut, false);
          }
        }
      }
      return;
    }
  }

  /* Normal named binding. */
  const char* bname = NULL;
  uint32_t    blen  = 0;
  if (name_node->type == AST_LIT_STRING) {
    bname = name_node->data.lit_string.value;
    blen  = name_node->data.lit_string.length;
  } else if (name_node->type == AST_VAR_REF && name_node->is_gensym) {
    bname = name_node->data.var_ref.name;
    blen  = name_node->data.var_ref.length;
  }

  if (bname && blen == 3 && memcmp(bname, "ctx", 3) == 0) {
    typer__errorf(tc, name_node->start, "'ctx' is reserved");
    typer__infer_node(tc, val_node);
    return;
  }
  if (bname && !name_node->is_gensym && tc->scope_depth > 0 &&
      !(blen == 1 && bname[0] == '_')) {
    const TyperBinding* prev = typer__scope_resolve_cur(tc, bname, blen, name_node->scope_mark);
    if (prev) {
      if (prev->is_mut != is_mut && tc->in_suspending_proc) {
        typer__errorf(tc, name_node->start,
                      "variable '%.*s' redeclared with different storage shape",
                      (int)blen, bname);
      } else if (!prev->is_mut && !is_mut) {
        typer__errorf(tc, name_node->start, "variable '%.*s' already defined in this scope",
                      (int)blen, bname);
      }
    }
  }

  /* Infer RHS with expected type context for literal/const propagation. */
  JaclType saved_exp = tc->expected_type;
  uint32_t saved_idx = tc->expected_idx;
  if (has_type && decl.type != TYPE_DYN) {
    tc->expected_type = decl.type;
    tc->expected_idx  = decl.idx;
  }
  typer__infer_node(tc, val_node);
  tc->expected_type = saved_exp;
  tc->expected_idx  = saved_idx;

  TypeSpec bind_spec = decl;
  if (has_type) {
    if (decl.type == TYPE_DYN) {
      /* Explicit `def dyn x $s`: reject implicit boxing of bare struct! */
      if (val_node->inferred_type == TYPE_STRUCT) {
        char msg[256];
        jacl_format_assign_struct_to_dyn(msg, sizeof(msg), bname ? bname : "_", bname ? blen : 1);
        typer__error(tc, val_node->start.line, val_node->start.column, msg);
      }
      bind_spec = decl;
    } else {
      typer__check_value_compat(tc, decl, val_node, bname, blen);
      bind_spec = decl;
    }
  } else {
    /* Unannotated `def x expr` / `mut x expr`:
     * Inherit proved static types (struct, buf, slice, ptr, typed-arr, fnptr,
     * typed scalar exprs); keep `nil` and unannotated `mut` bindings of
     * dynamic-world types (str, vec, map, closure, bool) as dyn so idioms like
     * `mut buf ""; set buf [slice ...]` and `mut need_draw $true; set need_draw [fn]`
     * stay dynamic unless explicitly annotated (`mut str buf ""`). */
    JaclType vt = (JaclType)val_node->inferred_type;
    bool keep_dyn = (vt == TYPE_NIL) ||
                    (is_mut && (vt == TYPE_STR || vt == TYPE_BOOL || vt == TYPE_VEC ||
                                vt == TYPE_MAP || vt == TYPE_ARR || vt == TYPE_CLOSURE));
    if (keep_dyn) {
      bind_spec.type = TYPE_DYN;
      bind_spec.idx  = UINT32_MAX;
    } else {
      bind_spec.type          = vt;
      bind_spec.idx           = val_node->inferred_struct_idx;
      bind_spec.buf_len       = val_node->inferred_buf_len;
      bind_spec.buf_inner_len = val_node->inferred_buf_inner_len;
    }
  }

  name_node->inferred_type          = (uint8_t)bind_spec.type;
  name_node->inferred_struct_idx    = bind_spec.idx;
  name_node->inferred_buf_len       = bind_spec.buf_len;
  name_node->inferred_buf_inner_len = bind_spec.buf_inner_len;

  if (bname) {
    typer__scope_add_full(tc, bname, blen, name_node->scope_mark,
                          bind_spec.type, bind_spec.idx, bind_spec.buf_len,
                          bind_spec.buf_inner_len, is_mut, false);
  }
}

/* --- Handle set --- */

static void typer__handle_set(TyperCtx* tc, AstNode* node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  node->inferred_type = TYPE_NIL;
  if (argc < 2) return;

  AstNode* lhs = args[0];
  AstNode* rhs = args[1];

  /* Field / element assignment: `set $p->field val` or `set $buf->i val` (parsed as HEAD_DOT) */
  if (lhs->type == AST_COMMAND && lhs->data.command.head_id == HEAD_DOT &&
      lhs->data.command.arg_count == 2) {
    AstNode* recv = lhs->data.command.args[0];
    AstNode* key  = lhs->data.command.args[1];
    typer__infer_node(tc, recv);
    JaclType rt = (JaclType)recv->inferred_type;

    /* Pointer to struct: dereference pointee for field write. */
    uint32_t sidx = UINT32_MAX;
    if (rt == TYPE_STRUCT) {
      sidx = recv->inferred_struct_idx;
    } else if (rt == TYPE_PTR) {
      TypeSpec pt = typer__decode_idx(tc, recv->inferred_struct_idx);
      if (pt.type == TYPE_STRUCT) sidx = pt.idx;
    }

    if (sidx != UINT32_MAX && sidx < tc->struct_count && key->type == AST_LIT_STRING) {
      const TyperStruct* s = &tc->structs[sidx];
      const char* fn = key->data.lit_string.value;
      uint32_t    fl = key->data.lit_string.length;
      int fi = typer__struct_find_field(s, fn, fl);
      if (fi < 0) {
        if (s->is_ctx) {
          typer__errorf(tc, key->start, "no field '%.*s' on ctx", (int)fl, fn);
        } else {
          typer__errorf(tc, key->start, "no field '%.*s' on struct '%.*s'",
                        (int)fl, fn, (int)s->name_len, s->name);
        }
        typer__infer_node(tc, rhs);
        return;
      }
      if (!s->field_is_mut[fi]) {
        if (s->is_ctx) {
          typer__errorf(tc, key->start, "cannot mutate immutable field '%.*s' on ctx", (int)fl, fn);
        } else {
          typer__errorf(tc, key->start, "cannot mutate immutable field '%.*s' on struct '%.*s'",
                        (int)fl, fn, (int)s->name_len, s->name);
        }
      }
      JaclType ftype = (JaclType)s->field_types[fi];
      JaclType saved = tc->expected_type;
      if (ftype != TYPE_DYN) tc->expected_type = ftype;
      typer__infer_node(tc, rhs);
      tc->expected_type = saved;
      if (ftype != TYPE_DYN) {
        JaclType actual = typer__retype_literal(tc, rhs, ftype);
        if (actual == TYPE_DYN) {
          char msg[256];
          jacl_format_field_dyn_assign(msg, sizeof(msg), s->name, s->name_len, fn, fl, ftype);
          typer__error(tc, rhs->start.line, rhs->start.column, msg);
        } else if (actual != ftype) {
          char msg[256];
          jacl_format_field_mismatch(msg, sizeof(msg), s->name, s->name_len, fn, fl, ftype, actual);
          typer__error(tc, rhs->start.line, rhs->start.column, msg);
        }
      }
      return;
    }

    /* Buffer / Slice / Typed-Arr element write: `set $buf->i val` */
    if (rt == TYPE_BUF || rt == TYPE_SLICE || rt == TYPE_TYPED_ARR) {
      typer__infer_node(tc, key);
      if (rt == TYPE_BUF && key->type == AST_LIT_INT && recv->inferred_buf_len > 0) {
        int64_t idx = key->data.lit_int.value;
        if (idx < 0 || (uint64_t)idx >= recv->inferred_buf_len) {
          char bdesc[64];
          TypeSpec bsp = { TYPE_BUF, recv->inferred_struct_idx, recv->inferred_buf_len, 0 };
          typer__format_spec(tc, bsp, bdesc, sizeof(bdesc));
          typer__errorf(tc, key->start, "buf index %" PRId64 " out of bounds for %s", idx, bdesc);
        }
      }
      TypeSpec el = typer__decode_idx(tc, recv->inferred_struct_idx);
      JaclType saved = tc->expected_type;
      if (el.type != TYPE_DYN) tc->expected_type = el.type;
      typer__infer_node(tc, rhs);
      tc->expected_type = saved;
      if (el.type != TYPE_DYN) {
        JaclType actual = typer__retype_literal(tc, rhs, el.type);
        if (actual != el.type) {
          typer__errorf(tc, rhs->start,
                        "buf-set value type %s does not match buf element type %s",
                        type_name(actual), type_name(el.type));
        } else if (el.type == TYPE_PTR && el.idx != UINT32_MAX &&
                   rhs->inferred_struct_idx != UINT32_MAX && rhs->inferred_struct_idx != el.idx) {
          typer__errorf(tc, rhs->start,
                        "buf-set value is a pointer to a different type than the buf's [Ptr T]");
        }
      }
      return;
    }

    typer__infer_node(tc, key);
    typer__infer_node(tc, rhs);
    return;
  }

  /* Simple variable mutation: `set x val` */
  const char* nm = NULL;
  uint32_t    nl = 0;
  if (lhs->type == AST_LIT_STRING) {
    nm = lhs->data.lit_string.value;
    nl = lhs->data.lit_string.length;
  } else if (lhs->type == AST_VAR_REF) {
    nm = lhs->data.var_ref.name;
    nl = lhs->data.var_ref.length;
  }

  const TyperBinding* b = nm ? typer__scope_resolve(tc, nm, nl, lhs->scope_mark) : NULL;
  if (b) {
    if (b->is_param) {
      typer__errorf(tc, lhs->start, "cannot mutate parameter '%.*s'", (int)nl, nm);
    } else if (!b->is_mut) {
      typer__errorf(tc, lhs->start, "cannot mutate immutable binding '%.*s'", (int)nl, nm);
    }
    TypeSpec want = { (JaclType)b->type, b->struct_idx, b->buf_len, b->buf_inner_len };
    JaclType saved = tc->expected_type;
    if (want.type != TYPE_DYN) tc->expected_type = want.type;
    typer__infer_node(tc, rhs);
    tc->expected_type = saved;
    if (want.type != TYPE_DYN) {
      typer__check_value_compat(tc, want, rhs, nm, nl);
    }
    return;
  }
  typer__infer_node(tc, rhs);
}

/* --- Handle proc (named and anonymous) --- */

static void typer__handle_proc(TyperCtx* tc, AstNode* node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  node->inferred_type = TYPE_CLOSURE;

  bool has_name_slot = (argc >= 3 && args[0]->type == AST_LIT_STRING && typer__is_param_list_node(args[1]));
  bool is_named      = has_name_slot && args[0]->data.lit_string.length > 0;
  const char* pname  = is_named ? args[0]->data.lit_string.value : "<lambda>";
  uint32_t    plen   = is_named ? args[0]->data.lit_string.length : 8;
  AstNode*    pblk   = has_name_slot ? args[1] : (argc >= 2 && typer__is_param_list_node(args[0]) ? args[0] : NULL);
  AstNode*    rnode  = has_name_slot ? (argc == 4 ? args[2] : NULL) : (argc == 3 ? args[1] : NULL);
  AstNode*    body   = has_name_slot ? (argc == 4 ? args[3] : args[2]) : (argc >= 2 ? args[argc - 1] : NULL);

  if (!pblk || !body) return;

  const char* pnames[TYPER_MAX_PROC_PARAMS];
  uint32_t    plens[TYPER_MAX_PROC_PARAMS];
  TypeSpec    pspecs[TYPER_MAX_PROC_PARAMS];
  bool        variadic = false;
  /* For named top-level procs, by-value cap was already checked in pre-pass; check for nested/anon. */
  uint32_t pc = typer__parse_proc_params(tc, pblk, pnames, plens, pspecs,
                                         &variadic, !is_named, false);

  TypeSpec ret = { TYPE_DYN, UINT32_MAX, 0, 0 };
  bool has_ret = false;
  if (rnode) {
    if (rnode->type == AST_COMMAND && typer__check_retired_compound(tc, rnode)) {
      has_ret = false;
    } else if (typer__parse_type_node(tc, rnode, &ret, true)) {
      has_ret = true;
    }
  }

  /* Register nested named procs so recursive inner calls resolve. */
  if (is_named && tc->scope_depth > 0 && !typer__find_proc(tc, pname, plen) &&
      tc->proc_count < TYPER_MAX_PROCS) {
    TyperProc* p = &tc->procs[tc->proc_count++];
    memset(p, 0, sizeof(*p));
    p->name              = pname;
    p->name_len          = plen;
    p->return_type       = (uint8_t)ret.type;
    p->return_struct_idx = ret.idx;
    p->return_buf_len    = ret.buf_len;
    p->param_count       = (uint8_t)pc;
    p->is_variadic       = variadic;
    p->fixed_param_count = variadic && pc > 0 ? (uint8_t)(pc - 1) : (uint8_t)pc;
    p->is_generator      = typer__body_yields(body);
    for (uint32_t i = 0; i < pc; i++) {
      p->param_types[i]       = (uint8_t)pspecs[i].type;
      p->param_struct_idxs[i] = pspecs[i].idx;
      p->param_buf_lens[i]    = pspecs[i].buf_len;
    }
  }

  bool is_gen = typer__body_yields(body);
  bool     saved_gen  = tc->in_generator;
  bool     saved_susp = tc->in_suspending_proc;
  uint32_t saved_yidx = tc->yield_elem_idx;
  JaclType saved_rt   = tc->cur_proc_ret_type;
  uint32_t saved_ri   = tc->cur_proc_ret_idx;
  const char* saved_pn = tc->cur_proc_name;
  uint32_t    saved_pl = tc->cur_proc_name_len;

  tc->in_generator       = is_gen;
  tc->in_suspending_proc = typer__body_suspends(body);
  tc->yield_elem_idx     = (has_ret && ret.type == TYPE_STREAM) ? ret.idx : UINT32_MAX;
  tc->cur_proc_ret_type  = has_ret ? ret.type : TYPE_DYN;
  tc->cur_proc_ret_idx   = has_ret ? ret.idx : UINT32_MAX;
  tc->cur_proc_name      = pname;
  tc->cur_proc_name_len  = plen;
  tc->proc_depth++;
  typer__scope_push(tc);

  for (uint32_t i = 0; i < pc; i++) {
    typer__scope_add_full(tc, pnames[i], plens[i], 0,
                          pspecs[i].type, pspecs[i].idx, pspecs[i].buf_len,
                          pspecs[i].buf_inner_len, false, /*is_param=*/true);
  }

  JaclType saved_exp = tc->expected_type;
  if (has_ret && ret.type != TYPE_DYN && ret.type != TYPE_STREAM) {
    tc->expected_type = ret.type;
  }
  typer__infer_node(tc, body);
  tc->expected_type = saved_exp;

  /* Validate generator tail & proc return type. */
  if (is_gen) {
    typer__check_gen_tail(tc, body);
  } else if (body->type == AST_BLOCK && body->data.block.count > 0 && !body->data.block.trailing_semi) {
    AstNode* tail = body->data.block.commands[body->data.block.count - 1];
    if (tail && tail->type != AST_RETURN) {
      if (has_ret && ret.type != TYPE_DYN && ret.type != TYPE_NIL) {
        JaclType actual = typer__retype_literal(tc, tail, ret.type);
        if (actual == TYPE_DYN) {
          char msg[256];
          jacl_format_proc_return_dyn(msg, sizeof(msg), pname, plen, ret.type);
          typer__error(tc, tail->start.line, tail->start.column, msg);
        } else if (actual != ret.type) {
          char msg[256];
          jacl_format_proc_return_mismatch(msg, sizeof(msg), pname, plen, ret.type, actual);
          typer__error(tc, tail->start.line, tail->start.column, msg);
        } else if (ret.type == TYPE_STRUCT && ret.idx != UINT32_MAX &&
                   tail->inferred_struct_idx != UINT32_MAX && tail->inferred_struct_idx != ret.idx) {
          typer__errorf(tc, tail->start,
                        "type error: proc %.*s returns wrong struct type", (int)plen, pname);
        }
      } else if (!has_ret && is_named && tail->inferred_type == TYPE_STRUCT) {
        typer__errorf(tc, tail->start,
                      "proc %.*s returns a struct but has no return type; add a return type annotation",
                      (int)plen, pname);
      }
    }
  }

  typer__scope_pop(tc);
  tc->proc_depth--;
  tc->in_generator       = saved_gen;
  tc->in_suspending_proc = saved_susp;
  tc->yield_elem_idx     = saved_yidx;
  tc->cur_proc_ret_type  = saved_rt;
  tc->cur_proc_ret_idx   = saved_ri;
  tc->cur_proc_name      = saved_pn;
  tc->cur_proc_name_len  = saved_pl;
}

/* --- Binary & unary numeric / comparison inference (#94) --- */

static bool typer__is_arith_head(uint16_t hid) {
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT;
}

static bool typer__is_cmp_head(uint16_t hid) {
  return hid == HEAD_LT || hid == HEAD_LE || hid == HEAD_GT ||
         hid == HEAD_GE || hid == HEAD_EQ_EQ || hid == HEAD_BANG_EQ;
}

static void typer__infer_binop(TyperCtx* tc, AstNode* node, uint16_t hid) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  bool is_arith = typer__is_arith_head(hid);

  /* Infer all operands first. */
  for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);

  /* Unary minus `-x`: preserves static numeric type (or retypes literal via expected_type). */
  if (hid == HEAD_MINUS && argc == 1) {
    if (is_numeric_type((JaclType)args[0]->inferred_type)) {
      node->inferred_type = args[0]->inferred_type;
    } else if (is_numeric_type(tc->expected_type) &&
               (args[0]->type == AST_LIT_INT || args[0]->type == AST_LIT_FLOAT)) {
      node->inferred_type = (uint8_t)typer__retype_literal(tc, args[0], tc->expected_type);
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  /* Pointer arithmetic & comparison checks. */
  for (uint32_t i = 0; i < argc; i++) {
    if (args[i]->inferred_type == TYPE_PTR) {
      if (is_arith) {
        char msg[256];
        jacl_format_ptr_arithmetic(msg, sizeof(msg));
        typer__error(tc, node->start.line, node->start.column, msg);
        node->inferred_type = TYPE_DYN;
        return;
      }
      if (argc == 2 && args[0]->inferred_type == TYPE_PTR && args[1]->inferred_type == TYPE_PTR) {
        if (args[0]->inferred_struct_idx != UINT32_MAX &&
            args[1]->inferred_struct_idx != UINT32_MAX &&
            args[0]->inferred_struct_idx != args[1]->inferred_struct_idx) {
          char msg[256];
          jacl_format_ptr_compare_pointee_mismatch(msg, sizeof(msg));
          typer__error(tc, node->start.line, node->start.column, msg);
        }
        node->inferred_type = TYPE_BOOL;
        return;
      }
    }
  }

  /* Find the first proved static numeric operand (preferring non-literals so e.g.
   * `[+ 3.0 $f64_var]` adopts f64 rather than the literal's default f32). */
  JaclType proved = TYPE_DYN;
  for (uint32_t i = 0; i < argc; i++) {
    if (args[i]->type == AST_LIT_INT || args[i]->type == AST_LIT_FLOAT) continue;
    JaclType t = (JaclType)args[i]->inferred_type;
    if (is_numeric_type(t)) { proved = t; break; }
  }
  if (proved == TYPE_DYN) {
    for (uint32_t i = 0; i < argc; i++) {
      JaclType t = (JaclType)args[i]->inferred_type;
      if (is_numeric_type(t)) { proved = t; break; }
    }
  }
  /* If no operand was typed yet, check contextual expected_type for arithmetic. */
  if (proved == TYPE_DYN && is_arith && is_numeric_type(tc->expected_type)) {
    bool all_lits = true;
    for (uint32_t i = 0; i < argc; i++) {
      if (args[i]->type != AST_LIT_INT && args[i]->type != AST_LIT_FLOAT &&
          !typer__is_int_const_expr(args[i])) {
        all_lits = false;
        break;
      }
    }
    if (all_lits) proved = tc->expected_type;
  }

  if (proved != TYPE_DYN) {
    bool all_match = true;
    for (uint32_t i = 0; i < argc; i++) {
      JaclType t = (JaclType)args[i]->inferred_type;
      if ((t == TYPE_DYN || (args[i]->type == AST_LIT_FLOAT && is_float_type(proved))) &&
          (args[i]->type == AST_LIT_INT || args[i]->type == AST_LIT_FLOAT ||
           typer__is_int_const_expr(args[i]))) {
        t = typer__retype_literal(tc, args[i], proved);
      }
      if (t == TYPE_DYN) {
        all_match = false;
      } else if (t != proved) {
        if (is_arith || is_numeric_type(t)) {
          typer__errorf(tc, node->start, "type error: cannot %s %s and %s",
                        typer__op_verb(hid), type_name(proved), type_name(t));
        }
        all_match = false;
      }
    }
    if (is_arith) {
      node->inferred_type = all_match ? (uint8_t)proved : TYPE_DYN;
    } else {
      node->inferred_type = TYPE_BOOL;
    }
    return;
  }

  node->inferred_type = is_arith ? TYPE_DYN : TYPE_BOOL;
}

/* --- Arrow / dot access (`$x->field`, `$buf->i`, `[. $x k v]`) --- */

static void typer__infer_dot(TyperCtx* tc, AstNode* node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  if (argc < 2) { node->inferred_type = TYPE_DYN; return; }

  AstNode* recv = args[0];
  AstNode* key  = args[1];
  typer__infer_node(tc, recv);

  /* 3-arg dot mutation `[. EXPR key VAL]` -> check struct field mutability & compat. */
  if (argc == 3) {
    JaclType rt3 = (JaclType)recv->inferred_type;
    uint32_t sidx3 = UINT32_MAX;
    if (rt3 == TYPE_STRUCT) sidx3 = recv->inferred_struct_idx;
    else if (rt3 == TYPE_PTR) {
      TypeSpec pt = typer__decode_idx(tc, recv->inferred_struct_idx);
      if (pt.type == TYPE_STRUCT) sidx3 = pt.idx;
    }
    if (sidx3 != UINT32_MAX && sidx3 < tc->struct_count && key->type == AST_LIT_STRING) {
      const TyperStruct* s = &tc->structs[sidx3];
      const char* fn = key->data.lit_string.value;
      uint32_t    fl = key->data.lit_string.length;
      int fi = typer__struct_find_field(s, fn, fl);
      if (fi < 0) {
        if (s->is_ctx) typer__errorf(tc, key->start, "no field '%.*s' on ctx", (int)fl, fn);
        else if (s->field_count > 0)
          typer__errorf(tc, key->start, "no field '%.*s' on struct '%.*s'",
                        (int)fl, fn, (int)s->name_len, s->name);
        typer__infer_node(tc, args[2]);
      } else {
        if (!s->field_is_mut[fi]) {
          if (s->is_ctx)
            typer__errorf(tc, key->start, "cannot mutate immutable field '%.*s' on ctx", (int)fl, fn);
          else
            typer__errorf(tc, key->start, "cannot mutate immutable field '%.*s' on struct '%.*s'",
                          (int)fl, fn, (int)s->name_len, s->name);
        }
        TypeSpec fsp = { (JaclType)s->field_types[fi], s->field_struct_idxs[fi],
                         s->field_buf_lens[fi], 0 };
        JaclType saved = tc->expected_type;
        if (fsp.type != TYPE_DYN) tc->expected_type = fsp.type;
        typer__infer_node(tc, args[2]);
        tc->expected_type = saved;
        if (fsp.type != TYPE_DYN) typer__check_value_compat(tc, fsp, args[2], fn, fl);
      }
      node->inferred_type = TYPE_NIL;
      return;
    }
    typer__infer_node(tc, key);
    typer__infer_node(tc, args[2]);
    node->inferred_type = TYPE_NIL;
    return;
  }

  /* Module-binding value access: `$mod->name` */
  if (recv->type == AST_VAR_REF && key->type == AST_LIT_STRING) {
    const TyperImportProc* imp = typer__find_bound_export(
        tc, recv->data.var_ref.name, recv->data.var_ref.length,
        key->data.lit_string.value, key->data.lit_string.length);
    if (imp) {
      node->inferred_type = imp->return_type;
      return;
    }
  }

  JaclType rt = (JaclType)recv->inferred_type;

  /* Struct or [Ptr Struct] field read. */
  uint32_t sidx = UINT32_MAX;
  if (rt == TYPE_STRUCT) {
    sidx = recv->inferred_struct_idx;
  } else if (rt == TYPE_PTR) {
    TypeSpec pt = typer__decode_idx(tc, recv->inferred_struct_idx);
    if (pt.type == TYPE_STRUCT) sidx = pt.idx;
  }
  if (sidx != UINT32_MAX && sidx < tc->struct_count && key->type == AST_LIT_STRING) {
    const TyperStruct* s = &tc->structs[sidx];
    const char* fn = key->data.lit_string.value;
    uint32_t    fl = key->data.lit_string.length;
    int fi = typer__struct_find_field(s, fn, fl);
    if (fi < 0) {
      if (s->is_ctx) typer__errorf(tc, key->start, "no field '%.*s' on ctx", (int)fl, fn);
      else if (s->field_count > 0)
        typer__errorf(tc, key->start, "no field '%.*s' on struct '%.*s'",
                      (int)fl, fn, (int)s->name_len, s->name);
      node->inferred_type = TYPE_DYN;
      return;
    }
    node->inferred_type       = s->field_types[fi];
    node->inferred_struct_idx = s->field_struct_idxs[fi];
    node->inferred_buf_len    = s->field_buf_lens[fi];
    return;
  }

  /* [Buf N T] / [Slice T] / [Arr T] indexing. */
  if (rt == TYPE_BUF || rt == TYPE_SLICE || rt == TYPE_TYPED_ARR) {
    typer__infer_node(tc, key);
    uint32_t recv_dim = (recv->type == AST_COMMAND && recv->data.command.head_id == HEAD_DOT &&
                         recv->inferred_buf_inner_len > 0)
                        ? recv->inferred_buf_inner_len : recv->inferred_buf_len;
    bool dyn_idx = (rt == TYPE_BUF && recv_dim > 0 && key->type != AST_LIT_INT);
    if (rt == TYPE_BUF && recv_dim > 0) {
      if (key->type == AST_LIT_INT) {
        int64_t idx = key->data.lit_int.value;
        if (idx < 0 || (uint64_t)idx >= recv_dim) {
          char bdesc[64];
          TypeSpec bsp = { TYPE_BUF, recv->inferred_struct_idx, recv_dim, 0 };
          typer__format_spec(tc, bsp, bdesc, sizeof(bdesc));
          typer__errorf(tc, key->start, "buf index %" PRId64 " out of bounds for %s", idx, bdesc);
        }
      } else {
        /* Dynamic index into a buf: stamp dimension size on this dot node so codegen bounds-checks. */
        node->inferred_buf_len = recv_dim;
      }
    }
    TypeSpec el = typer__decode_idx(tc, recv->inferred_struct_idx);
    node->inferred_type       = (uint8_t)el.type;
    node->inferred_struct_idx = el.idx;
    if (el.type == TYPE_BUF) {
      if (dyn_idx) node->inferred_buf_inner_len = el.buf_len;
      else         node->inferred_buf_len = el.buf_len;
    }
    return;
  }

  /* [Ptr T] indexing (`$p->0` reads T; for [Ptr [Buf N Elem]], peels one outer dim -> Elem). */
  if (rt == TYPE_PTR) {
    typer__infer_node(tc, key);
    TypeSpec pt = typer__decode_idx(tc, recv->inferred_struct_idx);
    if (pt.type == TYPE_BUF) {
      TypeSpec el = typer__decode_idx(tc, pt.idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      if (el.type == TYPE_BUF) node->inferred_buf_len = el.buf_len;
    } else {
      node->inferred_type       = (uint8_t)pt.type;
      node->inferred_struct_idx = pt.idx;
    }
    return;
  }

  typer__infer_node(tc, key);
  node->inferred_type = TYPE_DYN;
}

/* --- Compound constructor command heads: `[[Buf N T] ...]`, `[[Arr T] ...]` --- */

static void typer__infer_compound_ctor(TyperCtx* tc, AstNode* node, AstNode* head) {
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;

  /* Retire [[Vec T] ...], [[Map K V] ...], etc. */
  if (typer__check_retired_compound(tc, head)) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }

  TypeSpec sp;
  if (typer__parse_type_node(tc, head, &sp, true)) {
    if (sp.type == TYPE_BUF) {
      if (argc > sp.buf_len) {
        typer__errorf(tc, node->start,
                      "[Buf %u ...]: %u values provided, max %u",
                      sp.buf_len, argc, sp.buf_len);
      }
      TypeSpec el = typer__decode_idx(tc, sp.idx);
      JaclType saved = tc->expected_type;
      for (uint32_t i = 0; i < argc; i++) {
        if (is_int_type(el.type) && args[i]->type == AST_LIT_INT) {
          int64_t lo = 0; uint64_t hi = 0;
          typer__int_range(el.type, &lo, &hi);
          int64_t v = args[i]->data.lit_int.value;
          if (args[i]->data.lit_int.big || v < lo || (v >= 0 && (uint64_t)v > hi)) {
            typer__errorf(tc, args[i]->start,
                          "element %u value %" PRId64 " out of range for %s",
                          i, v, type_name(el.type));
          } else {
            args[i]->inferred_type = (uint8_t)el.type;
          }
          continue;
        }
        tc->expected_type = (el.type != TYPE_DYN) ? el.type : TYPE_DYN;
        typer__infer_node(tc, args[i]);
        if (el.type != TYPE_DYN) {
          JaclType act = typer__retype_literal(tc, args[i], el.type);
          if (act != el.type) {
            typer__errorf(tc, args[i]->start,
                          "[Buf %u %s]: element %u expected %s, got %s",
                          sp.buf_len, type_name(el.type), i, type_name(el.type), type_name(act));
          }
        }
      }
      tc->expected_type = saved;
      node->inferred_type          = TYPE_BUF;
      node->inferred_struct_idx    = sp.idx;
      node->inferred_buf_len       = sp.buf_len;
      node->inferred_buf_inner_len = sp.buf_inner_len;
      return;
    }

    if (sp.type == TYPE_TYPED_ARR) {
      TypeSpec el = typer__decode_idx(tc, sp.idx);
      JaclType saved = tc->expected_type;
      if (el.type != TYPE_DYN) tc->expected_type = el.type;
      for (uint32_t i = 0; i < argc; i++) {
        typer__infer_node(tc, args[i]);
        if (el.type != TYPE_DYN) {
          JaclType act = typer__retype_literal(tc, args[i], el.type);
          if (act != el.type) {
            char msg[256];
            const char* en = (el.type == TYPE_STRUCT && el.idx < tc->struct_count)
                             ? tc->structs[el.idx].name : type_name(el.type);
            uint32_t enl = (el.type == TYPE_STRUCT && el.idx < tc->struct_count)
                           ? tc->structs[el.idx].name_len : (uint32_t)strlen(en);
            jacl_format_typed_arr_elem(msg, sizeof(msg), en, enl, i, el.type != TYPE_STRUCT, act);
            typer__error(tc, args[i]->start.line, args[i]->start.column, msg);
          }
        }
      }
      tc->expected_type = saved;
      node->inferred_type       = TYPE_TYPED_ARR;
      node->inferred_struct_idx = sp.idx;
      return;
    }
  }

  /* General dynamic command head `[[get-fn] args...]` or `[$mod->fn args...]`. */
  if (head->data.command.head_id == HEAD_DOT && head->data.command.arg_count == 2 &&
      head->data.command.args[0]->type == AST_VAR_REF &&
      head->data.command.args[1]->type == AST_LIT_STRING) {
    const TyperImportProc* imp = typer__find_bound_export(
        tc, head->data.command.args[0]->data.var_ref.name,
        head->data.command.args[0]->data.var_ref.length,
        head->data.command.args[1]->data.lit_string.value,
        head->data.command.args[1]->data.lit_string.length);
    if (imp) {
      for (uint32_t i = 0; i < argc; i++) {
        JaclType want = (i < imp->param_count) ? (JaclType)imp->param_types[i] : TYPE_DYN;
        JaclType saved = tc->expected_type;
        if (want != TYPE_DYN) tc->expected_type = want;
        typer__infer_node(tc, args[i]);
        tc->expected_type = saved;
        if (want != TYPE_DYN) {
          JaclType act = typer__retype_literal(tc, args[i], want);
          if (act != want) {
            typer__errorf(tc, args[i]->start,
                          "type error: argument %u of %.*s expected %s, got %s",
                          i + 1, (int)imp->name_len, imp->name, type_name(want), type_name(act));
          }
        }
      }
      node->inferred_type = imp->return_type;
      return;
    }
  }

  typer__infer_node(tc, head);
  for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
  /* If head is a [FnPtr {P...} R], stamp its return type and check args! */
  if (head->inferred_type == TYPE_FNPTR && head->inferred_struct_idx < tc->shared_reg->count &&
      tc->shared_reg->shapes[head->inferred_struct_idx].kind == TYPE_SHAPE_FNPTR) {
    const TypeShape* sh = &tc->shared_reg->shapes[head->inferred_struct_idx];
    TypeSpec rt = typer__decode_idx(tc, sh->u.fnptr.return_idx);
    node->inferred_type       = (uint8_t)rt.type;
    node->inferred_struct_idx = rt.idx;
    node->inferred_buf_len    = rt.buf_len;
    return;
  }
  node->inferred_type = TYPE_DYN;
}

/* --- Command inference dispatcher --- */

static void typer__infer_command(TyperCtx* tc, AstNode* node) {
  uint32_t piped = tc->pipe_implicit_arg;
  tc->pipe_implicit_arg = 0;
  AstNode* head = node->data.command.head;
  uint32_t argc = node->data.command.arg_count;
  AstNode** args = node->data.command.args;
  uint16_t hid = node->data.command.head_id;

  if (!head) { node->inferred_type = TYPE_DYN; return; }

  /* Compound head: `[[Buf 4 i32] ...]`, `[[Arr i32] ...]`, `[$mod->fn ...]`, `[[get-fn] ...]`. */
  if (head->type == AST_COMMAND) {
    typer__infer_compound_ctor(tc, node, head);
    return;
  }

  /* Variable head `[$fn arg1 ...]` (closure or FnPtr call). */
  if (head->type != AST_LIT_STRING) {
    typer__infer_node(tc, head);
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (head->inferred_type == TYPE_FNPTR && head->inferred_struct_idx < tc->shared_reg->count &&
        tc->shared_reg->shapes[head->inferred_struct_idx].kind == TYPE_SHAPE_FNPTR) {
      const TypeShape* sh = &tc->shared_reg->shapes[head->inferred_struct_idx];
      if (argc != sh->u.fnptr.param_count) {
        typer__errorf(tc, node->start, "fnptr expects %u arguments but got %u",
                      (unsigned)sh->u.fnptr.param_count, argc);
      } else {
        uint32_t off = sh->u.fnptr.params_off;
        for (uint32_t i = 0; i < argc; i++) {
          TypeSpec psp = typer__decode_idx(tc, tc->shared_reg->fnptr_param_pool[off + i]);
          typer__check_value_compat(tc, psp, args[i], NULL, 0);
        }
      }
      TypeSpec rt = typer__decode_idx(tc, sh->u.fnptr.return_idx);
      node->inferred_type       = (uint8_t)rt.type;
      node->inferred_struct_idx = rt.idx;
      node->inferred_buf_len    = rt.buf_len;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Check builtin arity table first. */
  if (hid != HEAD_NONE) typer__check_builtin_arity(tc, node, hid, argc);

  /* #374 / #375 / #386: explicit-capture `[portable ...]`, `[query-ir ...]`,
   * `[run-portable ...]`, `[resolve-pin ...]`, `[use-pin ...]`, `[isolated ...]`. */
  if (hid == HEAD_PORTABLE) {
    if (argc < 2 || argc > 3 || !typer__is_param_list_node(args[0]) ||
        args[argc - 1]->type != AST_BLOCK) {
      typer__errorf(tc, node->start,
                    "portable: expects [portable {captures} {body}] or [portable {captures} {caps} {body}]");
      node->inferred_type = TYPE_DYN;
      return;
    }
    /* Extract capture names from args[0]. */
    const char* cnames[64];
    uint32_t clens[64];
    uint32_t ncaps = 0;
    AstNode* cl = args[0];
    if (cl->type == AST_COMMAND) {
      AstNode* ch = cl->data.command.head;
      if (ch && ch->type == AST_LIT_STRING && ch->data.lit_string.length > 0 && ncaps < 64) {
        cnames[ncaps] = ch->data.lit_string.value;
        clens[ncaps++] = ch->data.lit_string.length;
      }
      for (uint32_t k = 0; k < cl->data.command.arg_count && ncaps < 64; k++) {
        AstNode* ca = cl->data.command.args[k];
        if (ca && ca->type == AST_LIT_STRING && ca->data.lit_string.length > 0) {
          cnames[ncaps] = ca->data.lit_string.value;
          clens[ncaps++] = ca->data.lit_string.length;
        }
      }
    } else if (cl->type == AST_BLOCK) {
      for (uint32_t bi = 0; bi < cl->data.block.count && ncaps < 64; bi++) {
        AstNode* item = cl->data.block.commands[bi];
        if (!item) continue;
        if (item->type == AST_COMMAND) {
          AstNode* ch = item->data.command.head;
          if (ch && ch->type == AST_LIT_STRING && ch->data.lit_string.length > 0 && ncaps < 64) {
            cnames[ncaps] = ch->data.lit_string.value;
            clens[ncaps++] = ch->data.lit_string.length;
          }
          for (uint32_t k = 0; k < item->data.command.arg_count && ncaps < 64; k++) {
            AstNode* ca = item->data.command.args[k];
            if (ca && ca->type == AST_LIT_STRING && ca->data.lit_string.length > 0 && ncaps < 64) {
              cnames[ncaps] = ca->data.lit_string.value;
              clens[ncaps++] = ca->data.lit_string.length;
            }
          }
        } else if (item->type == AST_LIT_STRING && item->data.lit_string.length > 0) {
          cnames[ncaps] = item->data.lit_string.value;
          clens[ncaps++] = item->data.lit_string.length;
        }
      }
    }
    for (uint32_t ci = 0; ci < ncaps; ci++) {
      const TyperBinding* b = typer__scope_resolve(tc, cnames[ci], clens[ci], node->scope_mark);
      if (b) {
        if (b->is_mut) {
          typer__errorf(tc, node->start,
                        "portable: cannot capture mutable binding '%.*s'",
                        (int)clens[ci], cnames[ci]);
        }
        if (b->type == TYPE_PTR || b->type == TYPE_FNPTR ||
            b->type == TYPE_ARR || b->type == TYPE_BUF || b->type == TYPE_SLICE) {
          typer__errorf(tc, node->start,
                        "portable: capture '%.*s' is not value.usc-encodable",
                        (int)clens[ci], cnames[ci]);
        }
      }
    }
    /* Static purity / capability check on body via caps.c (#373). */
    AstNode* body = args[argc - 1];
    JaclCapFootprint fp;
    jacl_caps_analyze(&body, 1, &fp);
    if (argc == 2) {
      if (!fp.pure) {
        typer__errorf(tc, node->start,
                      "portable: body must be pure (no capabilities, mutable state, or pointers)");
      }
    } else {
      /* 3-arg form: allow only explicitly named ctx capabilities, still forbid ptr/interp/dynamic/mut. */
      if (fp.uses_ptr || fp.uses_interpret || fp.uses_mut_state || fp.dynamic_caps ||
          fp.bin_count > 0 || fp.ctx_write_count > 0) {
        typer__errorf(tc, node->start,
                      "portable: body uses forbidden pointers, mutable state, or dynamic capabilities");
      }
      /* Extract allowed cap names from args[1]. */
      const char* acaps[32];
      uint32_t alens[32];
      uint32_t nacaps = 0;
      AstNode* al = args[1];
      if (al->type == AST_COMMAND) {
        AstNode* ah = al->data.command.head;
        if (ah && ah->type == AST_LIT_STRING && ah->data.lit_string.length > 0 && nacaps < 32) {
          acaps[nacaps] = ah->data.lit_string.value;
          alens[nacaps++] = ah->data.lit_string.length;
        }
        for (uint32_t k = 0; k < al->data.command.arg_count && nacaps < 32; k++) {
          AstNode* aa = al->data.command.args[k];
          if (aa && aa->type == AST_LIT_STRING && aa->data.lit_string.length > 0) {
            acaps[nacaps] = aa->data.lit_string.value;
            alens[nacaps++] = aa->data.lit_string.length;
          }
        }
      }
      for (uint32_t r = 0; r < fp.ctx_read_count; r++) {
        uint32_t rl = (uint32_t)strlen(fp.ctx_reads[r]);
        bool allowed = false;
        for (uint32_t k = 0; k < nacaps; k++) {
          if (alens[k] == rl && memcmp(acaps[k], fp.ctx_reads[r], rl) == 0) {
            allowed = true; break;
          }
        }
        if (!allowed) {
          typer__errorf(tc, node->start,
                        "portable: body accesses undeclared capability '$$%s'", fp.ctx_reads[r]);
        }
      }
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_QUERY_IR) {
    if (argc < 2 || argc > 3) {
      typer__errorf(tc, node->start, "query-ir: expects 2 or 3 arguments");
    } else {
      typer__infer_node(tc, args[0]);
      if (args[1]->type != AST_BLOCK) typer__infer_node(tc, args[1]);
      if (argc == 3) typer__infer_node(tc, args[2]);
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_RUN_PORTABLE) {
    if (argc < 2 || argc > 4) {
      typer__errorf(tc, node->start, "run-portable: expects 2..4 arguments");
    }
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_RESOLVE_PIN || hid == HEAD_USE_PIN) {
    if (argc != 1) {
      typer__errorf(tc, node->start, "%s: expects 1 argument",
                    hid == HEAD_RESOLVE_PIN ? "resolve-pin" : "use-pin");
    }
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_ISOLATED) {
    if (argc < 1 || argc > 3) {
      typer__errorf(tc, node->start, "isolated: expects 1..3 arguments ([isolated {expr} [fuel [mem]]])");
    } else {
      if (args[0]->type != AST_BLOCK) typer__infer_node(tc, args[0]);
      for (uint32_t i = 1; i < argc; i++) typer__infer_node(tc, args[i]);
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* --- Core forms --- */
  if (hid == HEAD_DEF)  { typer__handle_def_mut(tc, node, false); return; }
  if (hid == HEAD_MUT)  { typer__handle_def_mut(tc, node, true);  return; }
  if (hid == HEAD_SET)  { typer__handle_set(tc, node); return; }
  if (hid == HEAD_PROC) { typer__handle_proc(tc, node); return; }
  if (hid == HEAD_RETURN) {
    if (argc >= 1) {
      if (tc->in_generator) {
        typer__errorf(tc, node->start, "cannot return a value from a generator");
      }
      JaclType saved = tc->expected_type;
      if (tc->cur_proc_ret_type != TYPE_DYN) tc->expected_type = tc->cur_proc_ret_type;
      typer__infer_node(tc, args[0]);
      tc->expected_type = saved;
      if (!tc->in_generator && tc->cur_proc_ret_type != TYPE_DYN &&
          tc->cur_proc_ret_type != TYPE_NIL) {
        TypeSpec want = { tc->cur_proc_ret_type, tc->cur_proc_ret_idx, 0, 0 };
        typer__check_value_compat(tc, want, args[0], tc->cur_proc_name, tc->cur_proc_name_len);
      }
      node->inferred_type = args[0]->inferred_type;
    } else {
      node->inferred_type = TYPE_NIL;
    }
    return;
  }
  if (hid == HEAD_EXTERN) { node->inferred_type = TYPE_NIL; return; }
  if (hid == HEAD_DOT)  { typer__infer_dot(tc, node); return; }

  /* Optional chaining `?.`: rejected on static structs. */
  if (hid == HEAD_QDOT) {
    if (argc >= 1) typer__infer_node(tc, args[0]);
    if (argc >= 2 && args[1]->type != AST_LIT_STRING) typer__infer_node(tc, args[1]);
    if (argc >= 1 && args[0]->inferred_type == TYPE_STRUCT &&
        args[0]->inferred_struct_idx < tc->struct_count) {
      const TyperStruct* s = &tc->structs[args[0]->inferred_struct_idx];
      typer__errorf(tc, node->start,
                    "?. cannot be used on struct '%.*s'; use -> for struct field access",
                    (int)s->name_len, s->name);
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Arithmetic & comparisons (#94). */
  if (typer__is_arith_head(hid) || typer__is_cmp_head(hid)) {
    typer__infer_binop(tc, node, hid);
    return;
  }

  /* Logical && / || */
  if (hid == HEAD_AMP_AMP || hid == HEAD_PIPE_PIPE) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_BOOL;
    return;
  }

  /* Pipe `|`: propagate lhs stream/value into rhs (each rhs stage receives 1 implicit piped arg). */
  if (hid == HEAD_PIPE) {
    for (uint32_t i = 0; i < argc; i++) {
      tc->pipe_implicit_arg = (i > 0) ? 1u : 0u;
      typer__infer_node(tc, args[i]);
      tc->pipe_implicit_arg = 0u;
    }
    if (argc >= 2) {
      node->inferred_type       = args[argc - 1]->inferred_type;
      node->inferred_struct_idx = args[argc - 1]->inferred_struct_idx;
      node->inferred_buf_len    = args[argc - 1]->inferred_buf_len;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  /* Type System v2: `[sizeof T]` and `[alignof T]` -> compile-time u64 constant. */
  if (hid == HEAD_SIZEOF || hid == HEAD_ALIGNOF) {
    node->inferred_type = TYPE_U64;
    if (argc == 1) {
      TypeSpec sp;
      if (!typer__parse_type_node(tc, args[0], &sp, true)) {
        if (!tc->result || tc->result->error_count == 0)
          typer__errorf(tc, args[0]->start, "type error: %s expects a static type",
                        hid == HEAD_SIZEOF ? "sizeof" : "alignof");
      } else if (!is_static_type(sp.type)) {
        typer__errorf(tc, args[0]->start,
                      "type error: %s requires a static C-ABI type, got %s",
                      hid == HEAD_SIZEOF ? "sizeof" : "alignof", type_name(sp.type));
      } else {
        uint32_t sz = 0, al = 0;
        typer__type_layout(tc, sp, node->start, &sz, &al);
        node->inferred_buf_len = (hid == HEAD_SIZEOF) ? sz : al;
      }
    }
    return;
  }

  /* #210: `output StructName` — declared Unir output schema for `emit`. */
  if (hid == HEAD_OUTPUT) {
    node->inferred_type = TYPE_NIL;
    if (argc == 1) {
      TypeSpec sp;
      if (!typer__parse_type_node(tc, args[0], &sp, true) || sp.type != TYPE_STRUCT) {
        typer__errorf(tc, args[0]->start, "type error: output expects a declared flat struct name");
      } else {
        tc->output_struct_idx = sp.idx;
        node->inferred_struct_idx = sp.idx;
      }
    }
    return;
  }

  /* #371: `[schema-of Name]` and `[schema-desc Name]` — compile-time Unir schema resolution. */
  if (hid == HEAD_SCHEMA_OF || hid == HEAD_SCHEMA_DESC) {
    node->inferred_type = TYPE_DYN;
    if (argc == 1) {
      if (args[0]->type != AST_LIT_STRING ||
          !schema_reg_find(&tc->schema_reg, args[0]->data.lit_string.value,
                           args[0]->data.lit_string.length)) {
        typer__errorf(tc, args[0]->start,
                      "type error: %s expects a declared schema or struct name",
                      hid == HEAD_SCHEMA_OF ? "schema-of" : "schema-desc");
      }
    }
    return;
  }

  /* #371: `[emit $val SchemaName]` — allow a declared schema name directly as the 2nd arg. */
  if (hid == HEAD_EMIT) {
    if (argc >= 1) typer__infer_node(tc, args[0]);
    if (argc >= 2) {
      if (!(args[1]->type == AST_LIT_STRING &&
            schema_reg_find(&tc->schema_reg, args[1]->data.lit_string.value,
                            args[1]->data.lit_string.length))) {
        typer__infer_node(tc, args[1]);
      }
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* #210: `[frame-view T $bytes]` — verified zero-copy view over a Unir frame. */
  if (hid == HEAD_FRAME_VIEW) {
    if (argc == 2) {
      TypeSpec sp;
      typer__infer_node(tc, args[1]);
      if (!typer__parse_type_node(tc, args[0], &sp, true) ||
          (sp.type != TYPE_STRUCT && sp.type != TYPE_PTR && sp.type != TYPE_SLICE)) {
        typer__errorf(tc, args[0]->start,
                      "type error: frame-view target must be a flat struct, [Ptr S], or [Slice S]");
        node->inferred_type = TYPE_DYN;
      } else {
        node->inferred_type       = (uint8_t)sp.type;
        node->inferred_struct_idx = sp.idx;
        node->inferred_buf_len    = sp.buf_len;
      }
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  /* Type System v2 Slices: `[as-slice $buf_or_arr]`, `[slice ...]`, `[slice-len]`, `[slice-get]`, `[slice-set]`. */
  if (hid == HEAD_AS_SLICE) {
    if (argc == 1) {
      typer__infer_node(tc, args[0]);
      JaclType rt = (JaclType)args[0]->inferred_type;
      if (rt == TYPE_BUF || rt == TYPE_TYPED_ARR || rt == TYPE_SLICE) {
        node->inferred_type       = TYPE_SLICE;
        node->inferred_struct_idx = args[0]->inferred_struct_idx;
      } else {
        typer__errorf(tc, args[0]->start,
                      "type error: as-slice expects [Buf N T], [Arr T], or [Slice T], got %s",
                      type_name(rt));
        node->inferred_type = TYPE_DYN;
      }
    }
    return;
  }
  if (hid == HEAD_SLICE_LEN) {
    if (argc == 1) {
      typer__infer_node(tc, args[0]);
      if (args[0]->inferred_type != TYPE_SLICE && args[0]->inferred_type != TYPE_DYN) {
        typer__errorf(tc, args[0]->start, "type error: slice-len expects [Slice T], got %s",
                      type_name((JaclType)args[0]->inferred_type));
      }
    }
    node->inferred_type = TYPE_U64;
    return;
  }
  if (hid == HEAD_SLICE_GET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2 && args[0]->inferred_type == TYPE_SLICE) {
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      node->inferred_buf_len    = el.buf_len;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_SLICE_SET) {
    if (argc == 3) {
      typer__infer_node(tc, args[0]);
      typer__infer_node(tc, args[1]);
      if (args[0]->inferred_type == TYPE_SLICE) {
        TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
        JaclType saved = tc->expected_type;
        if (el.type != TYPE_DYN) tc->expected_type = el.type;
        typer__infer_node(tc, args[2]);
        tc->expected_type = saved;
        if (el.type != TYPE_DYN) typer__check_value_compat(tc, el, args[2], NULL, 0);
      } else {
        typer__infer_node(tc, args[2]);
      }
    }
    node->inferred_type = TYPE_NIL;
    return;
  }
  if (hid == HEAD_SLICE) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc >= 2 && (args[0]->inferred_type == TYPE_BUF ||
                      args[0]->inferred_type == TYPE_SLICE ||
                      args[0]->inferred_type == TYPE_TYPED_ARR)) {
      node->inferred_type       = TYPE_SLICE;
      node->inferred_struct_idx = args[0]->inferred_struct_idx;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Explicit border: `[box $x]`, `[unbox T $v]` / `[unbox $b]`, `[to T $v]`, `[deref $b]`, `[swap $b $f]`. */
  if (hid == HEAD_BOX) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_UNBOX) {
    if (argc == 2) {
      /* Type System v2 explicit unboxing: `[unbox T $dyn_val]` -> static T */
      TypeSpec sp;
      typer__infer_node(tc, args[1]);
      if (!typer__parse_type_node(tc, args[0], &sp, true) || !is_static_type(sp.type)) {
        typer__errorf(tc, args[0]->start, "type error: unbox target must be a static type");
        node->inferred_type = TYPE_DYN;
      } else {
        node->inferred_type       = (uint8_t)sp.type;
        node->inferred_struct_idx = sp.idx;
        node->inferred_buf_len    = sp.buf_len;
      }
      return;
    }
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_TO) {
    if (argc == 2) {
      TypeSpec sp;
      typer__infer_node(tc, args[1]);
      if (typer__parse_type_node(tc, args[0], &sp, true)) {
        JaclType src = (JaclType)args[1]->inferred_type;
        if (src == TYPE_STR && is_numeric_type(sp.type)) {
          typer__errorf(tc, node->start, "type error: cannot convert str to %s", type_name(sp.type));
        }
        node->inferred_type       = (uint8_t)sp.type;
        node->inferred_struct_idx = sp.idx;
        node->inferred_buf_len    = sp.buf_len;
        return;
      }
    }
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_DEREF || hid == HEAD_SWAP || hid == HEAD_RESET || hid == HEAD_ATOM) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Control flow: if, while, for, try, with-ctx */
  if (hid == HEAD_IF) {
    /* if cond {then} [elif cond {then} ...] [else {else}] */
    JaclType common = TYPE_DYN;
    uint32_t common_idx = UINT32_MAX;
    uint32_t common_bl  = 0;
    bool have_branch = false;
    bool has_else = false;
    for (uint32_t i = 0; i < argc; i++) {
      if (typer__word_eq(args[i], "elif", 4) || typer__word_eq(args[i], "else", 4)) {
        if (typer__word_eq(args[i], "else", 4)) has_else = true;
        continue;
      }
      bool is_branch = (args[i]->type == AST_BLOCK);
      if (is_branch) {
        typer__scope_push(tc);
        typer__infer_node(tc, args[i]);
        typer__scope_pop(tc);
        if (!have_branch) {
          common     = (JaclType)args[i]->inferred_type;
          common_idx = args[i]->inferred_struct_idx;
          common_bl  = args[i]->inferred_buf_len;
          have_branch = true;
        } else if (common != (JaclType)args[i]->inferred_type ||
                   common_idx != args[i]->inferred_struct_idx) {
          common = TYPE_DYN;
          common_idx = UINT32_MAX;
          common_bl = 0;
        }
      } else {
        typer__infer_node(tc, args[i]);
      }
    }
    /* Two-block form `[if cond {then} {else}]` has an implicit else. */
    if (!has_else && argc == 3 && args[1]->type == AST_BLOCK && args[2]->type == AST_BLOCK)
      has_else = true;
    if (has_else && have_branch) {
      node->inferred_type       = (uint8_t)common;
      node->inferred_struct_idx = common_idx;
      node->inferred_buf_len    = common_bl;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  /* #371: Open-by-default `match` (with optional schema-checked sum validation).
   *   match $scrut { Pat [bind] { body } ... [else [x] { body }] }
   *   match SchemaName $scrut { ... }
   *   match $scrut as SchemaName { ... } */
  if (hid == HEAD_MATCH) {
    AstNode* scrut = NULL;
    AstNode* arms_blk = NULL;
    AstNode* schema_node = NULL;
    const char* sname = NULL;
    uint32_t sname_len = 0;

    if (argc == 2 && args[1]->type == AST_BLOCK) {
      scrut = args[0];
      arms_blk = args[1];
    } else if (argc == 3 && args[0]->type == AST_LIT_STRING && args[2]->type == AST_BLOCK) {
      sname = args[0]->data.lit_string.value;
      sname_len = args[0]->data.lit_string.length;
      scrut = args[1];
      arms_blk = args[2];
    } else if (argc == 4 && typer__word_eq(args[1], "as", 2) &&
               args[2]->type == AST_LIT_STRING && args[3]->type == AST_BLOCK) {
      scrut = args[0];
      sname = args[2]->data.lit_string.value;
      sname_len = args[2]->data.lit_string.length;
      arms_blk = args[3];
    } else {
      typer__errorf(tc, node->start,
                    "type error: match expects `match $expr { ... }` or `match Schema $expr { ... }`");
      node->inferred_type = TYPE_DYN;
      return;
    }

    typer__infer_node(tc, scrut);

    if (sname) {
      schema_node = schema_reg_find(&tc->schema_reg, sname, sname_len);
      if (!schema_node || schema_node->type != AST_DEFSCHEMA ||
          schema_node->data.defschema.kind != SCHEMA_KIND_SUM) {
        typer__errorf(tc, node->start,
                      "type error: match schema '%.*s' is not a declared sum schema",
                      (int)sname_len, sname);
        schema_node = NULL;
      }
    }

    bool covered[SCHEMA_MAX_MEMBERS];
    memset(covered, 0, sizeof(covered));
    bool has_fallback = false;
    JaclType common = TYPE_DYN;
    uint32_t common_idx = UINT32_MAX;
    uint32_t common_bl = 0;
    bool have_branch = false;

    for (uint32_t i = 0; i < arms_blk->data.block.count; i++) {
      AstNode* arm = arms_blk->data.block.commands[i];
      if (!arm || arm->type != AST_COMMAND || arm->data.command.arg_count < 1) {
        typer__errorf(tc, arm ? arm->start : arms_blk->start,
                      "type error: invalid match arm (expected `Pattern [bind] { body }`)");
        continue;
      }
      uint32_t ac = arm->data.command.arg_count;
      AstNode* pat = arm->data.command.head;
      AstNode* body = arm->data.command.args[ac - 1];
      if (!body || body->type != AST_BLOCK || ac > 2) {
        typer__errorf(tc, arm->start,
                      "type error: match arm expects `Pattern [bind] { body }`");
        continue;
      }
      bool is_else = pat && (typer__word_eq(pat, "else", 4) || typer__word_eq(pat, "_", 1));
      AstNode* bind_tok = (ac == 2) ? arm->data.command.args[0] : NULL;
      if (bind_tok && bind_tok->type != AST_LIT_STRING) {
        typer__errorf(tc, bind_tok->start, "type error: match arm binding must be a variable name");
        bind_tok = NULL;
      }

      if (is_else) {
        has_fallback = true;
      } else if (schema_node && pat && pat->type == AST_LIT_STRING) {
        const char* vn = pat->data.lit_string.value;
        uint32_t vl = pat->data.lit_string.length;
        int found = -1;
        for (uint32_t vi = 0; vi < schema_node->data.defschema.entry_count; vi++) {
          if (schema_node->data.defschema.entry_name_lens[vi] == vl &&
              memcmp(schema_node->data.defschema.entry_names[vi], vn, vl) == 0) {
            found = (int)vi;
            break;
          }
        }
        if (found < 0) {
          typer__errorf(tc, pat->start,
                        "type error: unknown variant '%.*s' for sum schema '%.*s'",
                        (int)vl, vn, (int)sname_len, sname);
        } else {
          if ((uint32_t)found < SCHEMA_MAX_MEMBERS) covered[found] = true;
          bool has_payload = schema_node->data.defschema.entry_type_lens[found] > 0;
          if (!has_payload && bind_tok) {
            typer__errorf(tc, bind_tok->start,
                          "type error: unit variant '%.*s' of '%.*s' carries no payload",
                          (int)vl, vn, (int)sname_len, sname);
          } else if (has_payload && !bind_tok) {
            typer__errorf(tc, pat->start,
                          "type error: variant '%.*s' of '%.*s' carries a payload (bind it or use '_')",
                          (int)vl, vn, (int)sname_len, sname);
          }
        }
      }

      typer__scope_push(tc);
      if (bind_tok && !typer__word_eq(bind_tok, "_", 1)) {
        JaclType bty = is_else ? (JaclType)scrut->inferred_type : TYPE_DYN;
        uint32_t bidx = is_else ? scrut->inferred_struct_idx : UINT32_MAX;
        uint32_t bbl = is_else ? scrut->inferred_buf_len : 0;
        typer__scope_add_full(tc, bind_tok->data.lit_string.value,
                              bind_tok->data.lit_string.length,
                              bind_tok->scope_mark, bty, bidx, bbl, 0, false, false);
      }
      typer__infer_node(tc, body);
      typer__scope_pop(tc);

      if (!have_branch) {
        common = (JaclType)body->inferred_type;
        common_idx = body->inferred_struct_idx;
        common_bl = body->inferred_buf_len;
        have_branch = true;
      } else if (common != (JaclType)body->inferred_type ||
                 common_idx != body->inferred_struct_idx) {
        common = TYPE_DYN;
        common_idx = UINT32_MAX;
        common_bl = 0;
      }
    }

    bool all_covered = false;
    if (schema_node && !has_fallback) {
      all_covered = true;
      for (uint32_t vi = 0; vi < schema_node->data.defschema.entry_count && vi < SCHEMA_MAX_MEMBERS; vi++) {
        if (!covered[vi]) {
          all_covered = false;
          typer__errorf(tc, node->start,
                        "type error: non-exhaustive match on schema '%.*s': missing variant '%.*s' (add an arm or 'else')",
                        (int)sname_len, sname,
                        (int)schema_node->data.defschema.entry_name_lens[vi],
                        schema_node->data.defschema.entry_names[vi]);
        }
      }
    }

    if ((has_fallback || all_covered) && have_branch) {
      node->inferred_type       = (uint8_t)common;
      node->inferred_struct_idx = common_idx;
      node->inferred_buf_len    = common_bl;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  if (hid == HEAD_WHILE) {
    if (argc >= 1) typer__infer_node(tc, args[0]);
    if (argc >= 2) {
      typer__scope_push(tc);
      typer__infer_node(tc, args[1]);
      typer__scope_pop(tc);
    }
    node->inferred_type = TYPE_NIL;
    return;
  }

  if (hid == HEAD_FOR) {
    /* Valid shapes:
     *   for $coll { body }               (argc == 2, args[1] is block -> $it)
     *   for $coll $cb                    (argc == 2, args[1] is expr)
     *   for $coll var { body }           (argc == 3, args[2] is block)
     *   for $coll k v { body }           (argc == 4, args[3] is block) */
    if (argc < 2 || argc > 4 || (argc >= 3 && args[argc - 1]->type != AST_BLOCK)) {
      typer__errorf(tc, node->start,
                    "for requires: $collection { body }, $collection [enum] value { body }, or $collection $callback");
      node->inferred_type = TYPE_NIL;
      return;
    }
    typer__infer_node(tc, args[0]);
    TypeSpec elem = { TYPE_DYN, UINT32_MAX, 0, 0 };
    JaclType ct = (JaclType)args[0]->inferred_type;
    if ((ct == TYPE_STREAM || ct == TYPE_BUF || ct == TYPE_SLICE || ct == TYPE_TYPED_ARR) &&
        args[0]->inferred_struct_idx != UINT32_MAX) {
      elem = typer__decode_idx(tc, args[0]->inferred_struct_idx);
    }
    if (argc == 2 && args[1]->type != AST_BLOCK) {
      typer__infer_node(tc, args[1]);
      node->inferred_type = TYPE_NIL;
      return;
    }
    typer__scope_push(tc);
    if (argc == 2) {
      typer__scope_add_full(tc, "it", 2, 0, elem.type, elem.idx, elem.buf_len, 0, false, false);
      typer__infer_node(tc, args[1]);
    } else if (argc == 3) {
      if (args[1]->type == AST_LIT_STRING) {
        typer__scope_add_full(tc, args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                              args[1]->scope_mark, elem.type, elem.idx, elem.buf_len, 0, false, false);
      }
      typer__infer_node(tc, args[2]);
    } else if (argc == 4) {
      JaclType kt = (ct == TYPE_VEC || ct == TYPE_STREAM || ct == TYPE_BUF ||
                     ct == TYPE_SLICE || ct == TYPE_TYPED_ARR)
                    ? TYPE_I32 : TYPE_DYN;
      if (args[1]->type == AST_LIT_STRING) {
        typer__scope_add_full(tc, args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                              args[1]->scope_mark, kt, UINT32_MAX, 0, 0, false, false);
      }
      if (args[2]->type == AST_LIT_STRING) {
        typer__scope_add_full(tc, args[2]->data.lit_string.value, args[2]->data.lit_string.length,
                              args[2]->scope_mark, elem.type, elem.idx, elem.buf_len, 0, false, false);
      }
      typer__infer_node(tc, args[3]);
    }
    typer__scope_pop(tc);
    node->inferred_type = TYPE_NIL;
    return;
  }

  if (hid == HEAD_TRY) {
    if (argc == 3) {
      typer__scope_push(tc);
      typer__infer_node(tc, args[0]);
      typer__scope_pop(tc);
      typer__scope_push(tc);
      if (args[1]->type == AST_LIT_STRING) {
        typer__scope_add_full(tc, args[1]->data.lit_string.value, args[1]->data.lit_string.length,
                              args[1]->scope_mark, TYPE_DYN, UINT32_MAX, 0, 0, false, false);
      }
      typer__infer_node(tc, args[2]);
      typer__scope_pop(tc);
      if (args[0]->inferred_type == args[2]->inferred_type &&
          args[0]->inferred_struct_idx == args[2]->inferred_struct_idx) {
        node->inferred_type       = args[0]->inferred_type;
        node->inferred_struct_idx = args[0]->inferred_struct_idx;
        node->inferred_buf_len    = args[0]->inferred_buf_len;
      } else {
        node->inferred_type = TYPE_DYN;
      }
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  if (hid == HEAD_WITH_CTX) {
    /* with-ctx { field val, ... } { body } */
    if (argc >= 2 && args[0]->type == AST_BLOCK) {
      const TyperStruct* ctx = &tc->structs[1];
      for (uint32_t i = 0; i < args[0]->data.block.count; i++) {
        AstNode* entry = args[0]->data.block.commands[i];
        if (!entry || entry->type != AST_COMMAND || !entry->data.command.head ||
            entry->data.command.head->type != AST_LIT_STRING || entry->data.command.arg_count < 1)
          continue;
        const char* fn = entry->data.command.head->data.lit_string.value;
        uint32_t    fl = entry->data.command.head->data.lit_string.length;
        AstNode*    fv = entry->data.command.args[0];
        int fi = typer__struct_find_field(ctx, fn, fl);
        if (fi < 0) {
          typer__errorf(tc, entry->start, "no field '%.*s' on ctx", (int)fl, fn);
          typer__infer_node(tc, fv);
          continue;
        }
        JaclType ft = (JaclType)ctx->field_types[fi];
        JaclType saved = tc->expected_type;
        if (ft != TYPE_DYN) tc->expected_type = ft;
        typer__infer_node(tc, fv);
        tc->expected_type = saved;
        if (ft != TYPE_DYN) {
          JaclType act = typer__retype_literal(tc, fv, ft);
          if (act != ft) {
            char msg[256];
            jacl_format_field_mismatch(msg, sizeof(msg), "ctx", 3, fn, fl, ft, act);
            typer__error(tc, fv->start.line, fv->start.column, msg);
          }
        }
      }
    }
    if (argc >= 2) {
      typer__scope_push(tc);
      typer__infer_node(tc, args[argc - 1]);
      typer__scope_pop(tc);
      node->inferred_type       = args[argc - 1]->inferred_type;
      node->inferred_struct_idx = args[argc - 1]->inferred_struct_idx;
      node->inferred_buf_len    = args[argc - 1]->inferred_buf_len;
    } else {
      node->inferred_type = TYPE_DYN;
    }
    return;
  }

  /* Yield inside generators. */
  if (hid == HEAD_YIELD) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (tc->in_generator && argc >= 1) {
      if (tc->yield_elem_idx == UINT32_MAX) {
        JaclType yt = (JaclType)args[0]->inferred_type;
        if (yt == TYPE_STRUCT || typer__is_wide_scalar(yt)) {
          typer__errorf(tc, args[0]->start,
                        "yield of typed value (%s) in an unannotated generator; annotate return as [Stream %s]",
                        type_name(yt), type_name(yt));
        }
      } else {
        TypeSpec want = typer__decode_idx(tc, tc->yield_elem_idx);
        typer__check_value_compat(tc, want, args[0], NULL, 0);
      }
    }
    node->inferred_type = TYPE_NIL;
    return;
  }

  /* Compile-time `[assert-type EXPR TYPE]` */
  if (hid == HEAD_ASSERT_TYPE) {
    if (argc == 2) {
      TypeSpec want;
      typer__infer_node(tc, args[0]);
      if (!typer__parse_type_node(tc, args[1], &want, false)) {
        const char* tn = args[1]->type == AST_LIT_STRING ? args[1]->data.lit_string.value : "?";
        uint32_t    tl = args[1]->type == AST_LIT_STRING ? args[1]->data.lit_string.length : 1;
        typer__errorf(tc, args[1]->start, "assert-type: unknown type '%.*s'", (int)tl, tn);
      } else {
        JaclType act = (JaclType)args[0]->inferred_type;
        if (act != want.type || (want.type == TYPE_STRUCT && args[0]->inferred_struct_idx != want.idx)) {
          typer__errorf(tc, node->start, "assert-type failed: expected %s, got %s",
                        type_name(want.type), type_name(act));
        }
      }
    }
    node->inferred_type = TYPE_NIL;
    return;
  }

  /* Typed pointer builtins: ptr-null, ptr-cast, ptr-addr, ptr-deref, ptr-offset, ptr-diff, addr. */
  if (hid == HEAD_PTR_NULL) {
    if (argc == 1) {
      TypeSpec sp;
      if (!typer__parse_type_node(tc, args[0], &sp, false) || sp.type != TYPE_PTR) {
        char msg[256]; jacl_format_ptr_null_bad_arg(msg, sizeof(msg));
        typer__error(tc, node->start.line, node->start.column, msg);
        node->inferred_type = TYPE_DYN;
      } else {
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = sp.idx;
      }
    }
    return;
  }
  if (hid == HEAD_PTR_CAST) {
    if (argc == 2) {
      TypeSpec sp;
      typer__infer_node(tc, args[1]);
      if (!typer__parse_type_node(tc, args[0], &sp, false) || sp.type != TYPE_PTR) {
        char msg[256]; jacl_format_ptr_cast_bad_first_arg(msg, sizeof(msg));
        typer__error(tc, node->start.line, node->start.column, msg);
        node->inferred_type = TYPE_DYN;
      } else {
        JaclType vt = typer__retype_literal(tc, args[1], TYPE_U64);
        if (vt != TYPE_U64 && vt != TYPE_PTR && vt != TYPE_DYN) {
          char msg[256]; jacl_format_ptr_cast_value_not_u64(msg, sizeof(msg), vt);
          typer__error(tc, args[1]->start.line, args[1]->start.column, msg);
        }
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = sp.idx;
      }
    }
    return;
  }
  if (hid == HEAD_PTR_ADDR) {
    if (argc == 1) {
      typer__infer_node(tc, args[0]);
      if (args[0]->inferred_type != TYPE_PTR && args[0]->inferred_type != TYPE_DYN) {
        char msg[256]; jacl_format_ptr_op_expects_ptr(msg, sizeof(msg), "ptr-addr", (JaclType)args[0]->inferred_type);
        typer__error(tc, args[0]->start.line, args[0]->start.column, msg);
      }
    }
    node->inferred_type = TYPE_U64;
    return;
  }
  if (hid == HEAD_PTR_DEREF) {
    if (argc == 1) {
      typer__infer_node(tc, args[0]);
      if (args[0]->inferred_type == TYPE_PTR) {
        TypeSpec pt = typer__decode_idx(tc, args[0]->inferred_struct_idx);
        node->inferred_type       = (uint8_t)pt.type;
        node->inferred_struct_idx = pt.idx;
        node->inferred_buf_len    = pt.buf_len;
        return;
      }
      if (args[0]->inferred_type != TYPE_DYN) {
        char msg[256]; jacl_format_ptr_op_expects_ptr(msg, sizeof(msg), "ptr-deref", (JaclType)args[0]->inferred_type);
        typer__error(tc, args[0]->start.line, args[0]->start.column, msg);
      }
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_PTR_OFFSET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2) {
      if (args[0]->inferred_type == TYPE_PTR) {
        JaclType ot = (JaclType)args[1]->inferred_type;
        if (ot != TYPE_DYN && !is_int_type(ot)) {
          char msg[256]; jacl_format_ptr_offset_non_numeric(msg, sizeof(msg), ot);
          typer__error(tc, args[1]->start.line, args[1]->start.column, msg);
        }
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = args[0]->inferred_struct_idx;
        return;
      }
      if (args[0]->inferred_type != TYPE_DYN) {
        char msg[256]; jacl_format_ptr_op_expects_ptr(msg, sizeof(msg), "ptr-offset", (JaclType)args[0]->inferred_type);
        typer__error(tc, args[0]->start.line, args[0]->start.column, msg);
      }
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_PTR_DIFF) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2) {
      JaclType a = (JaclType)args[0]->inferred_type;
      JaclType b = (JaclType)args[1]->inferred_type;
      if ((a != TYPE_PTR && a != TYPE_DYN) || (b != TYPE_PTR && b != TYPE_DYN)) {
        char msg[256]; jacl_format_ptr_diff_expects_two(msg, sizeof(msg), a, b);
        typer__error(tc, node->start.line, node->start.column, msg);
      } else if (a == TYPE_PTR && b == TYPE_PTR &&
                 args[0]->inferred_struct_idx != args[1]->inferred_struct_idx) {
        char msg[256]; jacl_format_ptr_diff_pointee_mismatch(msg, sizeof(msg));
        typer__error(tc, node->start.line, node->start.column, msg);
      }
    }
    node->inferred_type = TYPE_I64;
    return;
  }
  if (hid == HEAD_ADDR) {
    if (argc == 1) {
      typer__infer_node(tc, args[0]);
      JaclType t = (JaclType)args[0]->inferred_type;
      if (is_static_type(t)) {
        TypeSpec sp = { t, args[0]->inferred_struct_idx, args[0]->inferred_buf_len, 0 };
        /* `[addr $nested_buf]` takes the flat base address of the leaf element. */
        while (sp.type == TYPE_BUF && sp.idx != UINT32_MAX) {
          sp = typer__decode_idx(tc, sp.idx);
        }
        node->inferred_type       = TYPE_PTR;
        node->inferred_struct_idx = typer__encode_spec(tc, sp);
        return;
      }
    }
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Buffer builtins: buf-len, buf-get, buf-set, buf-unchecked-get, buf-unchecked-set. */
  if (hid == HEAD_BUF_LEN) {
    if (argc == 1) typer__infer_node(tc, args[0]);
    node->inferred_type = TYPE_I32;
    return;
  }
  if (hid == HEAD_BUF_GET || hid == HEAD_BUF_UGET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2 && args[0]->inferred_type == TYPE_BUF) {
      if (args[1]->type == AST_LIT_INT && args[0]->inferred_buf_len > 0) {
        int64_t idx = args[1]->data.lit_int.value;
        if (idx < 0 || (uint64_t)idx >= args[0]->inferred_buf_len) {
          char bdesc[64];
          TypeSpec bsp = { TYPE_BUF, args[0]->inferred_struct_idx, args[0]->inferred_buf_len, 0 };
          typer__format_spec(tc, bsp, bdesc, sizeof(bdesc));
          typer__errorf(tc, args[1]->start, "buf index %" PRId64 " out of bounds for %s", idx, bdesc);
        }
      }
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      node->inferred_buf_len    = el.buf_len;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_BUF_SET || hid == HEAD_BUF_USET) {
    if (argc == 3) {
      typer__infer_node(tc, args[0]);
      typer__infer_node(tc, args[1]);
      if (args[0]->inferred_type == TYPE_BUF) {
        TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
        JaclType saved = tc->expected_type;
        if (el.type != TYPE_DYN) tc->expected_type = el.type;
        typer__infer_node(tc, args[2]);
        tc->expected_type = saved;
        if (el.type != TYPE_DYN) {
          JaclType act = typer__retype_literal(tc, args[2], el.type);
          if (act != el.type) {
            typer__errorf(tc, args[2]->start,
                          "buf-set value type %s does not match buf element type %s",
                          type_name(act), type_name(el.type));
          } else if (el.type == TYPE_PTR && el.idx != UINT32_MAX &&
                     args[2]->inferred_struct_idx != UINT32_MAX && args[2]->inferred_struct_idx != el.idx) {
            typer__errorf(tc, args[2]->start,
                          "buf-set value is a pointer to a different type than the buf's [Ptr T]");
          }
        }
      } else {
        typer__infer_node(tc, args[2]);
      }
    }
    node->inferred_type = TYPE_NIL;
    return;
  }

  /* Dynamic collections & explicit-border guards. */
  if (hid == HEAD_VEC) {
    for (uint32_t i = 0; i < argc; i++) {
      typer__infer_node(tc, args[i]);
      typer__check_dyn_collection_elem(tc, args[i], "vec");
    }
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_VEC_PUSH) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2) typer__check_dyn_collection_elem(tc, args[1], "vec");
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_VEC_GET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2 && args[0]->inferred_type == TYPE_STREAM) {
      typer__errorf(tc, args[0]->start,
                    "vec-get requires a vector; got stream (use collect to materialize)");
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_VEC_LEN || hid == HEAD_MAP_LEN || hid == HEAD_ARR_LEN ||
      hid == HEAD_LENGTH || hid == HEAD_BYTE_LENGTH || hid == HEAD_HASH) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_I32;
    return;
  }
  if (hid == HEAD_VEC_SET || hid == HEAD_VEC_CONCAT || hid == HEAD_VEC_SLICE) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (hid == HEAD_VEC_SET && argc == 3) typer__check_dyn_collection_elem(tc, args[2], "vec");
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_MAP) {
    for (uint32_t i = 0; i < argc; i++) {
      typer__infer_node(tc, args[i]);
      typer__check_dyn_collection_elem(tc, args[i], "map");
    }
    node->inferred_type = TYPE_MAP;
    return;
  }
  if (hid == HEAD_MAP_SET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 3) typer__check_dyn_collection_elem(tc, args[2], "map");
    node->inferred_type = TYPE_MAP;
    return;
  }
  if (hid == HEAD_MAP_REMOVE) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_MAP;
    return;
  }
  if (hid == HEAD_MAP_KEYS || hid == HEAD_MAP_VALS) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_MAP_HAS || hid == HEAD_BOX_Q || hid == HEAD_ATOM_Q ||
      hid == HEAD_FUTURE_Q || hid == HEAD_ERROR_Q || hid == HEAD_DONE_Q ||
      hid == HEAD_FILE_EXISTS || hid == HEAD_TAINTED_Q || hid == HEAD_SECRET_Q ||
      hid == HEAD_STARTS_WITH || hid == HEAD_ENDS_WITH) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_BOOL;
    return;
  }

  /* Mutable arr ops (both untyped `[arr ...]` and typed `[Arr T]`). */
  if (hid == HEAD_ARR) {
    for (uint32_t i = 0; i < argc; i++) {
      typer__infer_node(tc, args[i]);
      typer__check_dyn_collection_elem(tc, args[i], "arr");
    }
    node->inferred_type = TYPE_ARR;
    return;
  }
  if (hid == HEAD_ARR_GET) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 2 && args[0]->inferred_type == TYPE_TYPED_ARR) {
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      node->inferred_buf_len    = el.buf_len;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_ARR_POP) {
    if (argc == 1) typer__infer_node(tc, args[0]);
    if (argc == 1 && args[0]->inferred_type == TYPE_TYPED_ARR) {
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      node->inferred_buf_len    = el.buf_len;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_ARR_PUSH || hid == HEAD_ARR_SET) {
    uint32_t vi = (hid == HEAD_ARR_PUSH) ? 1 : 2;
    if (argc > vi) {
      typer__infer_node(tc, args[0]);
      if (hid == HEAD_ARR_SET) typer__infer_node(tc, args[1]);
      if (args[0]->inferred_type == TYPE_TYPED_ARR) {
        TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
        JaclType saved = tc->expected_type;
        if (el.type != TYPE_DYN) tc->expected_type = el.type;
        typer__infer_node(tc, args[vi]);
        tc->expected_type = saved;
        if (el.type != TYPE_DYN) typer__check_value_compat(tc, el, args[vi], NULL, 0);
      } else {
        typer__infer_node(tc, args[vi]);
        typer__check_dyn_collection_elem(tc, args[vi], "arr");
      }
    }
    node->inferred_type = TYPE_NIL;
    return;
  }

  /* Streams & string builtins. */
  if (hid == HEAD_RANGE || hid == HEAD_RANGE_INCLUSIVE) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type       = TYPE_STREAM;
    node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_I64);
    return;
  }
  if (hid == HEAD_LINES) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type       = TYPE_STREAM;
    node->inferred_struct_idx = JACL_SCALAR_TYPE_IDX(TYPE_STR);
    return;
  }
  if ((hid == HEAD_FILTER || hid == HEAD_TAKE) &&
      !typer__find_proc(tc, head->data.lit_string.value, head->data.lit_string.length)) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (hid == HEAD_FILTER && argc >= 2 && args[0]->inferred_type == TYPE_STREAM &&
        args[0]->inferred_struct_idx != UINT32_MAX) {
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      AstNode* cb = args[1];
      bool is_inline = (cb->type == AST_COMMAND &&
                        (cb->data.command.head_id == HEAD_PROC ||
                         (cb->data.command.head && cb->data.command.head->type == AST_LIT_STRING &&
                          cb->data.command.head->data.lit_string.length == 1 &&
                          cb->data.command.head->data.lit_string.value[0] == '\\')));
      if (el.type == TYPE_STRUCT && !is_inline) {
        typer__errorf(tc, cb->start, "stream HOF over struct stream requires an inline callback");
      }
    }
    if (argc >= 1) {
      node->inferred_type       = args[0]->inferred_type;
      node->inferred_struct_idx = args[0]->inferred_struct_idx;
    } else {
      node->inferred_type = TYPE_STREAM;
    }
    return;
  }
  if (hid == HEAD_TRANSFORM) {
    if (argc >= 1) typer__infer_node(tc, args[0]);
    if (argc >= 1 && args[0]->inferred_type == TYPE_VEC) {
      for (uint32_t i = 1; i < argc; i++) typer__infer_node(tc, args[i]);
      node->inferred_type       = TYPE_VEC;
      node->inferred_struct_idx = UINT32_MAX;
      return;
    }
    node->inferred_type       = TYPE_STREAM;
    node->inferred_struct_idx = UINT32_MAX;
    uint32_t src_eidx = (argc >= 1 && args[0]->inferred_type == TYPE_STREAM)
                        ? args[0]->inferred_struct_idx : UINT32_MAX;
    if (argc >= 2 && src_eidx != UINT32_MAX) {
      TypeSpec el = typer__decode_idx(tc, src_eidx);
      AstNode* mapper = args[1];
      bool is_inline = (mapper->type == AST_COMMAND &&
                        (mapper->data.command.head_id == HEAD_PROC ||
                         (mapper->data.command.head && mapper->data.command.head->type == AST_LIT_STRING &&
                          mapper->data.command.head->data.lit_string.length == 1 &&
                          mapper->data.command.head->data.lit_string.value[0] == '\\')));
      if (el.type == TYPE_STRUCT && !is_inline) {
        typer__errorf(tc, mapper->start, "stream HOF over struct stream requires an inline callback");
      }
      AstNode* probe_body = NULL;
      AstNode  synth_cmd;
      const char* pname = "it";
      uint32_t    plen  = 2;
      if (mapper->type == AST_COMMAND) {
        uint16_t mhid = mapper->data.command.head_id;
        AstNode* mh  = mapper->data.command.head;
        uint32_t ma  = mapper->data.command.arg_count;
        AstNode** margs = mapper->data.command.args;
        if (mhid == HEAD_PROC && ma >= 2) {
          bool hns = (ma >= 3 && margs[0]->type == AST_LIT_STRING && typer__is_param_list_node(margs[1]));
          AstNode* mp = hns ? margs[1] : margs[0];
          probe_body  = margs[ma - 1];
          const char* pns[TYPER_MAX_PROC_PARAMS];
          uint32_t    pls[TYPER_MAX_PROC_PARAMS];
          TypeSpec    pss[TYPER_MAX_PROC_PARAMS];
          uint32_t    mpc = typer__parse_proc_params(tc, mp, pns, pls, pss, NULL, false, false);
          if (mpc >= 1) { pname = pns[0]; plen = pls[0]; }
        } else if (mh && mh->type == AST_LIT_STRING && mh->data.lit_string.length == 1 &&
                   mh->data.lit_string.value[0] == '\\' && ma >= 1) {
          if (ma == 2 && typer__is_param_list_node(margs[0]) && margs[1]->type == AST_BLOCK) {
            const char* pns[TYPER_MAX_PROC_PARAMS];
            uint32_t    pls[TYPER_MAX_PROC_PARAMS];
            TypeSpec    pss[TYPER_MAX_PROC_PARAMS];
            uint32_t    mpc = typer__parse_proc_params(tc, margs[0], pns, pls, pss, NULL, false, false);
            if (mpc >= 1) { pname = pns[0]; plen = pls[0]; }
            probe_body = margs[1];
          } else {
            memset(&synth_cmd, 0, sizeof(synth_cmd));
            synth_cmd.type = AST_COMMAND;
            synth_cmd.start = mapper->start;
            synth_cmd.end = mapper->end;
            synth_cmd.data.command.head = margs[0];
            synth_cmd.data.command.head_id = (uint16_t)ast__compute_head_id(margs[0]);
            synth_cmd.data.command.args = (ma > 1) ? &margs[1] : NULL;
            synth_cmd.data.command.arg_count = ma - 1;
            probe_body = &synth_cmd;
          }
        }
      }
      if (probe_body) {
        TyperResult probe_res = {0};
        TyperResult* saved_res = tc->result;
        tc->result = &probe_res;
        typer__scope_push(tc);
        typer__scope_add_full(tc, pname, plen, 0, el.type, el.idx, el.buf_len, el.buf_inner_len, false, true);
        typer__infer_node(tc, probe_body);
        typer__scope_pop(tc);
        tc->result = saved_res;
        if (probe_res.error_count == 0) {
          TypeSpec out_sp = { (JaclType)probe_body->inferred_type,
                              probe_body->inferred_struct_idx,
                              probe_body->inferred_buf_len,
                              probe_body->inferred_buf_inner_len };
          node->inferred_struct_idx = typer__encode_spec(tc, out_sp);
        }
      } else {
        typer__infer_node(tc, mapper);
      }
    } else {
      for (uint32_t i = 1; i < argc; i++) typer__infer_node(tc, args[i]);
    }
    return;
  }
  if (hid == HEAD_COLLECT) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_FIRST) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    if (argc == 1 && args[0]->inferred_type == TYPE_STREAM &&
        args[0]->inferred_struct_idx != UINT32_MAX) {
      TypeSpec el = typer__decode_idx(tc, args[0]->inferred_struct_idx);
      node->inferred_type       = (uint8_t)el.type;
      node->inferred_struct_idx = el.idx;
      return;
    }
    node->inferred_type = TYPE_DYN;
    return;
  }
  if (hid == HEAD_TO_STRING || hid == HEAD_CONCAT || hid == HEAD_BUF_STRING) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_STR;
    return;
  }
  if (hid == HEAD_PRINT) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_NIL;
    return;
  }
  if (hid == HEAD_PARALLEL) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_VEC;
    return;
  }
  if (hid == HEAD_RACE) {
    JaclType common = TYPE_DYN;
    for (uint32_t i = 0; i < argc; i++) {
      typer__infer_node(tc, args[i]);
      if (i == 0) common = (JaclType)args[i]->inferred_type;
      else if (common != (JaclType)args[i]->inferred_type) common = TYPE_DYN;
    }
    node->inferred_type = (uint8_t)common;
    return;
  }
  if (hid == HEAD_SPAWN || hid == HEAD_AWAIT) {
    for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
    node->inferred_type = TYPE_DYN;
    return;
  }

  /* Struct constructor: `[Point x 1 y 2]` */
  const char* hname = head->data.lit_string.value;
  uint32_t    hlen  = head->data.lit_string.length;
  uint32_t    sidx  = typer__struct_index(tc, hname, hlen);
  if (sidx != UINT32_MAX) {
    const TyperStruct* s = &tc->structs[sidx];
    for (uint32_t i = 0; i + 1 < argc; i += 2) {
      AstNode* fn_node = args[i];
      AstNode* fv_node = args[i + 1];
      int fi = (fn_node->type == AST_LIT_STRING)
               ? typer__struct_find_field(s, fn_node->data.lit_string.value,
                                          fn_node->data.lit_string.length) : -1;
      if (fi >= 0) {
        TypeSpec fsp = { (JaclType)s->field_types[fi], s->field_struct_idxs[fi],
                         s->field_buf_lens[fi], 0 };
        JaclType saved = tc->expected_type;
        if (fsp.type != TYPE_DYN) tc->expected_type = fsp.type;
        typer__infer_node(tc, fv_node);
        tc->expected_type = saved;
        if (fsp.type != TYPE_DYN) {
          typer__check_value_compat(tc, fsp, fv_node,
                                    s->field_names[fi], s->field_name_lens[fi]);
        }
      } else {
        typer__infer_node(tc, fv_node);
      }
    }
    node->inferred_type       = TYPE_STRUCT;
    node->inferred_struct_idx = sidx;
    return;
  }

  /* Named proc / extern call. */
  const TyperProc* proc = typer__find_proc(tc, hname, hlen);
  if (proc) {
    bool has_spread = typer__has_spread_arg(node);
    uint32_t eff_argc = argc + piped;
    if (!has_spread && !proc->is_variadic && eff_argc != proc->param_count) {
      typer__errorf(tc, node->start, "proc '%.*s' expects %u arguments but got %u",
                    (int)proc->name_len, proc->name, (unsigned)proc->param_count, eff_argc);
    } else if (!has_spread && proc->is_variadic && eff_argc < proc->fixed_param_count) {
      typer__errorf(tc, node->start, "proc '%.*s' expects at least %u arguments but got %u",
                    (int)proc->name_len, proc->name, (unsigned)proc->fixed_param_count, eff_argc);
    }
    for (uint32_t i = 0; i < argc; i++) {
      uint32_t pi = i + piped;
      TypeSpec psp = { TYPE_DYN, UINT32_MAX, 0, 0 };
      if (pi < proc->param_count && !(proc->is_variadic && pi >= proc->fixed_param_count)) {
        psp.type    = (JaclType)proc->param_types[pi];
        psp.idx     = proc->param_struct_idxs[pi];
        psp.buf_len = proc->param_buf_lens[pi];
      }
      JaclType saved = tc->expected_type;
      if (psp.type != TYPE_DYN) tc->expected_type = psp.type;
      typer__infer_node(tc, args[i]);
      tc->expected_type = saved;

      if (psp.type == TYPE_DYN) {
        /* Explicit border: refuse silently passing bare struct to untyped dyn param?
         * Keep compatible with polymorphic builtins while checking explicit typed params. */
        continue;
      }

      /* Allow [Buf N T] -> [Ptr T] (and [Ptr [Buf N T]] slice passing) at proc/extern call sites. */
      if (psp.type == TYPE_PTR && args[i]->inferred_type == TYPE_BUF) {
        TypeSpec arg_buf = { TYPE_BUF, args[i]->inferred_struct_idx, args[i]->inferred_buf_len, 0 };
        uint32_t arg_buf_idx = typer__encode_spec(tc, arg_buf);
        if (psp.idx != UINT32_MAX &&
            args[i]->inferred_struct_idx != psp.idx &&
            arg_buf_idx != psp.idx) {
          typer__errorf(tc, args[i]->start,
                        "type error: argument %u of %.*s: [Buf] element type does not match [Ptr] pointee",
                        i + 1, (int)proc->name_len, proc->name);
        }
        continue;
      }

      /* Non-capturing proc name passed as [FnPtr {P...} R] argument. */
      if (psp.type == TYPE_FNPTR && args[i]->type == AST_VAR_REF) {
        const TyperProc* fp = typer__find_proc(tc, args[i]->data.var_ref.name,
                                               args[i]->data.var_ref.length);
        if (fp) {
          args[i]->inferred_type       = TYPE_FNPTR;
          args[i]->inferred_struct_idx = psp.idx;
          continue;
        }
      }

      JaclType act = typer__retype_literal(tc, args[i], psp.type);
      if (act != psp.type) {
        typer__errorf(tc, args[i]->start,
                      "type error: argument %u of %.*s expected %s, got %s",
                      i + 1, (int)proc->name_len, proc->name,
                      type_name(psp.type), type_name(act));
      } else if (psp.type == TYPE_STRUCT && psp.idx != UINT32_MAX &&
                 args[i]->inferred_struct_idx != UINT32_MAX &&
                 args[i]->inferred_struct_idx != psp.idx) {
        typer__errorf(tc, args[i]->start,
                      "type error: argument %u of %.*s has mismatched struct type",
                      i + 1, (int)proc->name_len, proc->name);
      } else if (psp.type == TYPE_BUF && psp.buf_len > 0 && args[i]->inferred_buf_len > 0 &&
                 psp.buf_len != args[i]->inferred_buf_len) {
        typer__errorf(tc, args[i]->start,
                      "type error: argument %u of %.*s expected [Buf %u ...], got [Buf %u ...]",
                      i + 1, (int)proc->name_len, proc->name,
                      psp.buf_len, args[i]->inferred_buf_len);
      }
    }
    node->inferred_type       = proc->return_type;
    node->inferred_struct_idx = proc->return_struct_idx;
    node->inferred_buf_len    = proc->return_buf_len;
    return;
  }

  /* Unknown command (builtin or dynamic call): walk args, leave DYN. */
  for (uint32_t i = 0; i < argc; i++) typer__infer_node(tc, args[i]);
  node->inferred_type = TYPE_DYN;
}

/* --- Main recursive AST node walker --- */

static void typer__infer_node(TyperCtx* tc, AstNode* node) {
  if (!node) return;
  switch (node->type) {
    case AST_LIT_INT:
      if (is_int_type(tc->expected_type)) {
        if (typer__check_lit_range(tc, node, tc->expected_type))
          node->inferred_type = (uint8_t)tc->expected_type;
        else
          node->inferred_type = TYPE_DYN;
      } else {
        node->inferred_type = TYPE_DYN;
      }
      break;

    case AST_LIT_FLOAT:
      if (is_float_type(tc->expected_type)) {
        node->inferred_type = (uint8_t)tc->expected_type;
      } else {
        node->inferred_type = TYPE_F32;
      }
      break;

    case AST_LIT_STRING:
      node->inferred_type = TYPE_STR;
      break;

    case AST_INTERP_STRING:
      for (uint32_t i = 0; i < node->data.interp_string.count; i++)
        typer__infer_node(tc, node->data.interp_string.segments[i]);
      node->inferred_type = TYPE_STR;
      break;

    case AST_VAR_REF: {
      const char* nm = node->data.var_ref.name;
      uint32_t    nl = node->data.var_ref.length;
      if ((nl == 4 && memcmp(nm, "true", 4) == 0) ||
          (nl == 5 && memcmp(nm, "false", 5) == 0)) {
        node->inferred_type = TYPE_BOOL;
        break;
      }
      if (nl == 3 && memcmp(nm, "nil", 3) == 0) {
        node->inferred_type = TYPE_NIL;
        break;
      }
      const TyperBinding* b = typer__scope_resolve(tc, nm, nl, node->scope_mark);
      if (b) {
        /* Reject capturing a bare static struct across a closure boundary (must [box] first). */
        if (b->type == TYPE_STRUCT && b->proc_depth < tc->proc_depth && b->scope_depth > 0 &&
            !(nl == 3 && memcmp(nm, "ctx", 3) == 0)) {
          typer__errorf(tc, node->start,
                        "cannot capture bare struct '%.*s' in closure; use [box ...] to box it first",
                        (int)nl, nm);
        }
        node->inferred_type          = b->type;
        node->inferred_struct_idx    = b->struct_idx;
        node->inferred_buf_len       = b->buf_len;
        node->inferred_buf_inner_len = b->buf_inner_len;
      } else if (typer__find_proc(tc, nm, nl) != NULL) {
        node->inferred_type = TYPE_CLOSURE;
      } else {
        node->inferred_type = TYPE_DYN;
      }
      break;
    }

    case AST_BLOCK: {
      uint32_t n = node->data.block.count;
      JaclType saved_exp = tc->expected_type;
      typer__scope_push(tc);
      for (uint32_t i = 0; i < n; i++) {
        /* Propagate expected_type ONLY to the tail expression of the block. */
        tc->expected_type = (i + 1 == n && !node->data.block.trailing_semi) ? saved_exp : TYPE_DYN;
        typer__infer_node(tc, node->data.block.commands[i]);
      }
      typer__scope_pop(tc);
      tc->expected_type = saved_exp;
      if (n > 0 && !node->data.block.trailing_semi) {
        AstNode* last = node->data.block.commands[n - 1];
        node->inferred_type          = last->inferred_type;
        node->inferred_struct_idx    = last->inferred_struct_idx;
        node->inferred_buf_len       = last->inferred_buf_len;
        node->inferred_buf_inner_len = last->inferred_buf_inner_len;
      } else {
        node->inferred_type = TYPE_NIL;
      }
      break;
    }

    case AST_COMMAND:
      typer__infer_command(tc, node);
      break;

    case AST_RETURN:
      if (node->data.return_stmt.value) {
        if (tc->in_generator) {
          typer__errorf(tc, node->start, "cannot return a value from a generator");
        }
        JaclType saved = tc->expected_type;
        if (tc->cur_proc_ret_type != TYPE_DYN) tc->expected_type = tc->cur_proc_ret_type;
        typer__infer_node(tc, node->data.return_stmt.value);
        tc->expected_type = saved;
        if (!tc->in_generator && tc->cur_proc_ret_type != TYPE_DYN &&
            tc->cur_proc_ret_type != TYPE_NIL) {
          JaclType act = typer__retype_literal(tc, node->data.return_stmt.value, tc->cur_proc_ret_type);
          if (act != tc->cur_proc_ret_type) {
            char msg[256];
            jacl_format_proc_return_mismatch(msg, sizeof(msg),
                                             tc->cur_proc_name ? tc->cur_proc_name : "proc",
                                             tc->cur_proc_name ? tc->cur_proc_name_len : 4,
                                             tc->cur_proc_ret_type, act);
            typer__error(tc, node->start.line, node->start.column, msg);
          }
        }
      }
      node->inferred_type = TYPE_NIL;
      break;

    case AST_BREAK:
      if (node->data.break_stmt.value) typer__infer_node(tc, node->data.break_stmt.value);
      node->inferred_type = TYPE_NIL;
      break;

    case AST_SPREAD:
      typer__infer_node(tc, node->data.spread.expr);
      node->inferred_type = TYPE_DYN;
      break;

    case AST_SHELL_CMD:
      for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++)
        typer__infer_node(tc, node->data.shell_cmd.args[i]);
      node->inferred_type = TYPE_DYN;
      break;

    case AST_CTX_DECL:
      if (node->data.ctx_decl.default_expr) typer__infer_node(tc, node->data.ctx_decl.default_expr);
      node->inferred_type = TYPE_NIL;
      break;

    case AST_USE:
      if (node->data.use_decl.path_len > 0 &&
          (node->data.use_decl.path[0] == '#' || node->data.use_decl.path[0] == '@')) {
        if (node->data.use_decl.is_module_binding && node->data.use_decl.binding_name_len > 0) {
          typer__scope_add_full(tc, node->data.use_decl.binding_name,
                                node->data.use_decl.binding_name_len, 0,
                                TYPE_DYN, UINT32_MAX, 0, 0, false, false);
        } else {
          for (uint32_t ui = 0; ui < node->data.use_decl.name_count; ui++) {
            typer__scope_add_full(tc, node->data.use_decl.names[ui],
                                  node->data.use_decl.name_lens[ui], 0,
                                  TYPE_DYN, UINT32_MAX, 0, 0, false, false);
          }
        }
      }
      node->inferred_type = TYPE_DYN;
      break;

    case AST_DEFSTRUCT:
    case AST_DEFSCHEMA:
    case AST_DEFMACRO:
    case AST_QUOTE:
    case AST_SYNTAX_QUOTE:
    case AST_UNQUOTE:
    case AST_UNQUOTE_SPLICING:
    case AST_CONTINUE:
    case AST_DESTRUCTURE_VEC:
    case AST_DESTRUCTURE_NAMED:
    case AST_ERROR:
    default:
      node->inferred_type = TYPE_DYN;
      break;
  }
}

/* --- Public Entry Point --- */

void typer_infer(AstNode** nodes, uint32_t count, TyperResult* result_or_null,
                 TyperImportProc* imports, uint32_t import_count,
                 StructTypeRegistry* seed_registry, uint32_t seed_struct_count) {
  TyperCtx tc;
  memset(&tc, 0, sizeof(tc));
  tc.imports           = imports;
  tc.import_count      = import_count;
  tc.result            = result_or_null;
  tc.expected_type     = TYPE_DYN;
  tc.expected_idx      = UINT32_MAX;
  tc.yield_elem_idx    = UINT32_MAX;
  tc.cur_proc_ret_type = TYPE_DYN;
  tc.cur_proc_ret_idx  = UINT32_MAX;
  tc.output_struct_idx = UINT32_MAX;
  tc.struct_count      = 2; /* 0 = dyn placeholder, 1 = ctx */

  if (result_or_null) {
    result_or_null->error_count      = 0;
    result_or_null->first_error_line = 0;
    result_or_null->first_error_col  = 0;
    result_or_null->first_error[0]   = '\0';
  }

  /* Seed structs from persistent registry when provided. */
  if (seed_registry) {
    uint32_t seed_lim = seed_struct_count < seed_registry->count
                        ? seed_struct_count : seed_registry->count;
    for (uint32_t i = 2; i < seed_lim && i < TYPER_MAX_STRUCTS; i++) {
      StructTypeDef* sd = seed_registry->defs[i];
      while (tc.struct_count < i && tc.struct_count < TYPER_MAX_STRUCTS)
        memset(&tc.structs[tc.struct_count++], 0, sizeof(tc.structs[0]));
      if (tc.struct_count >= TYPER_MAX_STRUCTS) break;
      if (!sd) {
        memset(&tc.structs[tc.struct_count++], 0, sizeof(tc.structs[0]));
        continue;
      }
      TyperStruct* s = &tc.structs[tc.struct_count++];
      s->name       = sd->name;
      s->name_len   = sd->name_len;
      s->total_size = sd->total_size;
      s->alignment  = sd->alignment;
      s->layout_done = true;
      uint32_t fc = sd->field_count > TYPER_MAX_STRUCT_FIELDS ? TYPER_MAX_STRUCT_FIELDS : sd->field_count;
      s->field_count = (uint8_t)fc;
      for (uint32_t fi = 0; fi < fc; fi++) {
        s->field_types[fi]       = (uint8_t)sd->fields[fi].type;
        s->field_names[fi]       = sd->fields[fi].name;
        s->field_name_lens[fi]   = sd->fields[fi].name_len;
        s->field_struct_idxs[fi] = sd->fields[fi].struct_type_idx;
        s->field_buf_lens[fi]    = sd->fields[fi].buf_len;
        s->field_offsets[fi]     = sd->fields[fi].offset;
        s->field_sizes[fi]       = sd->fields[fi].size;
        s->field_aligns[fi]      = sd->fields[fi].alignment;
        s->field_is_mut[fi]      = sd->fields[fi].is_mutable;
      }
    }
  }

  struct_registry__init_at_offset(&tc.shape_reg, TYPER_MAX_STRUCTS);
  tc.shared_reg = seed_registry ? seed_registry : &tc.shape_reg;

  /* Register imported CapitalCase struct placeholders from `use "path" {Name}`. */
  for (uint32_t ni = 0; ni < count; ni++) {
    AstNode* n = nodes[ni];
    if (!n || n->type != AST_USE) continue;
    for (uint32_t i = 0; i < n->data.use_decl.name_count; i++) {
      const char* nm = n->data.use_decl.names[i];
      uint32_t    nl = n->data.use_decl.name_lens[i];
      if (nl == 0 || !(nm[0] >= 'A' && nm[0] <= 'Z')) continue;
      if (typer__struct_index(&tc, nm, nl) != UINT32_MAX || tc.struct_count >= TYPER_MAX_STRUCTS) continue;
      TyperStruct* s = &tc.structs[tc.struct_count++];
      s->name     = nm;
      s->name_len = nl;
    }
  }

  typer__register_structs(&tc, nodes, count);
  uint32_t ctx_idx = typer__register_ctx_struct(&tc, nodes, count, seed_registry);
  typer__scope_add_full(&tc, "ctx", 3, 0, TYPE_STRUCT, ctx_idx, 0, 0, false, false);
  typer__register_procs(&tc, nodes, count);

  /* Register top-level destructuring imports (`binding == NULL`). */
  for (uint32_t i = 0; i < import_count; i++) {
    TyperImportProc* imp = &imports[i];
    if (imp->binding) continue;
    if (imp->arity < 0) {
      if (!typer__scope_resolve(&tc, imp->name, imp->name_len, 0)) {
        typer__scope_add_full(&tc, imp->name, imp->name_len, 0,
                              (JaclType)imp->return_type, UINT32_MAX, 0, 0, false, false);
      }
      continue;
    }
    if (tc.proc_count >= TYPER_MAX_PROCS || typer__find_proc(&tc, imp->name, imp->name_len)) continue;
    TyperProc* p = &tc.procs[tc.proc_count++];
    memset(p, 0, sizeof(*p));
    p->name              = imp->name;
    p->name_len          = imp->name_len;
    p->return_type       = imp->return_type;
    p->return_struct_idx = UINT32_MAX;
    uint32_t pc = imp->param_count > TYPER_MAX_PROC_PARAMS ? TYPER_MAX_PROC_PARAMS : imp->param_count;
    p->param_count       = (uint8_t)pc;
    p->fixed_param_count = (uint8_t)pc;
    for (uint32_t pi = 0; pi < pc; pi++) {
      p->param_types[pi]       = imp->param_types[pi];
      p->param_struct_idxs[pi] = UINT32_MAX;
    }
  }

  /* Walk every top-level statement/expression. */
  for (uint32_t i = 0; i < count; i++) {
    typer__infer_node(&tc, nodes[i]);
  }

  struct_registry__destroy(&tc.shape_reg);
}

#endif /* TYPER_C */
