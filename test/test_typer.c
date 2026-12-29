/* Typer-only test harness. Runs the typer (typer_infer) on small JACL
 * programs and asserts that specific AST nodes have the expected
 * inferred_type. See TYPE_SYSTEM.md for the type system overview.
 *
 * Why this exists: end-to-end tests through codegen + VM miss any
 * divergence between the typer and the compiler that doesn't happen
 * to manifest as a runtime difference. Asserting directly on the
 * typer's AST annotations, a wrong inferred_type fails immediately
 * even when the bytecode compiles cleanly.
 *
 * Each test compiles a small JACL string, runs the typer, then walks
 * the AST and asserts on specific nodes. The find helpers do
 * pre-order search; the typical test pattern is:
 *
 *   def DECL VALUE  → find_cmd(root, "def") then ->args[0] for DECL
 *   [op a b]        → find_cmd(root, "op") then ->args[i] for the operands */

#include "../src/jacl.h"
#include "../lib/arena/arena.h"
#include <stdio.h>
#include <string.h>

static int passes = 0;
static int failures = 0;

static const char* current_test = "(none)";

#define ASSERT_TYPE(node, expected) do {                                  \
  AstNode* _n = (node);                                                    \
  JaclType _exp = (expected);                                              \
  JaclType _got = _n ? (JaclType)_n->inferred_type : TYPE_DYN;             \
  if (!_n) {                                                               \
    fprintf(stderr, "  FAIL %s: node is NULL (line %d)\n",                 \
            current_test, __LINE__);                                       \
    failures++;                                                            \
  } else if (_got != _exp) {                                               \
    fprintf(stderr, "  FAIL %s: expected %s got %s (line %d)\n",           \
            current_test, type_name(_exp), type_name(_got), __LINE__);     \
    failures++;                                                            \
  } else {                                                                 \
    passes++;                                                              \
  }                                                                        \
} while (0)

#define ASSERT_NOT_NULL(node) do {                                         \
  if (!(node)) {                                                           \
    fprintf(stderr, "  FAIL %s: expected non-NULL (line %d)\n",            \
            current_test, __LINE__);                                       \
    failures++;                                                            \
  }                                                                        \
} while (0)

/* Pre-order walk: return the first AST_COMMAND whose head string
 * equals the given name. Skips the search-result's own subtree —
 * use find_cmd_after for sibling-search semantics if needed. */
static AstNode* find_cmd(AstNode* n, const char* head) {
  if (!n) return NULL;
  if (n->type == AST_COMMAND) {
    AstNode* h = n->data.command.head;
    if (h && h->type == AST_LIT_STRING) {
      size_t want = strlen(head);
      if (h->data.lit_string.length == want &&
          memcmp(h->data.lit_string.value, head, want) == 0) {
        return n;
      }
    }
    AstNode* r = find_cmd(n->data.command.head, head);
    if (r) return r;
    for (uint32_t i = 0; i < n->data.command.arg_count; i++) {
      r = find_cmd(n->data.command.args[i], head);
      if (r) return r;
    }
  } else if (n->type == AST_BLOCK) {
    for (uint32_t i = 0; i < n->data.block.count; i++) {
      AstNode* r = find_cmd(n->data.block.commands[i], head);
      if (r) return r;
    }
  } else if (n->type == AST_INTERP_STRING) {
    for (uint32_t i = 0; i < n->data.interp_string.count; i++) {
      AstNode* r = find_cmd(n->data.interp_string.segments[i], head);
      if (r) return r;
    }
  }
  return NULL;
}

/* Find AST_VAR_REF by name. */
static AstNode* find_var_ref(AstNode* n, const char* name) {
  if (!n) return NULL;
  if (n->type == AST_VAR_REF) {
    size_t want = strlen(name);
    if (n->data.var_ref.length == want &&
        memcmp(n->data.var_ref.name, name, want) == 0) {
      return n;
    }
  } else if (n->type == AST_COMMAND) {
    AstNode* r = find_var_ref(n->data.command.head, name);
    if (r) return r;
    for (uint32_t i = 0; i < n->data.command.arg_count; i++) {
      r = find_var_ref(n->data.command.args[i], name);
      if (r) return r;
    }
  } else if (n->type == AST_BLOCK) {
    for (uint32_t i = 0; i < n->data.block.count; i++) {
      AstNode* r = find_var_ref(n->data.block.commands[i], name);
      if (r) return r;
    }
  }
  return NULL;
}

/* Lex + parse + typer. Returns ParseResult with inferred_type set on
 * every reachable AST node. arena owns all allocations. */
static ParseResult run_typer(const char* src, arena_t* arena) {
  LexResult lex = lexer_lex(src, arena);
  if (lex.error_count) {
    fprintf(stderr, "  %s: lex error\n", current_test);
    ParseResult empty = {0};
    return empty;
  }
  ParseResult parse = parser_parse(lex, arena);
  if (parse.error_count) {
    fprintf(stderr, "  %s: parse error\n", current_test);
    return parse;
  }
  typer_infer(parse.nodes, parse.count, NULL, NULL, 0, NULL, 0);
  return parse;
}

/* --- Test cases --------------------------------------------------- */

/* The integer model: an unannotated integer literal is `dyn`, not `i32`. Its width is the
 * compiler's business (inline i32, boxed i64, boxed bigint), never the program's. */
static void test_int_literal_default_is_dyn(void) {
  current_test = "int_literal_default_is_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def x 5", &a);
  /* def NAME VALUE — args[1] is the literal */
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[1], TYPE_DYN);
  arena_destroy(&a);
}

/* ...including one too wide for an i32. Magnitude does not make a literal static. */
static void test_int_literal_past_i32_is_dyn(void) {
  current_test = "int_literal_past_i32_is_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def x 5000000000", &a);
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[1], TYPE_DYN);
  arena_destroy(&a);
}

/* Under an annotation it is exactly that width. */
static void test_int_literal_declared_i32(void) {
  current_test = "int_literal_declared_i32";
  arena_t a = {0};
  ParseResult r = run_typer("def i32 x 5", &a);
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[2], TYPE_I32);
  arena_destroy(&a);
}

static void test_int_literal_promoted_to_i64(void) {
  current_test = "int_literal_promoted_to_i64";
  arena_t a = {0};
  ParseResult r = run_typer("def i64 x 5", &a);
  /* def TYPE NAME VALUE — args[2] is the literal, expected_type=i64
   * pushes the literal up to TYPE_I64. */
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[2], TYPE_I64);
  arena_destroy(&a);
}

/* jacl #115: C widths, not C conversions. Two different static integer widths need an
 * explicit `to` — on comparison as much as on arithmetic, since that is where C's ranking
 * bites hardest (`-1 < 1u` is false there, because the signed operand goes unsigned). */
static void test_mixed_int_widths_reject(void) {
  current_test = "mixed_int_widths_reject";
  arena_t a = {0};
  arena_t b = {0};
  int bad = 0;
  TyperResult tr = {0};
  {
    /* i32 vs u32 — neither is an "unboxed" type, so this pair is precisely what the older
     * rule let through. (i32 vs i64 already errored, because i64 is unboxed.) */
    LexResult lex = lexer_lex("def i32 x 1\ndef u32 y 2\ndef r [< $x $y]", &a);
    ParseResult pr = parser_parse(lex, &a);
    typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
    if (tr.error_count == 0) {
      fprintf(stderr, "  FAIL %s: expected a type error for [< $i32 $u32]\n", current_test);
      failures++; bad = 1;
    }
  }
  /* ...and the same widths on both sides is fine. */
  {
    TyperResult ok = {0};
    LexResult lex = lexer_lex("def i32 x 1\ndef i32 y 2\ndef r [< $x $y]", &b);
    ParseResult pr = parser_parse(lex, &b);
    typer_infer(pr.nodes, pr.count, &ok, NULL, 0, NULL, 0);
    if (ok.error_count != 0) {
      fprintf(stderr, "  FAIL %s: same width should compare cleanly: %s\n",
              current_test, ok.first_error);
      failures++; bad = 1;
    }
  }
  if (!bad) passes++;
  arena_destroy(&a);
  arena_destroy(&b);
}

static void test_float_literal_default(void) {
  current_test = "float_literal_default";
  arena_t a = {0};
  ParseResult r = run_typer("def x 1.5", &a);
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[1], TYPE_F32);
  arena_destroy(&a);
}

static void test_float_literal_promoted_to_f64(void) {
  current_test = "float_literal_promoted_to_f64";
  arena_t a = {0};
  ParseResult r = run_typer("def f64 x 1.5", &a);
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[2], TYPE_F64);
  arena_destroy(&a);
}

static void test_string_literal(void) {
  current_test = "string_literal";
  arena_t a = {0};
  ParseResult r = run_typer("def x \"hello\"", &a);
  AstNode* def = r.nodes[0];
  ASSERT_TYPE(def->data.command.args[1], TYPE_STR);
  arena_destroy(&a);
}

static void test_var_ref_inherits_binding_type(void) {
  current_test = "var_ref_inherits_binding_type";
  arena_t a = {0};
  ParseResult r = run_typer("def i32 x 5\ndef y $x", &a);
  /* The $x in stmt 1 should be typed I32 from the binding. */
  AstNode* var_x = find_var_ref(r.nodes[1], "x");
  ASSERT_NOT_NULL(var_x);
  ASSERT_TYPE(var_x, TYPE_I32);
  arena_destroy(&a);
}

static void test_length_returns_i32(void) {
  current_test = "length_returns_i32";
  arena_t a = {0};
  ParseResult r = run_typer("def n [length \"hi\"]", &a);
  AstNode* len = find_cmd(r.nodes[0], "length");
  ASSERT_NOT_NULL(len);
  ASSERT_TYPE(len, TYPE_I32);
  arena_destroy(&a);
}

static void test_atom_q_returns_bool(void) {
  current_test = "atom_q_returns_bool";
  arena_t a = {0};
  ParseResult r = run_typer("def x 5\ndef b [atom? $x]", &a);
  AstNode* aq = find_cmd(r.nodes[1], "atom?");
  ASSERT_NOT_NULL(aq);
  ASSERT_TYPE(aq, TYPE_BOOL);
  arena_destroy(&a);
}

static void test_to_string_returns_str(void) {
  current_test = "to_string_returns_str";
  arena_t a = {0};
  ParseResult r = run_typer("def x 5\ndef s [to-string $x]", &a);
  AstNode* ts = find_cmd(r.nodes[1], "to-string");
  ASSERT_NOT_NULL(ts);
  ASSERT_TYPE(ts, TYPE_STR);
  arena_destroy(&a);
}

static void test_range_returns_stream(void) {
  current_test = "range_returns_stream";
  arena_t a = {0};
  ParseResult r = run_typer("def s [range 0 10]", &a);
  AstNode* rng = find_cmd(r.nodes[0], "range");
  ASSERT_NOT_NULL(rng);
  ASSERT_TYPE(rng, TYPE_STREAM);
  arena_destroy(&a);
}

static void test_vec_literal_returns_vec(void) {
  current_test = "vec_literal_returns_vec";
  arena_t a = {0};
  ParseResult r = run_typer("def xs [vec 1 2 3]", &a);
  AstNode* v = find_cmd(r.nodes[0], "vec");
  ASSERT_NOT_NULL(v);
  ASSERT_TYPE(v, TYPE_VEC);
  arena_destroy(&a);
}

static void test_vec_len_returns_i32(void) {
  current_test = "vec_len_returns_i32";
  arena_t a = {0};
  ParseResult r = run_typer("def xs [vec 1 2 3]\ndef n [vec-len $xs]", &a);
  AstNode* vl = find_cmd(r.nodes[1], "vec-len");
  ASSERT_NOT_NULL(vl);
  ASSERT_TYPE(vl, TYPE_I32);
  arena_destroy(&a);
}

static void test_retired_typed_vec_rejected(void) {
  current_test = "retired_typed_vec_rejected";
  arena_t a = {0};
  TyperResult tr = {0};
  LexResult lex = lexer_lex("def [Vec i32] xs [vec 1 2 3]", &a);
  ParseResult pr = parser_parse(lex, &a);
  typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
  if (tr.error_count == 0 || !strstr(tr.first_error, "[Vec T]")) {
    fprintf(stderr, "  FAIL %s: expected retired [Vec T] diagnostic, got '%s'\n",
            current_test, tr.first_error);
    failures++;
  } else { passes++; }
  arena_destroy(&a);
}

static void test_vec_push_returns_vec(void) {
  current_test = "vec_push_returns_vec";
  arena_t a = {0};
  ParseResult r = run_typer(
    "def xs [vec 1 2 3]\n"
    "def ys [vec-push $xs 4]", &a);
  AstNode* vp = find_cmd(r.nodes[1], "vec-push");
  ASSERT_NOT_NULL(vp);
  ASSERT_TYPE(vp, TYPE_VEC);
  arena_destroy(&a);
}

static void test_map_has_returns_bool(void) {
  current_test = "map_has_returns_bool";
  arena_t a = {0};
  ParseResult r = run_typer(
    "def m [map \"a\" 1]\n"
    "def b [map-has $m \"a\"]", &a);
  AstNode* mh = find_cmd(r.nodes[1], "map-has");
  ASSERT_NOT_NULL(mh);
  ASSERT_TYPE(mh, TYPE_BOOL);
  arena_destroy(&a);
}

static void test_def_sugar_returns_nil(void) {
  /* `def x 5` returns nil (a binding is a statement, not a value). */
  current_test = "def_sugar_returns_nil";
  arena_t a = {0};
  ParseResult r = run_typer("def x 5", &a);
  ASSERT_TYPE(r.nodes[0], TYPE_NIL);
  arena_destroy(&a);
}

static void test_mut_sugar_returns_nil(void) {
  current_test = "mut_sugar_returns_nil";
  arena_t a = {0};
  ParseResult r = run_typer("mut x 5", &a);
  ASSERT_TYPE(r.nodes[0], TYPE_NIL);
  arena_destroy(&a);
}

static void test_proc_def_returns_closure(void) {
  current_test = "proc_def_returns_closure";
  arena_t a = {0};
  ParseResult r = run_typer("proc f {} { 1 }", &a);
  ASSERT_TYPE(r.nodes[0], TYPE_CLOSURE);
  arena_destroy(&a);
}

static void test_print_returns_nil(void) {
  current_test = "print_returns_nil";
  arena_t a = {0};
  ParseResult r = run_typer("[print \"hi\"]", &a);
  AstNode* p = r.nodes[0];
  ASSERT_TYPE(p, TYPE_NIL);
  arena_destroy(&a);
}

static void test_parallel_returns_vec(void) {
  current_test = "parallel_returns_vec";
  arena_t a = {0};
  ParseResult r = run_typer(
      "proc f {} { 1 }\n"
      "def res [parallel { [f] } { [f] }]", &a);
  AstNode* par = find_cmd(r.nodes[1], "parallel");
  ASSERT_NOT_NULL(par);
  ASSERT_TYPE(par, TYPE_VEC);
  arena_destroy(&a);
}

static void test_spawn_returns_dyn(void) {
  current_test = "spawn_returns_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def f [spawn { 42 }]", &a);
  AstNode* sp = find_cmd(r.nodes[0], "spawn");
  ASSERT_NOT_NULL(sp);
  ASSERT_TYPE(sp, TYPE_DYN);
  arena_destroy(&a);
}

static void test_await_returns_dyn(void) {
  current_test = "await_returns_dyn";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def f [spawn { 42 }]\n"
      "def x [await $f]", &a);
  AstNode* aw = find_cmd(r.nodes[1], "await");
  ASSERT_NOT_NULL(aw);
  ASSERT_TYPE(aw, TYPE_DYN);
  arena_destroy(&a);
}

static void test_await_of_dyn_stays_dyn(void) {
  current_test = "await_of_dyn_stays_dyn";
  arena_t a = {0};
  ParseResult r = run_typer(
      "proc f {x} { [await $x] }", &a);
  AstNode* proc = r.nodes[0];
  AstNode* aw = find_cmd(proc, "await");
  ASSERT_NOT_NULL(aw);
  ASSERT_TYPE(aw, TYPE_DYN);
  arena_destroy(&a);
}

static void test_hash_returns_i32(void) {
  current_test = "hash_returns_i32";
  arena_t a = {0};
  ParseResult r = run_typer("def h [hash \"key\"]", &a);
  AstNode* h = find_cmd(r.nodes[0], "hash");
  ASSERT_NOT_NULL(h);
  ASSERT_TYPE(h, TYPE_I32);
  arena_destroy(&a);
}

static void test_typed_arr_get_narrows(void) {
  current_test = "typed_arr_get_narrows";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def [Arr i64] xs [[Arr i64] 1 2 3]\n"
      "def n [arr-get $xs 0]", &a);
  AstNode* ag = find_cmd(r.nodes[1], "arr-get");
  ASSERT_NOT_NULL(ag);
  ASSERT_TYPE(ag, TYPE_I64);
  arena_destroy(&a);
}

static void test_vec_get_returns_dyn(void) {
  current_test = "vec_get_returns_dyn";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def xs [vec 1 2 3]\n"
      "def n [vec-get $xs 0]", &a);
  AstNode* vg = find_cmd(r.nodes[1], "vec-get");
  ASSERT_NOT_NULL(vg);
  ASSERT_TYPE(vg, TYPE_DYN);
  arena_destroy(&a);
}

static void test_map_get_returns_dyn(void) {
  current_test = "map_get_returns_dyn";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def m [map \"a\" 1 \"b\" 2]\n"
      "def v [map-get $m \"a\"]", &a);
  AstNode* mg = find_cmd(r.nodes[1], "map-get");
  ASSERT_NOT_NULL(mg);
  ASSERT_TYPE(mg, TYPE_DYN);
  arena_destroy(&a);
}

static void test_try_unifies_body_and_handler(void) {
  current_test = "try_unifies_body_and_handler";
  arena_t a = {0};
  /* Body and handler both produce i32 → try result narrows to i32. */
  ParseResult r = run_typer("def i32 n 1\ndef res [try { $n } e { $n }]", &a);
  AstNode* tr = find_cmd(r.nodes[1], "try");
  ASSERT_NOT_NULL(tr);
  ASSERT_TYPE(tr, TYPE_I32);
  arena_destroy(&a);
}

static void test_try_handler_can_use_err_binding(void) {
  current_test = "try_handler_can_use_err_binding";
  arena_t a = {0};
  /* The error binding `e` is added to the handler scope as TYPE_DYN.
   * The handler's tail var-ref $e resolves through it. Body and
   * handler unify since both produce dyn. */
  ParseResult r = run_typer("def res [try { 1 } e { $e }]", &a);
  AstNode* tr = find_cmd(r.nodes[0], "try");
  ASSERT_NOT_NULL(tr);
  /* Body is i32, handler is dyn (var-ref to e) — unify fails → dyn. */
  ASSERT_TYPE(tr, TYPE_DYN);
  arena_destroy(&a);
}

static void test_try_heterogeneous_stays_dyn(void) {
  current_test = "try_heterogeneous_stays_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def res [try { 1 } e { \"oops\" }]", &a);
  AstNode* tr = find_cmd(r.nodes[0], "try");
  ASSERT_NOT_NULL(tr);
  ASSERT_TYPE(tr, TYPE_DYN);
  arena_destroy(&a);
}

static void test_with_ctx_inherits_body_type(void) {
  current_test = "with_ctx_inherits_body_type";
  arena_t a = {0};
  /* with-ctx overrides body — result is the body's tail type. */
  ParseResult r = run_typer(
      "ctx mut i32 level 0\n"
      "proc f {} { with-ctx { level 5 } { def i32 n 42\n$n } }", &a);
  AstNode* proc = r.nodes[1];
  AstNode* wc = find_cmd(proc, "with-ctx");
  ASSERT_NOT_NULL(wc);
  ASSERT_TYPE(wc, TYPE_I32);
  arena_destroy(&a);
}

static void test_race_homogeneous_narrows(void) {
  current_test = "race_homogeneous_narrows";
  arena_t a = {0};
  /* All race bodies produce i32 — race result narrows to i32. */
  ParseResult r = run_typer("def i32 n 1\ndef res [race { $n } { $n }]", &a);
  AstNode* rc = find_cmd(r.nodes[1], "race");
  ASSERT_NOT_NULL(rc);
  ASSERT_TYPE(rc, TYPE_I32);
  arena_destroy(&a);
}

static void test_race_heterogeneous_stays_dyn(void) {
  current_test = "race_heterogeneous_stays_dyn";
  arena_t a = {0};
  /* Bodies produce i32 and str — race result is dyn. */
  ParseResult r = run_typer("def res [race { 1 } { \"two\" }]", &a);
  AstNode* rc = find_cmd(r.nodes[0], "race");
  ASSERT_NOT_NULL(rc);
  ASSERT_TYPE(rc, TYPE_DYN);
  arena_destroy(&a);
}

/* --- [Stream T] generator-return annotation ---------------------- */

static void test_proc_stream_return_compound(void) {
  current_test = "proc_stream_return_compound";
  arena_t a = {0};
  /* proc with [Stream i64] return type — call returns TYPE_STREAM with
   * i64 element idx; for-loop binding narrows to i64. Mirrors the
   * [Future T] roundtrip — element idx encoded via JACL_SCALAR_TYPE_IDX. */
  ParseResult r = run_typer(
      "proc gen {} [Stream i64] { yield 1 }\n"
      "def s [gen]", &a);
  AstNode* call = find_cmd(r.nodes[1], "gen");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_STREAM);
  if (call) {
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_I64);
    if (call->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: stream elem idx expected %u got %u\n",
              current_test, want, call->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

/* jacl #117 (the stream half): a typed stream's element type survives
 * `transform` and `filter`, and `transform`'s output element is the **mapper's
 * return type** rather than the receiver's element type.
 *
 * This lives here rather than only in the corpus for the reason at the top of
 * this file: the failure was a typer-only divergence that produced correct
 * output. Every case below ran and printed the right numbers while the element
 * type was `dyn` — the only visible symptom was a `[to T …]` the program should
 * not have needed.
 *
 * `[\ …]` is deliberately left unexpanded here, which is exactly how the
 * emit-only build hands it to the typer (`jacl_expand_skip_prelude`): a command
 * whose head is the bare word `\` and whose head_id is HEAD_NONE. That is the
 * shape the old code rejected. */
static void assert_elem_idx(AstNode* n, uint32_t want, const char* what) {
  if (!n) {
    fprintf(stderr, "  FAIL %s: %s node is NULL\n", current_test, what);
    failures++;
    return;
  }
  if (n->inferred_struct_idx != want) {
    fprintf(stderr, "  FAIL %s: %s elem idx expected %u got %u\n",
            current_test, what, want, n->inferred_struct_idx);
    failures++;
  } else { passes++; }
}

static void test_transform_elem_is_mapper_return(void) {
  current_test = "transform_elem_is_mapper_return";
  arena_t a = {0};
  /* i64 source, i64-returning implicit-`it` mapper → [Stream i64] */
  ParseResult r = run_typer("def s [transform [range 1 4] [\\ * $it 10]]", &a);
  AstNode* xf = find_cmd(r.nodes[0], "transform");
  ASSERT_NOT_NULL(xf);
  ASSERT_TYPE(xf, TYPE_STREAM);
  assert_elem_idx(xf, JACL_SCALAR_TYPE_IDX(TYPE_I64), "transform");
  arena_destroy(&a);
}

static void test_transform_elem_follows_type_change(void) {
  current_test = "transform_elem_follows_type_change";
  arena_t a = {0};
  /* i64 source, bool-returning mapper → [Stream bool]. The receiver's element
   * type is NOT the answer — this is the half a "preserve the receiver" rule
   * gets wrong. */
  ParseResult r = run_typer("def s [transform [range 1 4] [\\ > $it 2]]", &a);
  AstNode* xf = find_cmd(r.nodes[0], "transform");
  ASSERT_NOT_NULL(xf);
  assert_elem_idx(xf, JACL_SCALAR_TYPE_IDX(TYPE_BOOL), "transform");
  arena_destroy(&a);
}

static void test_transform_elem_explicit_params_lambda(void) {
  current_test = "transform_elem_explicit_params_lambda";
  arena_t a = {0};
  /* The `[\ {params} {body}]` spelling: the params arrive wrapped in a BLOCK
   * (codegen's `in_block=1`), which the normalizer has to unwrap. */
  ParseResult r = run_typer("def s [transform [range 1 4] [\\ {n} { > $n 2 }]]", &a);
  AstNode* xf = find_cmd(r.nodes[0], "transform");
  ASSERT_NOT_NULL(xf);
  assert_elem_idx(xf, JACL_SCALAR_TYPE_IDX(TYPE_BOOL), "transform");
  arena_destroy(&a);
}

static void test_transform_elem_proc_literal(void) {
  current_test = "transform_elem_proc_literal";
  arena_t a = {0};
  /* The `[proc {params} {body}]` spelling — the form the old code already
   * accepted, kept here so a refactor cannot regress it while fixing the others. */
  ParseResult r = run_typer("def s [transform [range 1 4] [proc {x} { * $x 10 }]]", &a);
  AstNode* xf = find_cmd(r.nodes[0], "transform");
  ASSERT_NOT_NULL(xf);
  assert_elem_idx(xf, JACL_SCALAR_TYPE_IDX(TYPE_I64), "transform");
  arena_destroy(&a);
}

static void test_filter_preserves_transformed_elem(void) {
  current_test = "filter_preserves_transformed_elem";
  arena_t a = {0};
  /* `filter` hands back whatever it was given, so the element type survives a
   * transform → filter chain. */
  ParseResult r = run_typer(
      "def s [filter [transform [range 1 4] [\\ * $it 10]] [\\ > $it 15]]", &a);
  AstNode* fl = find_cmd(r.nodes[0], "filter");
  ASSERT_NOT_NULL(fl);
  assert_elem_idx(fl, JACL_SCALAR_TYPE_IDX(TYPE_I64), "filter");
  arena_destroy(&a);
}

/* The boundary: a mapper that MIXES widths stays dyn. Not this bug — jacl #115's
 * strict-mixed rule surfaces the error, the probe rolls back, and the element
 * falls to the lenient dyn path. Pinned so a future "widen the probe" change has
 * to decide about this case on purpose. */
static void test_transform_mixed_width_mapper_stays_dyn(void) {
  current_test = "transform_mixed_width_mapper_stays_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def s [transform [range 1 4] [\\ * $it 1.5]]", &a);
  AstNode* xf = find_cmd(r.nodes[0], "transform");
  ASSERT_NOT_NULL(xf);
  assert_elem_idx(xf, UINT32_MAX, "transform");
  arena_destroy(&a);
}

static void test_range_stream_elem_i64(void) {
  current_test = "range_stream_elem_i64";
  arena_t a = {0};
  /* `range` builtin produces TYPE_STREAM with i64 element idx (matches
     the runtime — OP_RANGE emits jacl_i64 values). */
  ParseResult r = run_typer("def s [range 0 10]", &a);
  AstNode* rng = find_cmd(r.nodes[0], "range");
  ASSERT_NOT_NULL(rng);
  ASSERT_TYPE(rng, TYPE_STREAM);
  if (rng) {
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_I64);
    if (rng->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: range elem idx expected %u got %u\n",
              current_test, want, rng->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_lines_stream_elem_str(void) {
  current_test = "lines_stream_elem_str";
  arena_t a = {0};
  /* `lines` produces TYPE_STREAM with str element idx. */
  ParseResult r = run_typer("def s [lines \"a\\nb\"]", &a);
  AstNode* ln = find_cmd(r.nodes[0], "lines");
  ASSERT_NOT_NULL(ln);
  ASSERT_TYPE(ln, TYPE_STREAM);
  if (ln) {
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_STR);
    if (ln->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: lines elem idx expected %u got %u\n",
              current_test, want, ln->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_unannotated_generator_stream_dyn(void) {
  current_test = "unannotated_generator_stream_dyn";
  arena_t a = {0};
  /* A generator without [Stream T] annotation returns TYPE_STREAM
   * with no element idx (UINT32_MAX) — same shape as [Stream dyn].
   * Mixed-type yields are permitted (yield is lenient when there's
   * no declared element type to check against). */
  ParseResult r = run_typer(
      "proc gen {} { yield 1; yield \"two\" }\n"
      "def s [gen]", &a);
  AstNode* call = find_cmd(r.nodes[1], "gen");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_STREAM);
  if (call) {
    if (call->inferred_struct_idx != UINT32_MAX) {
      fprintf(stderr, "  FAIL %s: stream elem idx expected sentinel got %u\n",
              current_test, call->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_retired_future_rejected(void) {
  current_test = "retired_future_rejected";
  arena_t a = {0};
  TyperResult tr = {0};
  LexResult lex = lexer_lex("def [Future i64] f [spawn { 42 }]", &a);
  ParseResult pr = parser_parse(lex, &a);
  typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
  if (tr.error_count == 0 || !strstr(tr.first_error, "[Future T]")) {
    fprintf(stderr, "  FAIL %s: expected retired [Future T] diagnostic, got '%s'\n",
            current_test, tr.first_error);
    failures++;
  } else { passes++; }
  arena_destroy(&a);
}

/* --- Stage 5a: typed pointers --- */

static void test_ptr_null_typed(void) {
  current_test = "ptr_null_typed";
  arena_t a = {0};
  /* [ptr-null [Ptr i32]] types as TYPE_PTR with i32 scalar pointee. */
  ParseResult r = run_typer("def p [ptr-null [Ptr i32]]", &a);
  AstNode* pn = find_cmd(r.nodes[0], "ptr-null");
  ASSERT_NOT_NULL(pn);
  ASSERT_TYPE(pn, TYPE_PTR);
  if (pn) {
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_I32);
    if (pn->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: pointee idx expected %u got %u\n",
              current_test, want, pn->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_ptr_null_struct_pointee(void) {
  current_test = "ptr_null_struct_pointee";
  arena_t a = {0};
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def p [ptr-null [Ptr Point]]", &a);
  AstNode* pn = find_cmd(r.nodes[1], "ptr-null");
  ASSERT_NOT_NULL(pn);
  ASSERT_TYPE(pn, TYPE_PTR);
  if (pn) {
    if (JACL_IS_SCALAR_TYPE_IDX(pn->inferred_struct_idx)) {
      fprintf(stderr, "  FAIL %s: pointee should be struct idx, got scalar sentinel %u\n",
              current_test, pn->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_ptr_cast_returns_typed_ptr(void) {
  current_test = "ptr_cast_returns_typed_ptr";
  arena_t a = {0};
  /* [ptr-cast [Ptr i32] $addr] types as TYPE_PTR with i32-pointee idx
   * (scalar sentinel). */
  ParseResult r = run_typer(
      "def u64 addr 0\n"
      "def p [ptr-cast [Ptr i32] $addr]", &a);
  AstNode* pc = find_cmd(r.nodes[1], "ptr-cast");
  ASSERT_NOT_NULL(pc);
  ASSERT_TYPE(pc, TYPE_PTR);
  if (pc) {
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_I32);
    if (pc->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: pointee idx expected %u got %u\n",
              current_test, want, pc->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_ptr_cast_struct_pointee(void) {
  current_test = "ptr_cast_struct_pointee";
  arena_t a = {0};
  /* [ptr-cast [Ptr Point] $addr] types as TYPE_PTR with Point's struct
   * registry index as pointee. */
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def u64 addr 0\n"
      "def p [ptr-cast [Ptr Point] $addr]", &a);
  AstNode* pc = find_cmd(r.nodes[2], "ptr-cast");
  ASSERT_NOT_NULL(pc);
  ASSERT_TYPE(pc, TYPE_PTR);
  if (pc) {
    /* Point is the first user struct; its idx should be a real
     * registry idx, not a scalar sentinel. */
    if (JACL_IS_SCALAR_TYPE_IDX(pc->inferred_struct_idx)) {
      fprintf(stderr, "  FAIL %s: pointee should be struct idx, got scalar sentinel %u\n",
              current_test, pc->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_ptr_addr_returns_u64(void) {
  current_test = "ptr_addr_returns_u64";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def u64 addr 0\n"
      "def [Ptr i32] p [ptr-cast [Ptr i32] $addr]\n"
      "def back [ptr-addr $p]", &a);
  AstNode* pa = find_cmd(r.nodes[2], "ptr-addr");
  ASSERT_NOT_NULL(pa);
  ASSERT_TYPE(pa, TYPE_U64);
  arena_destroy(&a);
}

static void test_ptr_t_def_annotation(void) {
  current_test = "ptr_t_def_annotation";
  arena_t a = {0};
  /* def [Ptr Point] p ... — binding's static type is TYPE_PTR with
   * Point's pointee idx; annotation parsing routes through typer. */
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def u64 addr 0\n"
      "def [Ptr Point] p [ptr-cast [Ptr Point] $addr]\n"
      "$p", &a);
  AstNode* var = find_var_ref(r.nodes[3], "p");
  ASSERT_NOT_NULL(var);
  ASSERT_TYPE(var, TYPE_PTR);
  arena_destroy(&a);
}

static void test_proc_ptr_return(void) {
  current_test = "proc_ptr_return";
  arena_t a = {0};
  /* proc with [Ptr Point] return type — call site narrows to TYPE_PTR
   * with Point's pointee idx. */
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "proc make {} [Ptr Point] {\n"
      "  def u64 a 0\n"
      "  ptr-cast [Ptr Point] $a\n"
      "}\n"
      "def p [make]", &a);
  /* The 'make' call returns the proc's declared type (TYPE_PTR). */
  AstNode* call = find_cmd(r.nodes[2], "make");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_PTR);
  arena_destroy(&a);
}

static void test_proc_slice_return_compound(void) {
  current_test = "proc_slice_return_compound";
  arena_t a = {0};
  ParseResult r = run_typer(
      "extern mk_slice {} [Slice i64]\n"
      "def s [mk_slice]\n"
      "def x [slice-get $s 0]", &a);
  AstNode* sg = find_cmd(r.nodes[2], "slice-get");
  ASSERT_NOT_NULL(sg);
  ASSERT_TYPE(sg, TYPE_I64);
  arena_destroy(&a);
}

static void test_extern_ptr_return_call(void) {
  current_test = "extern_ptr_return_call";
  arena_t a = {0};
  /* extern declaration registers a typed signature with the typer.
   * Subsequent calls narrow to the declared return type. */
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "extern get_pt {} [Ptr Point]\n"
      "def p [get_pt]", &a);
  AstNode* call = find_cmd(r.nodes[2], "get_pt");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_PTR);
  arena_destroy(&a);
}

static void test_extern_with_params(void) {
  current_test = "extern_with_params";
  arena_t a = {0};
  ParseResult r = run_typer(
      "extern add_one {u64 x} u64\n"
      "def r [add_one 41]", &a);
  AstNode* call = find_cmd(r.nodes[1], "add_one");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_U64);
  arena_destroy(&a);
}

static void test_extern_buf_to_ptr_decay(void) {
  /* [Buf N T] passed to a [Ptr T] parameter at an extern call site
   * type-checks (typer accepts the implicit decay). The compiler
   * emits OP_BUF_ADDR_LOCAL for the arg. See BUFFER_DESIGN.md M3. */
  current_test = "extern_buf_to_ptr_decay";
  arena_t a = {0};
  ParseResult r = run_typer(
      "extern sys_read {i32 fd [Ptr u8] dst u64 len} i32\n"
      "def [Buf 256 u8] buf\n"
      "def r [sys_read 0 $buf 256]", &a);
  AstNode* call = find_cmd(r.nodes[2], "sys_read");
  ASSERT_NOT_NULL(call);
  ASSERT_TYPE(call, TYPE_I32);
  arena_destroy(&a);
}

/* --- Stage 5b: deref + field auto-deref --- */

static void test_ptr_arrow_field_narrows(void) {
  current_test = "ptr_arrow_field_narrows";
  arena_t a = {0};
  /* $p->x where $p is [Ptr Point] narrows to the field's type (i32). */
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def u64 addr 0\n"
      "def [Ptr Point] p [ptr-cast [Ptr Point] $addr]\n"
      "$p->x", &a);
  AstNode* dot = find_cmd(r.nodes[3], ".");
  ASSERT_NOT_NULL(dot);
  ASSERT_TYPE(dot, TYPE_I32);
  arena_destroy(&a);
}

static void test_ptr_deref_scalar_narrows(void) {
  current_test = "ptr_deref_scalar_narrows";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def u64 addr 0\n"
      "def [Ptr u64] p [ptr-cast [Ptr u64] $addr]\n"
      "ptr-deref $p", &a);
  AstNode* d = find_cmd(r.nodes[2], "ptr-deref");
  ASSERT_NOT_NULL(d);
  ASSERT_TYPE(d, TYPE_U64);
  arena_destroy(&a);
}

/* --- Stage 5c: pointer arithmetic --- */

static void test_ptr_offset_preserves_pointee(void) {
  current_test = "ptr_offset_preserves_pointee";
  arena_t a = {0};
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def u64 addr 0\n"
      "def [Ptr Point] p [ptr-cast [Ptr Point] $addr]\n"
      "ptr-offset $p 3", &a);
  AstNode* off = find_cmd(r.nodes[3], "ptr-offset");
  ASSERT_NOT_NULL(off);
  ASSERT_TYPE(off, TYPE_PTR);
  if (off) {
    AstNode* p_ref = r.nodes[2];   /* def node for p */
    /* The result's pointee idx should match p's pointee idx. */
    if (off->inferred_struct_idx != p_ref->inferred_struct_idx) {
      /* p's binding-side struct_idx lives on the def itself; just
       * verify the offset node has a struct (non-scalar) idx. */
      if (JACL_IS_SCALAR_TYPE_IDX(off->inferred_struct_idx) ||
          off->inferred_struct_idx == UINT32_MAX) {
        fprintf(stderr, "  FAIL %s: pointee idx not preserved (got %u)\n",
                current_test, off->inferred_struct_idx);
        failures++;
        arena_destroy(&a);
        return;
      }
    }
    passes++;
  }
  arena_destroy(&a);
}

static void test_ptr_diff_returns_i64(void) {
  current_test = "ptr_diff_returns_i64";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def u64 addr 0\n"
      "def [Ptr i32] p [ptr-cast [Ptr i32] $addr]\n"
      "def [Ptr i32] q [ptr-cast [Ptr i32] $addr]\n"
      "ptr-diff $p $q", &a);
  AstNode* d = find_cmd(r.nodes[3], "ptr-diff");
  ASSERT_NOT_NULL(d);
  ASSERT_TYPE(d, TYPE_I64);
  arena_destroy(&a);
}

/* --- Stage 5b extension: nested struct field access through pointers --- */

static void test_ptr_nested_struct_field_chain(void) {
  current_test = "ptr_nested_struct_field_chain";
  arena_t a = {0};
  /* $o->inner->b types as i32 (inner is struct field, b is i32).
   * Nodes: [0] struct Inner, [1] struct Outer, [2] def addr,
   * [3] def o, [4] $o->inner->b expression. */
  ParseResult r = run_typer(
      "struct Inner {i32 a i32 b}\n"
      "struct Outer {Inner inner i32 tag}\n"
      "def u64 addr 0\n"
      "def [Ptr Outer] o [ptr-cast [Ptr Outer] $addr]\n"
      "$o->inner->b", &a);
  AstNode* outer_dot = find_cmd(r.nodes[4], ".");
  ASSERT_NOT_NULL(outer_dot);
  ASSERT_TYPE(outer_dot, TYPE_I32);
  arena_destroy(&a);
}

static void test_ptr_struct_field_returns_struct(void) {
  current_test = "ptr_struct_field_returns_struct";
  arena_t a = {0};
  ParseResult r = run_typer(
      "struct Inner {i32 a i32 b}\n"
      "struct Outer {Inner inner i32 tag}\n"
      "def u64 addr 0\n"
      "def [Ptr Outer] o [ptr-cast [Ptr Outer] $addr]\n"
      "$o->inner", &a);
  AstNode* dot = find_cmd(r.nodes[4], ".");
  ASSERT_NOT_NULL(dot);
  ASSERT_TYPE(dot, TYPE_STRUCT);
  arena_destroy(&a);
}

static void test_addr_of_scalar_field_returns_ptr(void) {
  current_test = "addr_of_scalar_field_returns_ptr";
  arena_t a = {0};
  /* Nodes: [0] struct, [1] def addr, [2] def p, [3] addr expr. */
  ParseResult r = run_typer(
      "struct P {i32 x}\n"
      "def u64 addr 0\n"
      "def [Ptr P] p [ptr-cast [Ptr P] $addr]\n"
      "addr $p->x", &a);
  AstNode* a_cmd = find_cmd(r.nodes[3], "addr");
  ASSERT_NOT_NULL(a_cmd);
  ASSERT_TYPE(a_cmd, TYPE_PTR);
  arena_destroy(&a);
}

/* --- Type System v2: explicit box / unbox border --- */

static void test_box_returns_dyn(void) {
  current_test = "box_returns_dyn";
  arena_t a = {0};
  ParseResult r = run_typer("def i32 n 42\ndef b [box $n]", &a);
  AstNode* box = find_cmd(r.nodes[1], "box");
  ASSERT_NOT_NULL(box);
  ASSERT_TYPE(box, TYPE_DYN);
  arena_destroy(&a);
}

static void test_unbox_narrows_to_static_type(void) {
  current_test = "unbox_narrows_to_static_type";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def i32 n 42\n"
      "def b [box $n]\n"
      "def x [unbox i32 $b]", &a);
  AstNode* u = find_cmd(r.nodes[2], "unbox");
  ASSERT_NOT_NULL(u);
  ASSERT_TYPE(u, TYPE_I32);
  arena_destroy(&a);
}

static void test_unbox_struct_narrows(void) {
  current_test = "unbox_struct_narrows";
  arena_t a = {0};
  ParseResult r = run_typer(
      "struct Point {i32 x i32 y}\n"
      "def b [box [Point x 1 y 2]]\n"
      "def p [unbox Point $b]", &a);
  AstNode* u = find_cmd(r.nodes[2], "unbox");
  ASSERT_NOT_NULL(u);
  ASSERT_TYPE(u, TYPE_STRUCT);
  if (u) {
    if (JACL_IS_SCALAR_TYPE_IDX(u->inferred_struct_idx)) {
      fprintf(stderr, "  FAIL %s: unboxed struct idx should not be scalar sentinel %u\n",
              current_test, u->inferred_struct_idx);
      failures++;
    } else { passes++; }
  }
  arena_destroy(&a);
}

static void test_deref_and_swap_on_atom_return_dyn(void) {
  current_test = "deref_and_swap_on_atom_return_dyn";
  arena_t a = {0};
  ParseResult r = run_typer(
      "def a [atom 0]\n"
      "proc inc {x} { + $x 1 }\n"
      "def v [deref $a]\n"
      "def n [swap $a $inc]", &a);
  AstNode* d = find_cmd(r.nodes[2], "deref");
  AstNode* s = find_cmd(r.nodes[3], "swap");
  ASSERT_NOT_NULL(d);
  ASSERT_NOT_NULL(s);
  ASSERT_TYPE(d, TYPE_DYN);
  ASSERT_TYPE(s, TYPE_DYN);
  arena_destroy(&a);
}

/* --- Stage 1 long-tail: nested proc registration --- */

static void test_nested_proc_call_narrows(void) {
  current_test = "nested_proc_call_narrows";
  arena_t a = {0};
  /* outer defines inner; calls to `inner` from outer's body should
   * narrow to inner's declared return type (i32), not dyn. */
  ParseResult r = run_typer(
      "proc outer {} {\n"
      "  proc inner {} i32 { 42 }\n"
      "  inner\n"
      "}", &a);
  AstNode* outer = r.nodes[0];
  /* The inner-call is the second AST_COMMAND with head "inner" — the
   * first is the proc definition. find_cmd does pre-order, so it
   * returns the proc-def node. We need the bare call. Walk the
   * outer's body block manually. */
  ASSERT_NOT_NULL(outer);
  if (outer && outer->type == AST_COMMAND &&
      outer->data.command.arg_count >= 3) {
    AstNode* body = outer->data.command.args[2];
    ASSERT_NOT_NULL(body);
    if (body && body->type == AST_BLOCK && body->data.block.count >= 2) {
      AstNode* call = body->data.block.commands[1];
      ASSERT_TYPE(call, TYPE_I32);
    } else {
      fprintf(stderr, "  FAIL %s: body shape unexpected\n", current_test);
      failures++;
    }
  }
  arena_destroy(&a);
}

/* --- Buffer types (M1: type plumbing only) ---------------------- */

/* `def [Buf N T] x ...` binds x as TYPE_BUF with scalar-encoded
 * element type and N stored in inferred_buf_len. The RHS will fail
 * the type-mismatch check (no buf-producing form ships in M1), but
 * the annotation must still annotate the binding correctly so the
 * var-ref to $x picks up the buf shape. See BUFFER_DESIGN.md M1. */
static void test_buf_def_annotation(void) {
  current_test = "buf_def_annotation";
  arena_t a = {0};
  ParseResult r = run_typer("def [Buf 256 u8] x 0\n$x", &a);
  AstNode* var = find_var_ref(r.nodes[1], "x");
  ASSERT_NOT_NULL(var);
  ASSERT_TYPE(var, TYPE_BUF);
  if (var) {
    if (var->inferred_buf_len != 256) {
      fprintf(stderr, "  FAIL %s: expected buf_len=256 got %u\n",
              current_test, var->inferred_buf_len);
      failures++;
    } else {
      passes++;
    }
    uint32_t want = JACL_SCALAR_TYPE_IDX(TYPE_U8);
    if (var->inferred_struct_idx != want) {
      fprintf(stderr, "  FAIL %s: expected struct_idx=%u got %u\n",
              current_test, want, var->inferred_struct_idx);
      failures++;
    } else {
      passes++;
    }
  }
  arena_destroy(&a);
}

/* --- Driver ------------------------------------------------------- */

/* --- `for` over maps + the enumerator (two-name) form -------------- */

static void test_for_map_key_value(void) {
  current_test = "for_map_key_value";
  arena_t a = {0};
  /* `for $map k v` over dyn map: k and v are dyn. */
  ParseResult r = run_typer(
    "def m [map \"a\" 1]\n"
    "for $m k v { print $k; print $v }", &a);
  AstNode* vk = find_var_ref(r.nodes[1], "k");
  AstNode* vv = find_var_ref(r.nodes[1], "v");
  ASSERT_NOT_NULL(vk);
  ASSERT_NOT_NULL(vv);
  ASSERT_TYPE(vk, TYPE_DYN);
  ASSERT_TYPE(vv, TYPE_DYN);
  arena_destroy(&a);
}

static void test_for_map_value_single(void) {
  current_test = "for_map_value_single";
  arena_t a = {0};
  ParseResult r = run_typer(
    "def m [map \"a\" 1]\n"
    "for $m v { print $v }", &a);
  AstNode* vv = find_var_ref(r.nodes[1], "v");
  ASSERT_NOT_NULL(vv);
  ASSERT_TYPE(vv, TYPE_DYN);
  arena_destroy(&a);
}

static void test_for_typed_arr_enumerate(void) {
  current_test = "for_typed_arr_enumerate";
  arena_t a = {0};
  /* `for $arr i x` over [Arr i64]: enumerator i is i32 index, x is i64 element. */
  ParseResult r = run_typer(
    "def [Arr i64] xs [[Arr i64] 1 2 3]\n"
    "for $xs i x { print $i; print $x }", &a);
  AstNode* vi = find_var_ref(r.nodes[1], "i");
  AstNode* vx = find_var_ref(r.nodes[1], "x");
  ASSERT_NOT_NULL(vi);
  ASSERT_NOT_NULL(vx);
  ASSERT_TYPE(vi, TYPE_I32);
  ASSERT_TYPE(vx, TYPE_I64);
  arena_destroy(&a);
}

static TyperResult run_typer_checked(const char* src, arena_t* arena) {
  TyperResult tr = {0};
  LexResult lex = lexer_lex(src, arena);
  if (lex.error_count) { tr.error_count = 1; return tr; }
  ParseResult parse = parser_parse(lex, arena);
  if (parse.error_count) { tr.error_count = 1; return tr; }
  typer_infer(parse.nodes, parse.count, &tr, NULL, 0, NULL, 0);
  return tr;
}

static void assert_typer_err(const char* label, const char* src, const char* want_sub) {
  current_test = label;
  arena_t a = {0};
  TyperResult tr = run_typer_checked(src, &a);
  if (tr.error_count == 0) {
    fprintf(stderr, "  FAIL %s: expected compile error containing '%s', got 0 errors\n",
            label, want_sub);
    failures++;
  } else if (!strstr(tr.first_error, want_sub)) {
    fprintf(stderr, "  FAIL %s: expected '%s', got '%s'\n",
            label, want_sub, tr.first_error);
    failures++;
  } else {
    passes++;
  }
  arena_destroy(&a);
}

static void assert_typer_ok(const char* label, const char* src) {
  current_test = label;
  arena_t a = {0};
  TyperResult tr = run_typer_checked(src, &a);
  if (tr.error_count != 0) {
    fprintf(stderr, "  FAIL %s: expected 0 errors, got '%s'\n",
            label, tr.first_error);
    failures++;
  } else {
    passes++;
  }
  arena_destroy(&a);
}

static void test_int_const_overflow_commitment_sites(void) {
  /* #147: overflowing constant integer expressions fail at compile time across all
   * commitment sites (def, mut, set, struct field-set, typed return, typed param). */
  assert_typer_err("const_ovf_def_i64",
                   "def i64 z [* 4000000000 4000000000]",
                   "out of range for i64");
  assert_typer_err("const_ovf_mut_i64",
                   "mut i64 z [* 4000000000 4000000000]",
                   "out of range for i64");
  assert_typer_err("const_ovf_set_i64",
                   "mut i64 z 0\nset z [* 4000000000 4000000000]",
                   "out of range for i64");
  assert_typer_err("const_ovf_mut_i32",
                   "mut i32 w [* 100000 100000]",
                   "out of range for i32");
  assert_typer_err("const_ovf_set_i32",
                   "mut i32 w 0\nset w [* 100000 100000]",
                   "out of range for i32");
  assert_typer_err("const_ovf_u32_underflow",
                   "def u32 u [- 1 2]",
                   "out of range for u32");
  assert_typer_err("const_ovf_return_i32",
                   "proc f {} i32 { * 100000 100000 }",
                   "out of range for i32");
  assert_typer_err("const_ovf_explicit_return_i32",
                   "proc f {} i32 { return [* 100000 100000] }",
                   "out of range for i32");
  assert_typer_err("const_ovf_param_i32",
                   "proc take {i32 x} { $x }\ntake [* 100000 100000]",
                   "out of range for i32");
  assert_typer_err("const_ovf_struct_field",
                   "struct S {mut i32 x}\nmut s [S x 0]\nset $s->x [* 100000 100000]",
                   "out of range for i32");
  /* In-range constant expressions adopt the declared width cleanly everywhere, incl. set. */
  assert_typer_ok("const_ok_def_i64", "def i64 ok [* 3000000000 2]");
  assert_typer_ok("const_ok_mut_i64", "mut i64 ok [* 3000000000 2]");
  assert_typer_ok("const_ok_set_i64", "mut i64 ok 0\nset ok [* 3000000000 2]");
  assert_typer_ok("const_ok_set_i32", "mut i32 ok 0\nset ok [* 1000 2000]");
  assert_typer_ok("const_ok_return_i64", "proc f {} i64 { * 3000000000 2 }");
  assert_typer_ok("const_ok_param_i64", "proc take {i64 x} i64 { $x }\ntake [* 3000000000 2]");
}

static void test_type_system_v2_border_and_layout(void) {
  /* Retired erased types produce explicit migration diagnostics. */
  assert_typer_err("v2_retire_vec", "def [Vec i32] xs [vec]", "[Vec T]");
  assert_typer_err("v2_retire_map", "def [Map str i32] m [map]", "[Map ...]");
  assert_typer_err("v2_retire_box", "def [Box i32] b [box 1]", "[Box T]");
  assert_typer_err("v2_retire_future", "def [Future i32] f [spawn { 1 }]", "[Future T]");
  assert_typer_err("v2_retire_proc", "proc g {[Proc {i32} i32] f} { $f }", "[Proc");

  /* Dynamic / GC fields are forbidden inside flat C-ABI structs. */
  assert_typer_err("v2_struct_forbids_str", "struct Bad {str name}", "cannot have dynamic/GC type");
  assert_typer_err("v2_struct_forbids_dyn", "struct Bad {dyn v}", "cannot have dynamic/GC type");
  assert_typer_err("v2_struct_forbids_vec", "struct Bad {vec xs}", "cannot have dynamic/GC type");
  assert_typer_err("v2_struct_forbids_buf_dyn", "struct Bad {[Buf 4 dyn] xs}", "invalid static type");

  /* Recursive by-value structs are rejected; pointer indirection is allowed. */
  assert_typer_err("v2_struct_direct_cycle", "struct Node {Node next}", "recursive");
  assert_typer_err("v2_struct_mutual_cycle", "struct A {B b}\nstruct B {A a}", "recursive");
  assert_typer_ok("v2_struct_ptr_cycle_ok", "struct Node {i64 val [Ptr Node] next}");

  /* Exact LP64 LE struct layout & compound fields. */
  assert_typer_ok("v2_struct_compound_fields",
                  "struct Inner {u8 tag u64 val}\n"
                  "struct Outer {Inner hdr [Buf 4 u16] data [Slice u8] view [FnPtr {i32} i32] cb}\n"
                  "def u64 sz [sizeof Outer]\n"
                  "def u64 al [alignof Outer]\n");

  /* Strict dyn <-> static border: no implicit boxing or unboxing. */
  assert_typer_err("v2_no_implicit_unbox_def",
                   "proc f {d} { def i32 x $d\n$x }", "cannot assign dyn to i32");
  assert_typer_ok("v2_explicit_unbox_def",
                  "proc f {d} i32 { def i32 x [unbox i32 $d]\n$x }");
  assert_typer_err("v2_no_implicit_box_struct_vec",
                   "struct Pt {i32 x i32 y}\ndef p [Pt x 1 y 2]\ndef xs [vec $p]",
                   "use [box ...]");
  assert_typer_err("v2_no_implicit_box_i64_vec",
                   "def i64 n 7\ndef xs [vec $n]",
                   "use [box ...]");
  assert_typer_ok("v2_explicit_box_struct_vec",
                  "struct Pt {i32 x i32 y}\ndef p [Pt x 1 y 2]\ndef xs [vec [box $p]]");
  assert_typer_ok("v2_explicit_box_i64_vec",
                  "def i64 n 7\ndef xs [vec [box $n]]");

  /* Slice & FnPtr & Unir output/frame-view typing. */
  assert_typer_ok("v2_slice_ops",
                  "def [Buf 4 i32] b\n"
                  "def [Slice i32] s [as-slice $b]\n"
                  "def u64 n [slice-len $s]\n"
                  "def i32 e [slice-get $s 0]\n"
                  "slice-set $s 0 99\n");
  assert_typer_ok("v2_unir_output_and_frame_view",
                  "struct Row {u32 id i64 ts}\n"
                  "output Row\n"
                  "proc parse {bytes} u32 {\n"
                  "  def Row r [frame-view Row $bytes]\n"
                  "  $r->id\n"
                  "}\n");
  assert_typer_err("v2_output_rejects_dyn", "output str", "flat struct");
}

static void test_caps_footprints_and_manifests(void) {
  current_test = "caps_footprints_and_manifests";

  /* 1. Pure script -> pure=true, caps=[], passes `# caps: []`. */
  {
    const char *src = "# caps: []\nproc sq {i64 x} i64 { * $x $x }\ndef r [sq 7]";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    if (!fp.pure || !ok || fp.ctx_read_count != 0 || fp.bin_count != 0 || fp.dynamic_caps) {
      fprintf(stderr, "  FAIL %s (pure): pure=%d ok=%d err='%s'\n", current_test, fp.pure, ok, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 2. Touching $$fs and !grep transitively reports fs + bin:grep. */
  {
    const char *src =
        "# caps: [fs, bin:grep]\n"
        "proc helper {} { def _ $$fs; !grep foo bar }\n"
        "helper";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    char jbuf[1024] = {0};
    jacl_caps_format_json(&fp, jbuf, sizeof jbuf);
    if (fp.pure || !ok || !strstr(jbuf, "\"fs\"") || !strstr(jbuf, "\"bin:grep\"")) {
      fprintf(stderr, "  FAIL %s (fs+grep): ok=%d json=%s err='%s'\n", current_test, ok, jbuf, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 3. Under `# caps: [clock]`, calling `[read-file ...]` fails closed. */
  {
    const char *src = "# caps: [clock]\nread-file \"/etc/passwd\"";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    if (ok || !strstr(err, "'fs'")) {
      fprintf(stderr, "  FAIL %s (undeclared fs): ok=%d err='%s'\n", current_test, ok, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 4. Under `# caps: [clock]`, smuggling capability via opaque dyn closure fails closed. */
  {
    const char *src =
        "# caps: [clock]\n"
        "proc invoke {f} { f 1 }\n"
        "def h [proc {x} { clock }]\n"
        "invoke $h";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    if (ok || !fp.dynamic_caps || !strstr(err, "dynamic")) {
      fprintf(stderr, "  FAIL %s (opaque closure): ok=%d dyn=%d err='%s'\n",
              current_test, ok, fp.dynamic_caps, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 5. Passing bare `$ctx` as a value or dynamically indexing `$ctx` fails closed. */
  {
    const char *src = "# caps: [clock]\ndef m $ctx\nclock";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    if (ok || !fp.dynamic_caps) {
      fprintf(stderr, "  FAIL %s (bare $ctx): ok=%d dyn=%d err='%s'\n",
              current_test, ok, fp.dynamic_caps, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 6. `set $$foo v` records ctx_writes and fails closed if undeclared. */
  {
    const char *src = "# caps: []\nctx mut i32 n 0\nset $$n 5";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    JaclCapFootprint fp;
    JaclCapManifest m;
    jacl_caps_parse_manifest(src, &m);
    jacl_caps_analyze(pr.nodes, pr.count, &fp);
    char err[256] = {0};
    bool ok = jacl_caps_check(&fp, &m, err, sizeof err);
    if (ok || fp.ctx_write_count != 1 || !strstr(err, "'n'")) {
      fprintf(stderr, "  FAIL %s (ctx write): ok=%d wc=%u err='%s'\n",
              current_test, ok, fp.ctx_write_count, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }
}

static void test_schema_and_match(void) {
  current_test = "test_schema_and_match";

  /* 1. Flat schema has identical LP64 sizeof/alignof to struct. */
  {
    const char *src =
      "struct S {u8 a, i64 b}\n"
      "schema P {u8 a, i64 b}\n"
      "def s1 [sizeof S]\n"
      "def s2 [sizeof P]\n"
      "def a1 [alignof S]\n"
      "def a2 [alignof P]\n";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    TyperResult tr = {0};
    typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
    if (tr.error_count != 0 ||
        pr.nodes[2]->data.command.args[1]->inferred_buf_len != 16 ||
        pr.nodes[3]->data.command.args[1]->inferred_buf_len != 16 ||
        pr.nodes[4]->data.command.args[1]->inferred_buf_len != 8 ||
        pr.nodes[5]->data.command.args[1]->inferred_buf_len != 8) {
      fprintf(stderr, "  FAIL %s (flat layout): errs=%u (%s)\n",
              current_test, tr.error_count, tr.first_error);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 2. Rich recursive & sum schemas produce exact pre-order SchemaTable matching unir-schemac. */
  {
    const char *src =
      "schema Node {text name, [list Node] children}\n"
      "schema Shape [sum {Square u32, Empty}]\n"
      "schema Thing {Shape shape, bytes hash}\n"
      "schema Sec {secret<text> tok, Decimal64(2) amt, Decimal128(4) bal}\n";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    TyperResult tr = {0};
    typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
    SchemaRegistry reg;
    schema_reg_init(&reg);
    schema_reg_collect(&reg, pr.nodes, pr.count);
    SchemaTable nt, tt, st;
    char err[128] = {0};
    bool ok = tr.error_count == 0 &&
              schema_build_table(&reg, "Node", 4, &nt, err, sizeof err) &&
              nt.count == 3 && nt.entries[0].tag == STYPE_STRUCT &&
              nt.entries[1].tag == STYPE_PRIM && nt.entries[2].tag == STYPE_LIST &&
              nt.entries[2].elem_idx == 0 &&
              schema_build_table(&reg, "Thing", 5, &tt, err, sizeof err) &&
              tt.count == 4 && tt.entries[1].tag == STYPE_SUM &&
              tt.entries[1].member_count == 2 && tt.entries[1].member_has_type[0] == 1 &&
              tt.entries[1].member_has_type[1] == 0 &&
              schema_build_table(&reg, "Sec", 3, &st, err, sizeof err) &&
              st.count == 5 && st.entries[1].tag == STYPE_SECRET &&
              st.entries[3].tag == STYPE_DECIMAL64 && st.entries[3].array_len == 2 &&
              st.entries[4].tag == STYPE_DECIMAL128 && st.entries[4].array_len == 4;
    if (!ok) {
      fprintf(stderr, "  FAIL %s (preorder tables): errs=%u (%s) err='%s'\n",
              current_test, tr.error_count, tr.first_error, err);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }

  /* 3. Schema-checked match catches unknown variant, arity mismatch, and missing variant. */
  {
    const char *bad_cases[3] = {
      "schema Reply [sum {Ok, Error text}]\nmatch Reply \"Ok\" { Ooops { 1 }; else { 0 } }",
      "schema Reply [sum {Ok, Error text}]\nmatch Reply \"Ok\" { Ok x { 1 }; Error e { 2 } }",
      "schema Reply [sum {Ok, Error text}]\nmatch Reply \"Ok\" { Ok { 1 } }",
    };
    const char *want[3] = { "unknown variant", "carries no payload", "non-exhaustive" };
    for (int i = 0; i < 3; i++) {
      arena_t a = {0};
      LexResult lx = lexer_lex(bad_cases[i], &a);
      ParseResult pr = parser_parse(lx, &a);
      TyperResult tr = {0};
      typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
      if (tr.error_count == 0 || !strstr(tr.first_error, want[i])) {
        fprintf(stderr, "  FAIL %s (bad match %d): errs=%u err='%s' want='%s'\n",
                current_test, i, tr.error_count, tr.first_error, want[i]);
        failures++;
      } else { passes++; }
      arena_destroy(&a);
    }
  }

  /* 4. Open match and exhaustive schema-checked match pass with 0 errors. */
  {
    const char *src =
      "schema Reply [sum {Ok, Error text}]\n"
      "def a [match \"Ok\" { Ok { 1 }; else x { 2 } }]\n"
      "def b [match Reply \"Ok\" { Ok { 1 }; Error _ { 2 } }]\n"
      "def c [match \"Ok\" as Reply { Ok { 1 }; else { 2 } }]\n";
    arena_t a = {0};
    LexResult lx = lexer_lex(src, &a);
    ParseResult pr = parser_parse(lx, &a);
    TyperResult tr = {0};
    typer_infer(pr.nodes, pr.count, &tr, NULL, 0, NULL, 0);
    if (tr.error_count != 0) {
      fprintf(stderr, "  FAIL %s (good match): errs=%u (%s)\n",
              current_test, tr.error_count, tr.first_error);
      failures++;
    } else { passes++; }
    arena_destroy(&a);
  }
}

int main(void) {
  printf("=== test_typer ===\n");

  test_int_literal_default_is_dyn();
  test_int_literal_past_i32_is_dyn();
  test_int_literal_declared_i32();
  test_mixed_int_widths_reject();
  test_int_literal_promoted_to_i64();
  test_float_literal_default();
  test_float_literal_promoted_to_f64();
  test_string_literal();
  test_var_ref_inherits_binding_type();
  test_length_returns_i32();
  test_atom_q_returns_bool();
  test_to_string_returns_str();
  test_range_returns_stream();
  test_vec_literal_returns_vec();
  test_vec_len_returns_i32();
  test_retired_typed_vec_rejected();
  test_vec_push_returns_vec();
  test_map_has_returns_bool();
  test_def_sugar_returns_nil();
  test_mut_sugar_returns_nil();
  test_proc_def_returns_closure();
  test_print_returns_nil();
  test_parallel_returns_vec();
  test_spawn_returns_dyn();
  test_await_returns_dyn();
  test_await_of_dyn_stays_dyn();
  test_hash_returns_i32();
  test_typed_arr_get_narrows();
  test_vec_get_returns_dyn();
  test_map_get_returns_dyn();
  test_try_unifies_body_and_handler();
  test_try_handler_can_use_err_binding();
  test_try_heterogeneous_stays_dyn();
  test_with_ctx_inherits_body_type();
  test_race_homogeneous_narrows();
  test_race_heterogeneous_stays_dyn();
  test_retired_future_rejected();
  test_proc_stream_return_compound();
  test_range_stream_elem_i64();
  test_lines_stream_elem_str();
  test_unannotated_generator_stream_dyn();

  test_ptr_null_typed();
  test_ptr_null_struct_pointee();
  test_ptr_cast_returns_typed_ptr();
  test_ptr_cast_struct_pointee();
  test_ptr_addr_returns_u64();
  test_ptr_t_def_annotation();
  test_proc_ptr_return();
  test_proc_slice_return_compound();
  test_extern_ptr_return_call();
  test_extern_with_params();
  test_extern_buf_to_ptr_decay();
  test_ptr_arrow_field_narrows();
  test_ptr_deref_scalar_narrows();
  test_ptr_offset_preserves_pointee();
  test_ptr_diff_returns_i64();
  test_ptr_nested_struct_field_chain();
  test_ptr_struct_field_returns_struct();
  test_addr_of_scalar_field_returns_ptr();
  test_box_returns_dyn();
  test_unbox_narrows_to_static_type();
  test_unbox_struct_narrows();
  test_deref_and_swap_on_atom_return_dyn();
  test_nested_proc_call_narrows();

  test_buf_def_annotation();

  test_for_map_key_value();
  test_for_map_value_single();
  test_for_typed_arr_enumerate();
  test_transform_elem_is_mapper_return();
  test_transform_elem_follows_type_change();
  test_transform_elem_explicit_params_lambda();
  test_transform_elem_proc_literal();
  test_filter_preserves_transformed_elem();
  test_transform_mixed_width_mapper_stays_dyn();
  test_int_const_overflow_commitment_sites();
  test_type_system_v2_border_and_layout();
  test_caps_footprints_and_manifests();
  test_schema_and_match();

  printf("\n%d/%d passed", passes, passes + failures);
  if (failures > 0) {
    printf(" (%d FAILED)\n", failures);
    return 1;
  }
  printf("\n");
  return 0;
}
