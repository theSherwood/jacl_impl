/*
 * JACL Static Capability Footprint & Fail-Closed `# caps:` Manifest Checker (jacl_impl#373)
 *
 * Computes a conservative post-macro capability footprint from `$ctx->*` / `$$*` reachability,
 * host-capability builtins, and `!prog` shell commands, with transitive fixed-point propagation
 * across statically known `proc` calls.
 *
 * Fail-closed guarantee: under an opt-in `# caps: [...]` header, any undeclared capability or
 * opaque dynamic capability dispatch (calling a dyn closure/parameter, indexing `$ctx` dynamically,
 * passing `$ctx` as a value, `[interpret]`/`[repl-eval]`, or non-constant `[service]`/`!cmd`)
 * is rejected at compile time.
 */

#ifndef JACL_CAPS_C
#define JACL_CAPS_C

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define JACL_CAPS_MAX_ITEMS 64
#define JACL_CAPS_MAX_NAME  64
#define JACL_CAPS_MAX_PROCS 128
#define JACL_CAPS_MAX_CALLS 64
#define JACL_CAPS_MAX_DEPTH 128

typedef struct {
  char     ctx_reads[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t ctx_read_count;
  char     ctx_writes[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t ctx_write_count;
  char     bins[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t bin_count;
  bool     uses_interpret;
  bool     uses_ptr;
  bool     uses_mut_state;
  bool     dynamic_caps;
  bool     pure;
  bool     overflow;
} JaclCapFootprint;

typedef struct {
  bool     has_manifest;
  char     declared[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t declared_count;
  bool     parse_error;
  char     error[256];
} JaclCapManifest;

static bool caps__add_item(char list[][JACL_CAPS_MAX_NAME], uint32_t* count,
                           const char* name, uint32_t len, bool* overflow) {
  if (!name || len == 0) return false;
  if (len >= JACL_CAPS_MAX_NAME) {
    if (overflow) *overflow = true;
    return false;
  }
  for (uint32_t i = 0; i < *count; i++) {
    if (strlen(list[i]) == len && memcmp(list[i], name, len) == 0) return false;
  }
  if (*count >= JACL_CAPS_MAX_ITEMS) {
    if (overflow) *overflow = true;
    return false;
  }
  memcpy(list[*count], name, len);
  list[*count][len] = '\0';
  (*count)++;
  return true;
}

static bool caps__add_read(JaclCapFootprint* fp, const char* name, uint32_t len) {
  bool ov = false;
  bool added = caps__add_item(fp->ctx_reads, &fp->ctx_read_count, name, len, &ov);
  if (ov) { fp->overflow = true; fp->dynamic_caps = true; }
  return added;
}

static bool caps__add_write(JaclCapFootprint* fp, const char* name, uint32_t len) {
  bool ov = false;
  bool added = caps__add_item(fp->ctx_writes, &fp->ctx_write_count, name, len, &ov);
  if (ov) { fp->overflow = true; fp->dynamic_caps = true; }
  return added;
}

static bool caps__add_bin(JaclCapFootprint* fp, const char* name, uint32_t len) {
  bool ov = false;
  bool added = caps__add_item(fp->bins, &fp->bin_count, name, len, &ov);
  if (ov) { fp->overflow = true; fp->dynamic_caps = true; }
  return added;
}

static bool caps__merge(JaclCapFootprint* dst, const JaclCapFootprint* src) {
  bool changed = false;
  for (uint32_t i = 0; i < src->ctx_read_count; i++)
    if (caps__add_read(dst, src->ctx_reads[i], (uint32_t)strlen(src->ctx_reads[i]))) changed = true;
  for (uint32_t i = 0; i < src->ctx_write_count; i++)
    if (caps__add_write(dst, src->ctx_writes[i], (uint32_t)strlen(src->ctx_writes[i]))) changed = true;
  for (uint32_t i = 0; i < src->bin_count; i++)
    if (caps__add_bin(dst, src->bins[i], (uint32_t)strlen(src->bins[i]))) changed = true;
  if (src->uses_interpret && !dst->uses_interpret) { dst->uses_interpret = true; changed = true; }
  if (src->uses_ptr && !dst->uses_ptr)             { dst->uses_ptr = true; changed = true; }
  if (src->uses_mut_state && !dst->uses_mut_state) { dst->uses_mut_state = true; changed = true; }
  if (src->dynamic_caps && !dst->dynamic_caps)     { dst->dynamic_caps = true; changed = true; }
  if (src->overflow && !dst->overflow)             { dst->overflow = true; changed = true; }
  return changed;
}

static void caps__finalize_pure(JaclCapFootprint* fp) {
  fp->pure = (fp->ctx_read_count == 0 &&
              fp->ctx_write_count == 0 &&
              fp->bin_count == 0 &&
              !fp->uses_interpret &&
              !fp->uses_ptr &&
              !fp->uses_mut_state &&
              !fp->dynamic_caps &&
              !fp->overflow);
}

typedef struct {
  const char*      names[JACL_CAPS_MAX_PROCS];
  uint32_t         name_lens[JACL_CAPS_MAX_PROCS];
  AstNode*         bodies[JACL_CAPS_MAX_PROCS];
  JaclCapFootprint fps[JACL_CAPS_MAX_PROCS];
  uint16_t         callees[JACL_CAPS_MAX_PROCS][JACL_CAPS_MAX_CALLS];
  uint32_t         callee_counts[JACL_CAPS_MAX_PROCS];
  uint32_t         proc_count;
  uint16_t         top_callees[JACL_CAPS_MAX_CALLS];
  uint32_t         top_callee_count;
  const char*      struct_names[JACL_CAPS_MAX_PROCS];
  uint32_t         struct_name_lens[JACL_CAPS_MAX_PROCS];
  uint32_t         struct_count;
} CapsAnalyzer;

static int32_t caps__find_proc(const CapsAnalyzer* ca, const char* name, uint32_t len) {
  for (uint32_t i = 0; i < ca->proc_count; i++) {
    if (ca->name_lens[i] == len && memcmp(ca->names[i], name, len) == 0) return (int32_t)i;
  }
  return -1;
}

static bool caps__is_struct_name(const CapsAnalyzer* ca, const char* name, uint32_t len) {
  for (uint32_t i = 0; i < ca->struct_count; i++) {
    if (ca->struct_name_lens[i] == len && memcmp(ca->struct_names[i], name, len) == 0) return true;
  }
  return false;
}

static void caps__record_callee(CapsAnalyzer* ca, int32_t caller_idx, uint16_t callee_idx,
                                JaclCapFootprint* fp) {
  uint16_t* arr = caller_idx >= 0 ? ca->callees[caller_idx] : ca->top_callees;
  uint32_t* cnt = caller_idx >= 0 ? &ca->callee_counts[caller_idx] : &ca->top_callee_count;
  for (uint32_t i = 0; i < *cnt; i++) {
    if (arr[i] == callee_idx) return;
  }
  if (*cnt >= JACL_CAPS_MAX_CALLS) {
    fp->overflow = true;
    fp->dynamic_caps = true;
    return;
  }
  arr[(*cnt)++] = callee_idx;
}

static bool caps__is_lambda_cmd(const AstNode* n) {
  return n && n->type == AST_COMMAND && n->data.command.head &&
         n->data.command.head->type == AST_LIT_STRING &&
         n->data.command.head->data.lit_string.length == 1 &&
         n->data.command.head->data.lit_string.value[0] == '\\';
}

static bool caps__is_known_pure_head(uint16_t hid) {
  switch (hid) {
    case HEAD_PLUS: case HEAD_MINUS: case HEAD_STAR: case HEAD_SLASH: case HEAD_PERCENT:
    case HEAD_PLUS_PCT: case HEAD_MINUS_PCT: case HEAD_STAR_PCT:
    case HEAD_LT: case HEAD_GT: case HEAD_LE: case HEAD_GE: case HEAD_EQ_EQ: case HEAD_BANG_EQ:
    case HEAD_PIPE: case HEAD_PIPE_PIPE: case HEAD_AMP_AMP: case HEAD_TILDE:
    case HEAD_RANGE: case HEAD_RANGE_INCLUSIVE:
    case HEAD_DOT: case HEAD_QDOT:
    case HEAD_DEF: case HEAD_MUT: case HEAD_SET: case HEAD_PROC:
    case HEAD_DEFSTRUCT: case HEAD_DEFMACRO:
    case HEAD_IF: case HEAD_WHILE: case HEAD_FOR:
    case HEAD_BREAK: case HEAD_CONTINUE: case HEAD_RETURN:
    case HEAD_TRY: case HEAD_WITH_CTX: case HEAD_MATCH:
    case HEAD_YIELD:
    case HEAD_VEC: case HEAD_VEC_GET: case HEAD_VEC_LEN: case HEAD_VEC_PUSH: case HEAD_VEC_SET:
    case HEAD_VEC_CONCAT: case HEAD_VEC_SLICE:
    case HEAD_ARR: case HEAD_ARR_GET: case HEAD_ARR_SET: case HEAD_ARR_PUSH:
    case HEAD_ARR_POP: case HEAD_ARR_LEN:
    case HEAD_MAP: case HEAD_MAP_GET: case HEAD_MAP_HAS: case HEAD_MAP_LEN:
    case HEAD_MAP_SET: case HEAD_MAP_REMOVE: case HEAD_MAP_KEYS: case HEAD_MAP_VALS:
    case HEAD_LENGTH: case HEAD_BYTE_LENGTH: case HEAD_INDEX: case HEAD_SLICE:
    case HEAD_CONCAT: case HEAD_HASH: case HEAD_TO_STRING:
    case HEAD_ERROR: case HEAD_ERROR_Q: case HEAD_ERROR_VAL: case HEAD_STACK_TRACE:
    case HEAD_PANIC: case HEAD_ASSERT_TYPE:
    case HEAD_BOX_Q: case HEAD_ATOM_Q: case HEAD_FUTURE_Q: case HEAD_UNBOX: case HEAD_TO:
    case HEAD_BUF_LEN: case HEAD_BUF_GET: case HEAD_BUF_SET:
    case HEAD_BUF_UGET: case HEAD_BUF_USET: case HEAD_BUF_STRING:
    case HEAD_STREAM_NEXT: case HEAD_COLLECT: case HEAD_COUNT: case HEAD_TAKE:
    case HEAD_FIRST: case HEAD_LINES: case HEAD_DONE_Q:
    case HEAD_QUOTE: case HEAD_SYNTAX_QUOTE:
    case HEAD_SYNTAX_KIND: case HEAD_SYNTAX_DATUM: case HEAD_SYNTAX_HEAD:
    case HEAD_SYNTAX_ARGS: case HEAD_SYNTAX_COMMANDS: case HEAD_SYNTAX_POS:
    case HEAD_SYNTAX_STR: case HEAD_MAKE_SYNTAX: case HEAD_SYNTAX_ERROR:
    case HEAD_SCHEMA: case HEAD_TYPEOF:
    case HEAD_REPL_ANALYZE: case HEAD_REPL_ENV: case HEAD_ANALYZE_CAPS:
    case HEAD_SET_TAINT: case HEAD_CLEAR_TAINT: case HEAD_TAINTED_Q: case HEAD_TAINT_ORIGIN:
    case HEAD_SET_SECRET: case HEAD_CLEAR_SECRET: case HEAD_SECRET_Q: case HEAD_SECRET_ORIGIN:
    case HEAD_STR_FIND: case HEAD_SPLIT: case HEAD_REPLACE:
    case HEAD_STARTS_WITH: case HEAD_ENDS_WITH:
    case HEAD_SIZEOF: case HEAD_ALIGNOF:
    case HEAD_AS_SLICE: case HEAD_SLICE_LEN: case HEAD_SLICE_GET: case HEAD_SLICE_SET:
    case HEAD_OUTPUT: case HEAD_FRAME_VIEW:
    case HEAD_SCHEMA_OF: case HEAD_SCHEMA_DESC:
    case HEAD_SCHEMA_INFO: case HEAD_CAP_P:
    case HEAD_PORTABLE: case HEAD_RUN_PORTABLE: case HEAD_QUERY_IR:
    case HEAD_DECIMAL: case HEAD_DECIMAL64: case HEAD_DECIMAL128: case HEAD_DECIMAL_Q:
    case HEAD_DEC_SCALE: case HEAD_DEC_WIDTH: case HEAD_DEC_UNSCALED: case HEAD_DEC_BYTES:
    case HEAD_DEC_ADD: case HEAD_DEC_SUB: case HEAD_DEC_MUL: case HEAD_DEC_DIV: case HEAD_DEC_CMP:
    case HEAD_DD_SCOPE: case HEAD_DD_CLOSE: case HEAD_DD_INPUT: case HEAD_DD_INPUT_SUMMARY:
    case HEAD_DD_PUSH: case HEAD_DD_ARRANGE: case HEAD_DD_PROJECT: case HEAD_DD_DISTINCT:
    case HEAD_DD_CONCAT: case HEAD_DD_JOIN: case HEAD_DD_ANTIJOIN: case HEAD_DD_ITERATE:
    case HEAD_DD_REDUCE: case HEAD_DD_SINK_MAP: case HEAD_DD_SINK_PINMAP:
    case HEAD_DD_SINK_ANNOTATIONS: case HEAD_DD_SINK_FORBID: case HEAD_DD_STEP:
    case HEAD_DD_POLL: case HEAD_DD_CURSOR: case HEAD_DD_PINMAP_ROW:
    case HEAD_DD_ROW_VIEW: case HEAD_DD_SCHEMA_FIELDS:
    case HEAD_COMPOSITION: case HEAD_LOGIC: case HEAD_QUERY_AT: case HEAD_WHY:
    case HEAD_WHAT_IF: case HEAD_SOLVE: case HEAD_COMPILE_DD_NODE:
      return true;
    default:
      return false;
  }
}

static bool caps__is_ctx_var(const AstNode* n) {
  return n && n->type == AST_VAR_REF &&
         n->data.var_ref.length == 3 &&
         memcmp(n->data.var_ref.name, "ctx", 3) == 0;
}

static void caps__collect_decls(CapsAnalyzer* ca, AstNode* node, uint32_t depth) {
  if (!node || depth > JACL_CAPS_MAX_DEPTH) return;
  if (node->type == AST_DEFSTRUCT) {
    if (ca->struct_count < JACL_CAPS_MAX_PROCS) {
      ca->struct_names[ca->struct_count] = node->data.defstruct.name;
      ca->struct_name_lens[ca->struct_count] = node->data.defstruct.name_len;
      ca->struct_count++;
    }
    return;
  }
  if (node->type == AST_DEFSCHEMA) {
    if (node->data.defschema.kind == 0 && ca->struct_count < JACL_CAPS_MAX_PROCS) {
      ca->struct_names[ca->struct_count] = node->data.defschema.name;
      ca->struct_name_lens[ca->struct_count] = node->data.defschema.name_len;
      ca->struct_count++;
    }
    return;
  }
  if (node->type == AST_COMMAND) {
    uint16_t hid = node->data.command.head_id;
    if (hid == HEAD_NONE && node->data.command.head &&
        node->data.command.head->type == AST_LIT_STRING) {
      hid = (uint16_t)ast__compute_head_id(node->data.command.head);
    }
    if (hid == HEAD_PROC &&
        node->data.command.arg_count >= 3 &&
        node->data.command.args[0]->type == AST_LIT_STRING) {
      const char* pn = node->data.command.args[0]->data.lit_string.value;
      uint32_t pl = node->data.command.args[0]->data.lit_string.length;
      AstNode* body = node->data.command.args[node->data.command.arg_count - 1];
      if (ca->proc_count < JACL_CAPS_MAX_PROCS) {
        ca->names[ca->proc_count] = pn;
        ca->name_lens[ca->proc_count] = pl;
        ca->bodies[ca->proc_count] = body;
        ca->proc_count++;
      }
    }
    return;
  }
  if (node->type == AST_BLOCK) {
    for (uint32_t i = 0; i < node->data.block.count; i++)
      caps__collect_decls(ca, node->data.block.commands[i], depth + 1);
  }
}

static void caps__walk(CapsAnalyzer* ca, int32_t caller_idx, AstNode* node,
                       JaclCapFootprint* fp, uint32_t depth);

static void caps__walk_hof_callback(CapsAnalyzer* ca, int32_t caller_idx, AstNode* cb,
                                    JaclCapFootprint* fp, uint32_t depth) {
  if (!cb) { fp->dynamic_caps = true; return; }
  if (caps__is_lambda_cmd(cb) ||
      (cb->type == AST_COMMAND && cb->data.command.head_id == HEAD_PROC)) {
    caps__walk(ca, caller_idx, cb, fp, depth + 1);
    return;
  }
  if (cb->type == AST_VAR_REF) {
    int32_t pi = caps__find_proc(ca, cb->data.var_ref.name, cb->data.var_ref.length);
    if (pi >= 0) {
      caps__record_callee(ca, caller_idx, (uint16_t)pi, fp);
      return;
    }
    fp->dynamic_caps = true;
    return;
  }
  if (cb->type == AST_LIT_STRING) {
    int32_t pi = caps__find_proc(ca, cb->data.lit_string.value, cb->data.lit_string.length);
    if (pi >= 0) {
      caps__record_callee(ca, caller_idx, (uint16_t)pi, fp);
      return;
    }
  }
  caps__walk(ca, caller_idx, cb, fp, depth + 1);
  fp->dynamic_caps = true;
}

static void caps__walk(CapsAnalyzer* ca, int32_t caller_idx, AstNode* node,
                       JaclCapFootprint* fp, uint32_t depth) {
  if (!node) return;
  if (depth > JACL_CAPS_MAX_DEPTH) {
    fp->dynamic_caps = true;
    return;
  }

  switch (node->type) {
    case AST_LIT_INT:
    case AST_LIT_FLOAT:
    case AST_LIT_STRING:
    case AST_DEFSTRUCT:
    case AST_DEFSCHEMA:
    case AST_DEFMACRO:
    case AST_QUOTE:
    case AST_SYNTAX_QUOTE:
    case AST_DESTRUCTURE_VEC:
    case AST_DESTRUCTURE_NAMED:
    case AST_ERROR:
      return;

    case AST_USE:
      if (node->data.use_decl.path && node->data.use_decl.path_len > 0 &&
          (node->data.use_decl.path[0] == '#' || node->data.use_decl.path[0] == '@')) {
        caps__add_read(fp, "resolver", 8);
      }
      return;

    case AST_CTX_DECL:
      caps__walk(ca, caller_idx, node->data.ctx_decl.default_expr, fp, depth + 1);
      return;

    case AST_VAR_REF:
      if (caps__is_ctx_var(node)) fp->dynamic_caps = true;
      return;

    case AST_BLOCK:
      for (uint32_t i = 0; i < node->data.block.count; i++)
        caps__walk(ca, caller_idx, node->data.block.commands[i], fp, depth + 1);
      return;

    case AST_INTERP_STRING:
      for (uint32_t i = 0; i < node->data.interp_string.count; i++)
        caps__walk(ca, caller_idx, node->data.interp_string.segments[i], fp, depth + 1);
      return;

    case AST_UNQUOTE:
      caps__walk(ca, caller_idx, node->data.unquote.child, fp, depth + 1);
      return;
    case AST_UNQUOTE_SPLICING:
      caps__walk(ca, caller_idx, node->data.unquote_splicing.child, fp, depth + 1);
      return;
    case AST_BREAK:
      caps__walk(ca, caller_idx, node->data.break_stmt.value, fp, depth + 1);
      return;
    case AST_RETURN:
      caps__walk(ca, caller_idx, node->data.return_stmt.value, fp, depth + 1);
      return;
    case AST_SPREAD:
      caps__walk(ca, caller_idx, node->data.spread.expr, fp, depth + 1);
      return;

    case AST_SHELL_CMD: {
      AstNode* h = node->data.shell_cmd.head;
      if (h && h->type == AST_LIT_STRING) {
        caps__add_bin(fp, h->data.lit_string.value, h->data.lit_string.length);
      } else {
        caps__walk(ca, caller_idx, h, fp, depth + 1);
        caps__add_read(fp, "exec", 4);
        fp->dynamic_caps = true;
      }
      for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++)
        caps__walk(ca, caller_idx, node->data.shell_cmd.args[i], fp, depth + 1);
      return;
    }

    case AST_COMMAND: {
      uint16_t hid = node->data.command.head_id;
      AstNode* head = node->data.command.head;
      if (hid == HEAD_NONE && head && head->type == AST_LIT_STRING) {
        hid = (uint16_t)ast__compute_head_id(head);
      }
      AstNode** args = node->data.command.args;
      uint32_t argc = node->data.command.arg_count;

      /* Named top-level `proc` is analyzed in the per-proc pass so unused procs don't pollute
       * top-level footprints; inline anonymous `[proc {params} {body}]` is walked conservatively. */
      if (hid == HEAD_PROC) {
        if (argc >= 2 && args[0]->type == AST_LIT_STRING) return;
        if (argc >= 2) caps__walk(ca, caller_idx, args[argc - 1], fp, depth + 1);
        return;
      }

      /* `match` arms carry pattern heads (variant/literal names) followed by arm body blocks;
       * walk scrutinee + each arm's body block without treating pattern heads as dynamic calls. */
      if (hid == HEAD_MATCH && argc >= 2 && args[argc - 1]->type == AST_BLOCK) {
        AstNode* scrut = (argc == 3 && args[0]->type == AST_LIT_STRING) ? args[1] : args[0];
        caps__walk(ca, caller_idx, scrut, fp, depth + 1);
        AstNode* arms = args[argc - 1];
        for (uint32_t i = 0; i < arms->data.block.count; i++) {
          AstNode* arm = arms->data.block.commands[i];
          if (arm && arm->type == AST_COMMAND && arm->data.command.arg_count >= 1) {
            AstNode* body = arm->data.command.args[arm->data.command.arg_count - 1];
            caps__walk(ca, caller_idx, body, fp, depth + 1);
          }
        }
        return;
      }

      /* Lambda `[\ ...]` -> head is `"\\"`, args form the implicit-`$it` command. */
      if (caps__is_lambda_cmd(node)) {
        if (argc >= 1) {
          /* Synthesize head/arg check on the lambda's inner command: args[0] is the inner head! */
          AstNode* lh = args[0];
          uint16_t lhid = (lh && lh->type == AST_LIT_STRING)
                              ? (uint16_t)ast__compute_head_id(lh)
                              : HEAD_NONE;
          AstNode inner = *node;
          inner.data.command.head = lh;
          inner.data.command.args = argc > 1 ? &args[1] : NULL;
          inner.data.command.arg_count = argc > 1 ? argc - 1 : 0;
          inner.data.command.head_id = lhid;
          caps__walk(ca, caller_idx, &inner, fp, depth + 1);
        }
        return;
      }

      /* `[. $ctx "field"]` (covers both `$ctx->field` and `$$field`) */
      if ((hid == HEAD_DOT || hid == HEAD_QDOT) && argc >= 2 && caps__is_ctx_var(args[0])) {
        if (args[1]->type == AST_LIT_STRING) {
          caps__add_read(fp, args[1]->data.lit_string.value, args[1]->data.lit_string.length);
        } else {
          caps__walk(ca, caller_idx, args[1], fp, depth + 1);
          fp->dynamic_caps = true;
        }
        for (uint32_t i = 2; i < argc; i++)
          caps__walk(ca, caller_idx, args[i], fp, depth + 1);
        return;
      }

      /* `[set [. $ctx "field"] val]` (covers `set $ctx->field v` and `set $$field v`) */
      if (hid == HEAD_SET && argc >= 2 && args[0]->type == AST_COMMAND &&
          args[0]->data.command.head_id == HEAD_DOT &&
          args[0]->data.command.arg_count >= 2 &&
          caps__is_ctx_var(args[0]->data.command.args[0])) {
        AstNode* fld = args[0]->data.command.args[1];
        if (fld->type == AST_LIT_STRING) {
          caps__add_write(fp, fld->data.lit_string.value, fld->data.lit_string.length);
        } else {
          caps__walk(ca, caller_idx, fld, fp, depth + 1);
          fp->dynamic_caps = true;
        }
        for (uint32_t i = 1; i < argc; i++)
          caps__walk(ca, caller_idx, args[i], fp, depth + 1);
        return;
      }

      /* `[with-ctx {field val ...} {body}]` */
      if (hid == HEAD_WITH_CTX && argc >= 2) {
        if (args[0]->type == AST_BLOCK) {
          for (uint32_t i = 0; i < args[0]->data.block.count; i++) {
            AstNode* entry = args[0]->data.block.commands[i];
            if (entry->type == AST_COMMAND && entry->data.command.arg_count >= 1) {
              for (uint32_t j = 0; j < entry->data.command.arg_count; j++)
                caps__walk(ca, caller_idx, entry->data.command.args[j], fp, depth + 1);
            } else {
              caps__walk(ca, caller_idx, entry, fp, depth + 1);
            }
          }
        } else {
          caps__walk(ca, caller_idx, args[0], fp, depth + 1);
        }
        for (uint32_t i = 1; i < argc; i++)
          caps__walk(ca, caller_idx, args[i], fp, depth + 1);
        return;
      }

      /* HOF stream builtins (`transform`, `filter`) walk their callback arg explicitly. */
      if (hid == HEAD_TRANSFORM || hid == HEAD_FILTER) {
        for (uint32_t i = 0; i < argc; i++) {
          if (i + 1 == argc) caps__walk_hof_callback(ca, caller_idx, args[i], fp, depth + 1);
          else caps__walk(ca, caller_idx, args[i], fp, depth + 1);
        }
        return;
      }

      /* `[portable {captures} [caps] {body}]`: args[0] (and optional caps list) are name lists,
       * not commands to invoke — only walk the body block (#374). */
      if (hid == HEAD_PORTABLE && argc >= 2) {
        caps__walk(ca, caller_idx, args[argc - 1], fp, depth + 1);
        return;
      }

      /* `def` / `mut` / `set` / `for` skip identifier-name arg positions (they are AST_LIT_STRING,
       * which is already a no-op in caps__walk). Walk all args. */
      for (uint32_t i = 0; i < argc; i++)
        caps__walk(ca, caller_idx, args[i], fp, depth + 1);

      switch (hid) {
        case HEAD_CLOCK:
          caps__add_read(fp, "clock", 5);
          return;
        case HEAD_ENTROPY:
          caps__add_read(fp, "entropy", 7);
          return;
        case HEAD_RESOLVE_PIN:
        case HEAD_USE_PIN:
          caps__add_read(fp, "resolver", 8);
          return;
        case HEAD_ISOLATED:
          fp->uses_interpret = true;
          fp->dynamic_caps = true;
          return;
        case HEAD_READ_FILE:
        case HEAD_WRITE_FILE:
        case HEAD_APPEND_FILE:
        case HEAD_DELETE_FILE:
        case HEAD_FILE_EXISTS:
        case HEAD_FILE_INFO:
        case HEAD_LIST_DIR:
          caps__add_read(fp, "fs", 2);
          return;
        case HEAD_EXEC:
          caps__add_read(fp, "exec", 4);
          fp->dynamic_caps = true;
          return;
        case HEAD_CAPS:
        case HEAD_BINS:
        case HEAD_CAP_LABEL:
          caps__add_read(fp, "bin", 3);
          return;
        case HEAD_WITH_ENV:
          caps__add_read(fp, "env", 3);
          return;
        case HEAD_PRINT:
        case HEAD_STDOUT:
        case HEAD_STDERR:
        case HEAD_EMIT:
          caps__add_read(fp, "out", 3);
          return;
        case HEAD_STDIN:
        case HEAD_READ_LINE:
        case HEAD_TRY_READ_LINE:
          caps__add_read(fp, "in", 2);
          return;
        case HEAD_ARGS:
          caps__add_read(fp, "args", 4);
          return;
        case HEAD_INTERPRET:
        case HEAD_INTERPRET_PRELUDE:
        case HEAD_REPL_EVAL:
          fp->uses_interpret = true;
          fp->dynamic_caps = true;
          return;
        case HEAD_PTR_CAST:
        case HEAD_PTR_ADDR:
        case HEAD_PTR_DEREF:
        case HEAD_PTR_OFFSET:
        case HEAD_PTR_DIFF:
        case HEAD_ADDR:
        case HEAD_PTR_NULL:
          fp->uses_ptr = true;
          return;
        case HEAD_BOX:
        case HEAD_DEREF:
        case HEAD_RESET:
        case HEAD_SWAP:
        case HEAD_ATOM:
        case HEAD_WATCH:
        case HEAD_UNWATCH:
        case HEAD_CHANNEL:
        case HEAD_READ:
        case HEAD_WRITE:
        case HEAD_CLOSE:
        case HEAD_SPAWN:
        case HEAD_AWAIT:
        case HEAD_PARALLEL:
        case HEAD_RACE:
        case HEAD_SLEEP:
        case HEAD_SIGNAL:
        case HEAD_CANCEL:
        case HEAD_SUSPEND:
        case HEAD_RESUME:
          fp->uses_mut_state = true;
          return;
        case HEAD_SERVICE:
        case HEAD_MUX:
        case HEAD_STREAM_FS:
        case HEAD_CONN_CONNECT:
        case HEAD_CONN_SERVE:
        case HEAD_RPC_CONNECT:
        case HEAD_RPC_SERVE:
        case HEAD_TRANSCRIPT:
        case HEAD_HOME:
        case HEAD_REGION:
          if (argc >= 1 && args[0]->type == AST_LIT_STRING) {
            caps__add_read(fp, args[0]->data.lit_string.value, args[0]->data.lit_string.length);
          } else {
            fp->dynamic_caps = true;
          }
          return;
        case HEAD_MOUNT_STAT:
        case HEAD_MOUNT_LIST:
        case HEAD_MOUNT_READ:
          if (argc >= 2 && args[0]->type == AST_LIT_STRING) {
            caps__add_read(fp, args[0]->data.lit_string.value, args[0]->data.lit_string.length);
          } else if (argc <= 1) {
            caps__add_read(fp, "mnt", 3);
          } else {
            fp->dynamic_caps = true;
          }
          return;
        case HEAD_SERVICE_CALL:
        case HEAD_SERVICE_SEND:
        case HEAD_SERVICE_EVENT:
        case HEAD_SERVICE_SCHEMA:
        case HEAD_STREAM_FS_CALL:
        case HEAD_CONN_SEND:
        case HEAD_CONN_RECV:
        case HEAD_CONN_CLOSE:
        case HEAD_RPC_SEND:
        case HEAD_RPC_RECV:
        case HEAD_RPC_CALL:
        case HEAD_RPC_QUEUED:
        case HEAD_RPC_CLOSE:
        case HEAD_MUX_STREAM:
        case HEAD_MUX_ACCEPT:
        case HEAD_MUX_SEND:
        case HEAD_MUX_RECV:
        case HEAD_MUX_FINISH:
        case HEAD_MUX_RESET:
        case HEAD_MUX_CLOSE:
        case HEAD_TRANSCRIPT_LINE:
        case HEAD_TRANSCRIPT_LINE_FULL:
        case HEAD_TRANSCRIPT_BLOCK:
        case HEAD_TRANSCRIPT_OUTPUT:
        case HEAD_TRANSCRIPT_PUSH:
        case HEAD_TRANSCRIPT_WRITE:
        case HEAD_TRANSCRIPT_END:
        case HEAD_TRANSCRIPT_FLUSH:
        case HEAD_TRANSCRIPT_JOB:
        case HEAD_TRANSCRIPT_JOB_END:
        case HEAD_TRANSCRIPT_PICK:
        case HEAD_TRANSCRIPT_OVERLAY:
        case HEAD_TRANSCRIPT_JOB_BLOCK:
        case HEAD_HANDLER_OPEN:
        case HEAD_LEGACY_JOB:
        case HEAD_FULL_SCREEN:
        case HEAD_HOME_LIMITS:
        case HEAD_HOME_PUT:
        case HEAD_HOME_NEXT:
        case HEAD_HOME_ENDED:
        case HEAD_JOB_WAIT:
        case HEAD_REGION_PRESENT:
        case HEAD_REGION_NEXT:
        case HEAD_REGION_CLOSE:
        case HEAD_EMBED_REQ:
        case HEAD_EMBED_REPLY:
        case HEAD_HOST_CALL:
        case HEAD_TUI_NEW:
        case HEAD_TUI_FREE:
        case HEAD_TUI_EVENT:
        case HEAD_TUI_PENDING:
        case HEAD_TUI_BEGIN:
        case HEAD_TUI_SPLIT:
        case HEAD_TUI_PUT:
        case HEAD_TUI_FILL:
        case HEAD_TUI_TEXT:
        case HEAD_TUI_LIST:
        case HEAD_TUI_TABLE:
        case HEAD_TUI_INPUT:
        case HEAD_TUI_PASSWORD:
        case HEAD_TUI_BUTTON:
        case HEAD_TUI_KEY:
        case HEAD_TUI_PRESENT:
          return;
        case HEAD_EXTERN:
          fp->dynamic_caps = true;
          return;
        default:
          break;
      }

      if (caps__is_known_pure_head(hid)) return;

      /* Non-builtin head: resolve statically against prelude/codegen specials, declared procs/structs, else fail closed. */
      if (head && head->type == AST_LIT_STRING) {
        const char* hn = head->data.lit_string.value;
        uint32_t hl = head->data.lit_string.length;
        if ((hl == 6 && memcmp(hn, "assert", 6) == 0) ||
            (hl == 3 && memcmp(hn, "and", 3) == 0) ||
            (hl == 2 && memcmp(hn, "or", 2) == 0) ||
            (hl == 3 && memcmp(hn, "not", 3) == 0) ||
            (hl == 4 && memcmp(hn, "incr", 4) == 0)) {
          return;
        }
        if (hl == 7 && memcmp(hn, "timeout", 7) == 0) {
          caps__add_read(fp, "clock", 5);
          fp->uses_mut_state = true;
          return;
        }
        int32_t pi = caps__find_proc(ca, hn, hl);
        if (pi >= 0) {
          caps__record_callee(ca, caller_idx, (uint16_t)pi, fp);
          return;
        }
        if (caps__is_struct_name(ca, hn, hl)) return;
        fp->dynamic_caps = true;
        return;
      }

      caps__walk(ca, caller_idx, head, fp, depth + 1);
      fp->dynamic_caps = true;
      return;
    }
  }
}

void jacl_caps_analyze(AstNode** nodes, uint32_t count, JaclCapFootprint* out) {
  memset(out, 0, sizeof(*out));
  /* CapsAnalyzer holds per-proc footprints and exceeds a 64 KiB JACL task fiber stack;
   * allocate on the heap so analyze-caps and run-portable stay stack-safe inside guest fibers. */
  CapsAnalyzer* ca = (CapsAnalyzer*)calloc(1, sizeof(CapsAnalyzer));
  if (!ca) {
    out->overflow = true;
    out->dynamic_caps = true;
    out->pure = false;
    return;
  }

  for (uint32_t i = 0; i < count; i++) caps__collect_decls(ca, nodes[i], 0);
  for (uint32_t p = 0; p < ca->proc_count; p++)
    caps__walk(ca, (int32_t)p, ca->bodies[p], &ca->fps[p], 0);
  for (uint32_t i = 0; i < count; i++)
    caps__walk(ca, -1, nodes[i], out, 0);

  bool changed = true;
  uint32_t iters = 0;
  while (changed && iters < JACL_CAPS_MAX_PROCS + 4) {
    changed = false;
    iters++;
    for (uint32_t p = 0; p < ca->proc_count; p++) {
      for (uint32_t k = 0; k < ca->callee_counts[p]; k++) {
        uint16_t target = ca->callees[p][k];
        if (target < ca->proc_count && caps__merge(&ca->fps[p], &ca->fps[target]))
          changed = true;
      }
    }
  }

  for (uint32_t k = 0; k < ca->top_callee_count; k++) {
    uint16_t target = ca->top_callees[k];
    if (target < ca->proc_count) caps__merge(out, &ca->fps[target]);
  }
  free(ca);
  caps__finalize_pure(out);
}

void jacl_caps_parse_manifest(const char* src, JaclCapManifest* out) {
  memset(out, 0, sizeof(*out));
  if (!src) return;

  const char* p = src;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '#') break;

    const char* line = p + 1;
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "caps:", 5) == 0) {
      out->has_manifest = true;
      const char* q = line + 5;
      while (*q == ' ' || *q == '\t') q++;
      if (*q != '[') {
        out->parse_error = true;
        snprintf(out->error, sizeof(out->error),
                 "caps error: expected '[' after '# caps:'");
        return;
      }
      q++;
      while (*q && *q != '\n' && *q != '\r') {
        while (*q == ' ' || *q == '\t' || *q == ',') q++;
        if (*q == ']') return;
        if (*q == '\0' || *q == '\n' || *q == '\r') break;
        const char* start = q;
        while (*q && *q != ',' && *q != ']' && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r')
          q++;
        uint32_t len = (uint32_t)(q - start);
        bool ov = false;
        caps__add_item(out->declared, &out->declared_count, start, len, &ov);
        if (ov) {
          out->parse_error = true;
          snprintf(out->error, sizeof(out->error),
                   "caps error: too many or overly long capability name in '# caps:'");
          return;
        }
      }
      out->parse_error = true;
      snprintf(out->error, sizeof(out->error),
               "caps error: unterminated '[...]' in '# caps:'");
      return;
    }
    while (*p && *p != '\n') p++;
  }
}

static bool caps__manifest_has(const JaclCapManifest* m, const char* name) {
  for (uint32_t i = 0; i < m->declared_count; i++) {
    if (strcmp(m->declared[i], name) == 0) return true;
  }
  return false;
}

bool jacl_caps_check(const JaclCapFootprint* fp, const JaclCapManifest* m,
                     char* err_out, uint32_t err_cap) {
  if (!m || !m->has_manifest) return true;
  if (m->parse_error) {
    if (err_out && err_cap) snprintf(err_out, err_cap, "%s", m->error);
    return false;
  }
  if (fp->uses_interpret) {
    if (err_out && err_cap)
      snprintf(err_out, err_cap,
               "caps error: dynamic interpret/repl-eval is forbidden under '# caps:' manifest");
    return false;
  }
  if (fp->dynamic_caps || fp->overflow) {
    if (err_out && err_cap)
      snprintf(err_out, err_cap,
               "caps error: dynamic/untracked capability dispatch is forbidden under '# caps:' manifest");
    return false;
  }
  if (fp->uses_ptr && !caps__manifest_has(m, "ptr")) {
    if (err_out && err_cap)
      snprintf(err_out, err_cap,
               "caps error: undeclared capability 'ptr' (add 'ptr' to '# caps:')");
    return false;
  }
  for (uint32_t i = 0; i < fp->ctx_read_count; i++) {
    if (!caps__manifest_has(m, fp->ctx_reads[i])) {
      if (err_out && err_cap)
        snprintf(err_out, err_cap,
                 "caps error: undeclared capability '%s' (read from $ctx; add '%s' to '# caps:')",
                 fp->ctx_reads[i], fp->ctx_reads[i]);
      return false;
    }
  }
  for (uint32_t i = 0; i < fp->ctx_write_count; i++) {
    if (!caps__manifest_has(m, fp->ctx_writes[i])) {
      if (err_out && err_cap)
        snprintf(err_out, err_cap,
                 "caps error: undeclared capability '%s' (written to $ctx; add '%s' to '# caps:')",
                 fp->ctx_writes[i], fp->ctx_writes[i]);
      return false;
    }
  }
  for (uint32_t i = 0; i < fp->bin_count; i++) {
    char bin_tag[JACL_CAPS_MAX_NAME + 8];
    snprintf(bin_tag, sizeof(bin_tag), "bin:%s", fp->bins[i]);
    if (!caps__manifest_has(m, bin_tag) &&
        !caps__manifest_has(m, "bin:*") &&
        !caps__manifest_has(m, "exec")) {
      if (err_out && err_cap)
        snprintf(err_out, err_cap,
                 "caps error: undeclared binary '%s' (add '%s' to '# caps:')",
                 fp->bins[i], bin_tag);
      return false;
    }
  }
  return true;
}

uint32_t jacl_caps_format_json(const JaclCapFootprint* fp, char* buf, uint32_t cap) {
  uint32_t pos = 0;
#define CAPS_PUT(...) do { \
    if (pos < cap) { \
      int _n = snprintf(buf + pos, cap - pos, __VA_ARGS__); \
      if (_n > 0) pos += ((uint32_t)_n < cap - pos) ? (uint32_t)_n : (cap - pos - 1); \
    } \
  } while (0)

  char merged[JACL_CAPS_MAX_ITEMS * 2][JACL_CAPS_MAX_NAME + 8];
  uint32_t mc = 0;
  for (uint32_t i = 0; i < fp->ctx_read_count && mc < JACL_CAPS_MAX_ITEMS * 2; i++) {
    bool dup = false;
    for (uint32_t j = 0; j < mc; j++) if (strcmp(merged[j], fp->ctx_reads[i]) == 0) dup = true;
    if (!dup) snprintf(merged[mc++], sizeof(merged[0]), "%s", fp->ctx_reads[i]);
  }
  for (uint32_t i = 0; i < fp->ctx_write_count && mc < JACL_CAPS_MAX_ITEMS * 2; i++) {
    bool dup = false;
    for (uint32_t j = 0; j < mc; j++) if (strcmp(merged[j], fp->ctx_writes[i]) == 0) dup = true;
    if (!dup) snprintf(merged[mc++], sizeof(merged[0]), "%s", fp->ctx_writes[i]);
  }
  for (uint32_t i = 0; i < fp->bin_count && mc < JACL_CAPS_MAX_ITEMS * 2; i++) {
    char tag[JACL_CAPS_MAX_NAME + 8];
    snprintf(tag, sizeof(tag), "bin:%s", fp->bins[i]);
    bool dup = false;
    for (uint32_t j = 0; j < mc; j++) if (strcmp(merged[j], tag) == 0) dup = true;
    if (!dup) snprintf(merged[mc++], sizeof(merged[0]), "%s", tag);
  }
  if (fp->uses_ptr && mc < JACL_CAPS_MAX_ITEMS * 2) {
    snprintf(merged[mc++], sizeof(merged[0]), "ptr");
  }

  CAPS_PUT("{\"pure\":%s,\"dynamic_caps\":%s,\"uses_interpret\":%s,\"uses_ptr\":%s,\"uses_mut_state\":%s,\"caps\":[",
           fp->pure ? "true" : "false",
           fp->dynamic_caps ? "true" : "false",
           fp->uses_interpret ? "true" : "false",
           fp->uses_ptr ? "true" : "false",
           fp->uses_mut_state ? "true" : "false");
  for (uint32_t i = 0; i < mc; i++)
    CAPS_PUT("%s\"%s\"", i ? "," : "", merged[i]);
  CAPS_PUT("],\"ctx_reads\":[");
  for (uint32_t i = 0; i < fp->ctx_read_count; i++)
    CAPS_PUT("%s\"%s\"", i ? "," : "", fp->ctx_reads[i]);
  CAPS_PUT("],\"ctx_writes\":[");
  for (uint32_t i = 0; i < fp->ctx_write_count; i++)
    CAPS_PUT("%s\"%s\"", i ? "," : "", fp->ctx_writes[i]);
  CAPS_PUT("],\"bins\":[");
  for (uint32_t i = 0; i < fp->bin_count; i++)
    CAPS_PUT("%s\"%s\"", i ? "," : "", fp->bins[i]);
  CAPS_PUT("]}");
#undef CAPS_PUT
  return pos;
}

#endif /* JACL_CAPS_C */
