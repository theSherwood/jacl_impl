/* cg_cmds.c — Control, binding, call command forms & assert (included by codegen.c). */

__attribute__((noinline))
static IrVal compile_cmd_control_forms(Cx *cx, AstNode *node, uint16_t hid, int *handled) {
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
  if (hid == HEAD_MATCH) return compile_match(cx, node);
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
    AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
    if (peel_flat_field_chain(cx, node, &root, &lsidx, &lfi, &toff)) {
      IrVal sv = compile_expr(cx, root);
      if (cx->failed) return 0;
      return emit_fstruct_load_field_at(cx, sv, lsidx, lfi, toff);
    }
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
    if (keyn->type == AST_LIT_STRING) {
      int sidx = expr_flat_sdef(cx, node->data.command.args[0]);
      if (sidx >= 0) {
        int fi = sdef_find_field(&cx->sdefs[sidx], keyn->data.lit_string.value, keyn->data.lit_string.length);
        if (fi >= 0) {
          IrVal sv = compile_expr(cx, node->data.command.args[0]);
          if (cx->failed) return 0;
          return emit_fstruct_store_field_at(cx, sv, sidx, fi, cx->sdefs[sidx].flay[fi].offset,
                                             node->data.command.args[2]);
        }
      }
    }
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
static IrVal compile_cmd_binding_forms(Cx *cx, AstNode *node, uint16_t hid, int *handled) {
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
    int decl_f32 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "f32", 3) == 0 &&
                   (bargs[tshift + 1]->inferred_type == TYPE_F32 ||
                    bargs[tshift + 1]->type == AST_LIT_FLOAT);
    int decl_f64 = decl_raw && memcmp(bargs[0]->data.lit_string.value, "f64", 3) == 0 &&
                   (bargs[tshift + 1]->inferred_type == TYPE_F64 ||
                    bargs[tshift + 1]->type == AST_LIT_FLOAT);
    IrVal val;
    /* Which representation `val` arrives in — the binding's own reads dispatch on the slot's
     * `rep`, so a writer has to say what it is handing over. */
    uint8_t val_rep = decl_i64 ? REP_I64 : decl_i32 ? REP_I32
                    : decl_u32 ? REP_U32 : decl_u64 ? REP_U64
                    : decl_f32 ? REP_F32 : decl_f64 ? REP_F64 : REP_TAGGED;
    if (decl_i64) {
      val = compile_i64_tree(cx, bargs[tshift + 1]);
      if (cx->failed) return 0;
    } else if (decl_i32) {
      val = compile_i32_tree_raw(cx, bargs[tshift + 1]);
      if (cx->failed) return 0;
    } else if (decl_u32 || decl_u64) {
      val = compile_uint_tree_raw(cx, bargs[tshift + 1], decl_u32 ? 32 : 64);
      if (cx->failed) return 0;
    } else if (decl_f32 || decl_f64) {
      val = compile_float_tree_raw(cx, bargs[tshift + 1], decl_f64);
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
      if (val_rep != REP_TAGGED && !cx->failed) {
        Binding *nb = env_lookup_marked(cx, name, len, name_mark);   /* an untagged word, not a JaclVal */
        if (nb) nb->rep = val_rep;
      }
      /* Carry static flat struct type onto the binding for inline field loads/stores (#340). */
      if (!cx->failed) {
        int sidx = -1;
        if (tshift && bargs[0]->type == AST_LIT_STRING)
          sidx = sdef_index(cx, bargs[0]->data.lit_string.value, bargs[0]->data.lit_string.length);
        if (sidx < 0) sidx = expr_flat_sdef(cx, bargs[tshift + 1]);
        if (sidx >= 0) {
          Binding *nb = env_lookup_marked(cx, name, len, name_mark);
          if (nb) nb->struct_sdef_idx = sidx;
        }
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
    /* `set $p->x V` / `set $o->inner->x V` — in-place struct field mutation. */
    if (node->data.command.arg_count == 2 && node->data.command.args[0]->type == AST_COMMAND &&
        node->data.command.args[0]->data.command.head_id == HEAD_DOT &&
        node->data.command.args[0]->data.command.arg_count == 2 &&
        node->data.command.args[0]->data.command.args[1]->type == AST_LIT_STRING) {
      AstNode *dot = node->data.command.args[0];
      AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
      if (peel_flat_field_chain(cx, dot, &root, &lsidx, &lfi, &toff)) {
        IrVal sv = compile_expr(cx, root);
        if (cx->failed) return 0;
        return emit_fstruct_store_field_at(cx, sv, lsidx, lfi, toff, node->data.command.args[1]);
      }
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
      case REP_F32: val = compile_float_tree_raw(cx, node->data.command.args[1], 0); break;
      case REP_F64: val = compile_float_tree_raw(cx, node->data.command.args[1], 1); break;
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
static IrVal compile_cmd_call_forms(Cx *cx, AstNode *node, uint16_t hid, int *handled) {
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
      int is_f64 = 0;
      if (float_arith(node, &is_f64)) return compile_float_tree(cx, node, is_f64);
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
    /* ...native f32/f64 arithmetic (#94). */
    { int is_f64 = 0;
      if (float_arith(node, &is_f64)) return compile_float_tree(cx, node, is_f64); }
    /* ...and a native comparison when it proved both operands the same integer or float width (#94). */
    { int uns; int cw = typed_cmp_width(node, &uns);
      if (cw) return compile_typed_cmp(cx, node, cw, uns); }
    { int fw = float_cmp_width(node);
      if (fw) return compile_float_cmp(cx, node, fw == 64); }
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
  /* `[addr $buf->i]`, `[addr $p->field]`, `[addr $p]` — address of a buffer element,
   * flat struct field, or flat struct value. */
  if (hid == HEAD_ADDR && node->data.command.arg_count == 1) {
    AstNode *arg = node->data.command.args[0];
    if (arg->type == AST_COMMAND && arg->data.command.head_id == HEAD_DOT &&
        arg->data.command.arg_count == 2) {
      int apm = pin_push(cx, compile_expr(cx, arg->data.command.args[0]));
      if (cx->failed) return 0;
      AstNode *ixn = arg->data.command.args[1];
      IrVal idx = (ixn->type == AST_LIT_INT) ? lit_int_node(cx, ixn)
                : (ixn->type == AST_LIT_STRING)
                    ? compile_string_literal(cx, ixn->data.lit_string.value, ixn->data.lit_string.length)
                    : compile_expr(cx, ixn);
      if (cx->failed) { pin_drop(cx, apm); return 0; }
      IrVal base = pin_get(cx, apm);
      pin_drop(cx, apm);
      IrVal a[] = {cx->sp, base, idx};
      return emit_rt_call(cx, "jacl_addr_of", a, 3);
    }
    IrVal base = compile_expr(cx, arg);
    if (cx->failed) return 0;
    IrVal nil = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    IrVal a[] = {cx->sp, base, nil};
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

