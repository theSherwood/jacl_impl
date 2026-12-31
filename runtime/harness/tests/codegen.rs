//! P2.2 — codegen scaffold proof (real JACL source → TEMEN-IR → run).
//!
//! Builds the JACL frontend + the P2.2 codegen (`codegen/codegen.c`) into a driver
//! (`codegen/tests/emit_jacl.c`, compiled with gcc — the frontend's toolchain), which
//! parses a JACL snippet and emits the program as a v9 temen-encode **object** (decoded by
//! `decode_emitted`; `--text` still gives temen-text for the IR-inspection tests). Each
//! program is linked against the separately-translated runtime (the P2.0 path) and run on
//! interp + JIT; the result (an i32 JaclVal) is checked against the expected value.

use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;

use jacl_runtime_harness::{decode_emitted, link, translate_runtime};
use temen_ir::LinkUnit;
use temen_kernel::Value;

const CODEGEN_DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../codegen");

/// Build the codegen driver once per test process (gcc: the unity frontend uses
/// pre-declaration ordering clang rejects under -std=c99).
///
/// `-DJACL_EMIT_ONLY` selects the LLVM-free emit-only frontend (`src/jacl_emit.c`) —
/// the same TU the product ships (jacl_emit.wasm). It drops the legacy `compiler_compile`
/// static-error oracle, so accept/reject here is exactly the TEMEN backend's own behavior
/// (typer + codegen), not the old bytecode compiler's. This is a prerequisite for deleting
/// `compiler.c`/`vm.c` (item 6, slice 3c): the oracle path links against them.
fn driver() -> &'static Path {
    static BIN: OnceLock<PathBuf> = OnceLock::new();
    BIN.get_or_init(|| {
        let out = std::env::temp_dir().join(format!("jacl_emit_jacl_{}", std::process::id()));
        let status = Command::new("gcc")
            .args(["-O0", "-w", "-D_DEFAULT_SOURCE", "-DJACL_EMIT_ONLY"])
            .arg(format!("{CODEGEN_DIR}/tests/emit_jacl.c"))
            .arg(format!("{CODEGEN_DIR}/codegen.c"))
            .arg(format!("{CODEGEN_DIR}/irbuilder.c"))
            .arg("-o")
            .arg(&out)
            .args(["-lm", "-lpthread"])
            .status()
            .expect("spawn gcc (is gcc installed?)");
        assert!(status.success(), "gcc failed to build the codegen driver");
        out
    })
    .as_path()
}

/// Emit one case's program as the default v9 temen-encode **object** via the codegen.
/// Decoded by `decode_emitted` (`temen_encode::decode_unit`).
fn emit(case: &str) -> Vec<u8> {
    let out = Command::new(driver()).arg(case).output().expect("run emit_jacl");
    assert!(
        out.status.success(),
        "emit_jacl {case} failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    out.stdout
}

/// Emit one case's program as **temen-text** (`--text`), for tests that inspect the emitted IR.
fn emit_text(case: &str) -> String {
    let out = Command::new(driver()).arg("--text").arg(case).output().expect("run emit_jacl");
    assert!(
        out.status.success(),
        "emit_jacl --text {case} failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    String::from_utf8(out.stdout).expect("emit_jacl --text output is UTF-8")
}

/// Run a case expected to fail codegen; returns the emitted error (stderr).
fn emit_expecting_error(case: &str) -> String {
    let out = Command::new(driver()).arg(case).output().expect("run emit_jacl");
    assert!(!out.status.success(), "{case}: expected codegen to fail but it succeeded");
    String::from_utf8_lossy(&out.stderr).into_owned()
}

/// JaclVal encoding of an i32 (tag 0x02 high byte), matching the runtime + codegen.
fn i32_val(x: i32) -> i64 {
    ((0x02u64 << 56) | (x as u32 as u64)) as i64
}

/// Shared JIT code cache for `codegen.rs` tests backed by an on-disk `CodeDir` (`#249`, `#334`).
fn shared_jit_code() -> temen_run::JitCodeCache {
    jacl_runtime_harness::open_disk_code_cache()
}

/// Default backend for bulk language/stdlib codegen cases (#319): runs on the Cranelift JIT alone
/// (since `temen` owns engine-to-engine equivalence, matching `unir` decision #592.1) unless
/// `JACL_DIFF_ALL=1` is set to force bytecode + JIT differential execution on every case.
/// Concurrency/MT cases (`run_case_with`) and `codegen_differential_smoke` always run both engines.
fn default_codegen_backend() -> Option<temen_run::Backend> {
    if std::env::var("JACL_DIFF_ALL").as_deref() == Ok("1") {
        None
    } else {
        Some(temen_run::Backend::Jit)
    }
}

/// Compile `case`, link it against the runtime, wrap it with temen's powerbox entry
/// (`synth_manifest_start`), instantiate, and run the powerbox entry on [`default_codegen_backend`].
/// Returns the program's returned JaclVal and captured stdout. This is the uniform powerbox entry:
/// every program runs through the reactor, so a `[print …]` program's host I/O works the same way
/// a pure-compute one returns a value.
fn run_case_full(case: &str) -> (i64, Vec<u8>) {
    let cfg = temen_run::RunConfig {
        jit_code: Some(shared_jit_code()),
        ..temen_run::RunConfig::default()
    };
    run_case_with(case, &cfg, default_codegen_backend())
        .unwrap_or_else(|e| panic!("run {case}: {e}"))
}

/// [`run_case_full`] under an explicit [`temen_run::RunConfig`] (environment, limits), with the
/// run's own failure returned rather than panicked on. `backend` `None` runs interp and JIT and
/// enforces they agree (`run_diff`); `Some` runs that backend alone.
fn run_case_with(
    case: &str,
    cfg: &temen_run::RunConfig,
    backend: Option<temen_run::Backend>,
) -> Result<(i64, Vec<u8>), String> {
    let program =
        decode_emitted(&emit(case)).unwrap_or_else(|e| panic!("decode {case}: {e}"));
    let rt = jacl_runtime_harness::runtime_for_program(&program, false);
    run_program_on(rt, case, program, cfg, backend)
}

/// [`run_case_with`], `case` linked with the runtime `rt` (one built for a test, say).
fn run_case_on(
    rt: temen_llvm::Translated,
    case: &str,
    cfg: &temen_run::RunConfig,
    backend: Option<temen_run::Backend>,
) -> Result<(i64, Vec<u8>), String> {
    let program =
        decode_emitted(&emit(case)).unwrap_or_else(|e| panic!("decode {case}: {e}"));
    run_program_on(rt, case, program, cfg, backend)
}

fn run_program_on(
    rt: temen_llvm::Translated,
    case: &str,
    program: temen_ir::Module,
    cfg: &temen_run::RunConfig,
    backend: Option<temen_run::Backend>,
) -> Result<(i64, Vec<u8>), String> {

    // Retain the runtime's manifest capability imports (`write`, …) through the link
    // (post-IMPORTS.md-phase-4): `link` keeps an import no unit exports, and the
    // host binds it at instantiate. The program's entry is its func 0 — export it so we can
    // resolve its final index after linking (mirrors bin/jacl_temen.rs).
    let linked = link(&[
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit {
            module: program,
            exports: vec![("__prog_entry".to_string(), 0)],
            ..Default::default()
        },
    ])
    .unwrap_or_else(|e| panic!("link {case}: {e:?}"));
    let entry = linked
        .resolve_export("__prog_entry")
        .unwrap_or_else(|| panic!("{case}: entry export missing after link"));

    // Wrap the program entry in the paramless powerbox `_start` (temen lays out the writable
    // stash + memory), prune unreachable runtime functions (#250), then bind capability imports.
    let mut pb = temen_ir::synth_manifest_start(linked, entry, true)
        .unwrap_or_else(|e| panic!("synth_manifest_start {case}: {e}"));
    let _ = jacl_runtime_harness::prune_linked_image(&mut pb, &[])
        .unwrap_or_else(|e| panic!("prune {case}: {e}"));
    let imports = jacl_runtime_harness::default_imports();
    let inst = temen_run::instantiate_with_imports(pb, imports)
        .unwrap_or_else(|e| panic!("instantiate {case}: {e}"));
    let run = match backend {
        None => inst.run_diff(cfg)?,
        Some(b) => inst.run(b, cfg)?,
    };
    let result = match run.outcome {
        temen_run::Outcome::Returned(ref v) => match v.first() {
            Some(Value::I64(x)) => *x,
            other => panic!("{case}: unexpected returned value {other:?}"),
        },
        temen_run::Outcome::Exited(c) => panic!("{case}: program exited({c})"),
    };
    Ok((result, run.stdout))
}

/// Compile + run `case`, asserting the returned JaclVal equals `want` (stdout unused).
fn run_case(case: &str, want: i64) {
    let (iv, _) = run_case_full(case);
    assert_eq!(iv, want, "{case}");
}

#[test]
fn codegen_differential_smoke_bytecode_matches_jit() {
    // Focused differential pin across core codegen features (arithmetic, mutable state,
    // destructuring) even when bulk codegen cases default to JIT-only (#319).
    let cfg = temen_run::RunConfig {
        jit_code: Some(shared_jit_code()),
        ..temen_run::RunConfig::default()
    };
    for (case, want) in [
        ("add", i32_val(3)),
        ("mutate", i32_val(42)),
        ("destr_vec", i32_val(6)),
    ] {
        let (iv, _) = run_case_with(case, &cfg, None)
            .unwrap_or_else(|e| panic!("diff {case}: {e}"));
        assert_eq!(iv, want, "diff {case}");
    }
}

#[test]
fn arithmetic_add() {
    run_case("add", i32_val(3)); // [+ 1 2]
}

#[test]
fn arithmetic_nested() {
    run_case("nested", i32_val(7)); // [+ 1 [* 2 3]]
}

#[test]
fn arithmetic_sub_of_mul() {
    run_case("submul", i32_val(17)); // [- [* 4 5] 3]
}

#[test]
fn arithmetic_variadic_fold() {
    // TEMEN codegen folds `+` variadically (codegen.c, the compile_i32 / dynamic fold loops).
    // Now exercised: the driver is emit-only, so there is no legacy binary-`+` oracle to reject it.
    run_case("variadic", i32_val(10)); // [+ 1 2 3 4]
}

#[test]
fn arithmetic_div_and_mod() {
    run_case("div_mod", i32_val(5)); // [+ [/ 20 6] [% 20 6]] = 3 + 2
}

#[test]
fn binding_def_and_read() {
    run_case("bind_read", i32_val(15)); // def x 5; [+ $x 10]
}

#[test]
fn binding_mutate_with_set() {
    run_case("mutate", i32_val(42)); // mut c 1; set c 42; [+ $c 0]
}

#[test]
fn binding_set_to_expression() {
    run_case("reassign_expr", i32_val(42)); // mut c 1; set c [+ $c 41]; [+ $c 0]
}

#[test]
fn binding_block_scope() {
    run_case("scoped_block", i32_val(11)); // def x 1; { def y 10; [+ $x $y] }
}

#[test]
#[ignore = "TEMEN codegen deliberately permits top-level `def x; def x` as reassignment \
            (env_define's module_scope carve-out in codegen.c), matching the old VM's top-level \
            semantics. The emit-only driver has no oracle to reject it, so this stays ignored \
            unless top-level redef detection is added as a deliberate semantic change (ISSUES.md)."]
fn binding_same_scope_shadow_is_an_error() {
    let err = emit_expecting_error("shadow_err"); // def x 1; def x 2
    assert!(err.contains("already defined in this scope"), "unexpected error: {err}");
}

#[test]
fn binding_set_undefined_is_an_error() {
    let err = emit_expecting_error("set_undef_err"); // set nope 1
    assert!(err.contains("undefined variable"), "unexpected error: {err}");
}

#[test]
fn binding_set_immutable_is_an_error() {
    let err = emit_expecting_error("set_immut_err"); // def x 1; set x 2
    assert!(err.contains("immutable"), "unexpected error: {err}");
}

// ---- P2.4 control flow ----

#[test]
fn if_then_taken() {
    run_case("if_true", i32_val(10)); // [if [> 5 3] { 10 } else { 20 }]
}

#[test]
fn if_else_taken() {
    run_case("if_false", i32_val(20)); // [if [> 1 3] { 10 } else { 20 }]
}

#[test]
fn if_without_else_taken() {
    run_case("if_noelse_true", i32_val(7)); // [if [> 5 3] { 7 }]
}

#[test]
fn if_without_else_falls_to_nil() {
    run_case("if_noelse_false", 0); // [if [> 1 3] { 7 }] => nil (JACL_NIL == 0)
}

#[test]
fn if_branch_mutates_outer_binding() {
    run_case("if_sets_outer", i32_val(100)); // mut x 1; [if [> 5 3] { set x 100 }]; [+ $x 0]
}

#[test]
fn if_used_as_expression() {
    run_case("if_expr_bind", i32_val(9)); // def x [if [> 5 3] { 9 } else { 0 }]; [+ $x 0]
}

#[test]
fn elif_chain_middle_clause() {
    run_case("elif_chain", i32_val(22)); // [if false { 1 } elif true { 22 } else { 33 }]
}

#[test]
fn while_accumulating_loop() {
    run_case("while_sum", i32_val(15)); // sum 1..=5
}

#[test]
fn while_countdown_loop() {
    run_case("while_countdown", i32_val(30)); // 3 iterations × 10
}

// `for` iteration, current syntax `[for COLLECTION binding { body }]` (collection first, no
// `in` keyword). The collection is a `[vec …]` literal so its i32 elements sum to an inline
// i32 the test can assert (a `[range A B]` collection yields i64/heap-wide — see ISSUES.md).
#[test]
fn for_over_range_command() {
    run_case("for_range_cmd", i32_val(6)); // for [vec 1 2 3] i: 1+2+3
}

#[test]
fn for_over_range_sum() {
    run_case("for_sum", i32_val(10)); // for [vec 0 1 2 3 4] i: 0+1+2+3+4
}

#[test]
#[ignore = "the `A..B` dotdot form is not a valid for-collection in the current syntax \
            (parses as separate args); use `[range A B]` / `[vec …]`. See ISSUES.md"]
fn for_over_dotdot_range() {
    run_case("for_dotdot", i32_val(10)); // for i in 0..5: 0+1+2+3+4
}

#[test]
fn for_with_nested_if() {
    run_case("for_with_if", i32_val(7)); // for [vec 0 1 2 3 4] i where i > 2: 3+4
}

// ---- P2.5 procs & calls ----

#[test]
fn proc_simple_call() {
    run_case("proc_add", i32_val(42)); // proc add {x,y}; [add 40 2]
}

#[test]
fn proc_typed_params_and_return() {
    run_case("proc_typed", i32_val(42)); // proc add {i32 x, i32 y} i32
}

#[test]
fn proc_zero_args() {
    run_case("proc_zero_arg", i32_val(42)); // [answer]
}

#[test]
fn proc_calls_another_proc() {
    run_case("proc_calls_proc", i32_val(42)); // [dbl [inc 20]]
}

#[test]
fn proc_recursive_factorial() {
    run_case("proc_recursion", i32_val(120)); // [fac 5]
}

#[test]
fn proc_explicit_return() {
    run_case("proc_return", i32_val(42)); // proc f {n} {return [+ $n 1]}; [f 41]
}

#[test]
fn proc_with_local_loop() {
    run_case("proc_local_loop", i32_val(15)); // proc sumto {n} { while … }; [sumto 5]
}

#[test]
fn proc_arity_mismatch_is_an_error() {
    let err = emit_expecting_error("proc_arity_err"); // [add 1] for a 2-arg proc
    assert!(err.contains("expects 2 arguments but got 1"), "unexpected error: {err}");
}

#[test]
fn proc_tail_recursion() {
    run_case("proc_tail_rec", i32_val(5)); // count 5 0 -> 5
}

#[test]
fn proc_tail_recursion_is_constant_stack() {
    // 200k tail calls: must not overflow the native stack — proves return_call is a
    // real tail call on both backends.
    run_case("proc_tail_deep", i32_val(200_000));
}

// ---- P2.6 closures ----

#[test]
fn closure_basic_lambda() {
    run_case("closure_basic", i32_val(42)); // def f [\ {x} {[+ $x 1]}]; [$f 41]
}

#[test]
fn closure_captures_outer_binding() {
    run_case("closure_capture", i32_val(42)); // captures y=10; [$f 32]
}

#[test]
fn closure_anonymous_proc() {
    run_case("closure_anon_proc", i32_val(42)); // def f [proc {x} {[* $x 2]}]; [$f 21]
}

#[test]
fn closure_multiple_captures() {
    run_case("closure_multi_capture", i32_val(122)); // (100+20)+2
}

#[test]
fn closure_returned_from_proc_captures_param() {
    run_case("closure_returned_from_proc", i32_val(42)); // adder(5) then add5(37)
}

#[test]
fn closure_nested_transitive_capture() {
    run_case("closure_nested", i32_val(42)); // (1+10)+31, inner captures a and x
}

// ---- P2.6b: captured `mut` is boxed in a shared cell ----

#[test]
fn closure_mutates_captured_variable() {
    // inc() twice mutates the shared cell; the outer scope sees c == 2.
    run_case("closure_mut_capture", i32_val(2));
}

#[test]
fn closure_counter_factory_keeps_state() {
    // each make() closure has its own cell; calling it 3× yields 3.
    run_case("closure_counter_factory", i32_val(3));
}

#[test]
fn closures_share_one_mutable_cell() {
    // get and setx capture the same cell; setx 42 is visible to get.
    run_case("closure_shared_mut", i32_val(42));
}

// ---- P2.7: type-driven (unboxed) lowering ----

#[test]
fn typed_arithmetic_lowers_to_native_i32() {
    // proc f {i32 n} i32 { + $n [* 2 3] } — the typer proves i32, so native ops with no
    // runtime calls. The ops are 64-bit on the sign-extended operands so that leaving i32
    // range is observable (#102): the result is narrowed back to i32, and the sticky overflow
    // bit becomes the error flag.
    //
    // The annotation is load-bearing now. A bare `[+ 1 [* 2 3]]` is all literals, so it is
    // `dyn` and promotes rather than erroring (#112) — it takes the guarded dynamic path, not
    // this one. What keeps the body here unboxed is that `[* 2 3]` is a *constant subtree* and
    // adopts the i32 its sibling parameter supplies.
    let ir = emit_text("typed_nested");
    assert!(ir.contains("i64.mul") && ir.contains("i64.add"), "expected native ops:\n{ir}");
    assert!(!ir.contains("jacl_mul") && !ir.contains("jacl_add"), "should not call the runtime:\n{ir}");
    // The sticky overflow bit used to be folded into the result's error flag by a shift of
    // 61. With a raw return (#94 slice 2b) there is no result word to put a flag in, so the
    // bit becomes control flow instead: a branch that returns the error-tagged i32
    // (FLAG_ERROR | TAG_I32) as the pair's error word. Same rule, different channel — V6.
    assert!(
        ir.contains("i64.const 2449958197289549824"),
        "expected the overflow branch's error-tagged i32:\n{ir}"
    );
    run_case("typed_nested", i32_val(7)); // and it's still correct
}

#[test]
fn statement_error_check_is_inline() {
    // A non-tail statement's error auto-return is an inline error-flag test in the emitted
    // IR, not a call into jacl_is_error_v (whose whole body is that one test) — #98.
    let ir = emit_text("stmt_seq");
    assert!(
        !ir.contains("jacl_is_error_v"),
        "the statement-position error check should be inline:\n{ir}"
    );
    run_case("stmt_seq", i32_val(42));
}

#[test]
fn dynamic_arithmetic_keeps_runtime_calls() {
    // def x 5; [+ $x 10] — x is dyn, so the dynamic jacl_add path is used.
    let ir = emit_text("bind_read");
    assert!(ir.contains("jacl_add"), "dynamic arithmetic should call jacl_add:\n{ir}");
    run_case("bind_read", i32_val(15));
}

// ---- #98 item 4: the inline monomorphic i32 guard ----

#[test]
fn dynamic_arithmetic_guards_two_i32s_inline() {
    // Two dyn operands: the emitted IR tests both tags inline and adds natively, keeping the
    // jacl_add call only as the out-of-line slow path.
    let ir = emit_text("guard_dyn");
    assert!(ir.contains("i64.xor"), "expected the inline tag test:\n{ir}");
    assert!(ir.contains("i64.add"), "expected the native add:\n{ir}");
    assert!(ir.contains("jacl_add"), "the runtime call must remain as the slow path:\n{ir}");
    run_case("guard_dyn", i32_val(15));
}

#[test]
fn guard_tests_the_flag_bits_too() {
    // The guard's mask is the whole top byte (0xFF << 56) — the 5 type-index bits AND the
    // tainted/secret/error flags — so a flagged operand fails it and the runtime keeps owning
    // flag propagation. Narrowing this to the type bits (0x1F << 56) would silently drop
    // taint/secret on the fast path, so pin the constant.
    let ir = emit_text("guard_dyn");
    assert!(
        ir.contains("i64.const -72057594037927936"),
        "the guard must mask the full tag byte (0xFF << 56), flag bits included:\n{ir}"
    );
}

#[test]
fn guard_falls_through_to_the_runtime() {
    // Every case the guard does not prove must still get the runtime's answer: an i32 add that
    // overflows promotes to a wide int, a zero divisor is a domain error, a float operand
    // coerces, and `%` keeps C truncation semantics on a negative left operand.
    assert_eq!(run_case_full("guard_overflow").1, b"4000000000\n");
    assert_eq!(run_case_full("guard_div_zero").1, b"true\n");
    assert_eq!(run_case_full("guard_float_mix").1, b"3.5\n");
    run_case("guard_mod_neg", i32_val(-1));
}

// ---- #94 slice 2b: raw returns ----

#[test]
fn typed_proc_returns_a_raw_word_and_an_error_word() {
    // A raw word has no bit for the error flag (INVARIANTS.md V6), so the flag is a second
    // result. A typed caller takes the value word straight into its arithmetic and folds the
    // error word into the sticky overflow bit it already had — no box at the return, no
    // unbox at the call site, and no runtime call anywhere in the chain.
    let ir = emit_text("typed_raw_ret");
    assert!(
        ir.contains("-> (i64, i64)"),
        "the raw entry must return the (value, error) pair:\n{ir}"
    );
    assert!(
        ir.lines().any(|l| l.trim_start().starts_with("v") && l.contains(", v") && l.contains("= call ")),
        "expected a two-result call binding:\n{ir}"
    );
    run_case("typed_raw_ret", i32_val(23)); // (10+1) + (10+2)
    run_case("typed_raw_ret_i64", i32_val(5_000_001));
}

#[test]
fn a_raw_return_still_carries_its_errors() {
    // The error word is the whole error channel for a raw return, so both ways a typed body
    // can fail have to travel it: a domain error (zero divisor) and an overflow.
    assert_eq!(run_case_full("typed_raw_ret_err").1, b"");
    run_case("typed_raw_ret_err", i32_val(1));
    run_case("typed_raw_ret_ovf", i32_val(1));
}

// ---- jacl #95: a flagged dyn cannot become a static value ----

/// `JACL_FLAG_ERROR | JACL_FLAG_SECRET | JACL_FLAG_TAINTED` — bits 61..63 as one i64 mask.
const FLAGS_ALL: i64 = -2305843009213693952; // 0xE000_0000_0000_0000

#[test]
fn raw_crossing_tests_all_three_flags() {
    // Where a dyn value crosses into a raw, untagged word, the word has nowhere to put any of
    // the three flags. INVARIANTS.md V3 says a flagged value must not become a static one at
    // all, so the crossing tests the whole mask, not just the error bit. Narrowing this back
    // to `1 << 61` would launder taint and secret into a plain number, so pin the constant.
    // `[to "T" $dyn]` is the crossing: the sanctioned range-checked cast (#116), whose result
    // the typer types as T while the runtime hands it back tagged — so the typed tree that
    // consumes it has to unwrap it, and that is where a flag would be dropped.
    for case in ["flag_cross_i64", "flag_cross_i32"] {
        let ir = emit_text(case);
        assert!(
            ir.contains(&format!("i64.const {FLAGS_ALL}")),
            "{case}: the crossing must mask error|secret|tainted:\n{ir}"
        );
    }
    // And the values still compute: 5 + 1 = 6, 4 + 1 = 5.
    run_case("flag_cross_i64", i32_val(6));
    run_case("flag_cross_i32", i32_val(5));
}

#[test]
fn call_argument_survives_a_block_move() {
    // `[f 1 [if …]]` — the second argument's lowering leaves the block the first was
    // computed in. Every multi-operand site pins its siblings across that (#100); before
    // it, this emitted an operand reference into a block that does not define it.
    run_case("pin_call_arg", i32_val(3));
}

#[test]
fn closure_call_argument_survives_a_block_move() {
    // `[f [if …]]` with `f` a closure binding: the callee survives the argument's block move as
    // the closure (an i64 pin) and its i32 function index is read after the arguments. Pinning
    // the index itself put an i32 into an i64 frame param, and the verifier rejected the module
    // (jacl #170; `test/jacl/stale_operand_block_move.jacl`).
    run_case("pin_closure_call_arg", i32_val(11));
}

#[test]
fn a_binding_made_inside_an_operand_survives() {
    // A pin is released by truncating the env, so an operand that binds a real name must not
    // be truncated away with it (#100).
    run_case("pin_def_in_operand", i32_val(5));
}

#[test]
fn argument_position_arithmetic_reaches_the_guard() {
    // With siblings pinned, the monomorphic guard is allowed in operand position too, so a
    // proc-call argument's arithmetic lowers natively instead of calling the runtime (#100).
    // The guard's arithmetic fast path subtracts in i64 on the sign-extended operands (so it
    // can range-check the result), and `[- $x 1]` in argument position is the only subtraction
    // in this program — so an `i64.sub` here means the guard reached it.
    let ir = emit_text("arg_arith");
    assert!(ir.contains("i64.sub"), "argument-position [- $x 1] should lower natively:\n{ir}");
    run_case("arg_arith", i32_val(4));
}

#[test]
fn binop_operand_survives_a_block_move() {
    // `[+ $x [if … ]]`: the second operand's lowering leaves the block the first was computed
    // in, so the accumulator is pinned into the frame across it. Before that it was emitted as
    // a reference into a block that does not define it, and the verifier rejected the module.
    run_case("guard_if_operand", i32_val(3));
}

// ---- #102: overflow in a typed i32 computation ----

#[test]
fn typed_i32_overflow_is_a_catchable_error() {
    // A declared i32 cannot hold a promoted result, and silently wrapping would mean adding
    // an annotation changes a program's answers — so the tree's sticky overflow bit becomes
    // the error flag. `error?` sees it, and the arithmetic is otherwise untouched.
    run_case("typed_ovf", i32_val(1));
    run_case("typed_no_ovf", i32_val(42));
}

#[test]
fn typed_wrapping_operator_opts_out_of_the_check() {
    // `+%` is defined to wrap, so it emits the bare i32 op and no error.
    let ir = emit_text("typed_wrap");
    assert!(ir.contains("i32.add"), "+% should be a bare native add:\n{ir}");
    run_case("typed_wrap", i32_val(0));
}

#[test]
fn typed_tree_operand_can_move_blocks() {
    // The native accumulator and the overflow bit ride the frame in pins, so an operand that
    // leaves the block (an `[if …]`) no longer strands them — this used to fail verification
    // with a TypeMismatch between the stale i32 and an i64 value id.
    run_case("typed_ovf_if_operand", i32_val(3));
}

// ---- #106 slice 1a: a typed i64 is a raw 64-bit word ----

#[test]
fn typed_i64_local_is_a_raw_word() {
    // `def i64` holds an untagged machine word, so the arithmetic is a native 64-bit op with
    // no boxing in between — and the multiply's overflow check is the one thing it asks the
    // runtime, because the inline sign trick does not exist for multiply and dividing back
    // would trap on INT64_MIN / -1.
    let ir = emit_text("i64_raw");
    assert!(ir.contains("jacl_i64_mul_ovf"), "expected the raw i64 multiply:\n{ir}");
    assert!(!ir.contains("jacl_mul"), "should not go through the dynamic tower:\n{ir}");
    assert!(!ir.contains("jacl_widen_to"), "should not box into a heap i64:\n{ir}");
    // Crossing back into a dyn position boxes — and that box canonicalizes (#107).
    assert!(ir.contains("jacl_i64_box"), "expected the dyn crossing to canonicalize:\n{ir}");
}

// ---- #94 slice 1: typed comparisons, `/` and `%` are native ----

#[test]
fn typed_compare_and_divrem_are_native() {
    // Where the typer proved both operands, a comparison and a `/` or `%` are straight-line
    // native ops. The #98 monomorphic guard already reaches the same instructions, but pays a
    // runtime tag test and a diamond to find out it may; a proved operand needs neither.
    let ir = emit_text("typed_cmp_divrem");
    assert!(ir.contains("i32.rem_s"), "expected a native remainder:\n{ir}");
    assert!(ir.contains("i32.div_s"), "expected a native divide:\n{ir}");
    assert!(ir.contains("i32.eq"), "expected a native comparison:\n{ir}");
    for call in ["jacl_mod", "jacl_div", "jacl_eq", "jacl_val_equal"] {
        assert!(!ir.contains(call), "should not call {call}:\n{ir}");
    }
    run_case("typed_cmp_divrem", i32_val(3)); // and it is still correct
}

// ---- #94 slice 2a: typed params arrive raw ----

#[test]
fn typed_params_use_a_raw_entry_with_a_boxed_adapter() {
    // A proc with typed params gets two entries: the body compiled against raw words, and a
    // boxed adapter that unboxes and forwards. Direct calls that can prove the argument types
    // take the raw one; closures, exports and indirect calls keep the boxed one and are
    // correct without knowing the raw entry exists.
    //
    // When the return is *not* raw-able the adapter tail-calls, since both entries return one
    // value. A raw return (#94 slice 2b) makes the raw entry two-result, and `return_call`
    // requires a shared result signature — so that adapter calls and re-boxes instead.
    let ir = emit_text("typed_raw_params_dynret");
    assert!(ir.contains("return_call"), "expected the adapter to tail-call the raw entry:\n{ir}");
    let n = ir.matches("(i64, i64, i64) -> (i64)").count();
    assert!(n >= 2, "expected a raw entry alongside the boxed one, found {n}:\n{ir}");
    run_case("typed_raw_params_dynret", i32_val(7));
    run_case("typed_raw_params", i32_val(7));
}

// ---- #114: a typed i32 is a raw 32-bit word ----

#[test]
fn typed_i32_local_is_a_raw_word() {
    // `def i32` holds an untagged, sign-extended word, so the arithmetic reads the slot and
    // narrows rather than untagging a JaclVal — and nothing re-tags it in between.
    let ir = emit_text("i32_raw");
    assert!(!ir.contains("jacl_mul"), "should not go through the dynamic tower:\n{ir}");
    assert!(!ir.contains("jacl_add"), "should not go through the dynamic tower:\n{ir}");
    // The multiply is native, and the i32 overflow check computes it in 64 bits on the
    // sign-extended operands (#102) rather than asking the runtime the way i64 must.
    assert!(ir.contains("i64.mul"), "expected the widened native multiply:\n{ir}");
    assert!(!ir.contains("jacl_i64_mul_ovf"), "i32 checks overflow inline, not via a call:\n{ir}");
    // A raw word has no bit for the error flag, so the tree's sticky overflow bit has to
    // become a branch — the same trade the i64 path makes.
    assert!(ir.contains("br_if"), "expected overflow to become control flow:\n{ir}");
}

// ---- #119: u32 / u64 are raw *unsigned* words ----

#[test]
fn typed_u32_u64_use_the_unsigned_opcodes() {
    // The static unsigned widths had no lowering at all: every `u32`/`u64` operation went
    // through the dynamic tower, which reads each operand as an `int64_t` and uses the
    // *signed* op. `IRB_DIV_U`, `IRB_REM_U`, `IRB_LT_U` and friends existed in the IR and
    // nothing emitted any of them. Now the proved case does.
    let ir = emit_text("u32_raw");
    assert!(ir.contains("i32.div_u"), "expected a native unsigned divide:\n{ir}");
    assert!(!ir.contains("i32.div_s"), "a u32 divide must not be signed:\n{ir}");
    for call in ["jacl_div", "jacl_add", "jacl_widen_to"] {
        assert!(!ir.contains(call), "should not call {call}:\n{ir}");
    }
    // Crossing back into a dyn position canonicalizes, and a u32 never exceeds INT64_MAX, so
    // the cheaper signed box is exact there.
    assert!(ir.contains("jacl_i64_box"), "expected the dyn crossing to canonicalize:\n{ir}");
    run_case("u32_raw", i32_val(400000000));

    let ir = emit_text("u64_raw");
    assert!(ir.contains("i64.div_u"), "expected a native unsigned divide:\n{ir}");
    // Two `lt_u`: the program's own `<`, and the carry-out check on `+` — which for unsigned
    // is `r <u a`, not the operand-sign trick the signed path uses.
    assert!(ir.matches("i64.lt_u").count() >= 2, "expected unsigned compares:\n{ir}");
    assert!(!ir.contains("i64.lt_s"), "a u64 compare must not be signed:\n{ir}");
    // A u64 *can* exceed INT64_MAX, and the dynamic tower is signed, so its box is the one
    // that reaches bigint.
    assert!(ir.contains("jacl_u64_box"), "expected the unsigned dyn crossing:\n{ir}");
    run_case("u64_raw", i32_val(3));
}

// ---- P2.8: strings + collections ----

#[test]
fn string_literal_length() {
    run_case("str_len", i32_val(5)); // [length "hello"]
}

#[test]
fn string_concat_length() {
    run_case("str_concat_len", i32_val(5)); // [length [concat "ab" "cde"]]
}

#[test]
fn string_interpolation_length() {
    run_case("interp_len", i32_val(5)); // [length "val=$n"] with n=7 -> "val=7"
}

#[test]
fn vector_literal_length() {
    run_case("vec_len", i32_val(3)); // [length [vec 1 2 3]]
}

#[test]
fn vector_literal_length_four() {
    run_case("vec_len4", i32_val(4)); // [length [vec 10 20 30 40]]
}


// ---- P2.10: bring-up — combined programs, expected values frozen from the old bytecode VM ----
// The expected integers below were the old VM's outputs (Phase 6.3 retired the live `--oldvm`
// oracle; the values are frozen here so the check is preserved without linking `vm.c`). run_case
// still asserts interp == jit == want, so each stays a 3-way agreement against the reference.

#[test]
fn bringup_matches_old_vm() {
    for (case, want) in [
        ("bring_bindings", 42),     // def + dynamic arithmetic
        ("bring_nested_arith", 11), // typed (unboxed) nested arithmetic
        ("bring_factorial", 720),   // recursion + if/else
        ("bring_while_sum", 55),    // while + mut + set
        ("bring_if", 100),          // if expression
        ("bring_closure", 42),      // anonymous proc capturing an outer binding
        ("bring_counter", 3),       // anonymous proc capturing a mutable (cell)
        ("bring_str", 9),           // string concat + length
        ("bring_hof", 42),          // higher-order: proc taking a closure arg
        ("bring_proc_chain", 42),   // nested proc calls
        ("bring_recur_sum", 55),    // recursion + accumulation
    ] {
        run_case(case, i32_val(want));
    }
}

// ---- P3.1: generators (yield) on fibers ----

#[test]
fn generator_count_matches_old_vm() {
    // proc upto {n} { … yield $i … }; [for [upto 5] x { sum }] -> 0+1+2+3+4 = 10
    run_case("gen_count", i32_val(10));
}

#[test]
fn generator_squares_matches_old_vm() {
    // a generator yielding i*i, driven by for-over-generator -> 0+1+4+9+16 = 30
    run_case("gen_squares", i32_val(30));
}

// ---- P3.2: spawn / await (futures over fibers) ----

#[test]
fn spawn_await_matches_old_vm() {
    for (case, want) in [
        ("spawn_await", 42),
        ("spawn_capture", 42),
        ("spawn_two", 45),
        ("spawn_await_twice", 42),
    ] {
        run_case(case, i32_val(want));
    }
}

// ---- P3.3: parallel / race ----

#[test]
fn parallel_race_matches_old_vm() {
    // parallel returns a vector (consumed via destructuring `def [a b] …`); race returns
    // the first block's result.
    for (case, want) in [("parallel", 45), ("parallel3", 42), ("race", 42)] {
        run_case(case, i32_val(want));
    }
}

#[test]
fn typed_proc_body_is_unboxed() {
    // proc add {i32 x, i32 y} i32 {+ $x $y} — typed params, so the body adds natively (in 64
    // bits, to observe i32 overflow — see typed_arithmetic_lowers_to_native_i32).
    let ir = emit_text("proc_typed");
    assert!(ir.contains("i64.add"), "typed proc body should add natively:\n{ir}");
    assert!(!ir.contains("jacl_add"), "typed proc body should not call jacl_add:\n{ir}");
    run_case("proc_typed", i32_val(42));
}

// ---- P3.5 host I/O: print through the powerbox (stdout captured, interp == jit) ----

#[test]
fn print_string_to_stdout() {
    let (_, out) = run_case_full("print_str"); // [print "hello"]
    assert_eq!(out, b"hello\n", "print of a string reaches stdout via the powerbox");
}

#[test]
fn print_int_to_stdout() {
    let (_, out) = run_case_full("print_int"); // [print [+ 40 2]]
    assert_eq!(out, b"42\n");
}

#[test]
fn print_two_statements() {
    let (_, out) = run_case_full("print_two"); // [print "hi"] [print 7]
    assert_eq!(out, b"hi\n7\n");
}

#[test]
fn nested_await() {
    // def a [spawn {42}]; def b [spawn {[await $a]}]; [await $b]  -> 42.
    // A task awaiting another task's future: demand-driven await runs the inner task on a
    // nested fiber while the outer task is suspended at the resume.
    let (iv, _) = run_case_full("nested_await");
    assert_eq!(iv, i32_val(42), "nested await result");
}

// --- P2.10 bring-up: combined programs across the supported subset, each returning an i32.
// These mirror the native bytecode test/*.c exec cases on the TEMEN backend (item 6, slice 3a):
// they run through the same emit -> link -> run_diff path (interp == JIT), so the TEMEN engine is
// the oracle the C exec tests are being retired in favor of.

#[test]
fn bring_bindings() {
    run_case("bring_bindings", i32_val(42)); // def x 5; def y 37; [+ $x $y]
}

#[test]
fn bring_nested_arith() {
    run_case("bring_nested_arith", i32_val(11)); // [+ 1 [* 2 [- 10 5]]]
}

#[test]
fn bring_factorial() {
    run_case("bring_factorial", i32_val(720)); // fac 6
}

#[test]
fn bring_while_sum() {
    run_case("bring_while_sum", i32_val(55)); // sum 1..10
}

#[test]
fn bring_if() {
    run_case("bring_if", i32_val(100)); // n=7 > 5 -> 100
}

#[test]
fn bring_closure() {
    run_case("bring_closure", i32_val(42)); // anon proc capturing $y=10, [$f 32]
}

#[test]
fn bring_counter() {
    run_case("bring_counter", i32_val(3)); // mutable-capturing proc invoked 3x
}

#[test]
fn bring_str() {
    run_case("bring_str", i32_val(9)); // [length [concat "foo" "barbaz"]]
}

#[test]
fn bring_hof() {
    run_case("bring_hof", i32_val(42)); // apply $dbl 21
}

#[test]
fn bring_proc_chain() {
    run_case("bring_proc_chain", i32_val(42)); // dbl(add 19 2)
}

#[test]
fn bring_recur_sum() {
    run_case("bring_recur_sum", i32_val(55)); // sumto 10, recursive
}

// --- Concurrency (spawn/await/parallel) on the TEMEN fiber scheduler. `race` is intentionally
// omitted: its result is the first block to finish, non-deterministic for pure-compute blocks.
#[test]
fn spawn_await() {
    run_case("spawn_await", i32_val(42)); // def f [spawn { [+ 40 2] }]; [await $f]
}

#[test]
fn spawn_two() {
    run_case("spawn_two", i32_val(45)); // [+ [await $a] [await $b]] -> 42 + 3
}

#[test]
fn spawn_capture() {
    run_case("spawn_capture", i32_val(42)); // spawn block captures $y=30; +12
}

#[test]
fn spawn_await_twice() {
    run_case("spawn_await_twice", i32_val(42)); // future resolves once, cached; 21+21
}

#[test]
fn parallel_two() {
    run_case("parallel", i32_val(45)); // def [a b] [parallel {…} {…}]; [+ $a $b]
}

#[test]
fn parallel_three() {
    run_case("parallel3", i32_val(42)); // 10 + 20 + 12
}

// ---- jacl #152: the pool size is the host's per-run choice (`JACL_WORKERS`) ----

fn workers_env(n: &str) -> temen_run::RunConfig {
    temen_run::RunConfig { env: vec![format!("JACL_WORKERS={n}").into_bytes()], ..Default::default() }
}

#[test]
fn swap_loses_no_update_across_parallel_workers() {
    // 8 x 2000 swaps on one atom, on 4 workers: `swap` commits with a compare-and-swap and retries
    // a lost race. A get-then-set lost updates here on both backends (as gc_stress_atom did). Taking
    // `$add1` in the loop also registers its signature from every worker at once — the race that
    // faulted the tree-walker (jacl #167).
    for _ in 0..3 {
        let (v, _) = run_case_with("swap_race", &workers_env("4"), None).unwrap_or_else(|e| panic!("{e}"));
        assert_eq!(v, i32_val(16000), "every swap must land");
    }
}

#[test]
fn a_fiber_waiting_on_the_scheduler_lock_strands_no_worker() {
    // jacl_impl#299: a fiber that waits for the scheduler lock parks in temen, and runs only when
    // its own worker re-polls it. That worker may be waiting for the same lock, to file the fiber
    // as blocked. A single wake on unlock that went to the fiber left the lock free and every
    // other waiter asleep: the tree-walker's deadlock, `ThreadFault`, which
    // `swap_loses_no_update_across_parallel_workers` met once in CI. Here the scheduler holds its
    // lock longer (`JACL_SCHED_HOLD`), so `parallel`'s spawns wait behind a holder at once: with
    // the single wake, the first run deadlocked.
    for _ in 0..3 {
        let rt = jacl_runtime_harness::translate_runtime_with(&["JACL_SCHED_HOLD=20000"]);
        let tree = Some(temen_run::Backend::Bytecode);
        let (v, _) = run_case_on(rt, "swap_race", &workers_env("4"), tree)
            .unwrap_or_else(|e| panic!("{e}"));
        assert_eq!(v, i32_val(16000), "every swap must land");
    }
}

#[test]
fn top_level_code_and_procs_share_a_top_level_mut() {
    // jacl #168: top-level code used to keep its own copy of a top-level `mut`, so a proc's `set`
    // never reached a later top-level read (0 here), nor a top-level `set` a proc (0).
    run_case("global_set_by_proc", i32_val(5));
    run_case("global_set_at_top", i32_val(7));
}

#[test]
fn parallel_tasks_setting_different_globals_lose_nothing() {
    // jacl #167: the module globals are one persistent map whose root every `set` replaces. With a
    // plain store, a task writing back a root built before another task's update undid that update —
    // of a *different* global. The root is replaced by compare-and-swap now: 4 tasks x 1000
    // increments of their own global sum to 4000 on 4 workers, on interp and JIT.
    for _ in 0..3 {
        let (v, _) = run_case_with("globals_race", &workers_env("4"), None).unwrap_or_else(|e| panic!("{e}"));
        assert_eq!(v, i32_val(4000), "every global's increments must land");
    }
}

#[test]
fn the_worker_count_comes_from_the_run_not_the_build() {
    // One module, two pool sizes: the answer does not depend on how many workers ran it.
    for n in ["1", "4"] {
        let (v, _) = run_case_with("parallel3", &workers_env(n), None).unwrap_or_else(|e| panic!("N={n}: {e}"));
        assert_eq!(v, i32_val(42), "parallel3 with JACL_WORKERS={n}");
    }

    // ...and the count really is read: with room for no vCPU beyond the root, the default pool (1,
    // which spawns nothing) still runs, while asking for 4 has to spawn and is refused.
    let one_vcpu = |env: Vec<Vec<u8>>| temen_run::RunConfig {
        env,
        limits: temen_run::Limits { spawn: Some(1), ..Default::default() },
        ..Default::default()
    };
    let (v, _) = run_case_with("parallel3", &one_vcpu(vec![]), None).expect("the default pool spawns nothing");
    assert_eq!(v, i32_val(42));
    assert!(
        run_case_with("parallel3", &one_vcpu(workers_env("4").env), None).is_err(),
        "JACL_WORKERS=4 must spawn pool workers, which a one-vCPU quota refuses"
    );
}

// --- Destructuring bind on TEMEN (item 6 slice 3a): retires test_destructure_*.c. Each is the
// native exec test's scenario rephrased to return an i32 so run_diff (interp == JIT) checks it.
#[test]
fn destructure_vec_positional() {
    run_case("destr_vec", i32_val(6)); // def [a b c] [vec 1 2 3]; a+b+c
}

#[test]
fn destructure_wildcard() {
    run_case("destr_wildcard", i32_val(20)); // def [_ b _] [vec 10 20 30]; b
}

#[test]
fn destructure_rest() {
    run_case("destr_rest", i32_val(4)); // def [head ..rest] [vec 1 2 3 4]; head + len(rest)
}

#[test]
fn destructure_named_from_map() {
    run_case("destr_named", i32_val(12)); // def m {x:5,y:7}; def {x,y} $m; x+y
}

#[test]
fn gen_sequential_yields() {
    run_case("gen_sequential", i32_val(6)); // proc with yield 1/2/3, summed over for -> 6
}

// --- Stream operators on TEMEN generators (probe for the test_stream_*/test_collect family).
#[test]
fn stream_collect_len() {
    run_case("stream_collect", i32_val(5)); // [length [collect [upto 5]]]
}

#[test]
fn stream_count() {
    run_case("stream_count", i32_val(7)); // [count [upto 7]]
}

// --- More stream operators on TEMEN (item 6 slice 3a): retires test_stream_transform/filter,
// the take/lines parts of test_stream_seq_ops/test_lines. Each runs on interp AND JIT.
#[test]
fn stream_transform_map() {
    run_case("stream_transform", i32_val(100)); // transform [upto 5] (*10), summed
}

#[test]
fn stream_filter_pred() {
    run_case("stream_filter", i32_val(30)); // filter [upto 10] (>5), summed: 6+7+8+9
}

#[test]
fn stream_take_n() {
    run_case("stream_take", i32_val(3)); // take 3 of [upto 100], summed: 0+1+2
}

#[test]
fn stream_lines_count() {
    run_case("stream_lines", i32_val(3)); // [count [lines "a\nb\nc"]]
}

#[test]
fn stream_first_elem() {
    run_case("stream_first", i32_val(6)); // first of filter([upto 10], >5) -> 6
}

// --- String equality + ordering on TEMEN (item 6 slice 3a): retires test_string_eq_cmp.c.
#[test]
fn string_equal() {
    run_case("string_eq", i32_val(1)); // [== "hello" "hello"] -> true
}

#[test]
fn string_not_equal() {
    run_case("string_neq", i32_val(0)); // [== "abc" "abd"] -> false
}

#[test]
fn string_less_than() {
    run_case("string_lt", i32_val(1)); // [< "abc" "abd"] -> true
}

#[test]
fn string_greater_than() {
    run_case("string_gt", i32_val(1)); // [> "xyz" "abc"] -> true
}

// --- index / slice builtins on TEMEN (item 6 slice 3a): retires test_index_builtin/test_slice_builtin.
#[test]
fn string_index() {
    run_case("string_index", i32_val(1)); // [index "hello" 1] == "e"
}

#[test]
fn string_index_heap() {
    run_case("string_index_heap", i32_val(1)); // [index "hello world" 7] == "o"
}

#[test]
fn vec_index() {
    run_case("vec_index", i32_val(20)); // [index [vec 10 20 30] 1]
}

#[test]
fn string_slice_range() {
    run_case("string_slice", i32_val(1)); // [slice "hello" 1 3] == "el"
}

#[test]
fn string_slice_from() {
    run_case("string_slice_from", i32_val(1)); // [slice "hello" 2] == "llo"
}

// ---- Syntax tour: the full single-file survey the README and AGENTS.md cite as the
// canonical, harness-verified picture of working syntax. Running it here makes that promise
// ("the harness runs it, so it cannot drift from the implementation") a real CI gate. ----

/// Absolute path to the canonical syntax tour.
const TOUR_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/tour.jacl");

/// JACL error flag — bit 61 of a `JaclVal` (mirrors `JACL_FLAG_ERROR` in `runtime/jaclrt.h`).
/// A failed `assert` expands to `panic`, which the TEMEN backend surfaces as an error *value*
/// that auto-returns out of the job (builtins.c `jacl_panic`) — so a tripped assert shows up
/// as an error-tagged return value, not a trap or a nonzero exit.
fn is_jacl_error(v: i64) -> bool {
    (v as u64) & (1u64 << 61) != 0
}

/// This crate's `target/<profile>` dir, which holds its binaries and `libjacl_runtime_harness.a`.
/// A binary's path names it in every cargo layout. The test's own binary does not since cargo 1.100,
/// which runs it from `target/<profile>/build/<crate>/<hash>/out/`, not `target/<profile>/deps/`.
fn target_profile_dir() -> PathBuf {
    Path::new(env!("CARGO_BIN_EXE_jacl_temen"))
        .parent()
        .expect("target/<profile> holds the binaries")
        .to_path_buf()
}

/// The **TEMEN-staged** frontend driver (`jacl_runtime_harness::staged_driver`): a program that
/// defines a `defmacro`, as tour.jacl does, needs it, since macro bodies expand by staging on the
/// TEMEN engine and the plain emit-only `driver()` rejects one with "emit-only build". Cached per
/// test process.
fn staged_driver() -> &'static Path {
    static BIN: OnceLock<PathBuf> = OnceLock::new();
    BIN.get_or_init(|| {
        jacl_runtime_harness::staged_driver(&target_profile_dir()).unwrap_or_else(|e| panic!("{e}"))
    })
    .as_path()
}

/// Emit a `.jacl` *file* through the staged driver's `--file` mode (`JACL_STAGE_ON_TEMEN=1` so
/// macros expand on the TEMEN engine) and link it with the runtime. Returns the linked module
/// and its entry.
fn emit_and_link_file(path: &str) -> (temen_ir::Module, u32) {
    link_program(path, emit_file(path), Vec::new())
}

/// The `.jacl` file at `path`, compiled by the staged driver, unlinked.
fn emit_file(path: &str) -> temen_ir::Module {
    let out = Command::new(staged_driver())
        .env("JACL_STAGE_ON_TEMEN", "1")
        .arg("--file")
        .arg(path)
        .output()
        .expect("run staged emit_jacl --file");
    assert!(
        out.status.success(),
        "staged emit_jacl --file {path} failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    decode_emitted(&out.stdout).unwrap_or_else(|e| panic!("decode {path}: {e}"))
}

/// `program` linked with the runtime and the units in `with` (an extern's C, say), and its entry.
fn link_program(path: &str, program: temen_ir::Module, with: Vec<LinkUnit>) -> (temen_ir::Module, u32) {
    let rt = translate_runtime();
    let mut units = vec![LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() }];
    units.extend(with);
    units.push(LinkUnit {
        module: program,
        exports: vec![("__prog_entry".to_string(), 0)],
        ..Default::default()
    });
    let linked = link(&units).unwrap_or_else(|e| panic!("link {path}: {e:?}"));
    let entry = linked
        .resolve_export("__prog_entry")
        .unwrap_or_else(|| panic!("{path}: entry export missing after link"));
    (linked, entry)
}

/// The capabilities a JACL program's manifest imports, as every harness grants them.
fn jacl_imports() -> temen_run::Imports {
    jacl_runtime_harness::default_imports()
}

/// Emit an arbitrary `.jacl` *file* and run it through the same link → powerbox → interp==jit
/// path as `run_case_full`. Returns the program's returned `JaclVal` and captured stdout.
fn run_jacl_file(path: &str) -> (i64, Vec<u8>) {
    run_jacl_file_with_stdin(path, &[])
}

/// [`run_jacl_file`], with `stdin` as the host's stdin.
fn run_jacl_file_with_stdin(path: &str, stdin: &[u8]) -> (i64, Vec<u8>) {
    let (linked, entry) = emit_and_link_file(path);
    let mut pb = temen_ir::synth_manifest_start(linked, entry, true)
        .unwrap_or_else(|e| panic!("synth_manifest_start {path}: {e}"));
    let _ = jacl_runtime_harness::prune_linked_image(&mut pb, &[])
        .unwrap_or_else(|e| panic!("prune {path}: {e}"));
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports())
        .unwrap_or_else(|e| panic!("instantiate {path}: {e}"));
    let config = temen_run::RunConfig { stdin: stdin.to_vec(), ..Default::default() };
    let run = if stdin.is_empty() {
        inst.run_diff(&config)
            .unwrap_or_else(|e| panic!("run {path}: {e}"))
    } else {
        let caps = [("stdin", temen_run::HostCap::stdin())];
        let bc = inst
            .run_with_caps(temen_run::Backend::Bytecode, &config, &caps)
            .unwrap_or_else(|e| panic!("run {path} (bytecode): {e}"));
        let jit = inst
            .run_with_caps(temen_run::Backend::Jit, &config, &caps)
            .unwrap_or_else(|e| panic!("run {path} (jit): {e}"));
        assert_eq!(bc.outcome, jit.outcome, "{path}: bytecode != jit outcome");
        assert_eq!(bc.stdout, jit.stdout, "{path}: bytecode != jit stdout");
        bc
    };
    let ret = match run.outcome {
        temen_run::Outcome::Returned(ref v) => match v.first() {
            Some(Value::I64(x)) => *x,
            other => panic!("{path}: unexpected returned value {other:?}"),
        },
        temen_run::Outcome::Exited(c) => panic!("{path}: exited({c}) instead of returning"),
    };
    (ret, run.stdout)
}

#[test]
fn a_quoted_wide_literal_survives_macro_staging() {
    // jacl #113. The staged-syntax wire carried AST_LIT_INT as 4 bytes, so a macro body
    // holding a literal past i32 could not be staged at all — `compile_synquote` and
    // `synw_encode` both refused it (correctly: #105 says a literal that does not fit is an
    // error, never a different number). The wire is 8 bytes as of SYNW_VERSION 2.
    //
    // This runs through the *staged* driver, so the whole path is live: compile_synquote ->
    // synw_encode -> the guest -> synrt_decode -> plain-data vec -> synrt_encode -> back. The
    // asserts are inside the program, because a wrong answer here would be a *plausible*
    // number and only a comparison catches it.
    // Both directions of the wire, because they are different code: a macro *argument* goes
    // compiler -> guest (syn_wire's writer, syn_rt's reader) and the *result* comes back
    // guest -> compiler (syn_rt's writer, syn_wire's reader). A zero-argument macro only
    // exercises the return trip — the first version of this test was exactly that, and stayed
    // green with a deliberately truncating argument codec.
    let src = r#"
defmacro wide {} {
  syntax-quote [+ 5000000000 1]
}
defmacro widest {} {
  syntax-quote [- 0 9223372036854775807]
}
defmacro passthru {n} {
  syntax-quote [+ ~n 0]
}
assert [== [wide] 5000000001]
assert [== [widest] -9223372036854775807]
assert [== [passthru 5000000000] 5000000000]
assert [== [passthru 9223372036854775807] 9223372036854775807]
"#;
    let path = std::env::temp_dir().join(format!("jacl_wide_quote_{}.jacl", std::process::id()));
    std::fs::write(&path, src).expect("write fixture");
    let (ret, stdout) = run_jacl_file(path.to_str().unwrap());
    let _ = std::fs::remove_file(&path);
    assert!(
        !is_jacl_error(ret),
        "a quoted wide literal did not survive staging (0x{:016x})",
        ret as u64
    );
    assert!(stdout.is_empty(), "unexpected output: {:?}", String::from_utf8_lossy(&stdout));
}

/// Write `src` to a temp file and run it through the staged driver, as [`run_jacl_file`].
fn run_jacl_source(name: &str, src: &str) -> (i64, Vec<u8>) {
    let path = std::env::temp_dir().join(format!("jacl_{name}_{}.jacl", std::process::id()));
    std::fs::write(&path, src).expect("write fixture");
    let out = run_jacl_file(path.to_str().unwrap());
    let _ = std::fs::remove_file(&path);
    out
}

/// Run `src` through the staged driver, insist it neither fails nor returns an error, and return
/// what it printed.
fn staged_stdout(name: &str, src: &str) -> String {
    let (ret, stdout) = run_jacl_source(name, src);
    let out = String::from_utf8_lossy(&stdout).into_owned();
    assert!(!is_jacl_error(ret), "{name} returned an error (0x{:016x}); printed {out:?}", ret as u64);
    out
}

/// Compile `src` through the staged driver, expecting it to be refused; returns its stderr.
fn staged_emit_error(name: &str, src: &str) -> String {
    let path = std::env::temp_dir().join(format!("jacl_{name}_{}.jacl", std::process::id()));
    std::fs::write(&path, src).expect("write fixture");
    let out = Command::new(staged_driver())
        .env("JACL_STAGE_ON_TEMEN", "1")
        .arg("--file")
        .arg(&path)
        .output()
        .expect("run staged emit_jacl --file");
    let _ = std::fs::remove_file(&path);
    assert!(!out.status.success(), "{name}: expected the compile to fail but it succeeded");
    String::from_utf8_lossy(&out.stderr).into_owned()
}

#[test]
fn a_macro_argument_can_hold_any_expression() {
    // jacl_impl#271. The staged-syntax wire carried six node kinds, so a block holding an
    // interpolated string, a `break`/`continue`/`return` or a spread could not be passed to a
    // macro at all ("staged arg encode failed"). Wire v3 carries every expression kind.
    let src = r#"
defmacro unless {cond body} {
  syntax-quote [if ~cond {} ~body]
}
defmacro sum-all {..xs} {
  syntax-quote [+ ~@xs]
}
proc first-big {xs} {
  for $xs x {
    unless [< $x 100] {
      print "found $x"
      return $x
    }
  }
  -1
}
print [first-big [vec 5 150 7 300]]
mut n 0
while $true {
  set n [+ $n 1]
  unless [< $n 3] { break }
}
print $n
mut odd 0
for [vec 1 2 3 4 5] v {
  unless [== [% $v 2] 1] { continue }
  set odd [+ $odd $v]
}
print $odd
def nums [vec 1 2 3]
print [sum-all ..$nums]
"#;
    // Printed rather than asserted: only a program's last statement decides its result, so a
    // failing top-level `assert` before it goes unnoticed (jacl_impl#273).
    assert_eq!(staged_stdout("macro_any_expression", src), "found 150\n150\n3\n9\n6\n");
}

#[test]
fn a_macro_template_can_build_any_expression() {
    // The same from the other side: `syntax-quote` built only those six kinds, so a template
    // holding an interpolated string or a `break` failed to compile.
    let src = r#"
defmacro say-x {} {
  syntax-quote [print "x is $x"]
}
defmacro stop-when {c} {
  syntax-quote [if ~c { break } {}]
}
def x 7
say-x
mut i 0
while $true {
  set i [+ $i 1]
  stop-when [== $i 4]
}
print $i
"#;
    assert_eq!(staged_stdout("macro_any_template", src), "x is 7\n4\n");
}

#[test]
fn gensyms_from_two_expansions_do_not_collide() {
    // Every staged run numbers its gensyms from zero, so two expansions in one scope both bound
    // `k__0` ("variable 'k__0' already defined in this scope"). The host now names each gensym
    // for the expansion that minted it.
    let src = r#"
defmacro keep {v} {
  syntax-quote [def [gensym "k"] ~v]
}
proc f {} {
  keep 1
  keep 2
  "ok"
}
assert [== [f] "ok"]
"#;
    let (ret, stdout) = run_jacl_source("macro_gensyms", src);
    assert!(!is_jacl_error(ret), "two gensym expansions collided (0x{:016x})", ret as u64);
    assert!(stdout.is_empty(), "unexpected output: {:?}", String::from_utf8_lossy(&stdout));
}

#[test]
fn a_failing_macro_reports_its_message_at_the_call() {
    // A macro that returned an error value trapped its staged run (a MemoryFault, reported only
    // as "TEMEN staging failed (rc=3)"), and so did one that returned a value that is not syntax.
    // The result wire now carries the macro's message, and the error leads with the call's
    // position.
    let err = staged_emit_error(
        "macro_error",
        "defmacro picky {x} {\n  error \"picky wants a block\"\n}\npicky 5\n",
    );
    assert!(err.contains("4:1: macro 'picky': picky wants a block"), "unexpected error: {err}");
    let err = staged_emit_error("macro_not_syntax", "defmacro answer {} {\n  42\n}\nanswer\n");
    assert!(
        err.contains("4:1: macro 'answer': the macro returned a value that is not syntax"),
        "unexpected error: {err}"
    );
}

#[test]
fn an_error_inside_a_macro_argument_points_at_its_line() {
    // The wire carried no positions, so every node that crossed a macro came back at 0:0, and a
    // type error in the caller's own code inside a macro call read `type error: 0:0`.
    let err = staged_emit_error(
        "macro_arg_position",
        "defmacro unless {cond body} {\n  syntax-quote [if ~cond {} ~body]\n}\n\
         unless [== 1 2] {\n  def i32 n \"not a number\"\n}\n",
    );
    assert!(err.contains("type error: 5:"), "unexpected error: {err}");
}

// The syntax builtins (jacl_impl#271 item 4): a staged macro body can look at its arguments and
// build syntax, not only fill in a template.

#[test]
fn a_macro_reads_a_block_of_names() {
    // `syntax-commands`, `syntax-head`, `syntax-args`, `make-syntax "command"` / `"lit-int"`.
    let src = r#"
defmacro enum {names} {
  mut heads [vec]
  mut vals [vec]
  for [syntax-commands $names] i c {
    if [> [vec-len [syntax-args $c]] 0] {
      syntax-error "enum: expected a bare name" $c
    }
    set heads [vec-push $heads [syntax-head $c]]
    set vals [vec-push $vals [make-syntax "lit-int" $i]]
  }
  def pattern [make-syntax "command" [vec-get $heads 0] [vec-slice $heads 1 [vec-len $heads]]]
  def values [make-syntax "command" [make-syntax "lit-string" "vec"] $vals]
  syntax-quote [def ~pattern ~values]
}
enum {red, green, blue}
print "$red $green $blue"
"#;
    assert_eq!(staged_stdout("macro_enum", src), "0 1 2\n");
}

#[test]
fn a_macro_expands_into_itself() {
    // `cond` peels one clause and leaves the rest to a smaller `cond`, which the expander expands
    // in turn: recursion through re-expansion, no helper procs. `syntax-kind` tells a test from
    // the `else` word; `make-syntax "block"` builds the rest.
    let src = r#"
defmacro cond {clauses} {
  def cs [syntax-commands $clauses]
  def test [syntax-head [vec-get $cs 0]]
  def body [vec-get [syntax-args [vec-get $cs 0]] 0]
  def rest [make-syntax "block" [vec-slice $cs 1 [vec-len $cs]]]
  if [== [syntax-kind $test] "lit-string"] {
    $body
  } elif [== [vec-len $cs] 1] {
    syntax-quote [if ~test ~body]
  } else {
    syntax-quote [if ~test ~body { cond ~rest }]
  }
}
proc sign {x} {
  cond {
    [> $x 0] { "positive" }
    [< $x 0] { "negative" }
    else { "zero" }
  }
}
print [sign 5]
print [sign -3]
print [sign 0]
"#;
    assert_eq!(staged_stdout("macro_cond", src), "positive\nnegative\nzero\n");
}

#[test]
fn a_macro_names_its_arguments() {
    // `syntax-datum` of a var-ref is its name; `make-syntax "interp-string"` builds the string.
    let src = r#"
defmacro show {..vars} {
  mut segs [vec]
  for $vars v {
    if [!= [syntax-kind $v] "var-ref"] {
      syntax-error "show: expected a variable" $v
    }
    def name [syntax-datum $v]
    def sep [if [== [vec-len $segs] 0] { "" } else { " " }]
    set segs [vec-push $segs [make-syntax "lit-string" "$sep$name="]]
    set segs [vec-push $segs $v]
  }
  def msg [make-syntax "interp-string" $segs]
  syntax-quote [print ~msg]
}
def user "ada"
def count 3
show $user $count
"#;
    assert_eq!(staged_stdout("macro_show", src), "user=ada count=3\n");
}

#[test]
fn staged_macro_capture_hygiene_and_caching() {
    // #271 item 5 (compile once per macro across repeated invocations) & item 6 (capture hygiene:
    // macro-introduced bindings get per-expansion scope marks and do not capture caller bindings
    // of the same spelling, nor get mutated by/mutate caller bindings).
    let src = r#"
defmacro add-tmp {x} {
  syntax-quote {
    def tmp 1
    + $tmp ~x
  }
}
defmacro bump-acc {x} {
  syntax-quote {
    mut acc 10
    set acc [+ $acc ~x]
    $acc
  }
}
proc run-hygiene {} {
  def tmp 100
  mut acc 50
  def a [add-tmp $tmp]
  def b [add-tmp $tmp]
  def c [bump-acc $acc]
  def d [bump-acc $acc]
  print "$a $b $c $d $tmp $acc"
}
run-hygiene
"#;
    assert_eq!(
        staged_stdout("macro_hygiene", src),
        "101 101 60 60 100 50\n"
    );
}

#[test]
fn staged_macro_caret_allows_anaphoric_capture() {
    // #271 item 6: `^name` (`is_caret`) forces scope_mark 0 so intentional anaphoric macros
    // still expose a binding to caller-supplied expressions.
    let src = r#"
defmacro alet {val body} {
  syntax-quote {
    def ^it ~val
    ~body
  }
}
proc run-anaphoric {} {
  print [alet 21 { * $it 2 }]
}
run-anaphoric
"#;
    assert_eq!(staged_stdout("macro_caret", src), "42\n");
}

#[test]
fn a_macro_quotes_its_argument() {
    // `syntax-str` writes the argument as the frontend's pretty-printer does.
    let src = r#"
defmacro dbg {expr} {
  def label [make-syntax "lit-string" [concat [syntax-str $expr] " = "]]
  syntax-quote [print [concat ~label [to-string ~expr]]]
}
def a 5
def b 3
dbg [+ $a [* $b 2]]
"#;
    assert_eq!(staged_stdout("macro_dbg", src), "[+ $a [* $b 2]] = 11\n");
}

#[test]
fn make_syntax_builds_commands_the_compiler_recognizes() {
    // A command built with `make-syntax` has no head id until the host gives it the parser's, and
    // codegen dispatches `if` on it. A bare `[gensym]` outside a template mints a name too.
    let src = r#"
defmacro my-unless {c b} {
  make-syntax "command" [make-syntax "lit-string" "if"] [vec $c [make-syntax "block" [vec]] $b]
}
defmacro swap {a b} {
  def t [gensym "t"]
  def ra [make-syntax "var-ref" [syntax-datum $a]]
  def rb [make-syntax "var-ref" [syntax-datum $b]]
  syntax-quote {
    def ~t ~ra
    set ~a ~rb
    set ~b ~t
  }
}
mut hit 0
my-unless [== 1 2] { set hit 5 }
mut x 1
mut y 2
swap x y
print "$hit $x $y"
"#;
    assert_eq!(staged_stdout("macro_make_syntax", src), "5 2 1\n");
}

#[test]
fn syntax_pos_says_where_an_argument_is() {
    // An argument's own line; a node the macro made has the call's — in a macro with no
    // parameters too, whose (native) run reads the argument wire only when asked.
    let src = "defmacro line-of {x} {\n  make-syntax \"lit-int\" [map-get [syntax-pos $x] line]\n}\n\
               defmacro here {} {\n  def n [make-syntax \"lit-int\" 0]\n  make-syntax \"lit-int\" [map-get [syntax-pos $n] line]\n}\n\
               print [line-of foo]\n\
               def z 1\n\
               print [line-of $z]\n\
               print [here]\n";
    assert_eq!(staged_stdout("macro_pos", src), "8\n10\n11\n");
}

#[test]
fn syntax_error_is_reported_at_the_node_it_names() {
    // The error leaves the body early (it is not its last statement), and is reported at the
    // argument it names rather than at the call.
    let err = staged_emit_error(
        "macro_syntax_error",
        "defmacro only-ints {x} {\n  if [!= [syntax-kind $x] \"lit-int\"] {\n    syntax-error \"expected an integer literal\" $x\n  }\n  $x\n}\n\
         print [only-ints 1]\n\
         print [only-ints \"two\"]\n",
    );
    assert!(err.contains("8:18: macro 'only-ints': expected an integer literal"), "unexpected error: {err}");
    // Inside a loop, in `enum`; and a builtin given the wrong kind of value fails the macro.
    let err = staged_emit_error(
        "macro_enum_error",
        "defmacro first {xs} {\n  for [syntax-commands $xs] c {\n    if [> [vec-len [syntax-args $c]] 0] { syntax-error \"a bare name\" $c }\n  }\n  make-syntax \"lit-int\" 1\n}\n\
         first {a, [b 1], c}\n",
    );
    assert!(err.contains("7:11: macro 'first': a bare name"), "unexpected error: {err}");
    let err = staged_emit_error("macro_builtin_misuse", "defmacro h {x} {\n  syntax-head $x\n}\nh 5\n");
    assert!(err.contains("4:1: macro 'h': syntax-head: not a command"), "unexpected error: {err}");
}

const READ_LINE_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/read_line.jacl");

#[test]
fn read_line_reads_the_host_stdin_a_line_at_a_time() {
    // The last line has no newline and still counts; a CRLF line loses its CR; an empty line is
    // an empty string, not the end.
    let (ret, stdout) = run_jacl_file_with_stdin(READ_LINE_JACL, b"hello\r\n\nworld");
    assert!(!is_jacl_error(ret), "read_line.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "1: hello\n2: \n3: world\nlines: 3\n");
}

/// A lazy stdin source over `lines` (temen#2019): "nothing yet" at first and until the next line
/// comes, so a reader always waits at least once; the end once the sender is gone.
fn lazy_stdin(lines: std::sync::mpsc::Receiver<Vec<u8>>) -> temen_run::StdinSource {
    let mut first = true;
    temen_run::StdinSource::new(move || {
        if std::mem::take(&mut first) {
            return None;
        }
        match lines.try_recv() {
            Ok(line) => Some(line),
            Err(std::sync::mpsc::TryRecvError::Empty) => None,
            Err(std::sync::mpsc::TryRecvError::Disconnected) => Some(Vec::new()),
        }
    })
}

#[test]
fn read_line_waits_on_the_stdin_bell() {
    // jacl_impl#270: with the host's stdin answering "nothing yet" and its bell granted as
    // `stdin.bell` (unir decision #259.1), `read-line` waits on the bell, which the host rings as
    // each line comes, rather than reading stdin every 10 ms.
    use jacl_runtime_harness::bell;
    use std::sync::Arc;
    let (linked, entry) = emit_and_link_file(READ_LINE_JACL);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let bell: Arc<bell::Bell> = Arc::default();
        let (tx, rx) = std::sync::mpsc::channel();
        let typist = {
            let bell = Arc::clone(&bell);
            std::thread::spawn(move || {
                for line in ["hello\r\n", "\n", "world"] {
                    std::thread::sleep(std::time::Duration::from_millis(20));
                    let _ = tx.send(line.as_bytes().to_vec());
                    bell::ring(&bell);
                }
                drop(tx);
                bell::ring(&bell);
            })
        };
        let cfg = temen_run::RunConfig { stdin_source: Some(lazy_stdin(rx)), ..Default::default() };
        let caps = [("stdin", temen_run::HostCap::stdin()), ("stdin.bell", bell::capability(&bell))];
        let run = inst
            .run_with_caps(backend, &cfg, &caps)
            .unwrap_or_else(|e| panic!("run read_line.jacl on {backend:?}: {e}"));
        typist.join().expect("the typist");
        assert_eq!(String::from_utf8_lossy(&run.stdout), "1: hello\n2: \n3: world\nlines: 3\n", "{backend:?}");
        assert!(bell::waited(&bell), "{backend:?}: read-line read stdin again instead of waiting on its bell");
    }
}

const CANCEL_WAITS_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/cancel_waits.jacl");

#[test]
fn a_cancel_ends_a_tasks_wait_at_once() {
    // jacl_impl#270: `sleep` waits once, to its deadline, and `read-line` on the host's stdin bell
    // until the host rings it, so a cancel must wake each (sched.c's job_request): before, each
    // looked again every slice (1 ms, 10 ms). Neither ends by itself; a run that hangs fails at the
    // limit rather than holding the suite. With one worker the tasks reach their waits before the
    // program's own sleep is re-polled, so the read is waiting on the bell when it is cancelled.
    use jacl_runtime_harness::bell;
    use std::sync::Arc;
    let (linked, entry) = emit_and_link_file(CANCEL_WAITS_JACL);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let pb = pb.clone();
        let (done, finished) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
            let bell: Arc<bell::Bell> = Arc::default();
            let (_never, rx) = std::sync::mpsc::channel();
            let cfg = temen_run::RunConfig { stdin_source: Some(lazy_stdin(rx)), ..Default::default() };
            let caps = [("stdin", temen_run::HostCap::stdin()), ("stdin.bell", bell::capability(&bell))];
            let run = inst
                .run_with_caps(backend, &cfg, &caps)
                .map(|run| run.stdout)
                .map_err(|e| e.to_string());
            let _ = done.send((run, bell::waited(&bell)));
        });
        let (run, waited) = finished
            .recv_timeout(std::time::Duration::from_secs(120))
            .unwrap_or_else(|_| panic!("{backend:?}: a cancelled task's wait never ended"));
        let out = run.unwrap_or_else(|e| panic!("run cancel_waits.jacl on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&out), "cancelled\ncancelled\n", "{backend:?}");
        assert!(waited, "{backend:?}: the read never waited on the bell, so its cancel was not tested");
    }
}

const BYTE_LENGTH_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/byte_length.jacl");

#[test]
fn byte_length_counts_a_strings_bytes() {
    // #194: the TEMEN codegen had no entry for `byte-length`. "é" is two bytes; a non-string is
    // an error value.
    let (ret, stdout) = run_jacl_file(BYTE_LENGTH_JACL);
    assert!(!is_jacl_error(ret), "byte_length.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "5\n6\n0\ntrue\n");
}

const GRAPHEME_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/grapheme.jacl");

#[test]
fn grapheme_length_index_and_slice() {
    // #199: length, index and slice count UAX #29 grapheme clusters while byte-length counts bytes.
    let (ret, stdout) = run_jacl_file(GRAPHEME_JACL);
    assert!(!is_jacl_error(ret), "grapheme.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "5\n6\né\néll\n");
}

const CONCAT_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/concat.jacl");

#[test]
fn concat_joins_a_non_string_as_its_string_form() {
    // #193: an integer among `concat`'s arguments was read as a string pointer, and the run
    // faulted or hung.
    let (ret, stdout) = run_jacl_file(CONCAT_JACL);
    assert!(!is_jacl_error(ret), "concat.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "[0] connected\na1truenilb\nxy\n");
}

const STRING_OPS_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/string_ops.jacl");

#[test]
fn string_search_split_replace_and_variadic_concat() {
    // #261 + #336: find (grapheme offsets), split, replace, starts-with?, ends-with?, and
    // variadic concat (0..N args, single-alloc chunks) across interpreter and JIT.
    let (ret, stdout) = run_jacl_file(STRING_OPS_JACL);
    assert!(!is_jacl_error(ret), "string_ops.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "ok\n");
}

const EARLY_RETURN_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/early_return.jacl");

#[test]
fn return_leaves_the_proc_from_anywhere_in_it() {
    // #192: a `return` nested in an if or a loop evaluated to its value and the proc went on;
    // and the parser read a line after an else-less `if` that starts with `+` as part of it.
    let (ret, stdout) = run_jacl_file(EARLY_RETURN_JACL);
    assert!(!is_jacl_error(ret), "early_return.jacl failed (0x{:016x})", ret as u64);
    assert_eq!(String::from_utf8_lossy(&stdout), "10\n6\n300\nnil\nfell through\n11\n8\n");
}

const CHANNELS_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/channels.jacl");

#[test]
fn channels_run_on_temen() {
    // Byte channels on Unir edges (docs/UNIR_CHANNELS.md, theSherwood/unir#18): round trips,
    // partial reads, frame splitting, end of stream, a writer and a reader parking on a
    // two-frame ring across two jobs, both closes, and bad arguments. Self-checking like the
    // tour: a failed assert returns an error value. `run_diff` enforces interp == jit.
    let (ret, stdout) = run_jacl_file(CHANNELS_JACL);
    assert!(
        !is_jacl_error(ret),
        "channels.jacl returned a JACL error (0x{:016x}); stdout: {:?}",
        ret as u64,
        String::from_utf8_lossy(&stdout)
    );
}

#[test]
fn shell_out_runs_when_exec_is_granted() {
    // `!cmd` resolves the `exec` capability by name; ungranted it is a catchable error value, by
    // design (a subprocess is pure host authority). test/jacl/io_pipe_to_file.jacl shells out to
    // `echo`, so it only passes with that grant (jacl #171) — here temen-run's real `host_exec`
    // backend, attenuated to `echo`, on the tree-walker and the JIT, against the file's own
    // `# expect:` lines.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/io_pipe_to_file.jacl");
    let src = std::fs::read_to_string(path).expect("read io_pipe_to_file.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (linked, entry) = emit_and_link_file(path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let caps = [("exec", temen_run::exec::host_exec(&["echo"]))];
        let run = inst
            .run_with_caps(backend, &temen_run::RunConfig::default(), &caps)
            .unwrap_or_else(|e| panic!("run io_pipe_to_file on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&run.stdout), want, "{backend:?}");
    }
    // ...and ungranted, the shell-out is the catchable error the program then prints.
    let run = inst.run_with_caps(temen_run::Backend::Jit, &temen_run::RunConfig::default(), &[]).expect("run");
    assert!(String::from_utf8_lossy(&run.stdout).starts_with("<error"), "an ungranted `!cmd` is an error value");
}

#[test]
fn a_bracketed_shell_command_is_a_value() {
    // #273: `[!cmd …]` parsed as a command named `!` ("unsupported command head '!'"), though
    // SYNTAX.md shows `def files [!ls -la]`. It is now the node `!cmd …` is in command mode.
    let path = std::env::temp_dir().join(format!("jacl_bracket_shell_{}.jacl", std::process::id()));
    std::fs::write(&path, "def out [!echo hi there]\nprint \"<$out>\"\nprint [!echo again]\n")
        .expect("write fixture");
    let (linked, entry) = emit_and_link_file(path.to_str().unwrap());
    let _ = std::fs::remove_file(&path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    let caps = [("exec", temen_run::exec::host_exec(&["echo"]))];
    let run = inst
        .run_with_caps(temen_run::Backend::Jit, &temen_run::RunConfig::default(), &caps)
        .expect("run");
    assert_eq!(String::from_utf8_lossy(&run.stdout), "<hi there\n>\nagain\n\n");
}

#[test]
fn a_shell_argument_is_one_word() {
    // #277: shell arguments lexed as JACL tokens, so `-la` reached echo as `-` and `la`, `/usr/bin`
    // as four pieces, and `--color=auto` did not lex. Now whitespace separates words; a quoted run
    // joins one; `$name` alone is its value and with text around it interpolates; `..$xs` spreads
    // (it did not compile: no shell argument spread had a lowering); a value that is not a string
    // is passed as its text. A plain integer (`-1`) lexes as the number, for a JACL stage, and
    // reaches a host command as written; `0755` and `1.10`, which would not print back so, stay text.
    let path = std::env::temp_dir().join(format!("jacl_shell_words_{}.jacl", std::process::id()));
    std::fs::write(
        &path,
        "def dir \"/tmp\"\n\
         def args [vec p q]\n\
         def n 7\n\
         print [!echo -n -la /usr/bin ../x x.y *.jacl --color=auto a=b -1 0755 1.10]\n\
         print [!echo -n --msg=\"hi there\" $dir/sub ..$args $n file[0-9].txt {a,b}]\n",
    )
    .expect("write fixture");
    let (linked, entry) = emit_and_link_file(path.to_str().unwrap());
    let _ = std::fs::remove_file(&path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    let caps = [("exec", temen_run::exec::host_exec(&["echo"]))];
    let run = inst
        .run_with_caps(temen_run::Backend::Jit, &temen_run::RunConfig::default(), &caps)
        .expect("run");
    assert_eq!(
        String::from_utf8_lossy(&run.stdout),
        "-la /usr/bin ../x x.y *.jacl --color=auto a=b -1 0755 1.10\n\
         --msg=hi there /tmp/sub p q 7 file[0-9].txt {a,b}\n"
    );
}

#[test]
fn a_closure_called_with_the_wrong_number_of_arguments_is_an_error() {
    // #281: an indirect call checked only that the callee was a closure, so a wrong argument count
    // reached call_indirect, and the guest was killed (IndirectCallType). A closure now records how
    // many parameters it takes, and a call that does not match is a catchable error.
    let out = staged_stdout(
        "closure_arity",
        "proc add3 {a, b, c} { + [+ $a $b] $c }\n\
         def f $add3\n\
         print [f 1 2 3]\n\
         print [$f 1]\n\
         def g [\\ {x} { * $x 2 }]\n\
         print [g 3 4]\n\
         print [error? [g 3 4]]\n\
         print [collect [transform [vec 1] [\\ {a b} { + $a $b }]]]\n",
    );
    assert_eq!(
        out,
        "6\n<error: proc 'f' expects 3 arguments but got 1>\n\
         <error: proc 'g' expects 1 argument but got 2>\ntrue\n\
         [vec \"closure expects 2 arguments but got 1\"]\n"
    );
}

#[test]
fn a_closure_rest_parameter_collects_the_rest() {
    // #280: `[\ {a, ..rest} …]` bound `..` and `rest` as two parameters, so a call with any other
    // count trapped, and a variadic proc used as a value did too. A closure whose last parameter
    // collects the rest takes its arguments packed in one vector.
    let out = staged_stdout(
        "closure_rest",
        "def r [\\ {a, ..rest} { vec-len $rest }]\n\
         print [r 1 2 3]\n\
         print [r 1]\n\
         print [r]\n\
         def p [proc {a, ..rest} { vec-len $rest }]\n\
         print [p 1 2 3]\n\
         def all [\\ {..xs} { vec-len $xs }]\n\
         print [all]\n\
         print [collect [transform [vec 7 8] $all]]\n\
         proc lg {l, ..m} { vec-len $m }\n\
         def h $lg\n\
         print [h 1 2 3]\n",
    );
    assert_eq!(
        out,
        "2\n0\n<error: proc 'r' expects at least 1 argument but got 0>\n2\n0\n[vec 1 1]\n2\n"
    );
}

#[test]
fn a_destructuring_dotdot_binds_the_other_fields() {
    // #280: `def {..} $p` and `def {x, ..} $p` failed to compile ("binding form needs a name and a
    // value"), and `def {x, ..rest} $p` sliced a struct as a vector. A bare `..` binds every field
    // of a struct whose type is known at compile time; `..rest` collects a struct's or a map's
    // other fields into a map, and a vector's other elements into a vector.
    let out = staged_stdout(
        "dotdot_destructure",
        "struct P {i32 x, i32 y, i32 z}\n\
         proc a {} { def p [P x 1 y 2 z 3]; def {..} $p; + [+ $x $y] $z }\n\
         print [a]\n\
         proc b {} { def p [P x 1 y 2 z 3]; def {y, ..} $p; + $x $y }\n\
         print [b]\n\
         proc c {P q} { def {..} $q; $z }\n\
         print [c [P x 7 y 8 z 9]]\n\
         def p [P x 1 y 2 z 3]\n\
         def {x, ..rest} $p\n\
         print [map-get $rest y]\n\
         print [map-has $rest x]\n\
         def {a, ..others} [map a 1 b 2]\n\
         print [map-has $others b]\n\
         def {h, ..t} [vec 1 2 3]\n\
         print $t\n",
    );
    assert_eq!(out, "6\n3\n9\n2\nfalse\ntrue\n[vec 2 3]\n");
    let err = staged_emit_error("dotdot_unknown", "def ps [vec 1]\ndef {..} [vec-get $ps 0]\n");
    assert!(err.contains("struct type is known at compile time"), "{err}");
}

#[test]
fn a_destructuring_dotdot_takes_the_struct_the_typer_infers() {
    // #280: `def {..}` found its struct only in a constructor or a binding codegen had watched being
    // made, so a global struct read in a proc, a proc's typed return, and a loop over a vec of
    // structs failed to compile. It takes the struct the typer infers. A vec literal of one struct
    // carries that element type, and a `def` keeps it; a `mut` does not (it may be set to any vec),
    // nor does a pushed copy. The names `..` binds are the typer's too, so the field `x` is an i32
    // here even where an outer `x` is a str.
    let out = staged_stdout(
        "dotdot_typer",
        "struct P {i32 x, i32 y}\n\
         struct Q {P at, i32 tag}\n\
         def p [P x 1 y 2]\n\
         proc show {} { def {..} $p; + $x $y }\n\
         print [show]\n\
         proc origin {} P { P x 5 y 6 }\n\
         def {..} [origin]\n\
         print [+ $x $y]\n\
         def ps [[Arr P] [P x 10 y 20] [P x 30 y 40]]\n\
         for $ps q { def {..} $q; print [+ $x $y] }\n\
         def {..} [Q at [P x 3 y 4] tag 9]\n\
         def {..} $at\n\
         print \"$tag $x $y\"\n",
    );
    assert_eq!(out, "3\n11\n30\n70\n9 3 4\n");
    let out = staged_stdout(
        "dotdot_shadow",
        "struct P {i32 x, i32 y}\ndef str x outer\ndef {..} [P x 7 y 8]\ndef i32 w $x\nprint $w\n",
    );
    assert_eq!(out, "7\n");
    for (name, src) in [
        ("dotdot_mut", "mut ms [vec 1]\nfor $ms q { def {..} $q }\n"),
        ("dotdot_pushed", "def ps [vec 1]\nfor [vec-push $ps 9] q { def {..} $q }\n"),
    ] {
        let err = staged_emit_error(name, &format!("struct P {{i32 x, i32 y}}\n{src}"));
        assert!(err.contains("struct type is known at compile time"), "{name}: {err}");
    }
}

/// `# expect-error:` programs in `test/jacl` that do not yet fail with their message on TEMEN
/// (#281): burned down to zero once the typer enforces every rule.
const EXPECT_ERROR_BURN_DOWN: &[&str] = &[];

/// How `path` fails: `Ok` when its compile error, or the uncaught error that ends its run, carries
/// `want`; else what happened instead.
fn expect_error_outcome(path: &Path, want: &str, rt: &temen_llvm::Translated) -> Result<(), String> {
    let out = Command::new(staged_driver())
        .env("JACL_STAGE_ON_TEMEN", "1")
        .arg("--file")
        .arg(path)
        .output()
        .expect("run staged emit_jacl --file");
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).into_owned();
        if err.contains(want) {
            return Ok(());
        }
        return Err(format!("its compile failed with {:?}", err.lines().next().unwrap_or("")));
    }
    let program = decode_emitted(&out.stdout).map_err(|e| format!("decode: {e}"))?;
    let linked = link(&[
        LinkUnit { module: rt.module.clone(), exports: rt.exports.clone(), ..Default::default() },
        LinkUnit { module: program, exports: vec![("__prog_entry".to_string(), 0)], ..Default::default() },
    ])
    .map_err(|e| format!("link: {e:?}"))?;
    let entry = linked.resolve_export("__prog_entry").ok_or("no entry after link")?;
    let pb = temen_ir::synth_manifest_start(linked, entry, true).map_err(|e| e.to_string())?;
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).map_err(|e| e.to_string())?;
    let mut config = temen_run::RunConfig::default();
    config.limits.fuel = Some(4_000_000_000);
    let run = match inst.run_with_caps(temen_run::Backend::Jit, &config, &[]) {
        Ok(r) => r,
        Err(e) => {
            let msg = e.to_string();
            if msg.contains(want) {
                return Ok(());
            }
            return Err(format!("its run stopped: {msg}"));
        }
    };
    let stdout = String::from_utf8_lossy(&run.stdout);
    match stdout.lines().filter(|l| l.starts_with("<error")).last() {
        Some(l) if l.contains(want) => Ok(()),
        Some(l) => Err(format!("it ended in {l}")),
        None => Err("it ran without an error".into()),
    }
}

#[test]
fn every_expect_error_program_fails_with_its_message() {
    // #281: the legacy compiler ran as emit_jacl's error oracle, and with it gone 68 of these
    // programs compiled, and most ran, with nothing checking. Each must now fail, at compile or at
    // run time, with the text its `# expect-error:` line gives, or be on EXPECT_ERROR_BURN_DOWN.
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl");
    let mut cases: Vec<(String, PathBuf, String)> = std::fs::read_dir(dir)
        .expect("read test/jacl")
        .filter_map(|e| {
            let path = e.ok()?.path();
            if path.extension()?.to_str()? != "jacl" {
                return None;
            }
            let src = std::fs::read_to_string(&path).ok()?;
            let want = src.lines().find_map(|l| l.strip_prefix("# expect-error:"))?.trim().to_string();
            Some((path.file_stem()?.to_str()?.to_string(), path, want))
        })
        .collect();
    cases.sort();
    let rt = translate_runtime();
    let mut wrong = Vec::new();
    for (name, path, want) in &cases {
        let listed = EXPECT_ERROR_BURN_DOWN.contains(&name.as_str());
        match expect_error_outcome(path, want, &rt) {
            Ok(()) if listed => wrong.push(format!("{name}: fails as expected now; take it off the list")),
            Err(e) if !listed => wrong.push(format!("{name}: expected an error with {want:?}, but {e}")),
            _ => {}
        }
    }
    assert!(wrong.is_empty(), "{} of {} programs:\n{}", wrong.len(), cases.len(), wrong.join("\n"));
}

#[test]
fn clock_reads_the_granted_clock() {
    // `[clock]` (runtime/clockcap.c) is the granted "clock" capability's op 0: the host's time in
    // nanoseconds, which the file reads from a clock that starts at 2^40 and moves 2 ms a read, on
    // the tree-walker and the JIT, against its own `# expect:` lines (theSherwood/unir#106: a job
    // stamps what it writes on the clock the host stamps frames with).
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/clock.jacl");
    let src = std::fs::read_to_string(path).expect("read clock.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (linked, entry) = emit_and_link_file(path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    let clock = || {
        let next = std::sync::atomic::AtomicI64::new(1 << 40);
        jacl_runtime_harness::host_cap(move |_, _, _| {
            next.fetch_add(2_000_000, std::sync::atomic::Ordering::Relaxed)
        })
    };
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let run = inst
            .run_with_caps(backend, &temen_run::RunConfig::default(), &[("clock", clock())])
            .unwrap_or_else(|e| panic!("run clock.jacl on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&run.stdout), want, "{backend:?}");
    }
    // ...and ungranted, it is an error the program sees.
    let run = inst.run_with_caps(temen_run::Backend::Jit, &temen_run::RunConfig::default(), &[]).expect("run");
    assert_eq!(String::from_utf8_lossy(&run.stdout), "no clock\n", "an ungranted `[clock]` is an error value");
}

#[test]
fn entropy_reads_the_granted_entropy() {
    // `[entropy]` (runtime/entropycap.c, #300) is the granted "entropy" capability's op 0: 64
    // random bits, which the file reads from an entropy that counts up from 0x0123456789abcdef, on
    // the tree-walker and the JIT, against its own `# expect:` lines (a replica's source, unir
    // §9.3, is drawn from it: theSherwood/nisaba#48).
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/entropy.jacl");
    let src = std::fs::read_to_string(path).expect("read entropy.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (linked, entry) = emit_and_link_file(path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    let entropy = || {
        let next = std::sync::atomic::AtomicI64::new(0x0123_4567_89ab_cdef);
        jacl_runtime_harness::host_cap(move |_, _, _| {
            next.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
        })
    };
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let run = inst
            .run_with_caps(backend, &temen_run::RunConfig::default(), &[("entropy", entropy())])
            .unwrap_or_else(|e| panic!("run entropy.jacl on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&run.stdout), want, "{backend:?}");
    }
    // ...and ungranted, it is an error the program sees.
    let run = inst.run_with_caps(temen_run::Backend::Jit, &temen_run::RunConfig::default(), &[]).expect("run");
    assert_eq!(String::from_utf8_lossy(&run.stdout), "no entropy\n", "an ungranted `[entropy]` is an error value");
}

#[test]
fn file_info_tells_a_files_size_and_kind() {
    // `[file-info PATH]` (runtime/io.c, runtime/fscap.c; #244): on the guest VFS, and through a
    // granted `fs`, the capability's stat over a real directory, on the tree-walker and the JIT,
    // against the file's own `# expect:` lines.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/io_file_info.jacl");
    let src = std::fs::read_to_string(path).expect("read io_file_info.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (linked, entry) = emit_and_link_file(path);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    let dir = std::env::temp_dir().join(format!("jacl_file_info_{}", std::process::id()));
    std::fs::create_dir_all(dir.join("tmp")).expect("a scratch directory");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        for granted in [false, true] {
            let caps: Vec<(&str, temen_run::HostCap)> = match granted {
                true => vec![("fs", temen_run::fs::host_fs(dir.clone()))],
                false => vec![],
            };
            let run = inst
                .run_with_caps(backend, &temen_run::RunConfig::default(), &caps)
                .unwrap_or_else(|e| panic!("run io_file_info on {backend:?}: {e}"));
            assert_eq!(String::from_utf8_lossy(&run.stdout), want, "{backend:?}, fs granted: {granted}");
        }
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn an_extern_crosses_the_c_abi_in_its_declared_widths() {
    // #290: an `extern`'s scalars and its result cross in their declared widths, so an i64 or a u64
    // keeps its high half and a u32 or u64 at the top of its range is not negative, beside pointers
    // into JACL buffers. `buf_extern_c.jacl` calls the C catalog (`extern_catalog.c`) with each.
    // Its own `# expect:` lines, on the tree-walker, the bytecode engine and the JIT.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/buf_extern_c.jacl");
    let src = std::fs::read_to_string(path).expect("read buf_extern_c.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let cat = jacl_runtime_harness::translate_catalog();
    let catalog = LinkUnit { module: cat.module, exports: cat.exports, ..Default::default() };
    let (linked, entry) = link_program(path, emit_file(path), vec![catalog]);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    // `Backend::Bytecode` falls back to the tree-walker for a module outside its subset.
    assert!(
        temen_bytecode::compile_module(&pb).is_ok(),
        "buf_extern_c is outside the bytecode engine's subset, so its bytecode run would be a tree-walk"
    );
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .unwrap_or_else(|e| panic!("run buf_extern_c on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&run.stdout), want, "{backend:?}");
    }
}

#[test]
fn a_raw_tree_that_cannot_overflow_ends_in_no_branch() {
    // #290: a raw binding's tree ends in a branch out on overflow, unless none of its ops could
    // set the overflow bit (`emit_sticky_branch`). A literal, a raw read and a wrapping op can't,
    // so `typed_raw_no_dead_branch.jacl`, all raw bindings of those, emits no branch at all. main's
    // codegen emitted six, one for each of its raw trees.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/typed_raw_no_dead_branch.jacl");
    let m = emit_file(path);
    let branches = m
        .funcs
        .iter()
        .flat_map(|f| &f.blocks)
        .filter(|b| matches!(b.term, temen_ir::Terminator::BrIf { .. }))
        .count();
    assert_eq!(branches, 0, "typed_raw_no_dead_branch.jacl's conditional branches");
}

#[test]
fn a_program_object_exports_its_entry() {
    // #290: an application's linker (temen-link) binds the `__jacl_entry` its own code imports to
    // the export of that name in the program's object, so the object names its entry, func 0, in
    // the binary form and the text form alike.
    let object = decode_emitted(&emit("bind_read")).expect("decode the object");
    let text = temen_text::parse_module(&emit_text("bind_read")).expect("parse the text");
    for (form, m) in [("object", &object), ("text", &text)] {
        let exports: Vec<_> = m.exports.iter().map(|e| (e.name.as_str(), e.func)).collect();
        assert_eq!(exports, [("__jacl_entry", 0)], "the {form}'s exports");
    }
}

#[test]
fn a_binding_captures_an_error_in_a_nested_block() {
    // A `def` binds an error in a loop's body or a branch as it does in a proc's body, rather than
    // the block returning it (#204: the shell reaps a cancelled job's error in a loop). The file's
    // own `# expect:` lines, on the tree-walker and the JIT (run_jacl_file's differential).
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/error_def_captures_in_block.jacl");
    let src = std::fs::read_to_string(path).expect("read error_def_captures_in_block.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (_, out) = run_jacl_file(path);
    assert_eq!(String::from_utf8_lossy(&out), want);
}

#[test]
fn a_failing_top_level_statement_stops_the_program() {
    // #273: the top level ran on past a failed assert or a panic, and only the last form's value was
    // the program's, so a self-checking program (the tour) checked nothing before its last line. A
    // failing statement now ends the program with its error, as one in a block does.
    for (name, failing) in [("toperr_assert", "assert [== 1 2]"), ("toperr_panic", "panic boom")] {
        let (ret, out) = run_jacl_source(name, &format!("print before\n{failing}\nprint after\n"));
        assert!(is_jacl_error(ret), "{name}: the program's value is the error (0x{:016x})", ret as u64);
        let out = String::from_utf8_lossy(&out);
        assert!(out.starts_with("before\n<error: ") && !out.contains("after"), "{name}: {out:?}");
    }
    // A failure inside a proc stops the program at the call too.
    let (ret, out) = run_jacl_source(
        "toperr_call",
        "proc check {} { assert [== 1 2]; print unreached }\ncheck\nprint after\n",
    );
    assert!(is_jacl_error(ret));
    assert!(!String::from_utf8_lossy(&out).contains("after"));
    // A binding holds an error rather than returning it, at the top level as in a block.
    let out = staged_stdout(
        "toperr_def",
        "def e [error boom]\nprint [error? $e]\nmut m [error boom]\nprint [error? $m]\nprint after\n",
    );
    assert_eq!(out, "true\ntrue\nafter\n");
}

#[test]
fn a_failing_assert_says_what_failed() {
    // #273: `assert` lowered to a bare error, printed `<error: nil>`; SYNTAX.md and the prelude
    // macro promise "assertion failed: <source>". A predicate that is itself an error stays that
    // error, and a passing assert is nil.
    let out = staged_stdout(
        "assertmsg",
        "def x 5\n\
         print [assert [== $x 5]]\n\
         print [assert [== $x 6]]\n\
         print [assert == $x 7]\n\
         print [assert [error boom]]\n",
    );
    assert_eq!(
        out,
        "nil\n<error: assertion failed: [== $x 6]>\n<error: assertion failed: [== $x 7]>\n<error: boom>\n"
    );
}

#[test]
fn and_and_or_short_circuit_like_their_operators() {
    // #273: `and` / `or` are prelude macros over `&&` / `||`, which the emit path does not run, and
    // codegen had no lowering for them ("unsupported command head 'and'").
    let out = staged_stdout(
        "andor",
        "print [and $true $false]\n\
         print [or $false $true]\n\
         mut hits 0\n\
         proc hit {v} { set hits [+ $hits 1]; $v }\n\
         print [and $false [hit $true]]\n\
         print [or $true [hit $false]]\n\
         print $hits\n",
    );
    assert_eq!(out, "false\ntrue\nfalse\ntrue\n0\n");
}

#[test]
fn a_spread_in_a_vec_splices_its_elements() {
    // #273: `[vec 1 ..$more]` failed ("unsupported AST node (type 19)"): codegen spliced a spread
    // only into an operator or a variadic call. Spreading what is not a vector is an error value
    // (jacl_vec_concat checked no tag before, and read whatever it was given as a vector).
    let out = staged_stdout(
        "vecspread",
        "def more [vec 2 3]\n\
         print [vec 1 ..$more 4 ..$more]\n\
         print [vec ..[vec] ..$more]\n\
         proc f {..xs} { vec-len [vec 0 ..$xs] }\n\
         print [f 7 8]\n\
         print [error? [vec 1 ..5]]\n\
         print [error? [vec-concat [vec 1] 5]]\n\
         proc g {..xs} { vec 0 ..$xs }\n\
         print [g 7 8]\n\
         def {a ..rest} [vec 1 2 3]\n\
         print $rest\n",
    );
    // #277: in `{}` command mode, `vec 0 ..$xs` spread too (it passed `..` and `$xs`), and a
    // pattern's `..rest` still collects the rest whether or not a comma precedes it.
    assert_eq!(out, "[vec 1 2 3 4 2 3]\n[vec 2 3]\n3\ntrue\ntrue\n[vec 0 7 8]\n[vec 2 3]\n");
}

#[test]
fn a_c_style_for_runs_init_then_cond_body_step() {
    // `for {init; cond; step} { body }` had no lowering: it fell into `for COLL { body }` and
    // iterated over the header block's value. `continue` runs the step; `break` leaves the loop;
    // a `mut` the header declares is the loop's own, or, already declared, the enclosing one.
    let out = staged_stdout(
        "cfor",
        "mut p 1\n\
         for {mut i 1; <= $i 4; incr i} { set p [* $p $i] }\n\
         print $p\n\
         proc k {} {\n\
           mut s 0\n\
           for {mut i 0; < $i 10; set i [+ $i 1]} {\n\
             if [== $i 3] { continue }\n\
             if [== $i 6] { break }\n\
             set s [+ $s $i]\n\
           }\n\
           print $s\n\
           mut j 100\n\
           for {mut j 0; < $j 3; incr j} {}\n\
           print $j\n\
         }\n\
         k\n",
    );
    assert_eq!(out, "24\n12\n3\n");
}

#[test]
fn an_it_lambda_shares_the_mut_it_captures() {
    // `[\ cmd …]`, the implicit-`it` lambda, was not seen as a closure when codegen chose which
    // `mut`s to box, so capturing one failed to compile ("captured mutable not boxed") — at the top
    // level and in a proc, through a var-ref or a bare `set` target.
    let out = staged_stdout(
        "itlambda",
        "mut n 0\n\
         def bump [\\ set n [+ $n $it]]\n\
         bump 5\n\
         bump 2\n\
         print $n\n\
         proc k {} {\n\
           mut flag 0\n\
           def raise [\\ set flag 1]\n\
           raise 0\n\
           print $flag\n\
         }\n\
         k\n",
    );
    assert_eq!(out, "7\n1\n");
}

const PIPELINES_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/pipelines.jacl");
const STAGES_DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/pipelines");

#[test]
fn pipelines_run_on_temen() {
    // `!a | !b` across child vats (docs/UNIR_PIPELINES.md, theSherwood/unir#19): each program in
    // tests/pipelines/ is linked as a detached child image and granted as `bin.<name>`, with an
    // Instantiator to spawn them and a Budget to pay for their windows. Self-checking like the tour.
    // On every engine: Cranelift runs a stage's fibers and threads since temen#1469.
    let stages: Vec<(String, temen_ir::Module)> = ["gen", "upcase", "fail", "forever", "sink", "spin", "envdump", "value", "nums", "double"]
        .iter()
        .map(|name| {
            let path = format!("{STAGES_DIR}/{name}.jacl");
            let (linked, entry) = emit_and_link_file(&path);
            let image = temen_ir::synth_manifest_child_start(linked, entry, true)
                .unwrap_or_else(|e| panic!("synth_manifest_child_start {path}: {e}"));
            assert!(
                matches!(image.memory.map(|m| m.size_log2), Some(22 | 23)),
                "a stage's window must stay compact (4-8 MiB); unir_spawn sizes from the module"
            );
            (name.to_string(), image)
        })
        .collect();
    let (linked, entry) = emit_and_link_file(PIPELINES_JACL);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    // `Backend::Bytecode` falls back to the tree-walker for a module outside its subset; these
    // must not, or the bytecode run below would silently be a second tree-walk.
    for m in std::iter::once(&pb).chain(stages.iter().map(|(_, m)| m)) {
        assert!(
            temen_bytecode::compile_module(m).is_ok(),
            "a pipeline image is outside the bytecode engine's subset"
        );
    }
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let mut owned_caps: Vec<(String, temen_run::HostCap)> = vec![
            ("instantiator".into(), temen_run::HostCap::instantiator()),
            ("budget".into(), temen_run::HostCap::budget(None, None, None)),
        ];
        for (name, image) in &stages {
            owned_caps.push((format!("bin.{name}"), temen_run::HostCap::module(std::sync::Arc::new(image.clone()))));
        }
        let caps: Vec<(&str, temen_run::HostCap)> = owned_caps
            .into_iter()
            .map(|(k, v)| (Box::leak(k.into_boxed_str()) as &str, v))
            .collect();
        let compiles = temen_jit::module_compiles();
        let run = inst
            .run_with_caps(
                backend,
                // The root's `$env` (docs/CTX_ENV.md).
                &temen_run::RunConfig {
                    env: vec![b"JACL_TEST_ENV=root".to_vec()],
                    ..Default::default()
                },
                &caps,
            )
            .unwrap_or_else(|e| panic!("run pipelines.jacl on {backend:?}: {e}"));
        // On Cranelift the stages must run as JIT children, not be refused or fall back.
        if matches!(backend, temen_run::Backend::Jit) {
            assert!(
                temen_jit::module_compiles() > compiles,
                "no stage was JIT-compiled"
            );
        }
        let ret = match run.outcome {
            temen_run::Outcome::Returned(ref v) => match v.first() {
                Some(Value::I64(x)) => *x,
                other => panic!("{backend:?}: unexpected returned value {other:?}"),
            },
            temen_run::Outcome::Exited(c) => panic!("{backend:?}: exited({c}) instead of returning"),
        };
        assert!(
            !is_jacl_error(ret),
            "pipelines.jacl returned a JACL error on {backend:?} (0x{:016x}); stdout: {:?}",
            ret as u64,
            String::from_utf8_lossy(&run.stdout)
        );
        // Only the pipelines in value and statement position, and the `&` one, reached the
        // enclosing output; the typed one (`!nums 3 | !double`) as its values, printed.
        let want = [
            "HI\n".repeat(50),
            "q\n".repeat(50),
            "side\n".repeat(50),
            "0\n2\n4\n".into(),
            "BG\n".repeat(50),
        ]
        .concat();
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            want,
            "{backend:?}: the host's stdout"
        );
    }
}

const EDITOR_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/editor.jacl");
const FILES_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/files.jacl");

/// Runs the JACL program at `path`, linked with the units in `with` (its externs' C, say), as the
/// one client of unir's store vat, twice on one store directory (sessions 1 and 2), on every
/// engine: the vendored vat is the root, persisting to a directory granted as `fs`, with the
/// host's clock ([`host_clock`]), and the program is spawned with the store granted as `store`,
/// and the clock. Self-checking: a failed check is the client's error status, which fails the
/// test. Calls `check` with each engine and each run's report: ref `doc`'s text and the version
/// count.
fn serve_twice(path: &str, with: Vec<LinkUnit>, check: impl Fn(temen_run::Backend, [Vec<String>; 2])) {
    let (linked, entry) = link_program(path, emit_file(path), with);
    let client = temen_ir::synth_manifest_child_start(linked, entry, true)
        .unwrap_or_else(|e| panic!("synth_manifest_child_start {path}: {e}"));
    let (vat, helper) = jacl_runtime_harness::node::store_images();
    // The vat's window: its image's and 256 times over (unir e2e/temen/store, ROOT_LOG2).
    let vat_log2 = vat.memory.map(|m| m.size_log2).expect("a window") + 8;
    let inst = temen_run::instantiate(vat).expect("instantiate the store vat");
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let name = Path::new(path).file_stem().and_then(|n| n.to_str()).unwrap_or("client");
        let dir = std::env::temp_dir()
            .join(format!("jacl_{name}_{}_{backend:?}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("a scratch directory");
        let run = |source: u64| {
            // The client, and the vat's own child image, which its System spawns the store vat
            // from (theSherwood/unir#262).
            let config = temen_run::RunConfig {
                memory_size_log2: Some(vat_log2),
                stdin: format!("serve 1 {source}").into_bytes(),
                jit_code: Some(jacl_runtime_harness::node::code_cache()),
                ..Default::default()
            };
            let fs = temen_run::fs::host_fs(dir.clone());
            let caps = [
                ("fs", fs),
                ("clock", host_clock()),
                ("store-client", temen_run::HostCap::module(std::sync::Arc::new(client.clone()))),
                ("store-self", temen_run::HostCap::module(std::sync::Arc::new(helper.clone()))),
                ("instantiator", temen_run::HostCap::instantiator()),
                ("budget", temen_run::HostCap::budget(None, None, None)),
            ];
            let run = inst
                .run_with_caps(backend, &config, &caps)
                .unwrap_or_else(|e| panic!("run the store vat on {backend:?}: {e}"));
            let out = String::from_utf8_lossy(&run.stdout).into_owned();
            // The vat's report is its last three lines (a client may print before it).
            let report: Vec<&str> = out.lines().rev().take(3).collect();
            let status = report
                .last()
                .and_then(|l| l.strip_prefix("clients ["))
                .and_then(|l| l.strip_suffix(']'))
                .and_then(|l| l.parse::<i64>().ok())
                .unwrap_or_else(|| panic!("{backend:?}: no client status in {out:?}"));
            assert!(
                status != -1 && !is_jacl_error(status),
                "{backend:?}, session {source}: {name} failed (0x{:016x}); the vat said {out:?}",
                status as u64
            );
            report[..2].iter().rev().map(|l| l.to_string()).collect::<Vec<_>>()
        };
        let first = run(1);
        check(backend, [first, run(2)]);
        let _ = std::fs::remove_dir_all(&dir);
    }
}

#[test]
fn an_editor_keeps_its_document_in_the_store_vat() {
    // A JACL program as a client of unir's store vat (docs/UNIR_SERVICES.md, theSherwood/unir#51):
    // the editor types, undoes, redoes, branches and saves, then after the restart finds what it
    // saved and not what it typed after.
    serve_twice(EDITOR_JACL, Vec::new(), |backend, [first, second]| {
        // 11 versions typed, 6 more on the branch, 3 unsaved, 9 `#559` move-log entries minted by
        // `stream_proto::ReadOp::MoveRef` (6 undos, 1 redo, 1 undo, 1 `doc/world` move), and the
        // System the vat runs as (ref `sys/serve`, theSherwood/unir#262): its document, and the
        // composition the ref names, which pins it (theSherwood/unir decision #262.13).
        assert_eq!(first, ["doc \"hello there!!!\"", "versions 31"], "{backend:?}");
        // The unsaved 3 are gone; the second run's undo and redo append 2 `#559` move-log entries
        // on `doc@moves`. The System is written again, its two versions: it names the session its
        // store opens as, which is new.
        assert_eq!(second, ["doc \"hello there\"", "versions 32"], "{backend:?}");
    });
}

#[test]
fn a_directory_of_files_lives_in_the_store_vat() {
    // A versioned directory (theSherwood/unir#57, #65): files written on refs of their own, then
    // committed into directory `root` twice; after the restart the tree is as committed and the
    // first commit still holds the first version of main.
    serve_twice(FILES_JACL, Vec::new(), |backend, [first, second]| {
        // Four file versions (main twice), three directory versions (empty `CreateKind::PinMap`
        // plus two `PinPut` commits) and the System's two, its document and the composition that
        // pins it (theSherwood/unir#262, decision #262.13); nothing on `doc`.
        assert_eq!(first, ["doc \"\"", "versions 9"], "{backend:?}");
        // And the second session's System, two more, which names that session.
        assert_eq!(second, ["doc \"\"", "versions 11"], "{backend:?}");
    });
}

/// The host's clock, as a unir host grants one: op 0 the nanoseconds since the Unix epoch, so a
/// time read in one run is never read again in the next.
fn host_clock() -> temen_run::HostCap {
    jacl_runtime_harness::host_cap(|_, _, _| {
        let since = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH);
        since.map_or(0, |d| d.as_nanos() as i64)
    })
}

const HELD_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/held.jacl");
const HELD_C: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/held.c");

#[test]
fn a_sync_held_elsewhere_carries_its_frames_through_a_home() {
    // jacl_impl#295: a program whose replica's sync is held outside JACL, as an editor's core holds
    // its own (theSherwood/nisaba#48), carries the sync's frames over the store session it was
    // granted (`home`, `home-put`, `home-next`), waiting for the home or the sync's time in
    // `job-wait`. The store and the sync are `held.c`'s, linked beside it. Each run pulls `doc`,
    // then writes to it and forwards the commit, which the vat then holds.
    let core = jacl_runtime_harness::translate_c_unit(HELD_C);
    let core = LinkUnit { module: core.module, exports: core.exports, ..Default::default() };
    serve_twice(HELD_JACL, vec![core], |backend, [first, second]| {
        // `hello`; the writer's outcome (theSherwood/unir#187), in the outcomes ref the home makes
        // empty for its first, then that row; the move-log entry `doc@moves` the home appends when
        // creating the ref (theSherwood/unir#559); and the System's two (theSherwood/unir#262).
        assert_eq!(first, ["doc \"hello\"", "versions 6"], "{backend:?}");
        // ` world` and its outcome's row, and the second session's System, two more.
        assert_eq!(second, ["doc \"hello world\"", "versions 10"], "{backend:?}");
    });
}

const APP_HEAP_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/app_heap.jacl");
const APP_HEAP_C: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/app_heap.c");

#[test]
fn an_application_serves_the_units_heap() {
    // #301: an application that serves unir's heap itself, as one keeping a store in unir's unit
    // must (theSherwood/nisaba#48), has the runtime built without its own (`JACL_UNIR_APP_HEAP`,
    // `jacl_units --app-heap`), since a program defines the unit's heap once. The program's channel
    // then allocates in the application's heap, `app_heap.c`'s, which counts what it serves: on the
    // tree-walker and the JIT.
    let heap = |rt: &temen_llvm::Translated| {
        ["unir_host_alloc", "unir_host_free"].map(|f| rt.exports.iter().any(|(n, _)| n == f))
    };
    assert_eq!(heap(&translate_runtime()), [true, true], "the runtime serves the unit's heap");
    let rt = jacl_runtime_harness::translate_runtime_with(&["JACL_UNIR_APP_HEAP"]);
    assert_eq!(heap(&rt), [false, false], "unless the application does");
    let app = jacl_runtime_harness::translate_c_unit(APP_HEAP_C);
    let units = vec![
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit { module: app.module, exports: app.exports, ..Default::default() },
        LinkUnit {
            module: emit_file(APP_HEAP_JACL),
            exports: vec![("__prog_entry".to_string(), 0)],
            ..Default::default()
        },
    ];
    let linked = link(&units).unwrap_or_else(|e| panic!("link {APP_HEAP_JACL}: {e:?}"));
    let entry = linked.resolve_export("__prog_entry").expect("the program's entry");
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let run = inst
            .run_with_caps(backend, &temen_run::RunConfig::default(), &[])
            .unwrap_or_else(|e| panic!("run {APP_HEAP_JACL} on {backend:?}: {e}"));
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "through the application's heap\ntrue\n",
            "{backend:?}"
        );
    }
}

const PAIR_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/pair.jacl");

/// A JACL program compiled as a child image (the store vat spawns it), with its window's size,
/// log2. `prelude` is prepended to the source.
fn child_image(path: &str, prelude: &str) -> (temen_ir::Module, u8) {
    let source = std::fs::read_to_string(path).unwrap_or_else(|e| panic!("{path}: {e}"));
    let name = Path::new(path).file_stem().and_then(|n| n.to_str()).unwrap_or("child");
    let tmp = std::env::temp_dir().join(format!(
        "jacl_{name}_{}_{}.jacl",
        std::process::id(),
        prelude.len()
    ));
    std::fs::write(&tmp, format!("{prelude}{source}")).expect("write the program");
    let (linked, entry) = emit_and_link_file(tmp.to_str().expect("a UTF-8 path"));
    let _ = std::fs::remove_file(&tmp);
    let mut image = temen_ir::synth_manifest_child_start(linked, entry, true)
        .unwrap_or_else(|e| panic!("synth_manifest_child_start {path}: {e}"));
    let _ = jacl_runtime_harness::prune_linked_image(&mut image, &[])
        .unwrap_or_else(|e| panic!("prune {path}: {e}"));
    let log2 = image.memory.map(|m| m.size_log2).expect("a window");
    (image, log2)
}

/// Runs two machines ([`jacl_runtime_harness::node`]) joined by loopback TCP on `backend`, each
/// with its editor and the live I/O `setup` gives it, and with `dirs`, its store and its keys kept
/// in its own, and returns each machine's output. A machine whose editor failed never makes
/// `~done`, so the other would wait for it forever: past a deadline, fail with what has finished.
fn two_machines(
    editors: [(temen_ir::Module, u8); 2],
    backend: temen_run::Backend,
    dirs: Option<&[std::path::PathBuf; 2]>,
    mut setup: impl FnMut(usize) -> Box<dyn FnMut(&mut temen_run::RunConfig) + Send>,
) -> [String; 2] {
    use jacl_runtime_harness::node;
    let (vat, helper) = jacl_runtime_harness::node::store_images();
    // A machine run again on its directory is who it was: its keys are kept beside its store.
    let keys = match dirs {
        Some([d0, d1]) => match (node::kept(d0, 0), node::kept(d1, 1)) {
            (Ok(k0), Ok(k1)) => [k0, k1],
            _ => {
                let keys = node::pair(&vat, backend).expect("two machines' keys");
                node::keep(d0, 0, &keys[0]).and_then(|_| node::keep(d1, 1, &keys[1])).expect("kept");
                keys
            }
        },
        None => node::pair(&vat, backend).expect("two machines' keys"),
    };
    let listener = std::net::TcpListener::bind("127.0.0.1:0").expect("a loopback port");
    let addr = listener.local_addr().expect("its address");
    let (done, finished) = std::sync::mpsc::channel();
    for ((role, (editor, editor_log2)), keys) in editors.into_iter().enumerate().zip(keys) {
        let images = node::Images { vat: vat.clone(), helper: helper.clone(), editor, editor_log2 };
        let link = if role == 0 { None } else { Some(node::connect(addr).expect("connect")) };
        let listener = (role == 0).then(|| listener.try_clone().expect("the listener"));
        let (done, mut setup) = (done.clone(), setup(role));
        let dir = dirs.map(|d| d[role].clone());
        std::thread::spawn(move || {
            let link = link.unwrap_or_else(|| {
                node::accept(listener.as_ref().expect("machine 0 listens")).expect("accept")
            });
            let out = node::run(&images, link, keys, backend, dir.as_deref(), &mut *setup);
            let _ = done.send((role, out));
        });
    }
    let mut outs = [String::new(), String::new()];
    for _ in 0..2 {
        match finished.recv_timeout(std::time::Duration::from_secs(300)) {
            Ok((role, out)) => outs[role] = out,
            Err(_) => panic!("{backend:?}: a machine never finished; the other said {outs:?}"),
        }
    }
    outs
}

/// A machine's report line starting with `key`, without it.
fn field(out: &str, key: &str) -> String {
    out.lines()
        .find_map(|l| l.strip_prefix(key).map(str::to_owned))
        .unwrap_or_else(|| panic!("no {key:?} in {out:?}"))
}

/// Checks a machine's report: that its editor succeeded, and its link vat's session with the
/// store (its puller), its connection's sender, the proxy of the other machine's session and the
/// connection itself completed. Since theSherwood/unir#262 a networked machine is a System whose
/// link vat carries its connection, so the puller is the link vat's (`locals`), not the root's.
fn check_machine(backend: temen_run::Backend, out: &str) {
    // The editor's status, a JACL value.
    let clients: Vec<i64> = field(out, "clients ")
        .trim_matches(['[', ']'])
        .split(", ")
        .map(|x| x.parse().expect("a status"))
        .collect();
    assert!(
        clients.len() == 1 && clients[0] != -1 && !is_jacl_error(clients[0]),
        "{backend:?}: the editor failed: {out}"
    );
    assert_eq!(field(out, "locals "), "[0]", "{backend:?}: the puller failed: {out}");
    assert_eq!(field(out, "senders "), "[0]", "{backend:?}: {out}");
    assert_eq!(field(out, "proxies "), "[0]", "{backend:?}: {out}");
    assert_eq!(field(out, "links "), "ok", "{backend:?}: {out}");
}

const ED_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/ed.jacl");

/// A step of a scripted user at a terminal.
#[derive(Clone)]
enum Key {
    /// Types this line.
    Line(&'static str),
    /// Types nothing until this appears in what the terminal shows after the last thing awaited.
    Await(&'static str),
    /// Holds the editor in its read, as a terminal that blocks, until this appears on the other
    /// machine's terminal: what this one shows stays as it was meanwhile.
    Hold(&'static str),
    /// Types nothing until this appears on the other machine's terminal. Unlike [`Key::Hold`] the
    /// machine runs meanwhile, as the other one may need it to (#197).
    Seen(&'static str),
}

type Shown = std::sync::Arc<std::sync::Mutex<Vec<u8>>>;

/// Runs `ed.jacl` on two machines ([`two_machines`]), each driven by its script through its
/// terminal, its store kept in `dirs` if given; returns each machine's output and what each
/// terminal showed.
fn ed_session(
    backend: temen_run::Backend,
    dirs: Option<&[std::path::PathBuf; 2]>,
    scripts: [Vec<Key>; 2],
) -> ([String; 2], [String; 2]) {
    let editor = child_image(ED_JACL, "");
    let shown: [Shown; 2] = Default::default();
    let mut scripts = scripts.map(Some);
    let outs = two_machines([editor.clone(), editor], backend, dirs, |role| {
        let (mine, other) = (std::sync::Arc::clone(&shown[role]), std::sync::Arc::clone(&shown[1 - role]));
        let mut keys: std::collections::VecDeque<Key> = scripts[role].take().expect("one run").into();
        Box::new(move |cfg: &mut temen_run::RunConfig| {
            let tee = std::sync::Arc::clone(&mine);
            cfg.stdout_tee = Some(jacl_runtime_harness::stdout_tee(move |b| tee.lock().unwrap().extend_from_slice(b)));
            let (mine, other) = (std::sync::Arc::clone(&mine), std::sync::Arc::clone(&other));
            let mut keys = std::mem::take(&mut keys);
            // Where the last awaited text ended.
            let mut from = 0;
            cfg.stdin_source = Some(temen_run::StdinSource::new(move || loop {
                let after = |t: &Shown, at: usize| String::from_utf8_lossy(&t.lock().unwrap()[at..]).into_owned();
                match keys.front().cloned() {
                    None => return Some(Vec::new()),
                    Some(Key::Line(l)) => {
                        keys.pop_front();
                        return Some(format!("{l}\n").into_bytes());
                    }
                    Some(Key::Await(want)) => match after(&mine, from).find(want) {
                        Some(i) => {
                            from += i + want.len();
                            keys.pop_front();
                        }
                        // Nothing typed yet (temen#2019): the editor must show what arrives
                        // without a line from here (#195).
                        None => return None,
                    },
                    Some(Key::Seen(want)) => {
                        if !after(&other, 0).contains(want) {
                            return None;
                        }
                        keys.pop_front();
                    }
                    Some(Key::Hold(want)) => {
                        while !after(&other, 0).contains(want) {
                            std::thread::sleep(std::time::Duration::from_millis(5));
                        }
                        keys.pop_front();
                    }
                }
            }));
        })
    });
    (outs, shown.map(|s| String::from_utf8_lossy(&s.lock().unwrap()).into_owned()))
}

#[test]
fn two_people_edit_one_document_from_two_machines() {
    // ed.jacl on each machine, driven a line at a time through its stdin as a person would type
    // it, each waiting to see the other's edits arrive, which the editor shows without being sent
    // a line (#195). They append, insert, change and delete lines in turn, then edit at once; both
    // machines end with the same document.
    use Key::{Await, Line, Seen};
    let scripts = [
        vec![
            Await("(empty)"),
            Line("one"),
            Await("2  two"),
            Line(":i 1 zero"),
            Line(":d 9"),
            Await("? no line 9"),
            Await("3  TWO"),
            Line(":d 2"),
            Await("--\n1  zero\n2  TWO\n"),
            // Until machine 1 shows the delete: its editor shows only the head, so an insert
            // arriving with the delete would skip the view it waits for (#197).
            Seen("--\n1  zero\n2  TWO\n"),
            Line(":i 1 top"),
            Await("--\n1  top\n2  zero\n3  TWO\n4  bottom\n"),
            Line(":q"),
        ],
        vec![
            Await("1  one"),
            Line("two"),
            Await("1  zero"),
            Line(":c 3 TWO"),
            Await("--\n1  zero\n2  TWO\n"),
            Line("bottom"),
            Await("--\n1  top\n2  zero\n3  TWO\n4  bottom\n"),
            Line(":q"),
        ],
    ];
    // On every engine, the bytecode one included, which runs every vat on one thread: the editor
    // never blocks on its terminal (temen#2019), so the vats that replicate run while it waits
    // (#197).
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let (outs, shown) = ed_session(backend, None, scripts.clone());
        // Each terminal's last view of the document is the final one (both awaited it), then the
        // machine's report, which opens with its link vat's session (theSherwood/unir#262).
        let last = "--\n1  top\n2  zero\n3  TWO\n4  bottom\n(waiting for the other machine to quit)\nlocals ";
        for (out, shown) in outs.iter().zip(&shown) {
            check_machine(backend, out);
            assert!(shown.contains(last), "{backend:?}: the terminal showed {shown:?}");
        }
        assert_eq!(field(&outs[0], "head "), field(&outs[1], "head "), "{backend:?}: {outs:?}");
    }
}

#[test]
fn an_edit_means_the_line_its_user_saw() {
    // #196: machine 0's user sees "a b c" and deletes line 3; meanwhile machine 1's user inserts
    // a line at the top, which moves "c" to line 4. The delete is made to the version machine 0's
    // user saw and merged, so it removes "c", not the "b" that is line 3 by then.
    use Key::{Await, Hold, Line};
    let scripts = [
        vec![
            Line("a"),
            Line("b"),
            Line("c"),
            // Machine 0 has shown "a b c"; it stays so while machine 1 inserts.
            Hold("--\n1  new\n"),
            Line(":d 3"),
            Await("--\n1  new\n2  a\n3  b\n"),
            Line(":q"),
        ],
        // Machine 1 shows "new a b c" on the way, so it waits for machine 0's final view.
        vec![Await("3  c"), Line(":i 1 new"), Hold("--\n1  new\n2  a\n3  b\n"), Line(":q")],
    ];
    // `Key::Hold` intentionally blocks the editor's `stdin_source` thread so the editor holds its
    // view while the store and link vats replicate on their own threads; cooperative single-threaded
    // `Backend::Bytecode` would stall the whole machine during a blocking `stdin_source`.
    let backend = temen_run::Backend::Jit;
    let (outs, shown) = ed_session(backend, None, scripts);
    for out in &outs {
        check_machine(backend, out);
    }
    assert_eq!(field(&outs[0], "head "), field(&outs[1], "head "), "{outs:?}");
    // Machine 0 never showed "new a b c": its view went from what its user saw to the merge.
    assert!(shown[0].contains("--\n1  new\n2  a\n3  b\n(waiting"), "the terminal showed {:?}", shown[0]);
}

#[test]
fn two_people_pick_up_where_they_left_off() {
    // theSherwood/unir#86: each machine keeps its store in a directory. Two people write a line
    // each and quit; run again on the same directories, both editors open on that document and
    // go on editing it, and replication runs again (its stop ref, `~done`, is a session ref, so
    // the second session does not find the first's).
    use Key::{Await, Line};
    let dirs = [0, 1].map(|m| {
        let d = std::env::temp_dir().join(format!("jacl-unir-node-{}-{m}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).expect("a scratch directory");
        d
    });
    let sessions = [
        [
            vec![Await("(empty)"), Line("one"), Await("2  two"), Line(":q")],
            vec![Await("1  one"), Line("two"), Line(":q")],
        ],
        [
            vec![Await("1  one\n2  two\n"), Line(":c 1 ONE"), Await("3  three"), Line(":q")],
            vec![Await("1  one\n2  two\n"), Line("three"), Await("1  ONE"), Line(":q")],
        ],
    ];
    let backend = temen_run::Backend::Bytecode;
    for scripts in sessions {
        let (outs, _) = ed_session(backend, Some(&dirs), scripts);
        for out in &outs {
            check_machine(backend, out);
        }
        assert_eq!(field(&outs[0], "head "), field(&outs[1], "head "), "{outs:?}");
    }
    // A third start shows the document as the second session left it.
    let (outs, shown) = ed_session(backend, Some(&dirs), [vec![Line(":q")], vec![Line(":q")]]);
    for (out, shown) in outs.iter().zip(&shown) {
        check_machine(backend, out);
        assert!(shown.starts_with("1  ONE\n2  two\n3  three\n"), "the terminal showed {shown:?}");
    }
    for d in dirs {
        let _ = std::fs::remove_dir_all(d);
    }
}

#[test]
fn two_editors_share_a_document_across_machines() {
    // Two machines, each a temen instance running unir's store vat as `peer ROLE LOG2`, joined by
    // two loopback TCP connections (unir decisions 64, 66): each vat serves its machine's JACL
    // editor, and a puller on each side carries ref `doc` from the other, machine 1's merging.
    // The editors take turns, then type at once; both machines end at the same version.
    let editors = [0, 1].map(|role| child_image(PAIR_JACL, &format!("proc role {{}} {{ {role} }}\n")));
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let outs = two_machines(editors.clone(), backend, None, |_| Box::new(|_| {}));
        for out in &outs {
            assert_eq!(field(out, "doc "), "> hello world!", "{backend:?}: {out}");
            check_machine(backend, out);
        }
        assert_eq!(field(&outs[0], "head "), field(&outs[1], "head "), "{backend:?}: {outs:?}");
    }
}

#[test]
fn the_runtime_compiles_to_bytecode() {
    // The runtime as programs run it, linked with unir's C ABI, stays inside temen's bytecode
    // engine's subset: outside it, `Backend::Bytecode` falls back to the tree-walker, and a
    // bytecode run is a second tree-walk (docs/UNIR_CHANNELS.md, Build).
    let rt = translate_runtime();
    let linked = link(&[LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() }])
        .expect("link the runtime with unir's C ABI");
    assert!(
        temen_bytecode::compile_module(&linked).is_ok(),
        "jaclrt is outside the bytecode engine's subset"
    );
}

#[test]
fn syntax_tour_runs_clean_on_temen() {
    // tour.jacl exercises one feature area per section — values, bindings, the three modes,
    // interpolation, procs, lambdas, if/while/for, streams, destructuring, structs, maps,
    // mutable state, errors, macros, `ctx`, and spawn/await/parallel/race — each ending in
    // `assert`. A failed assert expands to `panic`, which the TEMEN backend returns as an error
    // *value* that propagates out as the job's result (no subsequent statement runs). So the
    // drift guard is twofold: the tour must run to completion on interp AND jit (`run_diff`
    // enforces they agree), and its returned value must not be an error. It prints nothing.
    let (ret, stdout) = run_jacl_file(TOUR_JACL);
    assert!(
        !is_jacl_error(ret),
        "tour.jacl returned a JACL error (0x{:016x}) — a syntax/feature regression tripped an \
         `assert` in the tour; bisect it against test/jacl/tour.jacl",
        ret as u64
    );
    assert!(
        stdout.is_empty(),
        "tour.jacl is assertion-only and must not print; got: {:?}",
        String::from_utf8_lossy(&stdout)
    );
}

const DECIMAL_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/decimal.jacl");

#[test]
fn decimal64_and_decimal128_runtime_and_wire_bytes() {
    let (ret, stdout) = run_jacl_file(DECIMAL_JACL);
    assert!(
        !is_jacl_error(ret),
        "decimal.jacl returned a JACL error (0x{:016x}); stdout={:?}",
        ret as u64,
        String::from_utf8_lossy(&stdout)
    );
    assert!(
        stdout.is_empty(),
        "decimal.jacl is assertion-only; got stdout={:?}",
        String::from_utf8_lossy(&stdout)
    );
}

const CTX_SHORTHAND_JACL: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../../test/jacl/ctx_shorthand_and_caps.jacl"
);

#[test]
fn ctx_shorthand_and_caps_runs_clean_on_temen() {
    let (ret, stdout) = run_jacl_file(CTX_SHORTHAND_JACL);
    assert!(
        !is_jacl_error(ret),
        "ctx_shorthand_and_caps.jacl returned a JACL error (0x{:016x})",
        ret as u64
    );
    assert!(
        stdout.is_empty(),
        "ctx_shorthand_and_caps.jacl must not print; got: {:?}",
        String::from_utf8_lossy(&stdout)
    );
}

const CAPS_MANIFEST_OK_JACL: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../../test/jacl/caps_manifest_ok.jacl"
);

#[test]
fn caps_manifest_ok_runs_clean_on_temen() {
    let (ret, stdout) = run_jacl_file(CAPS_MANIFEST_OK_JACL);
    assert!(
        !is_jacl_error(ret),
        "caps_manifest_ok.jacl returned a JACL error (0x{:016x})",
        ret as u64
    );
    assert!(
        stdout.is_empty(),
        "caps_manifest_ok.jacl must not print; got: {:?}",
        String::from_utf8_lossy(&stdout)
    );
}

const PANE_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/pane.jacl");

/// The scripted terminal for `pane.jacl`: each step's keys, typed once the terminal has been sent
/// the step's marker at least that many times (what the step before it shows), so the script
/// follows the program rather than a clock.
const PANE_SCRIPT: &[(&str, &str, usize)] = &[
    // Enter only once the line is echoed: a burst of keys may be drawn as its last frame alone.
    ("add f0 use b", "> ", 1),
    ("\r", "> add f0 use b", 1),
    ("ls\r", "added f0", 1),
    ("watch\r", "file  bytes", 1),
    ("add f1 def b\r", "dangling: f0 b", 1),
    // Ctrl-Z, once the view has changed in the foreground.
    ("\x1a", "dangling: none", 1),
    ("add f1 use c\r", "job 1 stopped", 1),
    ("fg\r", "job 1 has output waiting", 1),
    ("quit\r", "dangling: f1 c", 1),
];

#[test]
fn a_jacl_program_runs_in_a_terminal_pane() {
    // Stage 5's exit on the JACL side (#203; theSherwood/unir#79, #102), on the transcript
    // (#204; unir decisions 100, 117): a JACL program is the client of a pane over a live
    // terminal, which only unir's terminal vat holds, and writes what it shows as a transcript's
    // blocks. Its keys are echoed into its typed line; `ls` shows rows of a schema it declares,
    // which the driver lays out as a table (a bold header, numbers to the right); `watch` shows
    // unir's dangling view live as files change; Ctrl-Z moves that job to the background, where
    // what it shows waits until `fg`.
    let (client, log2) = child_image(PANE_JACL, "");
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let (out, frames) = pane_session(
            &client,
            log2,
            backend,
            "pane",
            PANE_SCRIPT,
            std::time::Duration::from_secs(600),
        );
        let at = |s: &str| {
            out.find(s)
                .unwrap_or_else(|| panic!("{backend:?}: no {s:?} in {out:?}"))
        };
        // Keys echoed into the typed line as they were typed.
        at("\x1b[K> add f0 use b");
        // Each command a block of the transcript, headed by the command in bold.
        at("\x1b[1madd f0 use b\x1b[0m");
        // The listing, rows of the File schema pane.jacl declares, as the driver lays out a
        // table: the header bold, the size right-aligned.
        at("\x1b[1mls\x1b[0m");
        assert!(
            at("\x1b[1mfile  bytes\x1b[0m") < at("\x1b[Kf0        6"),
            "{backend:?}"
        );
        // The view, live: the definition added in the foreground shows at once.
        assert!(at("dangling: f0 b") < at("dangling: none"), "{backend:?}");
        // In the background the job's output waits for `fg`: the job actively produces output
        // while stopped (signaled by "job 1 has output waiting") and no frame before the one
        // that shows the job continued shows it (#278). Compared by frame, not by place in the
        // stream: a frame that shows both draws the job's block, above, first.
        let frame = |s: &str| {
            frames
                .iter()
                .position(|f| f.contains(s))
                .unwrap_or_else(|| panic!("{backend:?}: no frame shows {s:?}: {out:?}"))
        };
        assert!(frame("job 1 stopped") < frame("job 1 has output waiting"), "{backend:?}");
        assert!(frame("job 1 has output waiting") < frame("job 1 continued"), "{backend:?}");
        assert!(
            frame("job 1 continued") <= frame("dangling: f1 c"),
            "{backend:?}: shown while stopped: {frames:?}"
        );
        // Nothing but the driver's own sequences reached the terminal: every escape opens a CSI.
        assert!(
            out.match_indices('\x1b')
                .all(|(i, _)| out[i + 1..].starts_with('[')),
            "{backend:?}"
        );
    }
}

/// Runs `client` in a pane of unir's store vat in its `shell` mode on `backend`, its terminal
/// typing each step of `script` once it has been sent the step's marker that many times, so the
/// script follows the program rather than a clock. Returns what the terminal was sent, once the
/// terminal and the view ended cleanly and the client did not fail, within `limit`.
fn pane_session(
    client: &temen_ir::Module,
    log2: u8,
    backend: temen_run::Backend,
    name: &str,
    script: &'static [(&'static str, &'static str, usize)],
    limit: std::time::Duration,
) -> (String, Vec<String>) {
    use jacl_runtime_harness::pane;
    use std::sync::{Arc, Mutex};
    let dir = std::env::temp_dir().join(format!("jacl_{name}_{}_{backend:?}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("a scratch directory");
    let shown = Arc::new(Mutex::new(String::new()));
    let (tee, keys) = (Arc::clone(&shown), Arc::clone(&shown));
    // Each of the terminal vat's writes is one frame it drew (unir's `drive`).
    let frames = Arc::new(Mutex::new(Vec::new()));
    let framed = Arc::clone(&frames);
    let (client, dir2) = (client.clone(), dir.clone());
    let (done, finished) = std::sync::mpsc::channel();
    // The terminal vat waits on stdin's bell (theSherwood/unir#259). What the terminal shows
    // releases the script's next keys, so the tee rings it.
    let bell: Arc<jacl_runtime_harness::bell::Bell> = Arc::default();
    let waited = Arc::clone(&bell);
    std::thread::spawn(move || {
        let mut step = 0;
        let mut terminal = |cfg: &mut temen_run::RunConfig| {
            let (tee, rung, framed) = (Arc::clone(&tee), Arc::clone(&bell), Arc::clone(&framed));
            cfg.stdout_tee = Some(jacl_runtime_harness::stdout_tee(move |b| {
                let frame = String::from_utf8_lossy(b);
                tee.lock().unwrap().push_str(&frame);
                framed.lock().unwrap().push(frame.into_owned());
                jacl_runtime_harness::bell::ring(&rung);
            }));
            let keys = Arc::clone(&keys);
            cfg.stdin_source = Some(temen_run::StdinSource::new(move || {
                let (typed, marker, times) = *script.get(step)?;
                if keys.lock().unwrap().matches(marker).count() < times {
                    return None;
                }
                step += 1;
                Some(typed.as_bytes().to_vec())
            }));
        };
        let size = pane::Size { rows: 24, cols: 80 };
        let out = pane::run(&client, log2, &[], backend, &dir2, size, &bell, &mut terminal);
        let _ = done.send(out);
    });
    let out = finished.recv_timeout(limit).unwrap_or_else(|_| {
        panic!(
            "{backend:?}: {name} never finished; it showed {:?}",
            shown.lock().unwrap()
        )
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(
        jacl_runtime_harness::bell::waited(&waited),
        "{backend:?}: {name}'s terminal vat polled stdin instead of waiting on its bell"
    );
    let status = jacl_runtime_harness::pane::report(&out)
        .unwrap_or_else(|| panic!("{backend:?}: no report in {out:?}"));
    assert_eq!(
        status[..3],
        [0, 0, 0],
        "{backend:?}: the terminal, the viewer or the view failed: {out:?}"
    );
    assert!(
        !is_jacl_error(status[3]) && status[3] != -1,
        "{backend:?}: {name}.jacl failed: {out:?}"
    );
    let frames = std::mem::take(&mut *frames.lock().unwrap());
    (out, frames)
}

const WAKE_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/wake.jacl");

#[test]
fn a_pane_client_waits_on_its_notification() {
    // #219 (theSherwood/unir#208): a pane client that opens the pane with the notification its
    // events signal waits for them on it, its worker too, rather than polling. A wait of a number
    // of seconds ends at its time, or sooner once a task has written to a transcript or ended since
    // the last call returned, so none is lost (jacl_impl#270), and a key ends one with the key. wake.jacl's waits that a task ends would last ten minutes, so a
    // task that did not end one would fail this run at its limit.
    let (client, log2) = child_image(WAKE_JACL, "");
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let (out, _) = pane_session(
            &client,
            log2,
            backend,
            "wake",
            &[("k", "ready", 1)],
            std::time::Duration::from_secs(300),
        );
        assert!(out.contains("keyed"), "{backend:?}: {out:?}");
    }
}

#[test]
fn to_narrow_int_casts_are_range_checked() {
    // #296: `[to i8/u8/i16/u16/u32 $v]` range-check and produce valid values (including u32 above
    // INT32_MAX passed into a statically typed `u32` parameter).
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/to_narrow_int_casts.jacl");
    let src = std::fs::read_to_string(path).expect("read to_narrow_int_casts.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (_, out) = run_jacl_file(path);
    assert_eq!(String::from_utf8_lossy(&out), want);
}

#[test]
fn map_ops_guard_against_non_map_values() {
    // #284: map operations check JACL_TAG_MAP instead of dereferencing a non-map value as a map node.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/map_non_map_guards.jacl");
    let src = std::fs::read_to_string(path).expect("read map_non_map_guards.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (_, out) = run_jacl_file(path);
    assert_eq!(String::from_utf8_lossy(&out), want);
}

#[test]
fn secret_taint_flags_end_to_end() {
    // #124: taint/secret producers, scrubbers, predicates, propagation, V3 coercion refusal,
    // `[secret]` output redaction, and `write-file`/`append-file` refusal.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../test/jacl/secret_taint_flags.jacl");
    let src = std::fs::read_to_string(path).expect("read secret_taint_flags.jacl");
    let want: String =
        src.lines().filter_map(|l| l.strip_prefix("# expect: ")).map(|l| format!("{l}\n")).collect();
    let (_, out) = run_jacl_file(path);
    assert_eq!(String::from_utf8_lossy(&out), want);
}

#[test]
fn type_system_v2_end_to_end_programs() {
    // #337, #210, #340, #94: flat LP64 LE structs, explicit box/unbox border with #95 taint/secret
    // refusal, [Slice T], [FnPtr], Unir wire output/frame-view, and native f32/f64 math.
    for file in [
        "type_system_v2_flat_structs.jacl",
        "type_system_v2_border_and_slices.jacl",
        "type_system_v2_unir_wire.jacl",
        "type_system_v2_native_floats.jacl",
    ] {
        let path = format!("{}/../../test/jacl/{file}", env!("CARGO_MANIFEST_DIR"));
        let src = std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("read {file}: {e}"));
        let want: String = src
            .lines()
            .filter_map(|l| l.strip_prefix("# expect: "))
            .map(|l| format!("{l}\n"))
            .collect();
        let (_, out) = run_jacl_file(&path);
        assert_eq!(String::from_utf8_lossy(&out), want, "{file}");
    }
}

#[test]
fn type_system_v2_flat_struct_c_ffi_parity() {
    // #340: pass a JACL flat LP64 LE struct pointer straight to C11 (`t_verify_flat_mixed`) and
    // verify exact sizeof, field offsets/values (u8/u64/i32/f64/u8[4]), and zeroed padding bytes.
    let src = "\
struct FlatMixed { u8 tag, u64 big, i32 count, f64 val, [Buf 4 u8] magic }\n\
extern t_verify_flat_mixed {[Ptr FlatMixed] m, i64 jacl_sz} i64\n\
proc main {} {\n\
  def m [FlatMixed tag 7 big 10000000007 count -42 val 3.5]\n\
  set $m->magic->0 0x7f\n\
  set $m->magic->1 0x45\n\
  set $m->magic->2 0x4c\n\
  set $m->magic->3 0x46\n\
  print [t_verify_flat_mixed [addr $m] [to i64 [sizeof FlatMixed]]]\n\
}\n\
main\n";
    let tmp = std::env::temp_dir().join(format!("jacl_flat_ffi_{}.jacl", std::process::id()));
    std::fs::write(&tmp, src).expect("write temp jacl");
    let cat = jacl_runtime_harness::translate_catalog();
    let catalog = LinkUnit { module: cat.module, exports: cat.exports, ..Default::default() };
    let path_str = tmp.to_str().unwrap();
    let (linked, entry) = link_program(path_str, emit_file(path_str), vec![catalog]);
    let _ = std::fs::remove_file(&tmp);
    let pb = temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start");
    let inst = temen_run::instantiate_with_imports(pb, jacl_imports()).expect("instantiate");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .unwrap_or_else(|e| panic!("flat struct C FFI on {backend:?}: {e}"));
        assert_eq!(String::from_utf8_lossy(&run.stdout), "9999999972\n", "{backend:?}");
    }
}

#[test]
fn type_system_v2_native_float_and_int_loop_ir_has_no_boxing() {
    // #94: verify tight typed f64 + i64 loops lower purely to native TEMEN IR float/int ops with
    // zero dynamic arithmetic or boxing runtime calls inside the raw proc body.
    let src = "\
proc sum_loop {i64 n} f64 {\n\
  mut f64 acc 0.0\n\
  mut i64 i 0\n\
  while [< $i $n] {\n\
    if [== [% $i 2] 0] {\n\
      set acc [+ $acc [to f64 $i]]\n\
    }\n\
    set i [+ $i 1]\n\
  }\n\
  return $acc\n\
}\n\
print [sum_loop 10]\n";
    let tmp = std::env::temp_dir().join(format!("jacl_native_loop_{}.jacl", std::process::id()));
    std::fs::write(&tmp, src).expect("write temp jacl");
    let out = Command::new(driver())
        .arg("--text")
        .arg("--file")
        .arg(&tmp)
        .output()
        .expect("emit --text");
    assert!(out.status.success(), "emit failed: {}", String::from_utf8_lossy(&out.stderr));
    let ir = String::from_utf8(out.stdout).expect("utf8 ir");
    // Find the raw proc function (takes `(i64, i64) -> (i64, i64)`).
    let raw_fn = ir
        .split("\nfunc ")
        .find(|f| f.contains("(i64, i64) -> (i64, i64)"))
        .unwrap_or_else(|| panic!("missing raw f64 return proc in IR:\n{ir}"));
    for forbidden in [
        "jacl_add",
        "jacl_sub",
        "jacl_mul",
        "jacl_lt",
        "jacl_mod",
        "jacl_eq",
        "jacl_f64_box",
        "jacl_f64_unbox",
        "jacl_i64_box",
        "jacl_i64_unbox",
    ] {
        assert!(
            !raw_fn.contains(forbidden),
            "raw loop proc must not call `{forbidden}`:\nfunc {raw_fn}"
        );
    }
    assert!(raw_fn.contains("f64.add"), "expected native f64.add in raw loop:\nfunc {raw_fn}");
    assert!(raw_fn.contains("i64.rem_s"), "expected native i64.rem_s in raw loop:\nfunc {raw_fn}");
    let (_, stdout) = run_jacl_file(tmp.to_str().unwrap());
    let _ = std::fs::remove_file(&tmp);
    assert_eq!(String::from_utf8_lossy(&stdout), "20\n");
}

#[test]
fn schema_and_match_runs_clean_on_temen() {
    let manifest_dir = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let path = manifest_dir.join("../../test/jacl/schema_and_match.jacl");
    let (_, stdout) = run_jacl_file(path.to_str().unwrap());
    assert_eq!(String::from_utf8_lossy(&stdout), "ok\n");
}

#[test]
fn first_class_caps_runs_clean_on_temen() {
    let manifest_dir = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let path = manifest_dir.join("../../test/jacl/first_class_caps.jacl");
    let (_, stdout) = run_jacl_file(path.to_str().unwrap());
    assert_eq!(String::from_utf8_lossy(&stdout), "ok\n");
}

#[test]
fn portable_and_resolver_runs_clean_on_temen() {
    // #374: end-to-end [portable] explicit captures, query.usc pushdown DAG,
    // and $$resolver pinned #blake3 / @petname#blake3 with independent BLAKE3 verification.
    let manifest_dir = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let path = manifest_dir.join("../../test/jacl/portable_and_resolver.jacl");
    let (_, stdout) = run_jacl_file(path.to_str().unwrap());
    assert_eq!(String::from_utf8_lossy(&stdout), "ok\n");
}

#[test]
fn portable_and_pinned_use_static_rejections_and_caps() {
    // #374: compile-time rejections for mut/Ptr/impure [portable] and unpinned @petname use,
    // plus static --caps footprint verification.
    let bad_cases: &[(&str, &str, &str)] = &[
        (
            "portable_mut",
            "mut x 1\ndef p [portable {x} { $x }]\n",
            "mut",
        ),
        (
            "portable_ptr",
            "def p [ptr-null [Ptr i32]]\ndef cl [portable {p} { $p }]\n",
            "value.usc-encodable",
        ),
        (
            "portable_impure",
            "def cl [portable {} { print \"hi\" }]\n",
            "pure",
        ),
        (
            "unpinned_petname",
            "use @alice/csv {parse}\n",
            "unpinned",
        ),
        (
            "bad_blake3_hex",
            "use #blake3:not64hex {x}\n",
            "64-hex",
        ),
    ];
    for (tag, src, needle) in bad_cases {
        let tmp = std::env::temp_dir().join(format!("jacl_374_{tag}_{}.jacl", std::process::id()));
        std::fs::write(&tmp, src).expect("write temp");
        let out = Command::new(driver())
            .arg("--file")
            .arg(&tmp)
            .output()
            .expect("run emit_jacl");
        let _ = std::fs::remove_file(&tmp);
        let stderr = String::from_utf8_lossy(&out.stderr);
        assert!(
            !out.status.success(),
            "{tag}: expected compile failure, got success"
        );
        assert!(
            stderr.to_lowercase().contains(&needle.to_lowercase()),
            "{tag}: expected stderr containing '{needle}', got: {stderr}"
        );
    }

    // Verify --caps records `resolver` for pinned `use` and treats `[portable]` as pure.
    let tmp = std::env::temp_dir().join(format!("jacl_374_caps_{}.jacl", std::process::id()));
    std::fs::write(
        &tmp,
        "def p [portable {} { + $it 1 }]\nuse #blake3:6e55b03e8aabc9a0a6e225b818ca407f673fa73ee9c6992c1edb6746a495a7f0 m\n",
    )
    .expect("write temp");
    let out = Command::new(driver())
        .arg("--caps")
        .arg("--file")
        .arg(&tmp)
        .output()
        .expect("run emit_jacl --caps");
    let _ = std::fs::remove_file(&tmp);
    assert!(out.status.success(), "--caps failed: {}", String::from_utf8_lossy(&out.stderr));
    let stdout = String::from_utf8_lossy(&out.stdout);
    assert!(stdout.contains("resolver"), "expected resolver cap in --caps output: {stdout}");
}




