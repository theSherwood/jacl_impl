//! End-to-end tests for the host-embedded JACL engine API (`include/jacl_embed.h`, #309):
//! - Reusable `EmbedVm` without taking over `main`, repeated calls on Bytecode + JIT (differential
//!   byte-for-byte `value.usc` parity).
//! - Pure/confined mode (`JACL_EMBED_PURE`) rejecting ambient capabilities (`read-file`, `exec`).
//! - Shared host heap mode (`JACL_EMBED_APP_HEAP`, #301).
//! - Structured `value.usc` exchange (maps, vectors, strings, integers, booleans, errors).
//! - Registered host callbacks (`jacl_vm_register_host_fn` / `[host-call ...]`).
//! - Deterministic `fuel_budget` exhaustion returning `JACL_EMBED_ERR_FUEL` and recovering cleanly
//!   on subsequent calls on the same VM instance.
//! - Direct C ABI exercise (`jacl_vm_init` -> `jacl_vm_register_host_fn` -> `jacl_vm_load_module`
//!   -> `jacl_vm_call` -> `jacl_vm_destroy`).

use std::ffi::{CStr, CString, c_void};
use std::ptr;

use jacl_runtime_harness::embed::{
    EmbedValue, EmbedVm, JACL_EMBED_APP_HEAP, JACL_EMBED_ERR_DENIED, JACL_EMBED_ERR_FUEL,
    JACL_EMBED_ERR_NOT_FOUND, JACL_EMBED_ERR_TOO_SMALL, JACL_EMBED_ERR_TRAP, JACL_EMBED_OK,
    JACL_EMBED_PURE, jacl_vm_call, jacl_vm_destroy, jacl_vm_init, jacl_vm_load_module,
    jacl_vm_register_host_fn,
};
use temen_run::Backend;

const LENS_MODULE: &str = r#"
# Pure JACL Lens-style module: summarizes items, calls a registered host function,
# raises structured errors, and includes an infinite loop for fuel-budget testing.

proc add {a b} {
  + $a $b
}

proc preview_node {node} {
  def name [map-get $node "name"]
  def size [map-get $node "size"]
  def bonus [host-call "weight_for" [vec $name $size]]
  def score [+ $size $bonus]
  map "title" [concat "file:" $name] "score" $score "large" [> $score 100]
}

proc fail_with {msg} {
  error $msg
}

proc infinite_loop {} {
  mut i 0
  while {== 1 1} {
    set i [+ $i 1]
  }
  $i
}
"#;

#[test]
fn pure_confinement_rejects_ambient_capabilities() {
    let mut vm = EmbedVm::new(JACL_EMBED_PURE);
    let bad_fs = r#"
proc leak {} {
  read-file "/etc/passwd"
}
"#;
    let err = vm
        .load_module(bad_fs, 0, &[])
        .expect_err("read-file must be denied in pure mode");
    assert_eq!(err.0, JACL_EMBED_ERR_DENIED);
    assert!(
        err.1.contains("read-file"),
        "expected read-file in error, got: {}",
        err.1
    );

    let bad_exec = r#"
proc run_cmd {} {
  exec "ls"
}
"#;
    let err2 = vm
        .load_module(bad_exec, 0, &[])
        .expect_err("exec must be denied in pure mode");
    assert_eq!(err2.0, JACL_EMBED_ERR_DENIED);
    assert!(err2.1.contains("exec"), "got: {}", err2.1);
}

#[test]
fn embedded_vm_repeated_calls_host_callbacks_fuel_and_recovery_diff() {
    let mut vm = EmbedVm::new(JACL_EMBED_PURE);
    vm.register_host_fn_rust("weight_for", |args_frame| {
        let EmbedValue::Vec(items) = EmbedValue::decode(args_frame)? else {
            return Err("expected Vec".into());
        };
        let EmbedValue::Text(name) = &items[0] else {
            return Err("expected Text name".into());
        };
        let bonus = (name.len() as i32) * 10;
        EmbedValue::I32(bonus).encode()
    });
    vm.load_module(LENS_MODULE, 0, &[])
        .expect("pure lens module compiles and loads");

    // 1. Repeated calls on Bytecode AND JIT produce identical canonical value.usc bytes.
    let args_add = EmbedValue::Vec(vec![EmbedValue::I32(19), EmbedValue::I32(23)])
        .encode()
        .unwrap();
    let bc_add = vm
        .call_on_backend(Backend::Bytecode, "add", &args_add, 5_000_000)
        .expect("bytecode add");
    let jit_add = vm
        .call_on_backend(Backend::Jit, "add", &args_add, 5_000_000)
        .expect("jit add");
    assert_eq!(bc_add, jit_add, "bytecode and JIT value.usc bytes must match");
    assert_eq!(EmbedValue::decode(&jit_add).unwrap(), EmbedValue::I32(42));

    // 2. Structured Map argument + registered host callback + structured Map return.
    let node_arg = EmbedValue::Vec(vec![EmbedValue::Map(vec![
        (
            EmbedValue::Text("name".into()),
            EmbedValue::Text("chapter1.md".into()),
        ),
        (EmbedValue::Text("size".into()), EmbedValue::I32(50)),
    ])])
    .encode()
    .unwrap();
    let bc_prev = vm
        .call_on_backend(Backend::Bytecode, "preview_node", &node_arg, 5_000_000)
        .expect("bytecode preview_node");
    let jit_prev = vm
        .call_on_backend(Backend::Jit, "preview_node", &node_arg, 5_000_000)
        .expect("jit preview_node");
    assert_eq!(bc_prev, jit_prev);
    let EmbedValue::Map(entries) = EmbedValue::decode(&jit_prev).unwrap() else {
        panic!("expected Map reply");
    };
    let lookup = |k: &str| {
        entries
            .iter()
            .find(|(ek, _)| ek == &EmbedValue::Text(k.into()))
            .map(|(_, v)| v.clone())
    };
    assert_eq!(
        lookup("title"),
        Some(EmbedValue::Text("file:chapter1.md".into()))
    );
    // "chapter1.md".len() == 11 -> bonus = 110 -> score = 50 + 110 = 160 -> large = true.
    assert_eq!(lookup("score"), Some(EmbedValue::I32(160)));
    assert_eq!(lookup("large"), Some(EmbedValue::Bool(true)));

    // 3. Fuel exhaustion returns JACL_EMBED_ERR_FUEL cleanly without crashing.
    for backend in [Backend::Bytecode, Backend::Jit] {
        let fuel_err = vm
            .call_on_backend(backend, "infinite_loop", &[], 20_000)
            .expect_err("infinite loop must exhaust fuel");
        assert_eq!(
            fuel_err.0, JACL_EMBED_ERR_FUEL,
            "{backend:?}: expected fuel error, got {fuel_err:?}"
        );
    }

    // 4. JACL error value returns JACL_EMBED_ERR_TRAP with Error value.usc payload.
    let err_arg = EmbedValue::Vec(vec![EmbedValue::Text("bad lens input".into())])
        .encode()
        .unwrap();
    let trap_err = vm
        .call_on_backend(Backend::Jit, "fail_with", &err_arg, 5_000_000)
        .expect_err("fail_with must return trap");
    assert_eq!(trap_err.0, JACL_EMBED_ERR_TRAP);
    assert!(trap_err.1.contains("bad lens input"), "got: {}", trap_err.1);

    // 5. After BOTH fuel exhaustion and a trapped call, the SAME VM keeps serving calls cleanly!
    let args_after = EmbedValue::Vec(vec![EmbedValue::I32(100), EmbedValue::I32(23)])
        .encode()
        .unwrap();
    let after_ok = vm
        .call("add", &args_after, 5_000_000)
        .expect("VM stays healthy after fuel exhaustion and traps");
    assert_eq!(EmbedValue::decode(&after_ok).unwrap(), EmbedValue::I32(123));
}

unsafe extern "C" fn c_weight_callback(
    user_data: *mut c_void,
    args_value_usc: *const u8,
    args_len: usize,
    out_value_usc: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    let mult = *(user_data as *const i32);
    let slice = std::slice::from_raw_parts(args_value_usc, args_len);
    let Ok(EmbedValue::Vec(items)) = EmbedValue::decode(slice) else {
        return JACL_EMBED_ERR_TRAP;
    };
    let Some(EmbedValue::Text(name)) = items.first() else {
        return JACL_EMBED_ERR_TRAP;
    };
    let reply = EmbedValue::I32((name.len() as i32) * mult)
        .encode()
        .unwrap();
    *out_len = reply.len();
    if reply.len() > out_cap {
        return JACL_EMBED_ERR_TOO_SMALL;
    }
    ptr::copy_nonoverlapping(reply.as_ptr(), out_value_usc, reply.len());
    JACL_EMBED_OK
}

#[test]
fn c_abi_end_to_end_with_app_heap() {
    unsafe {
        let vm = jacl_vm_init(JACL_EMBED_PURE | JACL_EMBED_APP_HEAP);
        assert!(!vm.is_null());

        let mut mult: i32 = 5;
        let cb_name = CString::new("weight_for").unwrap();
        assert_eq!(
            jacl_vm_register_host_fn(
                vm,
                cb_name.as_ptr(),
                Some(c_weight_callback),
                (&mut mult as *mut i32).cast::<c_void>()
            ),
            JACL_EMBED_OK
        );

        let mut err_buf = [0i8; 256];
        let rc = jacl_vm_load_module(
            vm,
            LENS_MODULE.as_ptr().cast(),
            LENS_MODULE.len(),
            JACL_EMBED_PURE,
            ptr::null(),
            0,
            err_buf.as_mut_ptr(),
            err_buf.len(),
        );
        assert_eq!(
            rc,
            JACL_EMBED_OK,
            "load_module failed: {}",
            CStr::from_ptr(err_buf.as_ptr()).to_string_lossy()
        );

        // Call preview_node via C ABI.
        let proc_prev = CString::new("preview_node").unwrap();
        let node_arg = EmbedValue::Vec(vec![EmbedValue::Map(vec![
            (
                EmbedValue::Text("name".into()),
                EmbedValue::Text("notes.md".into()),
            ),
            (EmbedValue::Text("size".into()), EmbedValue::I32(10)),
        ])])
        .encode()
        .unwrap();
        let mut out_buf = [0u8; 4096];
        let mut out_len: usize = 0;

        // First probe with too-small buffer -> JACL_EMBED_ERR_TOO_SMALL + required out_len.
        let rc_small = jacl_vm_call(
            vm,
            proc_prev.as_ptr(),
            node_arg.as_ptr(),
            node_arg.len(),
            5_000_000,
            out_buf.as_mut_ptr(),
            4,
            &mut out_len,
            err_buf.as_mut_ptr(),
            err_buf.len(),
        );
        assert_eq!(rc_small, JACL_EMBED_ERR_TOO_SMALL);
        assert!(out_len >= 16);

        // Real call with sufficient buffer -> JACL_EMBED_OK.
        let rc_ok = jacl_vm_call(
            vm,
            proc_prev.as_ptr(),
            node_arg.as_ptr(),
            node_arg.len(),
            5_000_000,
            out_buf.as_mut_ptr(),
            out_buf.len(),
            &mut out_len,
            err_buf.as_mut_ptr(),
            err_buf.len(),
        );
        assert_eq!(rc_ok, JACL_EMBED_OK);
        let EmbedValue::Map(entries) = EmbedValue::decode(&out_buf[..out_len]).unwrap() else {
            panic!("expected Map");
        };
        // "notes.md".len() == 8 * 5 = 40; + 10 = 50 -> large = false.
        let score = entries
            .iter()
            .find(|(k, _)| k == &EmbedValue::Text("score".into()))
            .map(|(_, v)| v.clone());
        assert_eq!(score, Some(EmbedValue::I32(50)));

        // Unknown proc -> JACL_EMBED_ERR_NOT_FOUND.
        let proc_missing = CString::new("does_not_exist").unwrap();
        assert_eq!(
            jacl_vm_call(
                vm,
                proc_missing.as_ptr(),
                ptr::null(),
                0,
                100_000,
                out_buf.as_mut_ptr(),
                out_buf.len(),
                &mut out_len,
                err_buf.as_mut_ptr(),
                err_buf.len(),
            ),
            JACL_EMBED_ERR_NOT_FOUND
        );

        // Over-budget call -> JACL_EMBED_ERR_FUEL, followed by healthy add call.
        let proc_spin = CString::new("infinite_loop").unwrap();
        assert_eq!(
            jacl_vm_call(
                vm,
                proc_spin.as_ptr(),
                ptr::null(),
                0,
                20_000,
                out_buf.as_mut_ptr(),
                out_buf.len(),
                &mut out_len,
                err_buf.as_mut_ptr(),
                err_buf.len(),
            ),
            JACL_EMBED_ERR_FUEL
        );

        let proc_add = CString::new("add").unwrap();
        let add_args = EmbedValue::Vec(vec![EmbedValue::I32(7), EmbedValue::I32(8)])
            .encode()
            .unwrap();
        assert_eq!(
            jacl_vm_call(
                vm,
                proc_add.as_ptr(),
                add_args.as_ptr(),
                add_args.len(),
                5_000_000,
                out_buf.as_mut_ptr(),
                out_buf.len(),
                &mut out_len,
                err_buf.as_mut_ptr(),
                err_buf.len(),
            ),
            JACL_EMBED_OK
        );
        assert_eq!(
            EmbedValue::decode(&out_buf[..out_len]).unwrap(),
            EmbedValue::I32(15)
        );

        jacl_vm_destroy(vm);
    }
}
