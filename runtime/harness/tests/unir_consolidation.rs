//! Integration tests for `jacl_impl#304` (Stages 1–4):
//! - Stage 1: `CAP_SELF LIST/LABEL` namespace reflection (`[caps]`, `[bins]`, `[cap-label]`),
//!   `unir-ns` `bin/<name>` command lookup, and zero-poll pipeline finish wakes (`#270`)
//! - Stage 2–3: Stage 4 compile-once PIC shared libraries (`PicLibraryCache`, `shares_code`) and
//!   first-class `Cap(CapRef)` capability values crossing vat boundaries via `value.usc` (`unir#42`)
//! - Stage 4: Hermetic `UnirTextOS` JACL shell profile (`test/jacl/unir_textos_shell.jacl`).

use std::path::Path;
use std::sync::Arc;

use jacl_runtime_harness::pic::{link_unit_from_module, PicEngine, PicLibraryCache};
use jacl_runtime_harness::{child_image, emit_program, host_cap, link_image, translate_runtime};
use temen_run::{Backend, HostCap, Outcome, RunConfig, Value};

const REPO_ROOT: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");

fn jacl_imports() -> temen_run::Imports {
    jacl_runtime_harness::default_imports()
}

fn run_jacl_with_caps(path: &Path, caps: &[(&str, HostCap)]) -> (i64, String) {
    let program = emit_program(path).unwrap_or_else(|e| panic!("emit {}: {e}", path.display()));
    let (image, _log2) = link_image(program, translate_runtime(), false)
        .unwrap_or_else(|e| panic!("link {}: {e}", path.display()));
    let inst = temen_run::instantiate_with_imports(image, jacl_imports()).expect("instantiate");
    let config = RunConfig::default();

    let bc = inst
        .run_with_caps(Backend::Bytecode, &config, caps)
        .expect("run bytecode");
    let jit = inst
        .run_with_caps(Backend::Jit, &config, caps)
        .expect("run cranelift");

    assert_eq!(bc.outcome, jit.outcome, "bytecode vs cranelift outcome mismatch");
    assert_eq!(bc.stdout, jit.stdout, "bytecode vs cranelift stdout mismatch");
    let ret = match bc.outcome {
        Outcome::Returned(ref v) => match v.first() {
            Some(Value::I64(x)) => *x,
            other => panic!("unexpected returned value {other:?}"),
        },
        Outcome::Exited(c) => panic!("exited({c}) instead of returning"),
    };
    (ret, String::from_utf8_lossy(&bc.stdout).into_owned())
}

#[test]
fn caps_bins_and_cap_label_reflect_live_namespace() {
    let src = r#"
proc main {} {
  def cs [caps]
  def bs [bins]
  assert [map-has $cs "bin.ls"]
  assert [map-has $cs "bin/grep"]
  assert [map-has $cs "tui.nisaba"]
  assert [map-has $cs "device/battery"]
  assert [map-has $cs "ui/cells"]

  assert [map-has $bs "ls"]
  assert [map-has $bs "grep"]
  assert [map-has $bs "nisaba"]
  assert [not [map-has $bs "battery"]]

  def ls_cap [map-get $bs "ls"]
  def grep_cap [map-get $bs "grep"]
  def tui_cap [map-get $bs "nisaba"]
  assert [== [map-get $ls_cap "__cap"] $true]
  assert [== [cap-label $ls_cap] "bin.ls"]
  assert [== [cap-label $grep_cap] "bin/grep"]
  assert [== [cap-label $tui_cap] "tui.nisaba"]
  assert [== [cap-label [map-get $ls_cap "handle"]] "bin.ls"]

  ## Single-stage `!nisaba` dispatches to full_screen_job when `tui.nisaba` is granted (#363).
  def r [!nisaba "foo.txt"]
  assert [error? $r]
  assert [== [to-string [error-val $r]] "full-screen: only in a job"]

  print "caps-reflect ok"
  0
}
main
"#;
    let path = std::env::temp_dir().join(format!("jacl_caps_reflect_{}.jacl", std::process::id()));
    std::fs::write(&path, src).expect("write temp jacl");
    let caps = [
        ("bin.ls", host_cap(|_, _, _| 0)),
        ("bin/grep", host_cap(|_, _, _| 0)),
        ("tui.nisaba", host_cap(|_, _, _| 0)),
        ("device/battery", host_cap(|_, _, _| 85)),
        ("ui/cells", host_cap(|_, _, _| 0)),
    ];
    let (ret, out) = run_jacl_with_caps(&path, &caps);
    let _ = std::fs::remove_file(&path);
    assert_eq!(ret & 0xFFFFFFFF, 0, "expected 0, got 0x{:016x}", ret as u64);
    assert_eq!(out.trim(), "caps-reflect ok");
}

#[test]
fn stage4_pic_library_shares_code_across_domains() {
    use temen_kernel::Limits;
    use temen_runtime::{exit_values, run_linked, RunConfig as RtRunConfig, RunMode};

    let lib_ir = r#"
memory 20
type 0 func (i64) -> (i64)
export 0 func "jacl_add_ten" 0

func (i64) -> (i64) {
block 0 (vx: i64) {
  vc = i64.const 10
  vr = i64.add vx vc
  return vr
}
}
"#;
    let make_guest = |init: i64| {
        format!(
            r#"
memory 20
type 0 func (i64) -> (i64)
import 0 func "jacl_add_ten" 0
export 0 func "main" 0

func () -> (i64) {{
block 0 () {{
  vdummy = i32.const 0
  vx = i64.const {init}
  vr = call.sym 0 vdummy (vx)
  return vr
}}
}}
"#
        )
    };

    let lib_unit = link_unit_from_module(temen_text::parse_module(lib_ir).expect("parse lib"));
    let unit_a = link_unit_from_module(temen_text::parse_module(&make_guest(20)).expect("parse a"));
    let unit_b = link_unit_from_module(temen_text::parse_module(&make_guest(35)).expect("parse b"));

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let lib1 = cache
            .get_or_compile(engine, "libjacl_core", &lib_unit)
            .expect("compile lib once");
        let lib2 = cache
            .get_or_compile(engine, "libjacl_core", &lib_unit)
            .expect("cache hit");
        assert_eq!(cache.compile_count(), 1);
        assert!(
            lib1.shares_code(&lib2),
            "cached PIC library must share executable code pages"
        );

        let prog_a = cache
            .link_closed(engine, "guest_a", &unit_a, &[lib1], Some("main"))
            .expect("link guest A");
        let prog_b = cache
            .link_closed(engine, "guest_b", &unit_b, &[lib2], Some("main"))
            .expect("link guest B");

        let make_cfg = || RtRunConfig {
            mode: RunMode::Cooperative,
            limits: Limits::default(),
            ..RtRunConfig::default()
        };
        let out_a = run_linked(&prog_a, &[], make_cfg());
        let out_b = run_linked(&prog_b, &[], make_cfg());
        assert_eq!(exit_values(&out_a.exit), Some(&[30][..]));
        assert_eq!(exit_values(&out_b.exit), Some(&[45][..]));
    }
}

#[test]
fn value_usc_cap_ref_crosses_vat_boundary_over_bin_slash() {
    // Spawn `tests/pipelines/value.jacl` granted under unir-ns `bin/value` and send a first-class
    // capability ref across the vat boundary twice (parent -> child -> parent via jv_Value_Cap).
    let stage_path = Path::new(REPO_ROOT).join("runtime/harness/tests/pipelines/value.jacl");
    let (stage_img, log2) = child_image(&stage_path).expect("build value child image");
    // #161: dynamic GC heap + lazy stacks + out-of-BSS unir_map shrink the window from 64 MiB (26) to <= 8 MiB (23).
    assert!(log2 <= 23, "expected shrunk window <= 8 MiB (log2 <= 23), got 2^{log2}");

    let parent_src = r#"
proc main {} {
  def cap [map __cap $true handle 42 type_id 9]
  def back {!value "args" $cap}
  assert [not [error? $back]]
  def got [vec-get $back 2]
  assert [== [map-get $got "__cap"] $true]
  assert [== [map-get $got "handle"] 42]
  assert [== [map-get $got "type_id"] 9]
  print "cap-cross-vat ok"
  0
}
main
"#;
    let parent_path =
        std::env::temp_dir().join(format!("jacl_cap_cross_vat_{}.jacl", std::process::id()));
    std::fs::write(&parent_path, parent_src).expect("write parent jacl");

    let caps = [
        ("bin/value", HostCap::module(Arc::new(stage_img))),
        ("instantiator", HostCap::instantiator()),
        ("budget", HostCap::budget(None, None, None)),
    ];
    let (ret, out) = run_jacl_with_caps(&parent_path, &caps);
    let _ = std::fs::remove_file(&parent_path);
    assert_eq!(ret & 0xFFFFFFFF, 0, "expected 0, got 0x{:016x}", ret as u64);
    assert_eq!(out.trim(), "cap-cross-vat ok");
}

#[test]
fn stage4_pic_libtemen_alloc_and_libjaclrt_compile_once_and_share_code() {
    use temen_kernel::{BudgetId, Limits};
    use temen_runtime::{
        exit_values, run_linked, GrantKind, InitialGrant, RunConfig as RtRunConfig, RunMode,
    };

    let alloc_guest_ir = r#"
memory 20
type 0 func (i64, i64) -> (i64)
type 1 func (i64, i64) -> ()
import 0 func "malloc" 0
import 1 func "free" 1
export 0 func "main" 0

func () -> (i64) {
block 0 () {
  vd = i32.const 0
  vsp = i64.const 524288
  vsz = i64.const 256
  vp = call.sym 0 vd (vsp, vsz)
  vval = i64.const 4242
  i64.store vp vval
  vgot = i64.load vp
  call.sym 1 vd (vsp, vp)
  return vgot
}
}
"#;
    let guest_unit =
        link_unit_from_module(temen_text::parse_module(alloc_guest_ir).expect("parse alloc guest"));

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let a1 = cache.get_or_compile_alloc(engine).expect("compile libtemen_alloc");
        let a2 = cache.get_or_compile_alloc(engine).expect("cache hit libtemen_alloc");
        assert!(a1.shares_code(&a2), "{engine:?}: libtemen_alloc must share code");

        let j1 = cache.get_or_compile_jaclrt(engine).expect("compile libjaclrt");
        let j2 = cache.get_or_compile_jaclrt(engine).expect("cache hit libjaclrt");
        assert!(j1.shares_code(&j2), "{engine:?}: libjaclrt must share code");
        assert_eq!(cache.compile_count(), 2, "{engine:?}: each PIC lib compiles once");

        let linked = cache
            .link_with_alloc(engine, "alloc_guest", &guest_unit, &[], Some("main"))
            .expect("link guest with libtemen_alloc");
        let cfg = RtRunConfig {
            mode: RunMode::Cooperative,
            limits: Limits::default(),
            reserved_size_log2: Some(temen_ir::default_reserved_log2()),
            initial_grants: vec![
                InitialGrant {
                    name: "memory".to_string(),
                    kind: GrantKind::AddressSpace {
                        base: 0,
                        size: 1u64 << 30,
                    },
                },
                InitialGrant {
                    name: "budget".to_string(),
                    kind: GrantKind::Budget(BudgetId::ROOT),
                },
            ],
            ..RtRunConfig::default()
        };
        let out = run_linked(&linked, &[], cfg);
        assert_eq!(exit_values(&out.exit), Some(&[4242][..]), "{engine:?}: {:?}", out.exit);
    }
}

#[test]
fn reachability_pruning_stubs_most_runtime_functions_for_minimal_program() {
    let fib_path = Path::new(REPO_ROOT).join("test/jacl/bench_scaled/fib.jacl");
    let program = emit_program(&fib_path).expect("emit fib.jacl");
    let rt = jacl_runtime_harness::runtime_for_program(&program, false);
    let total_rt = rt.module.funcs.len();
    let (image, log2) = link_image(program, rt, false).expect("link fib.jacl");
    // Count functions whose body was stubbed to a single unreachable trap block.
    let stubbed = image
        .funcs
        .iter()
        .filter(|f| {
            f.blocks.len() == 1
                && f.blocks[0].insts.is_empty()
                && matches!(f.blocks[0].term, temen_ir::Terminator::Unreachable)
        })
        .count();
    let live = image.funcs.len() - stubbed;
    assert!(
        stubbed > total_rt / 2,
        "expected >50% of {total_rt} runtime functions stubbed for fib.jacl, got {stubbed} stubbed ({live} live)"
    );
    assert!(live < 120, "expected <120 live functions for fib.jacl, got {live}");
    assert!(log2 <= 22, "minimal core program window must be <= 4 MiB (2^22), got 2^{log2}");
}

#[test]
fn unir_textos_shell_runs_clean_on_temen() {
    let path = Path::new(REPO_ROOT).join("test/jacl/unir_textos_shell.jacl");
    let caps = [
        ("bin/ls", host_cap(|_, _, _| 0)),
        ("bin.cat", host_cap(|_, _, _| 0)),
        ("device/battery", host_cap(|_, _, _| 92)),
        ("ui/cells", host_cap(|_, _, _| 0)),
    ];
    let (ret, out) = run_jacl_with_caps(&path, &caps);
    assert_eq!(ret & 0xFFFFFFFF, 0, "expected 0, got 0x{:016x}", ret as u64);
    assert_eq!(out.trim(), "unir-textos-shell ok");
}

#[test]
fn core_runtime_has_zero_unir_symbols() {
    let core = jacl_runtime_harness::translate_runtime_core();
    let bad_exports: Vec<_> = core
        .exports
        .iter()
        .filter(|(n, _)| n.starts_with("unir_"))
        .map(|(n, _)| n.as_str())
        .collect();
    assert!(
        bad_exports.is_empty(),
        "pure core runtime must not export unir_* symbols: {bad_exports:?}"
    );
    let bad_imports: Vec<_> = core
        .module
        .imports
        .iter()
        .filter(|i| i.name.starts_with("unir_"))
        .map(|i| i.name.as_str())
        .collect();
    assert!(
        bad_imports.is_empty(),
        "pure core runtime must not import unir_* symbols: {bad_imports:?}"
    );
    let linked = jacl_runtime_harness::link(&[temen_ir::LinkUnit {
        module: core.module,
        exports: core.exports,
        ..Default::default()
    }])
    .expect("link pure core runtime");
    assert!(
        !linked.exports.iter().any(|e| e.name.starts_with("unir_")),
        "linked core jaclrt.temen must not carry unir_* exports"
    );
}

#[test]
fn pic_libjaclrt_runs_programs_and_shares_code() {
    let dir = std::env::temp_dir().join(format!("jacl_pic_test_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("mkdir");
    let p1 = dir.join("p1.jacl");
    let p2 = dir.join("p2.jacl");
    std::fs::write(&p1, "print [+ 20 22]\n").expect("write p1");
    std::fs::write(&p2, "def xs [vec 1 2 3 4]\nprint [count $xs]\n").expect("write p2");

    let m1 = emit_program(&p1).expect("emit p1");
    let m2 = emit_program(&p2).expect("emit p2");

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let o1 = cache
            .run_jacl_program(engine, "p1", m1.clone(), Vec::new(), Vec::new())
            .expect("pic run p1");
        assert_eq!(
            String::from_utf8_lossy(&o1.stdout),
            "42\n",
            "{engine:?} p1 exit={:?}",
            o1.exit
        );
        assert_eq!(
            cache.compile_count(),
            2,
            "{engine:?}: libtemen_gc + libjaclrt_core compiled once each"
        );

        let o2 = cache
            .run_jacl_program(engine, "p2", m2.clone(), Vec::new(), Vec::new())
            .expect("pic run p2");
        assert_eq!(
            String::from_utf8_lossy(&o2.stdout),
            "4\n",
            "{engine:?} p2 exit={:?}",
            o2.exit
        );
        assert_eq!(
            cache.compile_count(),
            2,
            "{engine:?}: second program must reuse cached libtemen_gc + libjaclrt_core without recompiling"
        );
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn standalone_non_shell_repl_eval_works() {
    let dir = std::env::temp_dir().join(format!("jacl_standalone_repl_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("mkdir");
    let prog = dir.join("nisaba_like.jacl");
    std::fs::write(
        &prog,
        "repl-eval \"def answer 10\"\n\
         print [repl-eval \"+ \\x24answer 32\"]\n",
    )
    .expect("write standalone repl program");

    let (image, _log2) =
        jacl_runtime_harness::repl::repl_image(&prog, false).expect("build standalone repl image");
    let inst = temen_run::instantiate(image).expect("instantiate standalone repl");
    let cfg = temen_run::RunConfig {
        jit_code: Some(jacl_runtime_harness::open_disk_code_cache()),
        ..Default::default()
    };
    let out = inst
        .run(temen_run::Backend::Bytecode, &cfg)
        .expect("run standalone repl");
    assert_eq!(
        String::from_utf8_lossy(&out.stdout),
        "42\n",
        "standalone non-shell repl-eval failed: {:?}",
        out.outcome
    );
    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#96: linking pure JACL programs against the `-DJACL_SINGLE_THREADED` runtime
/// (built over `TEMEN_GC_SINGLE_THREADED` `libtemen_gc` with zero atomics/futexes/fibers)
/// makes the entire linked program admit whole-program wasm-tier emission (`mixed_ok == true`)
/// after `optimize_module` + `outline_cap_calls`, and runs with exact expected output.
#[test]
fn single_threaded_runtime_admits_whole_program_wasm_emit() {
    let dir = std::env::temp_dir().join(format!("jacl_wasm_emit_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("mkdir");
    let fib_path = dir.join("fib.jacl");
    std::fs::write(
        &fib_path,
        "proc fib {n} {\n\
           if [<= $n 1] { return $n }\n\
           + [fib [- $n 1]] [fib [- $n 2]]\n\
         }\n\
         print [fib 20]\n",
    )
    .expect("write fib.jacl");

    let program = emit_program(&fib_path).expect("emit fib");
    assert!(
        !jacl_runtime_harness::program_uses_concurrency(&program),
        "fib should be detected as non-concurrent"
    );
    let rt = jacl_runtime_harness::translate_runtime_single_threaded();
    let (mut image, _log2) =
        jacl_runtime_harness::link_image(program, rt, false).expect("link single-threaded fib");

    // Verify execution matches interp == JIT first.
    let inst = temen_run::instantiate(image.clone()).expect("instantiate fib");
    let run = inst
        .run_diff(&temen_run::RunConfig::default())
        .expect("run fib interp==jit");
    assert_eq!(String::from_utf8_lossy(&run.stdout), "6765\n");

    // Run the exact browser wasm-tier emission pipeline (`optimize_module` + `outline_cap_calls` +
    // `compile_module_tierup_b2_paged`, matching `temen-browser::coop_emit_for`).
    let _ = temen_opt::optimize_module(&mut image);
    let orig_funcs = image.funcs.len();
    temen_wasm_jit::outline_cap_calls(&mut image);
    let analysis = temen_wasm_jit::analyze(&image);

    // Every original (non-cap-wrapper) reachable function must be in the wasm-JIT subset:
    // zero atomics, zero futexes, zero fibers in user code, runtime, or GC.
    let non_cap_blockers: Vec<usize> = (0..orig_funcs)
        .filter(|&i| analysis.reachable[i] && !analysis.in_subset[i])
        .collect();
    assert!(
        non_cap_blockers.is_empty(),
        "single-threaded fib must have zero non-cap wasm-tier blockers; got {non_cap_blockers:?}"
    );

    // Emit the real WebAssembly binary via `compile_module_tierup_b2_paged` and assert every
    // reachable original function (including user `fib`, `__jacl_entry`, `jacl_alloc`, GC) is emitted!
    let table_log2 =
        10u32.max((image.funcs.len().max(1) as u64).next_power_of_two().trailing_zeros());
    let host = temen_wasm_jit::BounceHost { spill: false, parks: false, ..Default::default() };
    let (wasm, emit) = temen_wasm_jit::compile_module_tierup_b2_paged(
        &image,
        false,
        table_log2,
        12,
        host,
    )
    .expect("compile_module_tierup_b2_paged must emit single-threaded fib");

    let n_emit = emit.iter().filter(|&&e| e).count();
    let unemitted_orig: Vec<usize> = (0..orig_funcs)
        .filter(|&i| analysis.reachable[i] && !emit[i])
        .collect();
    eprintln!(
        "wasm-tier emit (fib, -DJACL_SINGLE_THREADED): wasm={} bytes, emit={}/{orig_funcs} original funcs (+{} cap bounce wrappers), _start_emitted={}",
        wasm.len(),
        n_emit,
        image.funcs.len() - orig_funcs,
        emit[0]
    );
    assert!(wasm.len() > 1024, "emitted wasm binary must be non-empty");
    assert!(emit[0], "_start (calling __jacl_entry and user fib) must be emitted to WebAssembly");
    assert!(
        unemitted_orig.is_empty(),
        "every reachable original function (user + runtime + GC) must be emitted; missed={unemitted_orig:?}"
    );
    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#270 slice 2: scheduler-owned timers (Option A: exact `JACL_WAIT_ABS` when "clock"
/// is granted, relative subtraction otherwise) and notification-armed `[channel]` read/write
/// waits, including immediate cancellation of both without wedging the channel's `busy` flag.
#[test]
fn scheduler_owned_timers_and_armable_channel_waits() {
    let dir = std::env::temp_dir().join(format!("jacl_sched_waits_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("mkdir");
    let prog = dir.join("sched_waits.jacl");
    std::fs::write(
        &prog,
        r#"# mode: concurrent
proc main {} {
  # 1. Three concurrent timers complete in deadline order (0.01 < 0.04 < 0.08).
  def order [atom [vec]]
  def t_slow [spawn { sleep 0.08; swap $order [\ vec-push $it "slow"]; 0 }]
  def t_fast [spawn { sleep 0.01; swap $order [\ vec-push $it "fast"]; 0 }]
  def t_mid  [spawn { sleep 0.04; swap $order [\ vec-push $it "mid"];  0 }]
  await $t_slow
  await $t_fast
  await $t_mid
  def got [deref $order]
  assert [== $got [vec "fast" "mid" "slow"]]

  # 2. Cancel wakes a long scheduler-owned sleep, a blocked armable channel read, and a
  #    blocked armable channel write at once, leaving the channel ends usable afterwards.
  def {w1, r1} [channel 2]
  def {w2, r2} [channel 1]
  write $w2 "fill"
  def f_sleep [spawn { sleep 30; 0 }]
  def f_read  [spawn { read $r1 16 }]
  def f_write [spawn { write $w2 "blocked" }]
  sleep 0.01
  assert [cancel $f_sleep]
  assert [cancel $f_read]
  assert [cancel $f_write]
  assert [== [error-val [await $f_sleep]] "cancelled"]
  assert [== [error-val [await $f_read]] "cancelled"]
  assert [== [error-val [await $f_write]] "cancelled"]

  # Channel ends must not be wedged after cancelling a blocked reader/writer.
  write $w1 "ok"
  def b1 [read $r1 16]
  assert [== [buf-string $b1] "ok"]
  def b2 [read $r2 16]
  assert [== [buf-string $b2] "fill"]
  close $w1
  close $r1
  close $w2
  close $r2
  print "sched-waits ok"
  0
}
main
"#,
    )
    .expect("write sched_waits.jacl");

    let clock_cap = || {
        host_cap(|_, _, _| {
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map_or(0, |d| d.as_nanos() as i64)
        })
    };

    // Case A: with "clock" capability granted (JACL_WAIT_ABS exact deadlines).
    let t0 = std::time::Instant::now();
    let (ret_clk, out_clk) = run_jacl_with_caps(&prog, &[("clock", clock_cap())]);
    assert!(
        t0.elapsed() < std::time::Duration::from_secs(30),
        "with-clock run took {:?} (cancel failed to wake 30s sleep?)",
        t0.elapsed()
    );
    assert_eq!(
        ret_clk & 0xFFFFFFFF,
        0,
        "with-clock returned 0x{:016x}, stdout={out_clk:?}",
        ret_clk as u64
    );
    assert_eq!(out_clk.trim(), "sched-waits ok");

    // Case B: without "clock" capability (Option A relative timeout fallback).
    let t1 = std::time::Instant::now();
    let (ret_noclk, out_noclk) = run_jacl_with_caps(&prog, &[]);
    assert!(
        t1.elapsed() < std::time::Duration::from_secs(30),
        "no-clock run took {:?} (cancel failed to wake 30s sleep?)",
        t1.elapsed()
    );
    assert_eq!(
        ret_noclk & 0xFFFFFFFF,
        0,
        "no-clock returned 0x{:016x}, stdout={out_noclk:?}",
        ret_noclk as u64
    );
    assert_eq!(out_noclk.trim(), "sched-waits ok");

    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#352: persistent `CodeDir v5` + zero-AST wire PIC replay across fresh `PicLibraryCache`
/// instances compiles `libtemen_gc` + `libjaclrt_core` on a cold cache and replays both from disk
/// with zero runtime compilations on a warm cache.
#[test]
fn pic_codedir_v5_persists_and_replays_across_caches() {
    let dir = std::env::temp_dir().join(format!("jacl_pic_codedir_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("mkdir");
    let codedir = dir.join("codedir");
    let p1 = dir.join("p1.jacl");
    std::fs::write(&p1, "print [* 6 7]\n").expect("write p1");
    let m1 = emit_program(&p1).expect("emit p1");

    // 1. Cold cache: compiles & flushes lazily compiled runtime functions to CodeDir v5.
    {
        let mut cold = PicLibraryCache::kept_in(&codedir).expect("open cold CodeDir");
        let out = cold
            .run_jacl_program(PicEngine::Cranelift, "p1", m1.clone(), Vec::new(), Vec::new())
            .expect("cold pic run");
        assert_eq!(String::from_utf8_lossy(&out.stdout), "42\n");
        assert_eq!(cold.compile_count(), 2, "cold run compiles gc + jaclrt_core");
    }

    // 2. Fresh cache over the same CodeDir: replays both runtime libraries from disk.
    {
        let mut warm = PicLibraryCache::kept_in(&codedir).expect("open warm CodeDir");
        let out = warm
            .run_jacl_program(PicEngine::Cranelift, "p1", m1, Vec::new(), Vec::new())
            .expect("warm pic run");
        assert_eq!(String::from_utf8_lossy(&out.stdout), "42\n");
        assert_eq!(
            warm.disk_replay_count(),
            2,
            "warm cache must replay libtemen_gc + libjaclrt_core from CodeDir v5"
        );
        assert_eq!(
            warm.compile_count(),
            0,
            "warm cache must not recompile cached PIC libraries"
        );
    }

    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#353: Stage 4 PIC runs programs with explicit `fs` (`host_fs` and `MemFsHandle`) and
/// `exec` (`host_exec`) capability grants while sharing compiled `libtemen_gc` + `libjaclrt_core`.
#[test]
fn pic_fs_and_exec_grants_share_code_across_domains() {
    use jacl_runtime_harness::pic::{host_exec_grant, host_fs_grant, mem_fs_grant, PicRunOpts};

    let dir = std::env::temp_dir().join(format!("jacl_pic_caps_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    let fs_root = dir.join("root");
    std::fs::create_dir_all(fs_root.join("tmp")).expect("mkdir fs_root");
    std::fs::write(fs_root.join("hello.txt"), "from-host-fs").expect("write hello.txt");

    let p_fs = dir.join("fs_test.jacl");
    std::fs::write(&p_fs, "print [read-file \"/hello.txt\"]\n").expect("write fs_test.jacl");
    let p_exec = dir.join("exec_test.jacl");
    std::fs::write(&p_exec, "print [!echo -n \"pic-exec-ok\"]\n").expect("write exec_test.jacl");

    let m_fs = emit_program(&p_fs).expect("emit fs_test");
    let m_exec = emit_program(&p_exec).expect("emit exec_test");

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let o1 = cache
            .run_jacl_program_with_opts(
                engine,
                "fs_host",
                m_fs.clone(),
                PicRunOpts {
                    fs_grant: Some(host_fs_grant(fs_root.clone())),
                    ..Default::default()
                },
            )
            .expect("pic run host_fs");
        assert_eq!(
            String::from_utf8_lossy(&o1.stdout),
            "from-host-fs\n",
            "{engine:?} host_fs exit={:?} stderr={}",
            o1.exit,
            String::from_utf8_lossy(&o1.stderr)
        );
        assert_eq!(cache.compile_count(), 2);

        let mem_fs = temen_fs::MemFsHandle::seeded(
            &[("hello.txt".to_string(), b"from-mem-fs".to_vec())],
            &["tmp".to_string()],
        );
        let o2 = cache
            .run_jacl_program_with_opts(
                engine,
                "fs_mem",
                m_fs.clone(),
                PicRunOpts {
                    fs_grant: Some(mem_fs_grant(mem_fs)),
                    ..Default::default()
                },
            )
            .expect("pic run mem_fs");
        assert_eq!(String::from_utf8_lossy(&o2.stdout), "from-mem-fs\n");
        assert_eq!(
            cache.compile_count(),
            2,
            "{engine:?}: host_fs + mem_fs must reuse cached libtemen_gc + libjaclrt_core"
        );

        let o3 = cache
            .run_jacl_program_with_opts(
                engine,
                "exec1",
                m_exec.clone(),
                PicRunOpts {
                    exec_grant: Some(host_exec_grant(&["echo"])),
                    ..Default::default()
                },
            )
            .expect("pic run exec1");
        assert_eq!(
            String::from_utf8_lossy(&o3.stdout),
            "pic-exec-ok\n",
            "{engine:?} exec1 exit={:?} stderr={}",
            o3.exit,
            String::from_utf8_lossy(&o3.stderr)
        );
        // `jacl_exec` routes through `unir_cabi`, so Auto promotes to the Unir profile
        // (reusing cached `libtemen_gc` and compiling `unir_cabi` + `libunir_dd` + `libjaclrt` once).
        assert_eq!(cache.compile_count(), 5);

        let o4 = cache
            .run_jacl_program_with_opts(
                engine,
                "exec2",
                m_exec.clone(),
                PicRunOpts {
                    exec_grant: Some(host_exec_grant(&["echo"])),
                    ..Default::default()
                },
            )
            .expect("pic run exec2");
        assert_eq!(String::from_utf8_lossy(&o4.stdout), "pic-exec-ok\n");
        assert_eq!(
            cache.compile_count(),
            5,
            "{engine:?}: second exec domain must reuse cached libtemen_gc + unir_cabi + libunir_dd + libjaclrt"
        );
    }

    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#353: Unir-profile Stage 4 PIC dynamically links `libtemen_gc` + `unir_cabi` +
/// `libunir_dd` + `libjaclrt` once and shares executable code pages across isolated domains.
#[test]
fn pic_unir_profile_shares_code_across_domains() {
    use jacl_runtime_harness::pic::{PicRunOpts, PicRuntimeProfile};

    let dir = std::env::temp_dir().join(format!("jacl_pic_unir_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("mkdir");
    let p1 = dir.join("u1.jacl");
    let p2 = dir.join("u2.jacl");
    std::fs::write(
        &p1,
        "def {w, r} [channel 4]\nwrite $w \"unir-pic\"\nprint [buf-string [read $r 16]]\n",
    )
    .expect("write u1");
    std::fs::write(
        &p2,
        "def {w, r} [channel 4]\nwrite $w \"domain-2\"\nprint [buf-string [read $r 16]]\n",
    )
    .expect("write u2");

    let m1 = emit_program(&p1).expect("emit u1");
    let m2 = emit_program(&p2).expect("emit u2");

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let o1 = cache
            .run_jacl_program_with_opts(
                engine,
                "u1",
                m1.clone(),
                PicRunOpts {
                    profile: PicRuntimeProfile::Unir,
                    ..Default::default()
                },
            )
            .expect("pic unir u1");
        assert_eq!(
            String::from_utf8_lossy(&o1.stdout),
            "unir-pic\n",
            "{engine:?} u1 exit={:?} stderr={}",
            o1.exit,
            String::from_utf8_lossy(&o1.stderr)
        );
        assert_eq!(
            cache.compile_count(),
            4,
            "{engine:?}: compiles libtemen_gc + unir_cabi + libunir_dd + libjaclrt once"
        );

        let o2 = cache
            .run_jacl_program_with_opts(
                engine,
                "u2",
                m2.clone(),
                PicRunOpts {
                    profile: PicRuntimeProfile::Unir,
                    ..Default::default()
                },
            )
            .expect("pic unir u2");
        assert_eq!(String::from_utf8_lossy(&o2.stdout), "domain-2\n");
        assert_eq!(
            cache.compile_count(),
            4,
            "{engine:?}: second Unir domain reuses cached PIC libraries"
        );
        let l1 = cache.get_or_compile_jaclrt(engine).expect("jaclrt");
        let l2 = cache.get_or_compile_jaclrt(engine).expect("jaclrt");
        assert!(l1.shares_code(&l2), "{engine:?}: libjaclrt must share code");
        let u1 = cache.get_or_compile_unir_cabi(engine).expect("unir_cabi");
        let u2 = cache.get_or_compile_unir_cabi(engine).expect("unir_cabi");
        assert!(u1.shares_code(&u2), "{engine:?}: unir_cabi must share code");
    }

    let _ = std::fs::remove_dir_all(&dir);
}

/// jacl_impl#353 + temen#3471: REPL/shell vats run as Stage 4 PIC (`libtemen_gc` + `unir_cabi` +
/// `libunir_dd` + `libjaclrt_repl` + §22 `Jit`), executing `repl-eval` dynamically while sharing
/// runtime code pages across isolated REPL domains.
#[test]
fn pic_repl_vat_runs_repl_eval_and_shares_code() {
    use jacl_runtime_harness::pic::{PicRunOpts, PicRuntimeProfile};

    let dir = std::env::temp_dir().join(format!("jacl_pic_repl_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("mkdir");
    let p1 = dir.join("r1.jacl");
    let p2 = dir.join("r2.jacl");
    std::fs::write(
        &p1,
        "repl-eval \"def base 10\"\nprint [repl-eval \"+ \\x24base 32\"]\n",
    )
    .expect("write r1");
    std::fs::write(
        &p2,
        "repl-eval \"proc sq {x} { * \\x24x \\x24x }\"\nprint [repl-eval \"sq 9\"]\n",
    )
    .expect("write r2");

    let m1 = emit_program(&p1).expect("emit r1");
    let m2 = emit_program(&p2).expect("emit r2");

    for engine in [PicEngine::Cranelift, PicEngine::Bytecode] {
        let mut cache = PicLibraryCache::new();
        let o1 = cache
            .run_jacl_program_with_opts(
                engine,
                "r1",
                m1.clone(),
                PicRunOpts {
                    profile: PicRuntimeProfile::Repl,
                    ..Default::default()
                },
            )
            .expect("pic repl r1");
        assert_eq!(
            String::from_utf8_lossy(&o1.stdout),
            "42\n",
            "{engine:?} repl r1 exit={:?} stderr={}",
            o1.exit,
            String::from_utf8_lossy(&o1.stderr)
        );
        assert_eq!(cache.compile_count(), 4);

        let o2 = cache
            .run_jacl_program_with_opts(
                engine,
                "r2",
                m2.clone(),
                PicRunOpts {
                    profile: PicRuntimeProfile::Repl,
                    ..Default::default()
                },
            )
            .expect("pic repl r2");
        assert_eq!(
            String::from_utf8_lossy(&o2.stdout),
            "81\n",
            "{engine:?} repl r2 exit={:?} stderr={}",
            o2.exit,
            String::from_utf8_lossy(&o2.stderr)
        );
        assert_eq!(
            cache.compile_count(),
            4,
            "{engine:?}: second REPL vat reuses cached libtemen_gc + unir_cabi + libunir_dd + libjaclrt_repl"
        );
        let r1 = cache.get_or_compile_jaclrt_repl(engine).expect("repl");
        let r2 = cache.get_or_compile_jaclrt_repl(engine).expect("repl");
        assert!(r1.shares_code(&r2), "{engine:?}: libjaclrt_repl must share code");
    }

    let _ = std::fs::remove_dir_all(&dir);
}


