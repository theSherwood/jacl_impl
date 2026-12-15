//! P2.1 — IR builder round-trip proof.
//!
//! Compiles the JACL-owned IR builder (`codegen/irbuilder.c`) plus a demo emitter
//! (`codegen/tests/emit_demo.c`) natively, runs it to get the temen-text for each
//! module, then parses → verifies → runs on interp + JIT — "Spike-1, but via the
//! builder." Covers literals/arithmetic, an SSA loop with block args (block-local
//! SSA), an intra-module direct call, a load/store memory round-trip, and a
//! `call.import` linked against the real runtime artifact (reusing the P2.0 path).
//!
//! For import-free modules it also asserts the builder's output is already the
//! *canonical* temen-text (`text == print_module(parse_module(text))`).
//!
//! It also gates the **binary** serializer (`irb_to_encoded`) against the text one:
//! `decode_unit(irb_to_encoded(m))` must equal `parse_module(irb_to_text(m))` across the
//! whole corpus (`encoded_binary_matches_text_module`) — item 1 of the guest-JIT staging
//! plan, since the §22 `Jit` capability consumes the binary form directly.

use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;

use jacl_runtime_harness::translate_runtime;
use temen_ir::{link, LinkUnit, Module, ValType};
use temen_kernel::{ContextExit, Value};

const CODEGEN_DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../codegen");

/// Build the demo emitter once per test process.
fn emitter() -> &'static Path {
    static BIN: OnceLock<PathBuf> = OnceLock::new();
    BIN.get_or_init(|| {
        let out = std::env::temp_dir().join(format!("jacl_emit_demo_{}", std::process::id()));
        let status = Command::new("clang")
            .args(["-O1", "-Wall", "-Wextra", "-Werror", "-o"])
            .arg(&out)
            .arg(format!("{CODEGEN_DIR}/irbuilder.c"))
            .arg(format!("{CODEGEN_DIR}/tests/emit_demo.c"))
            .status()
            .expect("spawn clang (is clang installed?)");
        assert!(status.success(), "clang failed to build the IR-builder demo");
        out
    })
    .as_path()
}

/// Emit one module's temen-text via the builder.
fn emit(module: &str) -> String {
    let out = Command::new(emitter())
        .arg(module)
        .output()
        .expect("run emit_demo");
    assert!(
        out.status.success(),
        "emit_demo {module} failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    String::from_utf8(out.stdout).expect("emit_demo output is UTF-8")
}

/// Emit one module's temen-encode **binary** via the builder (`irb_to_encoded`).
fn emit_encoded(module: &str) -> Vec<u8> {
    let out = Command::new(emitter())
        .arg(module)
        .arg("--encoded")
        .output()
        .expect("run emit_demo --encoded");
    assert!(
        out.status.success(),
        "emit_demo {module} --encoded failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    out.stdout
}

/// Run `entry` on bytecode + JIT, assert both equal `want` (normalized to the entry's
/// result type), and that the two backends agree.
fn check(module: &Module, entry: u32, args: &[Value], want: i64) {
    let rty = module.funcs[entry as usize].results[0];
    let slots: Vec<i64> = args
        .iter()
        .map(|v| match v {
            Value::I32(x) => *x as i64,
            Value::I64(x) => *x,
            other => panic!("unsupported arg {other:?}"),
        })
        .collect();
    let raw_i = match temen_runtime::run_module(module, entry, &slots, temen_runtime::RunConfig::default())
        .expect("bytecode run")
        .exit
    {
        ContextExit::Returned(s) => s[0],
        other => panic!("bytecode did not return: {other:?}"),
    };
    let iv = match rty {
        ValType::I32 => raw_i as u32 as i64,
        ValType::I64 => raw_i,
        other => panic!("unhandled result type {other:?}"),
    };

    let raw = match temen_runtime::run_cranelift(module, entry, &slots, temen_runtime::RunConfig::default())
        .expect("jit run")
        .exit
    {
        ContextExit::Returned(s) => s[0],
        other => panic!("jit did not return: {other:?}"),
    };
    let jv = match rty {
        ValType::I32 => raw as u32 as i64,
        ValType::I64 => raw,
        other => panic!("unhandled result type {other:?}"),
    };

    let want_norm = match rty {
        ValType::I32 => want as u32 as i64,
        _ => want,
    };
    assert_eq!(iv, want_norm, "bytecode entry {entry}");
    assert_eq!(jv, want_norm, "jit entry {entry}");
}

/// Parse + verify a self-contained (import-free) module, asserting the builder
/// emitted canonical temen-text.
fn parse_self_contained(module: &str) -> Module {
    let text = emit(module);
    let m = temen_text::parse_module(&text).unwrap_or_else(|e| panic!("parse {module}: {e:?}"));
    assert_eq!(
        text,
        temen_text::print_module(&m),
        "builder output for {module} is not canonical temen-text"
    );
    temen_verify::verify_module(&m).unwrap_or_else(|e| panic!("verify {module}: {e:?}"));
    m
}

#[test]
fn add2_arithmetic() {
    let m = parse_self_contained("add2");
    check(&m, 0, &[Value::I32(40), Value::I32(2)], 42);
    check(&m, 0, &[Value::I32(-5), Value::I32(8)], 3);
}

#[test]
fn sum_to_loop_with_block_args() {
    let m = parse_self_contained("sum_to");
    check(&m, 0, &[Value::I32(5)], 15);
    check(&m, 0, &[Value::I32(10)], 55);
    check(&m, 0, &[Value::I32(100)], 5050);
}

#[test]
fn direct_intra_module_call() {
    let m = parse_self_contained("call_addone");
    // func 1 (call_addone) calls func 0 (addone).
    check(&m, 1, &[Value::I32(41)], 42);
}

#[test]
fn multi_result_call_binds_every_result() {
    // `v2, v3 = call 0(v0, v1)` — one instruction, two consecutive value ids. The builder's
    // old `nresults == 1 ? 1 : 0` clamp dropped the second result silently, so nothing above
    // it could use a multi-result callee. parse_self_contained also asserts the printed text
    // is canonical, which is the real gate on the `v2, v3 = ` binding.
    let text = emit("multires");
    assert!(
        text.contains("v2, v3 = call 0(v0, v1)"),
        "expected a two-value binding:\n{text}"
    );
    let m = parse_self_contained("multires");
    // divmod(23, 5) = (4, 3); the caller folds them as q * 10 + r.
    check(&m, 1, &[Value::I32(23), Value::I32(5)], 43);
    check(&m, 1, &[Value::I32(-7), Value::I32(2)], -31); // (-3, -1) -> -30 + -1
}

#[test]
fn single_result_call_refuses_a_multi_result_callee() {
    // The guard that makes the old failure impossible: asking irb_call (one result) for a
    // two-result callee aborts instead of dropping the extra. Observed out-of-process,
    // because the refusal is an abort().
    let out = Command::new(emitter())
        .arg("multires_misuse")
        .output()
        .expect("run emit_demo");
    assert!(!out.status.success(), "irb_call accepted a two-result callee");
    let err = String::from_utf8_lossy(&out.stderr);
    assert!(
        err.contains("irb_call callee has 2 results"),
        "expected the multi-result refusal, got:\n{err}"
    );
}

#[test]
fn memory_load_store_round_trip() {
    let m = parse_self_contained("mem_roundtrip");
    // Store above the unconditional 16 KiB NULL guard (#1094: `[0, module_null_guard())` is
    // Unmapped on every module, so a low address like 64 now faults by design). The guest's real
    // scratch/heap already lives above the guard; this just picks a valid in-window address.
    let addr = temen_ir::module_null_guard() as i64 + 64;
    check(&m, 0, &[Value::I64(addr), Value::I64(0x1234_5678)], 0x1234_5678);
}

#[test]
#[ignore = "pre-existing link-model drift: runtime now imports `write`; old `link` + direct \
            interp/jit can't bind manifest capabilities. Needs the powerbox/`run_diff` model \
            (see codegen.rs::run_case_full and ISSUES.md). Fails identically on the base commit."]
fn closure_via_call_indirect() {
    // A hand-built closure (ref.func + closure object + call_indirect), linked against
    // the runtime: a closure over `+upval(10)` applied to 32 -> 42.
    let program = temen_text::parse_module(&emit("closure")).expect("parse closure");
    let rt = translate_runtime();
    let entry_sp = rt.entry_sp;
    let entry = rt.module.funcs.len() as u32;
    let linked = link(&[
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit { module: program, ..Default::default() },
    ])
    .expect("link closure program");
    assert!(linked.imports.is_empty(), "unresolved: {:?}", linked.imports);
    temen_verify::verify_module(&linked).expect("verify linked closure");

    let i32_val = |x: i32| ((0x02u64 << 56) | (x as u32 as u64)) as i64;
    let slots = [entry_sp as i64];
    let iv = match temen_runtime::run_module(&linked, entry, &slots, temen_runtime::RunConfig::default()).expect("bytecode").exit {
        ContextExit::Returned(s) => s[0],
        o => panic!("bytecode: {o:?}"),
    };
    assert_eq!(iv, i32_val(42), "bytecode closure");
    let jv = match temen_runtime::run_cranelift(&linked, entry, &slots, temen_runtime::RunConfig::default()).expect("jit").exit {
        ContextExit::Returned(s) => s[0],
        o => panic!("jit: {o:?}"),
    };
    assert_eq!(jv, i32_val(42), "jit closure");
}

#[test]
#[ignore = "pre-existing link-model drift: runtime now imports `write`; old `link` + direct \
            interp/jit can't bind manifest capabilities. Needs the powerbox/`run_diff` model \
            (see codegen.rs::run_case_full and ISSUES.md). Fails identically on the base commit."]
fn gc_keeps_live_root_across_collect() {
    // Build a live 3-element vector, leak some unreachable junk vectors (in a helper
    // whose frame is gone on return), then jacl_gc_collect. The live root must survive
    // — shadow roots keep it across the collect, so its nodes aren't swept
    // and length reads 3. Validates GC root discipline for codegen-shaped IR.
    let program = temen_text::parse_module(&emit("gc")).expect("parse gc");
    let rt = translate_runtime();
    let entry_sp = rt.entry_sp;
    let entry = rt.module.funcs.len() as u32;
    let linked = link(&[
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit { module: program, ..Default::default() },
    ])
    .expect("link gc");
    temen_verify::verify_module(&linked).expect("verify gc");

    let want = ((0x02u64 << 56) | 3) as i64; // jaclval_i32(3)
    let slots = [entry_sp as i64];
    let iv = match temen_runtime::run_module(&linked, entry, &slots, temen_runtime::RunConfig::default()).expect("bytecode gc").exit {
        ContextExit::Returned(s) => s[0],
        o => panic!("bytecode gc: {o:?}"),
    };
    assert_eq!(iv, want, "bytecode gc");
    let jv = match temen_runtime::run_cranelift(&linked, entry, &slots, temen_runtime::RunConfig::default()).expect("jit gc").exit {
        ContextExit::Returned(s) => s[0],
        o => panic!("jit gc: {o:?}"),
    };
    assert_eq!(jv, want, "jit gc");
}

#[test]
#[ignore = "pre-existing link-model drift: runtime now imports `write`; old `link` + direct \
            interp/jit can't bind manifest capabilities, and the entry takes explicit args the \
            paramless powerbox `_start` can't supply. Needs the powerbox/`run_diff` model (see \
            codegen.rs::run_case_full and ISSUES.md). Fails identically on the base commit."]
fn call_import_linked_against_runtime() {
    // The builder emits a program calling jacl_add via call.import; link it against
    // the separately-translated runtime (P2.0 path) and run.
    let text = emit("call_jacl_add");
    let program = temen_text::parse_module(&text).expect("parse call_jacl_add");

    let rt = translate_runtime();
    let entry_sp = rt.entry_sp;
    let rt_func_count = rt.module.funcs.len() as u32;
    let linked = link(&[
        LinkUnit {
            module: rt.module,
            exports: rt.exports,
            ..Default::default()
        },
        LinkUnit {
            module: program,
            ..Default::default()
        },
    ])
    .expect("link builder program against runtime");
    assert!(linked.imports.is_empty(), "unresolved: {:?}", linked.imports);
    temen_verify::verify_module(&linked).expect("verify linked");

    // jacl_add(40, 2) == 42, as i32 JaclVals (tag 0x02 in the high byte).
    let i32_val = |x: i32| ((0x02u64 << 56) | (x as u32 as u64)) as i64;
    check(
        &linked,
        rt_func_count,
        &[
            Value::I64(entry_sp as i64),
            Value::I64(i32_val(40)),
            Value::I64(i32_val(2)),
        ],
        i32_val(42),
    );
}

/// The binary serializer (`irb_to_encoded`) is gated against the text one: for every
/// demo module, decoding the emitted temen-encode bytes must yield the *same* `Module` the
/// text path produces via `parse_module`. This is item 1 of the guest-JIT staging plan —
/// the §22 `Jit` capability consumes these bytes directly, so binary and text must agree
/// bit-for-bit at the `Module` level (import/type interning, opcode bytes, LEB128, section
/// order). Covers all 12 instruction kinds and every terminator across the corpus.
#[test]
fn float_cast_and_bulk_memory() {
    let m = parse_self_contained("float_mem");
    let addr = temen_ir::module_null_guard() as i64 + 64;
    let x = 4.0f64.to_bits() as i64;
    let want = (-(4.0f64 * 2.5 + 1.5)).to_bits() as i64;
    check(&m, 0, &[Value::I64(addr), Value::I64(x)], want);
}

#[test]
fn encoded_binary_matches_text_module() {
    for module in [
        "add2",
        "sum_to",
        "call_addone",
        "multires",
        "mem_roundtrip",
        "call_jacl_add",
        "closure",
        "gc",
        "float_mem",
    ] {
        let from_text = temen_text::parse_module(&emit(module))
            .unwrap_or_else(|e| panic!("parse text {module}: {e:?}"));
        // irb emits a v9 **object** (pre-link unit) — decode it with `decode_unit`
        // (`decode_module` rejects objects). The demo corpus uses no `data.self`, so the
        // decoded Module equals the text one.
        let from_binary = temen_encode::decode_unit(&emit_encoded(module))
            .unwrap_or_else(|e| panic!("decode object {module}: {e:?}"));
        assert_eq!(
            from_binary, from_text,
            "irb_to_encoded({module}) decodes to a different Module than parse_module(irb_to_text)"
        );
    }
}
