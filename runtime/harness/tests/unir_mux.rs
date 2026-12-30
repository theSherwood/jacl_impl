//! Integration tests for `theSherwood/jacl_impl#308`:
//! `unir-stream::MuxCore` full-duplex multiplexed streams in `runtime/service_unir.c`.
//!
//! Spawns two real JACL child vats (`mux_server.jacl` responder + `mux_client.jacl` initiator)
//! over a single bidirectional Unir ring pair with real notifications (zero polling), exercising:
//! - Concurrent JACL fibers sharing one mux (RPC caller + server-initiated callback receiver)
//! - Full-duplex server-pushed callbacks interleaved while client RPCs are in flight
//! - Per-substream reset isolation (`mux-reset` on one substream does not disrupt sibling streams)
//! - Clean bidirectional `mux-finish` and `mux-close`
//! - Raw binary mode (`raw: true` + explicit catalog `entry`) on both JIT and bytecode engines.

use std::path::Path;
use std::process::Command;
use std::sync::Arc;

use jacl_runtime_harness::{child_image, link, translate_unit};
use temen_run::{Backend, HostCap, Outcome, RunConfig, Value};

const HARNESS_DIR: &str = env!("CARGO_MANIFEST_DIR");
const RUNTIME_DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/..");
const MUX_HOST_C: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/mux_host.c");
const MUX_CLIENT_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/mux_client.jacl");
const MUX_SERVER_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/mux_server.jacl");

fn build_mux_host_image() -> temen_ir::Module {
    let tag = format!("{}_{:?}", std::process::id(), std::thread::current().id());
    let tag: String = tag.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
    let ll = std::env::temp_dir().join(format!("jacl_mux_host_{tag}.ll"));
    let status = Command::new("clang")
        .args(["-O2", "-S", "-emit-llvm", "-fno-vectorize", "-fno-slp-vectorize", "-DNDEBUG"])
        .args(["--target=x86_64-unknown-linux-gnu"])
        .arg("-I")
        .arg(RUNTIME_DIR)
        .arg(MUX_HOST_C)
        .arg("-o")
        .arg(&ll)
        .status()
        .expect("spawn clang for mux_host.c");
    assert!(status.success(), "clang failed on mux_host.c");
    let host_unit = translate_unit(&ll);
    let _ = std::fs::remove_file(&ll);
    let linked = link(&[temen_ir::LinkUnit {
        module: host_unit.module,
        exports: host_unit.exports,
        ..Default::default()
    }])
    .expect("link mux_host with unir_cabi");
    let entry = linked
        .resolve_export("mux_host_main")
        .expect("mux_host_main export");
    let mut image =
        temen_ir::synth_manifest_start(linked, entry, true).expect("synth_manifest_start mux_host");
    let _ = jacl_runtime_harness::prune_linked_image(&mut image, &[]).expect("prune mux_host");
    temen_verify::verify_module(&image).expect("verify mux_host");
    image
}

fn run_mux_pair(server_path: &Path, client_path: &Path) -> String {
    let (srv_img, _) = child_image(server_path).expect("build mux server child image");
    let (cli_img, _) = child_image(client_path).expect("build mux client child image");
    let host_img = build_mux_host_image();

    let inst = temen_run::instantiate_with_imports(
        host_img,
        jacl_runtime_harness::default_imports(),
    )
    .expect("instantiate mux_host");

    let caps = [
        ("bin.server", HostCap::module(Arc::new(srv_img))),
        ("bin.client", HostCap::module(Arc::new(cli_img))),
        ("instantiator", HostCap::instantiator()),
        ("budget", HostCap::budget(None, None, None)),
        ("stdout", HostCap::stdout()),
    ];
    let config = RunConfig {
        memory_size_log2: Some(25),
        ..RunConfig::default()
    };

    let mut last_out = String::new();
    for backend in [Backend::Bytecode, Backend::Jit] {
        let res = inst
            .run_with_caps(backend, &config, &caps)
            .unwrap_or_else(|e| panic!("run_mux_pair on {backend:?}: {e:?}"));
        let out = String::from_utf8_lossy(&res.stdout).into_owned();
        let ret = match res.outcome {
            Outcome::Returned(ref v) => match v.first() {
                Some(Value::I64(x)) => *x,
                other => panic!("{backend:?}: unexpected return {other:?}, stdout={out:?}"),
            },
            Outcome::Exited(c) => panic!("{backend:?}: exited({c}), stdout={out:?}"),
        };
        assert_eq!(ret, 0, "{backend:?}: mux_host returned {ret}, stdout={out:?}");
        last_out = out;
    }
    last_out
}

#[test]
fn bidirectional_mux_client_handles_server_callbacks_during_concurrent_rpcs() {
    let out = run_mux_pair(Path::new(MUX_SERVER_JACL), Path::new(MUX_CLIENT_JACL));
    assert!(out.contains("mux-client ok"), "missing mux-client ok in stdout: {out:?}");
    assert!(out.contains("mux-server ok"), "missing mux-server ok in stdout: {out:?}");
}

#[test]
fn mux_raw_mode_and_custom_entry_roundtrip() {
    let pid = std::process::id();
    let srv = Path::new(HARNESS_DIR).join(format!("../../build/tmp_mux_raw_srv_{pid}.jacl"));
    let cli = Path::new(HARNESS_DIR).join(format!("../../build/tmp_mux_raw_cli_{pid}.jacl"));
    let _ = std::fs::create_dir_all(srv.parent().unwrap());

    std::fs::write(
        &srv,
        r#"
proc main {} {
  def m [mux "svc" "n" [map "role" "responder" "raw" $true]]
  assert [not [error? $m]]
  def acc [mux-accept $m $true]
  def sid [map-get $acc "stream"]
  def msg [mux-recv $m $sid $true]
  assert [== [map-get $msg "kind"] "data"]
  assert [== [map-get $msg "entry"] 7]
  assert [== [buf-string [map-get $msg "value"]] "raw-hello"]
  assert [== [mux-send $m $sid 9 "raw-reply"] $nil]
  def fin [mux-recv $m $sid $true]
  assert [== [map-get $fin "kind"] "fin"]
  assert [== [mux-finish $m $sid] $nil]
  assert [== [mux-close $m] $nil]
  print "mux-raw-server ok"
  0
}
main
"#,
    )
    .expect("write raw server");

    std::fs::write(
        &cli,
        r#"
proc main {} {
  def m [mux "svc" "n" [map "raw" $true]]
  assert [not [error? $m]]
  def sid [mux-stream $m "ordered"]
  assert [== [mux-send $m $sid 7 "raw-hello"] $nil]
  def rep [mux-recv $m $sid $true]
  assert [== [map-get $rep "kind"] "data"]
  assert [== [map-get $rep "entry"] 9]
  assert [== [buf-string [map-get $rep "value"]] "raw-reply"]
  assert [== [mux-finish $m $sid] $nil]
  def fin [mux-recv $m $sid $true]
  assert [== [map-get $fin "kind"] "fin"]
  assert [== [mux-close $m] $nil]
  print "mux-raw-client ok"
  0
}
main
"#,
    )
    .expect("write raw client");

    let out = run_mux_pair(&srv, &cli);
    let _ = std::fs::remove_file(&srv);
    let _ = std::fs::remove_file(&cli);
    assert!(out.contains("mux-raw-client ok"), "missing mux-raw-client ok: {out:?}");
    assert!(out.contains("mux-raw-server ok"), "missing mux-raw-server ok: {out:?}");
}

#[test]
fn stream_fs_keyed_map_and_text_roundtrip() {
    const SFS_HOST_C: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/stream_fs_host.c");
    const SFS_CLIENT_JACL: &str =
        concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/stream_fs_client.jacl");

    let tag = format!("sfs_{}_{:?}", std::process::id(), std::thread::current().id());
    let tag: String = tag
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || *c == '_')
        .collect();
    let ll = std::env::temp_dir().join(format!("jacl_{tag}.ll"));
    let status = Command::new("clang")
        .args([
            "-O2",
            "-S",
            "-emit-llvm",
            "-fno-vectorize",
            "-fno-slp-vectorize",
            "-DNDEBUG",
            "--target=x86_64-unknown-linux-gnu",
        ])
        .arg("-I")
        .arg(RUNTIME_DIR)
        .arg(SFS_HOST_C)
        .arg("-o")
        .arg(&ll)
        .status()
        .expect("spawn clang for stream_fs_host.c");
    assert!(status.success(), "clang failed on stream_fs_host.c");
    let host_unit = translate_unit(&ll);
    let _ = std::fs::remove_file(&ll);
    let linked = link(&[temen_ir::LinkUnit {
        module: host_unit.module,
        exports: host_unit.exports,
        ..Default::default()
    }])
    .expect("link stream_fs_host with unir_cabi");
    let entry = linked
        .resolve_export("stream_fs_host_main")
        .expect("stream_fs_host_main export");
    let mut host_img = temen_ir::synth_manifest_start(linked, entry, true)
        .expect("synth_manifest_start stream_fs_host");
    let _ = jacl_runtime_harness::prune_linked_image(&mut host_img, &[])
        .expect("prune stream_fs_host");
    temen_verify::verify_module(&host_img).expect("verify stream_fs_host");

    let (cli_img, _) = child_image(Path::new(SFS_CLIENT_JACL))
        .expect("build stream_fs_client child image");
    let inst = temen_run::instantiate_with_imports(
        host_img,
        jacl_runtime_harness::default_imports(),
    )
    .expect("instantiate stream_fs_host");

    let caps = [
        ("bin.client", HostCap::module(Arc::new(cli_img))),
        ("instantiator", HostCap::instantiator()),
        ("budget", HostCap::budget(None, None, None)),
        ("stdout", HostCap::stdout()),
    ];
    let config = RunConfig {
        memory_size_log2: Some(25),
        ..RunConfig::default()
    };

    for backend in [Backend::Bytecode, Backend::Jit] {
        let res = inst
            .run_with_caps(backend, &config, &caps)
            .unwrap_or_else(|e| panic!("stream_fs on {backend:?}: {e:?}"));
        let out = String::from_utf8_lossy(&res.stdout).into_owned();
        let ret = match res.outcome {
            Outcome::Returned(ref v) => match v.first() {
                Some(Value::I64(x)) => *x,
                other => panic!("{backend:?}: unexpected return {other:?}, stdout={out:?}"),
            },
            Outcome::Exited(c) => panic!("{backend:?}: exited({c}), stdout={out:?}"),
        };
        assert_eq!(ret, 0, "{backend:?}: stream_fs_host returned {ret}, stdout={out:?}");
        assert!(
            out.contains("stream-fs-client ok"),
            "{backend:?}: missing stream-fs-client ok in stdout: {out:?}"
        );
    }
}

#[test]
fn mount_cap_stat_list_read_in_pure_jacl() {
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("jacl_mount_cap_{pid}"));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(dir.join("sub")).expect("create scratch mount dir");
    std::fs::write(dir.join("init.jacl"), b"def x 42\n").expect("write init.jacl");
    std::fs::write(dir.join("sub/note.txt"), b"hello-from-mount").expect("write note.txt");

    let prog = Path::new(HARNESS_DIR).join(format!("../../build/tmp_mount_cap_{pid}.jacl"));
    let _ = std::fs::create_dir_all(prog.parent().unwrap());
    std::fs::write(
        &prog,
        r#"
proc main {} {
  def st [mount-stat "mnt" "init.jacl"]
  assert [== [map-get $st "kind"] "file"]
  assert [== [map-get $st "size"] 9]

  def st_def [mount-stat "sub"]
  assert [== [map-get $st_def "kind"] "dir"]

  assert [== [mount-stat "missing.txt"] $nil]

  def root_entries [mount-list]
  assert [== [length $root_entries] 2]
  assert [== [index $root_entries 0] "init.jacl"]
  assert [== [index $root_entries 1] "sub"]

  def sub_entries [mount-list "mnt" "sub"]
  assert [== [length $sub_entries] 1]
  assert [== [index $sub_entries 0] "note.txt"]

  assert [== [mount-read "init.jacl"] "def x 42\n"]
  assert [== [mount-read "mnt" "sub/note.txt"] "hello-from-mount"]

  ## Path traversal must be refused fail-closed.
  def bad [mount-read "../etc/passwd"]
  assert [error? $bad]

  print "mount-cap-jacl ok"
  0
}
main
"#,
    )
    .expect("write tmp_mount_cap.jacl");

    let (img, _) = jacl_runtime_harness::root_image(&prog).expect("build root image for mount_cap");
    let _ = std::fs::remove_file(&prog);

    let inst = temen_run::instantiate_with_imports(
        img,
        jacl_runtime_harness::default_imports(),
    )
    .expect("instantiate mount_cap");
    let caps = [
        ("mnt", temen_run::fs::host_fs(dir.clone())),
        ("stdout", HostCap::stdout()),
    ];
    let config = RunConfig {
        memory_size_log2: Some(25),
        ..RunConfig::default()
    };
    for backend in [Backend::Bytecode, Backend::Jit] {
        let res = inst
            .run_with_caps(backend, &config, &caps)
            .unwrap_or_else(|e| panic!("mount_cap on {backend:?}: {e:?}"));
        let out = String::from_utf8_lossy(&res.stdout).into_owned();
        assert!(
            out.contains("mount-cap-jacl ok"),
            "{backend:?}: missing mount-cap-jacl ok in stdout: {out:?}"
        );
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn typed_conn_flat_struct_roundtrip_in_pure_jacl() {
    let pid = std::process::id();
    let srv = Path::new(HARNESS_DIR).join(format!("../../build/tmp_conn_srv_{pid}.jacl"));
    let cli = Path::new(HARNESS_DIR).join(format!("../../build/tmp_conn_cli_{pid}.jacl"));
    let _ = std::fs::create_dir_all(srv.parent().unwrap());

    std::fs::write(
        &srv,
        r#"
schema Msg {i32 code, i32 value}

proc main {} {
  def s [schema-of Msg]
  def c [conn-serve "svc" $s "n"]
  assert [not [error? $c]]

  def m [conn-recv $c $true]
  assert [not [error? $m]]
  assert [== [map-get $m "entry"] 0]
  def req [frame-view Msg [map-get $m "bytes"]]
  assert [== $req->code 7]
  assert [== $req->value 21]

  def rep [Msg code $req->code value [* $req->value 2]]
  assert [== [conn-send $c 0 $rep] $nil]

  assert [== [conn-close $c] $nil]
  print "conn-server ok"
  0
}
main
"#,
    )
    .expect("write tmp_conn_srv.jacl");

    std::fs::write(
        &cli,
        r#"
schema Msg {i32 code, i32 value}

proc main {} {
  def s [schema-of Msg]
  def c [conn-connect "svc" $s "n"]
  assert [not [error? $c]]

  def req [Msg code 7 value 21]
  assert [== [conn-send $c 0 $req] $nil]

  def m [conn-recv $c $true]
  assert [not [error? $m]]
  assert [== [map-get $m "entry"] 0]
  def rep [frame-view Msg [map-get $m "bytes"]]
  assert [== $rep->code 7]
  assert [== $rep->value 42]

  assert [== [conn-close $c] $nil]
  print "conn-client ok"
  0
}
main
"#,
    )
    .expect("write tmp_conn_cli.jacl");

    let out = run_mux_pair(&srv, &cli);
    let _ = std::fs::remove_file(&srv);
    let _ = std::fs::remove_file(&cli);
    assert!(out.contains("conn-server ok"), "missing conn-server ok: {out:?}");
    assert!(out.contains("conn-client ok"), "missing conn-client ok: {out:?}");
}

#[test]
fn typed_rpc_call_and_unsolicited_event_queue_in_pure_jacl() {
    let pid = std::process::id();
    let srv = Path::new(HARNESS_DIR).join(format!("../../build/tmp_rpc_srv_{pid}.jacl"));
    let cli = Path::new(HARNESS_DIR).join(format!("../../build/tmp_rpc_cli_{pid}.jacl"));
    let _ = std::fs::create_dir_all(srv.parent().unwrap());

    std::fs::write(
        &srv,
        r#"
schema Msg {i32 code, i32 value}

def rpc-schema [map "types" [vec "i32" [map "struct" [map "name" "Msg" "fields" [vec [map "name" "code" "type" 0] [map "name" "value" "type" 0]]]]] "substreams" [vec [map "name" "rpc" "type" 1 "profile" 0] [map "name" "ev" "type" 1 "profile" 0]]]

proc main {} {
  def s [schema $rpc-schema]
  def r [rpc-serve "svc" $s "n"]
  assert [not [error? $r]]

  def m [rpc-recv $r $true]
  assert [not [error? $m]]
  assert [== [map-get $m "entry"] 0]
  def req [frame-view Msg [map-get $m "bytes"]]
  assert [== $req->code 7]
  assert [== $req->value 21]

  ## Push an unsolicited event (entry 1) BEFORE the reply (entry 0) to prove rpc-call buffers it.
  def ev [Msg code 99 value 123]
  assert [== [rpc-send $r 1 $ev] $nil]
  def rep [Msg code $req->code value [* $req->value 2]]
  assert [== [rpc-send $r 0 $rep] $nil]

  assert [== [rpc-close $r] $nil]
  print "rpc-server ok"
  0
}
main
"#,
    )
    .expect("write tmp_rpc_srv.jacl");

    std::fs::write(
        &cli,
        r#"
schema Msg {i32 code, i32 value}

def rpc-schema [map "types" [vec "i32" [map "struct" [map "name" "Msg" "fields" [vec [map "name" "code" "type" 0] [map "name" "value" "type" 0]]]]] "substreams" [vec [map "name" "rpc" "type" 1 "profile" 0] [map "name" "ev" "type" 1 "profile" 0]]]

proc main {} {
  def s [schema $rpc-schema]
  def r [rpc-connect "svc" $s "n"]
  assert [not [error? $r]]

  def req [Msg code 7 value 21]
  def rep_bytes [rpc-call $r 0 $req 0]
  assert [not [error? $rep_bytes]]
  def rep [frame-view Msg $rep_bytes]
  assert [== $rep->code 7]
  assert [== $rep->value 42]

  ## The unsolicited event sent before the reply must be waiting in the local queue.
  assert [== [rpc-queued $r] 1]
  def ev_msg [rpc-recv $r $true]
  assert [not [error? $ev_msg]]
  assert [== [map-get $ev_msg "entry"] 1]
  def ev [frame-view Msg [map-get $ev_msg "bytes"]]
  assert [== $ev->code 99]
  assert [== $ev->value 123]
  assert [== [rpc-queued $r] 0]

  assert [== [rpc-close $r] $nil]
  print "rpc-client ok"
  0
}
main
"#,
    )
    .expect("write tmp_rpc_cli.jacl");

    let out = run_mux_pair(&srv, &cli);
    let _ = std::fs::remove_file(&srv);
    let _ = std::fs::remove_file(&cli);
    assert!(out.contains("rpc-server ok"), "missing rpc-server ok: {out:?}");
    assert!(out.contains("rpc-client ok"), "missing rpc-client ok: {out:?}");
}
