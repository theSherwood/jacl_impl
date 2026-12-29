/* emit_jacl.c — drives the P2.2 codegen from real JACL source. Parses a named
 * source snippet through the JACL frontend (lexer + parser), runs temen_codegen_program,
 * and prints the resulting temen-text to stdout so a Rust harness test can link it
 * against the runtime and run it on interp + JIT.
 *
 *   emit_jacl <case>
 *
 * Cases map to small arithmetic programs (see source_for). Built with gcc (the
 * frontend's toolchain); the unity src/jacl.c provides lexer_lex / parser_parse. */
#include "../../src/jacl.c"   /* the JACL frontend unity (VM-free; self-defines JACL_EMIT_ONLY) */

/* Bridge: codegen synthesizes sugar AST nodes (implicit-`it` lambda bodies) and
 * needs head-id interning, which is static inside the frontend unity. */
HeadId jacl_compute_head_id_bridge(AstNode *head) { return ast__compute_head_id(head); }

#include "../codegen.h"
#include "../irbuilder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *source_for(const char *name) {
  if (!strcmp(name, "add"))      return "[+ 1 2]";
  if (!strcmp(name, "nested"))   return "[+ 1 [* 2 3]]";
  /* Typed twin of `nested`: a bare literal tree is `dyn` (jacl #112), so the typed-lowering
   * test needs an actual annotation. `[* 2 3]` is a constant subtree and adopts the i32 the
   * parameter gives it, which is what keeps the whole body on the unboxed path. */
  if (!strcmp(name, "typed_nested"))
    return "proc f {i32 n} i32 { + $n [* 2 3] }\n[f 1]";
  if (!strcmp(name, "submul"))   return "[- [* 4 5] 3]";
  if (!strcmp(name, "variadic")) return "[+ 1 2 3 4]";
  if (!strcmp(name, "div_mod"))  return "[+ [/ 20 6] [% 20 6]]";
  /* P2.3 bindings & scope */
  if (!strcmp(name, "bind_read"))    return "def x 5\n[+ $x 10]";
  if (!strcmp(name, "mutate"))       return "mut c 1\nset c 42\n[+ $c 0]";
  if (!strcmp(name, "reassign_expr"))return "mut c 1\nset c [+ $c 41]\n[+ $c 0]";
  if (!strcmp(name, "scoped_block")) return "def x 1\n{ def y 10\n[+ $x $y] }";
  /* A proc body with a non-tail, non-binding statement: the one shape that emits the
   * statement-position error auto-return (#98 — an inline flag test, not a call). */
  if (!strcmp(name, "stmt_seq"))     return "proc f {} {\n[+ 1 1]\n[+ 20 22] }\n[f]";
  /* #98 item 4 — the inline monomorphic i32 guard. `guard_dyn` is the shape that gets one
   * (two dyn operands in statement position); the rest check that every case the guard does
   * not prove still reaches the runtime, and that an operand survives a block move. */
  if (!strcmp(name, "guard_dyn"))       return "def a 5\ndef b 10\n[+ $a $b]";
  if (!strcmp(name, "guard_overflow"))  return "def a 2000000000\ndef s [+ $a $a]\n[print $s]";
  if (!strcmp(name, "guard_div_zero"))  return "def a 1\ndef b 0\ndef q [/ $a $b]\n[print [error? $q]]";
  if (!strcmp(name, "guard_float_mix")) return "def a 1.5\ndef b 2\ndef s [+ $a $b]\n[print $s]";
  if (!strcmp(name, "guard_mod_neg"))   return "def a -7\ndef b 3\n[% $a $b]";
  if (!strcmp(name, "guard_if_operand"))return "def x 1\n[+ $x [if [> 1 0] { 2 } { 3 }]]";
  /* #100 — sibling operands are pinned across an operand that moves the emission point.
   * `pin_call_arg` is the issue's repro (a proc call's second argument), `pin_def_in_operand`
   * covers a binding made inside an operand surviving the pin release, and `arg_arith` is the
   * payoff: argument-position arithmetic now reaches the monomorphic guard. */
  /* jacl #170: a closure called through a binding, with an argument that moves blocks — the callee's
   * i32 function index was pinned into the (i64) frame and failed verification. */
  if (!strcmp(name, "pin_closure_call_arg"))
    return "def f [\\ + $it 1]\n[f [if [> 1 0] { 10 } { 20 }]]";
  if (!strcmp(name, "pin_call_arg"))
    return "proc f {a, b} {+ $a $b}\ndef r [f 1 [if [> 1 0] { 2 } { 3 }]]\n[+ $r 0]";
  if (!strcmp(name, "pin_def_in_operand")) return "def a [+ 1 [def x 2]]\n[+ $a $x]";
  if (!strcmp(name, "arg_arith"))
    return "proc f {n} { $n }\ndef x 5\ndef r [f [- $x 1]]\n[+ $r 0]";
  /* #102 — overflow in a typed i32 computation is a catchable error, not a silent wrap;
   * `+%` is the explicit opt-in to wrapping. */
  if (!strcmp(name, "typed_ovf"))
    return "proc dbl {i32 n} i32 { + $n $n }\ndef r [dbl 2000000000]\n[if [error? $r] { 1 } { 0 }]";
  if (!strcmp(name, "typed_wrap"))
    return "proc dbl {i32 n} i32 { +% $n $n }\ndef r [dbl 2000000000]\n[if [error? $r] { 1 } { 0 }]";
  if (!strcmp(name, "typed_no_ovf")) return "proc dbl {i32 n} i32 { + $n $n }\n[dbl 21]";
  /* #106 slice 1a — a `def i64` local is a raw, untagged 64-bit word. */
  if (!strcmp(name, "i64_raw"))
    return "proc f {} {\n def i64 k 2000000\n def i64 d [* $k 1500]\n [+ $d 0] }\n[f]";
  /* #114 — a `def i32` local is a raw, untagged, sign-extended word. */
  if (!strcmp(name, "i32_raw"))
    return "proc f {} {\n def i32 a 100\n def i32 b [* $a $a]\n [+ $b 1] }\n[f]";
  /* jacl #119 — `u32`/`u64` are raw, untagged, **zero**-extended words with their own
   * arithmetic on the real unsigned opcodes. 4000000000 / 10 = 400000000, which the signed
   * divide the dynamic tower uses would get wrong if the value did not fit a signed i64. */
  if (!strcmp(name, "u32_raw"))
    return "proc f {} {\n def u32 a 4000000000\n def u32 b [/ $a 10]\n [+ $b 0] }\n[f]";
  /* The u64 form, above `INT32_MAX`: a native unsigned divide and an unsigned compare, and the
   * carry-out check on `+` is two unsigned compares rather than the signed sign trick. */
  if (!strcmp(name, "u64_raw"))
    return "proc f {u64 a u64 b} u64 { if [< $a $b] { / $b $a } { + $a $b } }\n[f 3000000000 9000000000]";
  /* #94 slice 1 — proved-typed comparisons, `/` and `%` lower to native ops with no runtime
   * call and no monomorphic-guard diamond. 20 % 6 == 2, so the taken branch is 20 / 6 = 3. */
  if (!strcmp(name, "typed_cmp_divrem"))
    return "proc f {i32 a i32 b} i32 { if [== [% $a $b] 2] { / $a $b } { 0 } }\n[f 20 6]";
  /* #94 slice 2a — a typed param arrives as a raw word at the raw entry; the boxed entry
   * becomes a tail-calling adapter that every other caller keeps using. 3 + 4 = 7. */
  if (!strcmp(name, "typed_raw_params"))
    return "proc add {i32 a i32 b} i32 { + $a $b }\n[add 3 4]";
  /* Raw params, boxed return (no return annotation): the adapter can still tail-call the raw
   * entry, because both entries return one value. With a raw return it cannot (#94 2b). */
  if (!strcmp(name, "typed_raw_params_dynret"))
    return "proc add {i32 a i32 b} { + $a $b }\n[add 3 4]";
  /* jacl #95 — a dyn value crossing into a raw word, where all three flags (error, taint,
   * secret) have to be tested because the raw word has no bits to carry any of them.
   *
   * `[to "T" $dyn]` is the crossing: the sanctioned, range-checked dyn -> static cast
   * (#116), whose result the typer types as T while the runtime hands it back *tagged*. So a
   * typed tree consuming it has to unwrap it, and that is where the flags would be dropped.
   * (These used to pass a dyn straight into a typed param, which reached the same code —
   * until #117 connected the typer's channel and made that the compile error TYPE_SYSTEM.md
   * § 2 always said it was.) */
  if (!strcmp(name, "flag_cross_i64"))
    return "proc f {} i64 {\n def d 5\n def i64 a [to \"i64\" $d]\n [+ $a 1] }\n[f]";
  if (!strcmp(name, "flag_cross_i32"))
    return "proc f {} i32 {\n def d 4\n [+ [to \"i32\" $d] 1] }\n[f]";
  /* #94 slice 2b — a typed proc returns a raw word plus an error word. `add` is called from
   * a typed tree (raw in, raw out, nothing boxed) and from dyn position (re-boxed). */
  if (!strcmp(name, "typed_raw_ret"))
    return "proc add {i32 a i32 b} i32 { + $a $b }\nproc f {i32 x} i32 { + [add $x 1] [add $x 2] }\n[f 10]";
  if (!strcmp(name, "typed_raw_ret_i64"))
    return "proc wide {i64 n} i64 { * $n 1000000 }\nproc g {i64 n} i64 { + [wide $n] 1 }\n[g 5]";
  /* The error channel: a zero divisor inside the raw callee must arrive as an error at the
   * caller, not as a plausible number. */
  if (!strcmp(name, "typed_raw_ret_err"))
    return "proc dv {i32 a i32 b} i32 { / $a $b }\ndef r [dv 7 0]\n[if [error? $r] { 1 } { 0 }]";
  /* Overflow in the raw callee travels the same channel. */
  if (!strcmp(name, "typed_raw_ret_ovf"))
    return "proc dbl {i32 n} i32 { + $n $n }\ndef r [dbl 2000000000]\n[if [error? $r] { 1 } { 0 }]";
  if (!strcmp(name, "typed_ovf_if_operand"))
    return "proc f {i32 x} i32 { + $x [if [> $x 0] { 2 } { 3 }] }\n[f 1]";
  /* error cases (driver exits nonzero) */
  if (!strcmp(name, "shadow_err"))   return "def x 1\ndef x 2";
  if (!strcmp(name, "set_undef_err"))return "set nope 1";
  if (!strcmp(name, "set_immut_err"))return "def x 1\nset x 2";
  /* P2.4 control flow */
  if (!strcmp(name, "if_true"))        return "[if [> 5 3] { 10 } { 20 }]";
  if (!strcmp(name, "if_false"))       return "[if [> 1 3] { 10 } { 20 }]";
  if (!strcmp(name, "if_noelse_true")) return "[if [> 5 3] { 7 }]";
  if (!strcmp(name, "if_noelse_false"))return "[if [> 1 3] { 7 }]";
  if (!strcmp(name, "if_sets_outer"))  return "mut x 1\n[if [> 5 3] { set x 100 }]\n[+ $x 0]";
  if (!strcmp(name, "while_sum"))
    return "mut i 1\nmut acc 0\n[while [<= $i 5] { set acc [+ $acc $i]\nset i [+ $i 1] }]\n[+ $acc 0]";
  if (!strcmp(name, "while_countdown"))
    return "mut n 3\nmut c 0\n[while [> $n 0] { set n [- $n 1]\nset c [+ $c 10] }]\n[+ $c 0]";
  if (!strcmp(name, "elif_chain"))
    return "[if [> 1 2] { 1 } { [if [> 3 2] { 22 } { 33 }] }]";
  if (!strcmp(name, "if_expr_bind"))
    return "def x [if [> 5 3] { 9 } { 0 }]\n[+ $x 0]";
  /* Current `for` syntax: `[for COLLECTION binding { body }]` (collection first, no `in`).
   * The collection is a `[vec …]` literal (i32 elements, so the sum stays an inline i32 —
   * `[range A B]` yields i64/heap-wide values that aren't a scalar the tests can assert). */
  if (!strcmp(name, "for_sum"))
    return "mut acc 0\n[for [vec 0 1 2 3 4] i { set acc [+ $acc $i] }]\n[+ $acc 0]";
  if (!strcmp(name, "for_range_cmd"))
    return "mut acc 0\n[for [vec 1 2 3] i { set acc [+ $acc $i] }]\n[+ $acc 0]";
  if (!strcmp(name, "for_dotdot"))
    return "mut acc 0\nfor i in 0..5 { set acc [+ $acc $i] }\n[+ $acc 0]";
  if (!strcmp(name, "for_with_if"))
    return "mut acc 0\n[for [vec 0 1 2 3 4] i { [if [> $i 2] { set acc [+ $acc $i] }] }]\n[+ $acc 0]";
  /* P2.5 procs & calls */
  if (!strcmp(name, "proc_add"))
    return "proc add {x, y} {+ $x $y}\n[add 40 2]";
  if (!strcmp(name, "proc_typed"))
    return "proc add {i32 x, i32 y} i32 {+ $x $y}\n[add 40 2]";
  if (!strcmp(name, "proc_zero_arg"))
    return "proc answer {} {42}\n[answer]";
  if (!strcmp(name, "proc_calls_proc"))
    return "proc inc {x} {+ $x 1}\nproc dbl {x} {* $x 2}\n[dbl [inc 20]]";
  if (!strcmp(name, "proc_recursion"))
    return "proc fac {n} {[if [<= $n 1] { 1 } { [* $n [fac [- $n 1]]] }]}\n[fac 5]";
  if (!strcmp(name, "proc_return"))
    return "proc f {n} {return [+ $n 1]}\n[f 41]";
  if (!strcmp(name, "proc_local_loop"))
    return "proc sumto {n} {mut acc 0\nmut i 1\n[while [<= $i $n] { set acc [+ $acc $i]\nset i [+ $i 1] }]\n[+ $acc 0]}\n[sumto 5]";
  if (!strcmp(name, "proc_arity_err"))
    return "proc add {x, y} {+ $x $y}\n[add 1]";
  if (!strcmp(name, "proc_tail_rec"))
    return "proc cnt {n, acc} {[if [<= $n 0] { $acc } { [cnt [- $n 1] [+ $acc 1]] }]}\n[cnt 5 0]";
  if (!strcmp(name, "proc_tail_deep"))
    return "proc cnt {n, acc} {[if [<= $n 0] { $acc } { [cnt [- $n 1] [+ $acc 1]] }]}\n[cnt 200000 0]";
  /* P2.6 closures */
  if (!strcmp(name, "closure_basic"))
    return "def f [\\ {x} { [+ $x 1] }]\n[$f 41]";
  if (!strcmp(name, "closure_capture"))
    return "def y 10\ndef f [\\ {x} { [+ $x $y] }]\n[$f 32]";
  if (!strcmp(name, "closure_anon_proc"))
    return "def f [proc {x} { [* $x 2] }]\n[$f 21]";
  if (!strcmp(name, "closure_multi_capture"))
    return "def a 100\ndef b 20\ndef f [\\ {x} { [+ [+ $a $b] $x] }]\n[$f 2]";
  if (!strcmp(name, "closure_returned_from_proc"))
    return "proc adder {n} { [\\ {x} { [+ $x $n] }] }\ndef add5 [adder 5]\n[$add5 37]";
  if (!strcmp(name, "closure_nested"))
    return "def a 1\ndef f [\\ {x} { [\\ {y} { [+ [+ $a $x] $y] }] }]\ndef g [$f 10]\n[$g 31]";
  /* P2.6b mut-capture cells (shared mutation) */
  if (!strcmp(name, "closure_mut_capture"))
    return "mut c 0\ndef inc [\\ {} { set c [+ $c 1] }]\n[$inc]\n[$inc]\n[+ $c 0]";
  if (!strcmp(name, "closure_counter_factory"))
    return "proc make {} { mut n 0\n[\\ {} { set n [+ $n 1] }] }\ndef c [make]\n[$c]\n[$c]\n[$c]";
  if (!strcmp(name, "closure_shared_mut"))
    return "mut x 10\ndef get [\\ {} { [+ $x 0] }]\ndef setx [\\ {v} { set x $v }]\n[$setx 42]\n[$get]";
  /* P2.8 strings + collections (checked via [length …] so the result is an i32) */
  if (!strcmp(name, "str_len"))        return "[length \"hello\"]";
  if (!strcmp(name, "str_concat_len")) return "[length [concat \"ab\" \"cde\"]]";
  if (!strcmp(name, "interp_len"))     return "def n 7\n[length \"val=$n\"]";
  if (!strcmp(name, "vec_len"))        return "[length [vec 1 2 3]]";
  if (!strcmp(name, "vec_len4"))       return "[length [vec 10 20 30 40]]";
  /* P2.10 bring-up — combined programs across the supported subset, each returning an
   * i32 so the result can be diffed against the old VM. */
  if (!strcmp(name, "bring_bindings"))
    return "def x 5\ndef y 37\n[+ $x $y]";
  if (!strcmp(name, "bring_nested_arith"))
    return "[+ 1 [* 2 [- 10 5]]]";
  if (!strcmp(name, "bring_factorial"))  /* braces-only else (canonical 3-arg if) */
    return "proc fac {n} {[if [<= $n 1] { 1 } { [* $n [fac [- $n 1]]] }]}\n[fac 6]";
  if (!strcmp(name, "bring_while_sum"))
    return "mut acc 0\nmut i 1\n[while [<= $i 10] { set acc [+ $acc $i]\nset i [+ $i 1] }]\n[+ $acc 0]";
  if (!strcmp(name, "bring_if"))
    return "def n 7\n[if [> $n 5] { 100 } { 200 }]";
  if (!strcmp(name, "bring_closure"))    /* anonymous proc (canonical) capturing $y */
    return "def y 10\ndef f [proc {x} { [+ $x $y] }]\n[$f 32]";
  if (!strcmp(name, "bring_counter"))    /* anonymous proc capturing a mutable */
    return "mut c 0\ndef inc [proc {} { set c [+ $c 1] }]\n[$inc]\n[$inc]\n[$inc]\n[+ $c 0]";
  if (!strcmp(name, "bring_str"))
    return "[length [concat \"foo\" \"barbaz\"]]";
  if (!strcmp(name, "bring_hof"))
    return "proc apply {f, x} { [$f $x] }\ndef dbl [proc {n} { [* $n 2] }]\n[apply $dbl 21]";
  if (!strcmp(name, "bring_proc_chain"))
    return "proc add {a, b} {+ $a $b}\nproc dbl {n} {* $n 2}\n[dbl [add 19 2]]";
  if (!strcmp(name, "bring_recur_sum")) /* sum 1..n recursively */
    return "proc sumto {n} {[if [<= $n 0] { 0 } { [+ $n [sumto [- $n 1]]] }]}\n[sumto 10]";
  /* P3.1 generators (yield) on fibers, driven by canonical for-over-generator */
  if (!strcmp(name, "gen_count"))
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\nmut s 0\n[for [upto 5] x { set s [+ $s $x] }]\n[+ $s 0]";
  if (!strcmp(name, "gen_squares"))
    return "proc sq {n} { mut i 1\n[while [<= $i $n] { yield [* $i $i]\nset i [+ $i 1] }] }\nmut s 0\n[for [sq 4] x { set s [+ $s $x] }]\n[+ $s 0]";
  if (!strcmp(name, "gen_sequential"))   /* explicit sequential yields (test_yield.c pattern) */
    return "proc gen {} { yield 1\nyield 2\nyield 3 }\nmut s 0\n[for [gen] x { set s [+ $s $x] }]\n[+ $s 0]"; /* -> 6 */
  if (!strcmp(name, "stream_collect"))   /* stream operator: collect a generator into a vec */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\n[length [collect [upto 5]]]"; /* -> 5 */
  if (!strcmp(name, "stream_count"))     /* stream operator: count elements */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\n[count [upto 7]]"; /* -> 7 */
  if (!strcmp(name, "stream_transform")) /* transform (map) over a generator via a \\-lambda */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\nmut s 0\n[for [transform [upto 5] [\\ * $it 10]] x { set s [+ $s $x] }]\n[+ $s 0]"; /* 0+10+20+30+40 -> 100 */
  if (!strcmp(name, "stream_filter"))    /* filter a generator via a \\-lambda predicate */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\nmut s 0\n[for [filter [upto 10] [\\ > $it 5]] x { set s [+ $s $x] }]\n[+ $s 0]"; /* 6+7+8+9 -> 30 */
  if (!strcmp(name, "stream_take"))      /* take N from a stream */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\nmut s 0\n[for [take [upto 100] 3] x { set s [+ $s $x] }]\n[+ $s 0]"; /* 0+1+2 -> 3 */
  if (!strcmp(name, "stream_lines"))     /* split a string into a line stream */
    return "[count [lines \"a\\nb\\nc\"]]"; /* -> 3 */
  if (!strcmp(name, "stream_first"))     /* first element of a stream */
    return "proc upto {n} { mut i 0\n[while [< $i $n] { yield $i\nset i [+ $i 1] }] }\n[+ [first [filter [upto 10] [\\ > $it 5]]] 0]"; /* first of (6,7,8,9) -> 6 */
  /* string equality + ordering (item 6 slice 3a: TEMEN coverage for test_string_eq_cmp.c) */
  if (!strcmp(name, "string_eq"))
    return "[if [== \"hello\" \"hello\"] { 1 } { 0 }]"; /* -> 1 */
  if (!strcmp(name, "string_neq"))
    return "[if [== \"abc\" \"abd\"] { 1 } { 0 }]";     /* -> 0 */
  if (!strcmp(name, "string_lt"))
    return "[if [< \"abc\" \"abd\"] { 1 } { 0 }]";      /* -> 1 */
  if (!strcmp(name, "string_gt"))
    return "[if [> \"xyz\" \"abc\"] { 1 } { 0 }]";      /* -> 1 */
  /* index / slice builtins (item 6 slice 3a: test_index_builtin / test_slice_builtin) */
  if (!strcmp(name, "string_index"))
    return "[if [== [index \"hello\" 1] \"e\"] { 1 } { 0 }]"; /* -> 1 */
  if (!strcmp(name, "string_index_heap"))  /* past an inline string's 7 bytes */
    return "[if [== [index \"hello world\" 7] \"o\"] { 1 } { 0 }]";
  if (!strcmp(name, "vec_index"))
    return "[+ [index [vec 10 20 30] 1] 0]";           /* -> 20 */
  if (!strcmp(name, "string_slice"))
    return "[if [== [slice \"hello\" 1 3] \"el\"] { 1 } { 0 }]"; /* chars [1,3) -> "el" -> 1 */
  if (!strcmp(name, "string_slice_from"))
    return "[if [== [slice \"hello\" 2] \"llo\"] { 1 } { 0 }]";  /* from 2 to end -> "llo" -> 1 */
  /* destructuring bind — vec positional, wildcard, rest, named-from-map (item 6 slice 3a:
   * TEMEN coverage for the native test_destructure_* exec tests, rephrased to return an i32). */
  if (!strcmp(name, "destr_vec"))
    return "def [a b c] [vec 1 2 3]\n[+ $a [+ $b $c]]";      /* -> 6 */
  if (!strcmp(name, "destr_wildcard"))
    return "def [_ b _] [vec 10 20 30]\n[+ $b 0]";           /* -> 20 */
  if (!strcmp(name, "destr_rest"))
    return "def [head ..rest] [vec 1 2 3 4]\n[+ $head [length $rest]]"; /* -> 1 + 3 = 4 */
  if (!strcmp(name, "destr_named"))
    return "def m [map \"x\" 5 \"y\" 7]\ndef {x, y} $m\n[+ $x $y]";     /* -> 12 */
  /* P3.2 spawn / await (futures over fibers) */
  if (!strcmp(name, "spawn_await"))
    return "def f [spawn { [+ 40 2] }]\n[await $f]";
  if (!strcmp(name, "spawn_capture"))
    return "def y 30\ndef f [spawn { [+ $y 12] }]\n[await $f]";
  if (!strcmp(name, "spawn_two"))
    return "def a [spawn { [* 6 7] }]\ndef b [spawn { [+ 1 2] }]\n[+ [await $a] [await $b]]";
  if (!strcmp(name, "spawn_await_twice")) /* future resolves once, cached */
    return "def f [spawn { [+ 20 1] }]\n[+ [await $f] [await $f]]";
  /* P3.3 parallel / race */
  if (!strcmp(name, "parallel"))
    return "def [a b] [parallel { [* 6 7] } { [+ 1 2] }]\n[+ $a $b]";
  if (!strcmp(name, "parallel3"))
    return "def [a b c] [parallel { 10 } { 20 } { 12 }]\n[+ [+ $a $b] $c]";
  if (!strcmp(name, "race"))
    return "[race { [+ 40 2] } { [+ 100 100] }]";
  /* jacl #168: a top-level `mut` a proc touches is one value — a proc's `set` is seen by top-level
   * code after it, and a top-level `set` by a proc. */
  if (!strcmp(name, "global_set_by_proc"))
    return "mut g 0\nproc f {} { set g 5 }\nf\n[+ $g 0]";
  if (!strcmp(name, "global_set_at_top"))
    return "mut h 0\nproc r {} { + $h 0 }\nset h 7\n[r]";
  /* jacl #167: 4 tasks each increment their own top-level global 1000 times on parallel workers;
   * the globals map's root is replaced by compare-and-swap, so no task undoes another's update. */
  if (!strcmp(name, "globals_race"))
    return "mut g0 0\nmut g1 0\nmut g2 0\nmut g3 0\n"
           "proc main {} {\n"
           "  def fs [parallel {\n    mut i 0\n    while [< $i 1000] { set g0 [+ $g0 1]; set i [+ $i 1] }\n"
           "  } {\n    mut i 0\n    while [< $i 1000] { set g1 [+ $g1 1]; set i [+ $i 1] }\n"
           "  } {\n    mut i 0\n    while [< $i 1000] { set g2 [+ $g2 1]; set i [+ $i 1] }\n"
           "  } {\n    mut i 0\n    while [< $i 1000] { set g3 [+ $g3 1]; set i [+ $i 1] }\n  }]\n"
           "  [+ [+ $g0 $g1] [+ $g2 $g3]]\n}\n"
           "main";
  /* jacl #152: `swap` is a compare-and-swap — 8 tasks x 2000 swaps on one atom lose no update even
   * when the pool runs them on parallel workers (a plain get-then-set did, once N > 1). */
  if (!strcmp(name, "swap_race"))
    return "proc add1 {x} { + $x 1 }\n"
           "proc bump {a} {\n  mut i 0\n  while [< $i 2000] {\n    swap $a $add1\n    set i [+ $i 1]\n  }\n  0\n}\n"
           "def a [atom 0]\n"
           "def fs [parallel { bump $a } { bump $a } { bump $a } { bump $a } { bump $a } { bump $a } { bump $a } { bump $a }]\n"
           "[deref $a]";
  /* nested await: a spawned task awaits another task's future (needs the parking scheduler) */
  if (!strcmp(name, "nested_await"))
    return "def a [spawn { [+ 40 2] }]\ndef b [spawn { [+ [await $a] 0] }]\n[await $b]";
  /* P3.5 host I/O — print through the powerbox */
  if (!strcmp(name, "print_str"))
    return "[print \"hello\"]";
  if (!strcmp(name, "print_int"))
    return "[print [+ 40 2]]";
  if (!strcmp(name, "print_two"))
    return "[print \"hi\"]\n[print 7]";
  return NULL;
}

/* Read a whole source file (for `--file`: the parity runner drives the corpus
 * `test/jacl/*.jacl` through the same pipeline as the named snippets). */
static char *read_whole_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *buf = malloc((size_t)n + 1);
  if (!buf) { fclose(f); return NULL; }
  if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
  buf[n] = 0;
  fclose(f);
  return buf;
}

/* Recursively find the first AST_ERROR node's message anywhere in the tree (parser errors
 * are frequently nested inside a command arg, block, return, or interpolation segment). */
static const char *find_ast_error(AstNode *n) {
  if (!n) return NULL;
  if (n->type == AST_ERROR) return n->data.error.message;
  const char *m;
  if (n->type == AST_COMMAND) {
    if ((m = find_ast_error(n->data.command.head))) return m;
    for (uint32_t i = 0; i < n->data.command.arg_count; i++)
      if ((m = find_ast_error(n->data.command.args[i]))) return m;
  } else if (n->type == AST_BLOCK) {
    for (uint32_t i = 0; i < n->data.block.count; i++)
      if ((m = find_ast_error(n->data.block.commands[i]))) return m;
  } else if (n->type == AST_RETURN) {
    if ((m = find_ast_error(n->data.return_stmt.value))) return m;
  } else if (n->type == AST_INTERP_STRING) {
    for (uint32_t i = 0; i < n->data.interp_string.count; i++)
      if ((m = find_ast_error(n->data.interp_string.segments[i]))) return m;
  }
  return NULL;
}

/* Expand user `defmacro`s into their expansions (in place). Returns NULL on success, else the
 * expansion error message (arena-backed). Pure arena-allocated: zero host GC/heap (#338). */
static const char *expand_macros_into(AstNode **nodes, uint32_t count, arena_t *arena,
                                      MacroTable *mt) {
  ExpandState es;
  memset(&es, 0, sizeof(es));
  uint32_t err_line = 0, err_col = 0;
  return ast_expand_macros(nodes, count, mt, arena, &es, &err_line, &err_col);
}
const char *expand_macros_inplace(AstNode **nodes, uint32_t count, arena_t *arena) {
  MacroTable mt;
  macro_table_init(&mt);
  const char *err = expand_macros_into(nodes, count, arena, &mt);
  macro_table_release(&mt);
  return err;
}
/* A REPL's lines (jacl_impl#204) share one table, so a line may use a macro an earlier one
 * defined; `arena` must outlive the session, as the macros' bodies live in it. */
const char *expand_macros_repl(AstNode **nodes, uint32_t count, arena_t *arena) {
  static MacroTable mt;
  static int ready = 0;
  if (!ready) { macro_table_init(&mt); ready = 1; }
  return expand_macros_into(nodes, count, arena, &mt);
}

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
/* Browser frontend entry (docs/TEMEN_BROWSER_PLAN.md, option b): compile a single JACL source
 * string to TEMEN IR text, entirely client-side. Returns a malloc'd C string the JS host reads via
 * UTF8ToString and frees via `_free`. On success the string is the self-contained IR text —
 * own-data addresses are inline `data.self` instructions (v9) the JS link path resolves, so
 * there is no separate `%%RELOCS%%` section. On failure it begins with `%%ERROR%%\n` then the
 * diagnostic — the same messages the native path prints to stderr, so `# expect-error` semantics
 * are preserved. Module programs (top-level `use`) need filesystem import resolution and are
 * rejected here for now (single-file live editing). Never returns NULL (OOM aside). */
static char *emit_dup(const char *s) {
  char *p = (char *)malloc(strlen(s) + 1);
  if (p) strcpy(p, s);
  return p;
}
/* `emit_dup` for a byte buffer (the binary object path — not NUL-terminated). */
static char *emit_dupn(const void *src, size_t n) {
  char *p = (char *)malloc(n ? n : 1);
  if (p) memcpy(p, src, n);
  return p;
}
static char *emit_err(const char *prefix, const char *msg) {
  size_t n = strlen("%%ERROR%%\n") + strlen(prefix) + strlen(msg) + 1;
  char *p = (char *)malloc(n);
  /* `%%%%` → literal `%%` under snprintf, so the string begins with the `%%ERROR%%` marker the JS
   * host tests for (a bare `%%ERROR%%` in the format would collapse to `%ERROR%`). */
  if (p) snprintf(p, n, "%%%%ERROR%%%%\n%s%s", prefix, msg);
  return p;
}
/* The shared compile core behind {@link jacl_emit_ir} (temen-text) and {@link jacl_emit_obj}
 * (the binary temen-encode container). Identical front half — lex, parse, macro-expand, type,
 * codegen — differing only in how the IrModule is serialized. `*out_len` is set on the BINARY
 * success path only; every error path returns a NUL-terminated `%%ERROR%%…` string and leaves it
 * alone (the wrappers fall back to strlen), so both entries keep one error protocol. */
static char *jacl_emit__serialize(const char *source, int binary, size_t *out_len) {
  arena_t arena = {0};
  LexResult toks = lexer_lex(source, &arena);
  if (toks.error_count) { arena_destroy(&arena); return emit_err("lex error", ""); }
  ParseResult parse = parser_parse(toks, &arena);
  if (parse.error_count) {
    const char *fe = NULL;
    for (uint32_t i = 0; i < parse.count && !fe; i++) fe = find_ast_error(parse.nodes[i]);
    char *out = emit_err("parse error: ", fe ? fe : "parse errors");
    arena_destroy(&arena);
    return out;
  }
  for (uint32_t i = 0; i < parse.count; i++) {
    if (parse.nodes[i]->type == AST_USE &&
        !(parse.nodes[i]->data.use_decl.path_len > 0 &&
          (parse.nodes[i]->data.use_decl.path[0] == '#' ||
           parse.nodes[i]->data.use_decl.path[0] == '@'))) {
      arena_destroy(&arena);
      return emit_err("module `use` is not supported in the browser frontend yet", "");
    }
  }
  { const char *me = expand_macros_inplace(parse.nodes, parse.count, &arena);
    if (me) { char *o = emit_err("macro error: ", me); arena_destroy(&arena); return o; } }
  { /* jacl #117: the typer's verdict is a compile error, not a note nobody reads. */
    TyperResult tr = {0};
    typer_infer(parse.nodes, parse.count, &tr, NULL, 0, NULL, 0);
    if (tr.error_count > 0) {
      char msg[320];
      if (tr.error_count > 1)
        snprintf(msg, sizeof msg, "%u:%u: %s (and %u more)", tr.first_error_line,
                 tr.first_error_col, tr.first_error, tr.error_count - 1);
      else
        snprintf(msg, sizeof msg, "%u:%u: %s", tr.first_error_line, tr.first_error_col,
                 tr.first_error);
      char *out = emit_err("type error: ", msg);
      arena_destroy(&arena);
      return out;
    }
  }
  char err[256] = {0};
  IrModule *m = temen_codegen_program(parse.nodes, parse.count, 0, /*in_guest=*/0, err, sizeof err);
  if (!m) { arena_destroy(&arena); return emit_err("", err[0] ? err : "codegen error"); }
  /* Own-data addresses are now inline `data.self` instructions (v9), so the text is
   * self-contained — no separate `%%RELOCS%%` section. (The JS link path decodes/links
   * `data.self` itself; a scoped follow-up alongside the object-dialect browser work.) */
  char *out;
  if (binary) {
    /* The binary container (`irb_to_encoded`) the host hands straight to the engine's link path,
     * which sniffs binary vs text by magic. Skips formatting the IR as text — measured ~47% of a
     * bytecode-interp compile and ~110 ms of a ~335 ms tier-up compile of the tour, since the text
     * form runs the whole module through `vsnprintf` (half of all calls) and the engine then parses
     * it back. `irbuilder.h` pins the two serializers equivalent:
     * `decode_unit(irb_to_encoded(m))` == `parse_unit(irb_to_text(m))`. */
    size_t blen = 0;
    uint8_t *bin = irb_to_encoded(m, &blen);
    out = bin ? emit_dupn(bin, blen) : NULL;
    free(bin);
    if (out && out_len) *out_len = blen;
  } else {
    char *text = irb_to_text(m);
    out = text ? emit_dup(text) : NULL;
    free(text);
  }
  irb_module_free(m);
  arena_destroy(&arena);
  return out;
}

EMSCRIPTEN_KEEPALIVE char *jacl_emit_ir(const char *source) {
  return jacl_emit__serialize(source, 0, NULL);
}

/* Compile `source` to a **binary** TEMEN object; `*out_len` gets its byte length. On a compile error
 * the return is the same NUL-terminated `%%ERROR%%…` text `jacl_emit_ir` produces (with `*out_len`
 * its strlen), so a host sniffs the two apart by the marker / the container magic. */
EMSCRIPTEN_KEEPALIVE char *jacl_emit_obj(const char *source, size_t *out_len) {
  size_t n = 0;
  char *p = jacl_emit__serialize(source, 1, &n);
  if (p && n == 0) n = strlen(p); /* an error string, not an object */
  if (out_len) *out_len = n;
  return p;
}

/* --- Warm-snapshot two-phase API (docs/TEMEN_WARM_COMPILER.md Slice 2) ---------------------------
 * The compiler's program-independent state — the built-in prelude macros — is parsed + compiled
 * ONCE into static storage (syntax.c `expand__prelude_*`, guarded by `expand__prelude_ready`); it
 * dominates the fixed per-compile floor. `jacl_emit_warmup` triggers that init so the host can
 * snapshot the post-warmup window (temen_warm_open) and restore it before each `jacl_emit_compile`,
 * paying the prelude init once instead of on every Run. Each compile runs on a fresh local arena
 * (jacl_emit_ir), so compiles are isolated; the snapshot restore keeps the warm prelude statics and
 * discards per-compile state. Requires the guest to be non-`vm_map`-growing (Slice 1) so the window
 * is snapshot-restorable (temen#816). */
EMSCRIPTEN_KEEPALIVE void jacl_emit_warmup(void) {
  /* A trivial compile exercises the lazy prelude/typer/codegen init paths into their statics; the
   * result (and its local arena) are discarded, leaving only the program-independent warm state. */
  char *w = jacl_emit_ir("0\n");
  free(w);
}
EMSCRIPTEN_KEEPALIVE char *jacl_emit_compile(const char *source) {
  return jacl_emit_ir(source);
}

/* {@link jacl_emit_compile}'s binary twin (the warm card's `eval_run` output). */
EMSCRIPTEN_KEEPALIVE char *jacl_emit_compile_obj(const char *source, size_t *out_len) {
  return jacl_emit_obj(source, out_len);
}
#endif /* __EMSCRIPTEN__ */

#ifdef JACL_STAGE_ON_TEMEN_BUILD
/* Staged build: link the TEMEN staging bridge (stage_bridge.c + the runtime/harness staticlib)
 * and install the macro-staging hook. Activation is still gated by the JACL_STAGE_ON_TEMEN env
 * var inside the expander, so this build behaves identically to the normal one unless the env
 * var is set. Built by jacl_runtime_harness::staged_driver (the harness tests, jacl_temen). */
extern void jacl_install_temen_stage_hook(void);
#endif

int main(int argc, char **argv) {
#ifdef JACL_STAGE_ON_TEMEN_BUILD
  jacl_install_temen_stage_hook();
#endif
  /* Output format. The default is the **binary** temen-encode container (guest-JIT staging
   * item 7 — the interchange format the harness decodes with `temen_encode::decode_module`,
   * no parse round-trip). `--text` restores the human/golden temen-text form. */
  int text_mode = 0;
  int caps_mode = 0;
  while (argc >= 2) {
    if (!strcmp(argv[1], "--text")) { text_mode = 1; argv++; argc--; }
    else if (!strcmp(argv[1], "--caps")) { caps_mode = 1; argv++; argc--; }
    else break;
  }
  const char *src = NULL;
  const char *file_path = NULL;   /* set in --file mode; enables module-aware compilation */
  if (argc == 3 && !strcmp(argv[1], "--file")) {
    src = read_whole_file(argv[2]);
    if (!src) { fprintf(stderr, "cannot read: %s\n", argv[2]); return 2; }
    file_path = argv[2];
  } else if (argc == 2) {
    src = source_for(argv[1]);
    if (!src) { fprintf(stderr, "unknown case: %s\n", argv[1]); return 2; }
  } else {
    fprintf(stderr, "usage: emit_jacl [--text] [--caps] <case> | emit_jacl [--text] [--caps] --file <path>\n");
    return 2;
  }

  arena_t arena = {0};
  LexResult toks = lexer_lex(src, &arena);
  if (toks.error_count) { fprintf(stderr, "lex errors: %u\n", toks.error_count); return 1; }
  ParseResult parse = parser_parse(toks, &arena);
  if (parse.error_count) {
    /* Surface the first AST_ERROR's message (as jacl_eval does) so `# expect-error`
     * oracles for parse-level rejections match, instead of a generic "parse errors: N".
     * The error node is often NESTED (a ctx decl inside a block, a `(` inside an
     * expression), so search recursively rather than only the top-level forms. */
    const char *first_err = NULL;
    for (uint32_t i = 0; i < parse.count && !first_err; i++)
      first_err = find_ast_error(parse.nodes[i]);
    /* Prefix `parse error:` — the corpus's parse-level oracles are written that way. */
    if (first_err) fprintf(stderr, "parse error: %s\n", first_err);
    else fprintf(stderr, "parse errors: %u\n", parse.error_count);
    return 1;
  }

  /* A program with a top-level `use` is a module program: its error oracle must be the
   * module-aware compiler (import-graph resolution, circular-import + cross-module type/arity
   * checks), not the single-file pass, which rejects any `use` as "requires module context". */
  AstNode **cg_nodes = parse.nodes;   /* what codegen compiles: the root file, or (for a module */
  uint32_t cg_count = parse.count;    /* program) all modules' forms concatenated in topo order */
  int is_module_program = 0;
  for (uint32_t i = 0; i < parse.count; i++)
    if (parse.nodes[i]->type == AST_USE) { is_module_program = 1; break; }

  if (is_module_program && file_path) {
    (void)file_path;
  }

  /* Macro expansion: rewrite compile-time macro call sites (prelude + user `defmacro`s)
   * into their expansions, exactly as the reference compiler does before codegen. Runs on
   * the codegen AST after module concatenation so cross-module macro uses expand too. */
  { const char *me = expand_macros_inplace(cg_nodes, cg_count, &arena);
    if (me) { fprintf(stderr, "%s\n", me); arena_destroy(&arena); return 1; } }

  /* Type inference: annotates each node's inferred_type, which the codegen uses for
   * type-driven (unboxed) lowering — and reports type errors, which until jacl #117 it
   * computed and threw away at every call site in the tree. */
  {
    TyperResult tr = {0};
    typer_infer(cg_nodes, cg_count, &tr, NULL, 0, NULL, 0);
    if (tr.error_count > 0) {
      /* The channel captures the first error and counts the rest, so say how many there are —
       * otherwise fixing one only reveals the next with no sense of how deep it goes. */
      if (tr.error_count > 1)
        fprintf(stderr, "type error: %u:%u: %s (and %u more)\n", tr.first_error_line,
                tr.first_error_col, tr.first_error, tr.error_count - 1);
      else
        fprintf(stderr, "type error: %u:%u: %s\n", tr.first_error_line, tr.first_error_col,
                tr.first_error);
      arena_destroy(&arena);
      return 1;
    }
  }

  /* Post-macro static capability footprint & fail-closed `# caps:` check (#373). */
  {
    JaclCapManifest manifest;
    jacl_caps_parse_manifest(src, &manifest);
    if (manifest.has_manifest || caps_mode) {
      JaclCapFootprint fp;
      jacl_caps_analyze(cg_nodes, cg_count, &fp);
      char cap_err[256] = {0};
      if (!jacl_caps_check(&fp, &manifest, cap_err, sizeof cap_err)) {
        fprintf(stderr, "%s\n", cap_err);
        arena_destroy(&arena);
        return 1;
      }
      if (caps_mode) {
        char jbuf[4096];
        uint32_t jlen = jacl_caps_format_json(&fp, jbuf, sizeof jbuf);
        if (jlen) fwrite(jbuf, 1, jlen, stdout);
        fputc('\n', stdout);
        arena_destroy(&arena);
        return 0;
      }
    }
  }

  char err[256] = {0};
  IrModule *m = temen_codegen_program(cg_nodes, cg_count, is_module_program, /*in_guest=*/0, err, sizeof err);
  if (!m) { fprintf(stderr, "%s\n", err); arena_destroy(&arena); return 1; }

  if (text_mode) {
    /* temen-text form (goldens / human diffs). Self-contained: own-data addresses are inline
     * `data.self` instructions (v9), so there is no separate relocation section. */
    char *text = irb_to_text(m);
    fputs(text, stdout);
    free(text);
  } else {
    /* Binary form (default): the temen-encode **object** (v9 object dialect). It carries its
     * own `data.self` addresses and unresolved `call.sym`s — `link` resolves both — so there
     * is no separate relocation frame. Decoded by the harness's `decode_emitted`
     * (`temen_encode::decode_unit`, runtime/harness/src/lib.rs). */
    size_t mlen = 0;
    uint8_t *mod = irb_to_encoded(m, &mlen);
    if (mlen && fwrite(mod, 1, mlen, stdout) != mlen) {
      perror("emit_jacl: write");
      free(mod); irb_module_free(m); arena_destroy(&arena); return 1;
    }
    free(mod);
  }
  irb_module_free(m);
  arena_destroy(&arena);
  return 0;
}
