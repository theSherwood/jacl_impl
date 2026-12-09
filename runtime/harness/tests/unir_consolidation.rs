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
    temen_run::Imports::new()
        .provide("write", HostCap::stdout())
        .provide("read", HostCap::stdin())
        .provide("exit", HostCap::exit())
        .provide("stdin", HostCap::stdin())
        .provide("vm_region_create", HostCap::memory(4))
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
  assert [map-has $cs "device/battery"]
  assert [map-has $cs "ui/cells"]

  assert [map-has $bs "ls"]
  assert [map-has $bs "grep"]
  assert [not [map-has $bs "battery"]]

  def ls_cap [map-get $bs "ls"]
  def grep_cap [map-get $bs "grep"]
  assert [== [map-get $ls_cap "__cap"] $true]
  assert [== [cap-label $ls_cap] "bin.ls"]
  assert [== [cap-label $grep_cap] "bin/grep"]
  assert [== [cap-label [map-get $ls_cap "handle"]] "bin.ls"]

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
    assert_eq!(log2, 26);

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
