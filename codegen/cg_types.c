/* cg_types.c — Type System v2 flat structs, slices, fnptrs, border ops & builtins (included by codegen.c). */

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

