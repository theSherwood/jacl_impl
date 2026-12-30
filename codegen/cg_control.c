/* cg_control.c — Closures, control flow (if/while/for/try), synquote & shell pipelines (included by codegen.c). */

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
    uint16_t hid = node->data.command.head_id;
    AstNode **args = node->data.command.args; uint32_t argc = node->data.command.arg_count;
    /* def/mut/for introduce bindings; `set` only mutates an existing one (so it does
     * not make the name closure-local — a `set` on a captured var still captures). */
    if ((hid == HEAD_DEF || hid == HEAD_MUT || hid == HEAD_FOR) &&
        argc >= 1 && args[0]->type == AST_LIT_STRING)
      set_add(ns, ls, n, args[0]->data.lit_string.value, args[0]->data.lit_string.length);
    if (hid == HEAD_MATCH && argc >= 2 && args[argc - 1]->type == AST_BLOCK) {
      AstNode *arms = args[argc - 1];
      for (uint32_t i = 0; i < arms->data.block.count; i++) {
        AstNode *arm = arms->data.block.commands[i];
        if (arm && arm->type == AST_COMMAND && arm->data.command.arg_count == 2 &&
            arm->data.command.args[0]->type == AST_LIT_STRING) {
          set_add(ns, ls, n, arm->data.command.args[0]->data.lit_string.value,
                  arm->data.command.args[0]->data.lit_string.length);
        }
      }
    }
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
    uint16_t hid = node->data.command.head_id;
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

#define MATCH_SCRUT "\x01""m-scrut"
#define MATCH_SCRUT_LEN 8

static IrVal compile_match_arm(Cx *cx, AstNode **arms, uint32_t count, uint32_t idx) {
  if (idx >= count) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  AstNode *arm = arms[idx];
  if (!arm || arm->type != AST_COMMAND || arm->data.command.arg_count < 1 ||
      arm->data.command.arg_count > 2) {
    cx_fail(cx, "invalid match arm (expected `Pattern [bind] { body }`)"); return 0;
  }
  uint32_t ac = arm->data.command.arg_count;
  AstNode *pat = arm->data.command.head;
  AstNode *bind = (ac == 2) ? arm->data.command.args[0] : NULL;
  AstNode *body = arm->data.command.args[ac - 1];
  if (!body || body->type != AST_BLOCK) {
    cx_fail(cx, "match arm expects a { body } block"); return 0;
  }

  int is_else = pat && (kw_is(pat, "else", 4) || kw_is(pat, "_", 1));
  if (is_else) {
    scope_enter(cx);
    if (bind && bind->type == AST_LIT_STRING && !kw_is(bind, "_", 1)) {
      Binding *bs = env_lookup(cx, MATCH_SCRUT, MATCH_SCRUT_LEN);
      env_define(cx, bind->data.lit_string.value, bind->data.lit_string.length,
                 bs->value, 0, bind->scope_mark);
    }
    IrVal res = compile_expr(cx, body);
    scope_exit(cx);
    return res;
  }

  if (!frame_guard(cx)) return 0;

  IrVal truth = 0;
  if (bind) {
    /* Tagged payload variant: `Variant bind { body }` matches 1-entry map `{"Variant": payload}`. */
    if (!pat || pat->type != AST_LIT_STRING || bind->type != AST_LIT_STRING) {
      cx_fail(cx, "match variant arm expects `Variant bind { body }`"); return 0;
    }
    IrVal tag_s = compile_string_literal(cx, pat->data.lit_string.value, pat->data.lit_string.length);
    Binding *bs = env_lookup(cx, MATCH_SCRUT, MATCH_SCRUT_LEN);
    IrVal ha[] = {cx->sp, bs->value, tag_s};
    IrVal has_v = emit_rt_call(cx, "jacl_map_has_v", ha, 3);
    int ph = pin_push(cx, has_v);
    bs = env_lookup(cx, MATCH_SCRUT, MATCH_SCRUT_LEN);
    IrVal la[] = {cx->sp, bs->value};
    IrVal len_v = emit_rt_call(cx, "jacl_len", la, 2);
    has_v = pin_get(cx, ph); pin_drop(cx, ph);
    IrVal is_has = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, has_v,
                              irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE));
    IrVal is_one = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, len_v,
                              irb_const_i64(cx->f, cx->cur, jaclval_i32(1)));
    truth = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, is_has, is_one);
  } else {
    /* Unit variant (`Ok`) or scalar/string/bool literal (`0`, `"hi"`, `$true`). */
    IrVal pat_v = compile_expr(cx, pat);
    if (cx->failed) return 0;
    Binding *bs = env_lookup(cx, MATCH_SCRUT, MATCH_SCRUT_LEN);
    IrVal eq_v = emit_binop_call(cx, "jacl_eq", bs->value, pat_v);
    truth = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, eq_v,
                       irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE));
  }

  int w = frame_width(cx);
  IrBlock then_blk = new_i64_block(cx, w);
  IrBlock else_blk = new_i64_block(cx, w);
  IrBlock join_blk = new_i64_block(cx, w + 1);
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  irb_br_if(cx->f, cx->cur, truth, then_blk, frame, w, else_blk, frame, w);

  /* then: bind payload (if any) and run body */
  enter_frame_block(cx, then_blk);
  scope_enter(cx);
  if (bind && !kw_is(bind, "_", 1)) {
    IrVal tag_s = compile_string_literal(cx, pat->data.lit_string.value, pat->data.lit_string.length);
    Binding *bs = env_lookup(cx, MATCH_SCRUT, MATCH_SCRUT_LEN);
    IrVal ga[] = {cx->sp, bs->value, tag_s};
    IrVal payload = emit_rt_call(cx, "jacl_map_get", ga, 3);
    env_define(cx, bind->data.lit_string.value, bind->data.lit_string.length,
               payload, 0, bind->scope_mark);
  }
  IrVal then_res = compile_expr(cx, body);
  scope_exit(cx);
  if (cx->failed) return 0;
  IrVal targs[IRB_MAX_FRAME + 2];
  fill_frame(cx, targs); targs[w] = then_res;
  irb_br(cx->f, cx->cur, join_blk, targs, w + 1);

  /* else: try remaining arms */
  enter_frame_block(cx, else_blk);
  IrVal else_res = compile_match_arm(cx, arms, count, idx + 1);
  if (cx->failed) return 0;
  IrVal eargs[IRB_MAX_FRAME + 2];
  fill_frame(cx, eargs); eargs[w] = else_res;
  irb_br(cx->f, cx->cur, join_blk, eargs, w + 1);

  enter_frame_block(cx, join_blk);
  return (IrVal)w;
}

static IrVal compile_match(Cx *cx, AstNode *node) {
  uint32_t argc = node->data.command.arg_count;
  AstNode **args = node->data.command.args;
  AstNode *scrut = NULL;
  AstNode *arms_blk = NULL;
  if (argc == 2 && args[1]->type == AST_BLOCK) {
    scrut = args[0]; arms_blk = args[1];
  } else if (argc == 3 && args[0]->type == AST_LIT_STRING && args[2]->type == AST_BLOCK) {
    scrut = args[1]; arms_blk = args[2];
  } else if (argc == 4 && kw_is(args[1], "as", 2) && args[3]->type == AST_BLOCK) {
    scrut = args[0]; arms_blk = args[3];
  } else {
    cx_fail(cx, "match expects `match $expr { ... }` or `match Schema $expr { ... }`");
    return 0;
  }

  scope_enter(cx);
  IrVal sv = compile_expr(cx, scrut);
  if (cx->failed) { scope_exit(cx); return 0; }
  env_define(cx, MATCH_SCRUT, MATCH_SCRUT_LEN, sv, 0, 0);
  IrVal res = compile_match_arm(cx, arms_blk->data.block.commands,
                                arms_blk->data.block.count, 0);
  scope_exit(cx);
  return res;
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
  uint16_t hid = n->data.command.head_id;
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
  uint16_t hid = stmt->data.command.head_id;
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
  int pin_stages = pin_push(cx, stages);
  IrVal empty[] = {cx->sp};
  IrVal argv = emit_rt_call(cx, "jacl_vec_empty", empty, 1);
  IrVal headv = compile_elem_pinned(cx, node->data.shell_cmd.head, &argv);
  if (cx->failed) { pin_drop(cx, pin_stages); return 0; }
  { IrVal a[] = {cx->sp, argv, headv}; argv = emit_rt_call(cx, "jacl_vec_push", a, 3); }
  for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) {
    /* `..$args` splices the vector's elements, one argument each. */
    AstNode *an = node->data.shell_cmd.args[i];
    int spread = an->type == AST_SPREAD;
    IrVal e = compile_elem_pinned(cx, spread ? an->data.spread.expr : an, &argv);
    if (cx->failed) { pin_drop(cx, pin_stages); return 0; }
    IrVal a[] = {cx->sp, argv, e};
    argv = emit_rt_call(cx, spread ? "jacl_vec_concat" : "jacl_vec_push", a, 3);
  }
  stages = pin_get(cx, pin_stages);
  pin_drop(cx, pin_stages);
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

