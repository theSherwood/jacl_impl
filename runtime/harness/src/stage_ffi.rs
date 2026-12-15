//! C-ABI bridge that runs a codegen'd staged-macro module on the TEMEN engine, in-process,
//! for the native JACL frontend (Phase 5 of `docs/TEMEN_MACRO_STAGING_PLAN.md`). This is the
//! embedding half of "run on an TEMEN runtime instance": `expand__node`, behind
//! `JACL_STAGE_ON_TEMEN`, codegens a macro body into a staged-macro module (a v9 temen-encode
//! object), encodes the argument syntax values to a `syn_wire` buffer, calls `jacl_temen_stage`,
//! and decodes the returned result wire — replacing the legacy VM's `jacl_ctx_run_closure`.
//!
//! The path mirrors `bin/stage_macro.rs` exactly (decode_unit → link vs the staging runtime →
//! `synth_manifest_start` → run with the arg wire on stdin), except the staging runtime is
//! translated **once** and cached: translation dominates the cost, and it is identical for
//! every macro.

use std::collections::HashMap;
use std::os::raw::c_int;
use std::sync::{Arc, Mutex, OnceLock};

use temen_ir::{LinkUnit, Module};

/// The staging-extended runtime, translated once (translation is the expensive step and is
/// the same for every macro). [`crate::link`] takes the units by value, so each call links a
/// clone. `None` if translation ever fails (reported per-call).
fn staging_runtime() -> &'static Option<(Module, Vec<(String, u32)>)> {
    static RT: OnceLock<Option<(Module, Vec<(String, u32)>)>> = OnceLock::new();
    RT.get_or_init(|| {
        // translate_runtime_staging panics on a build failure; treat that as "unavailable".
        std::panic::catch_unwind(|| {
            let t = crate::translate_runtime_staging();
            (t.module, t.exports)
        })
        .ok()
    })
}

/// Compile-once cache of linked+instantiated staged-macro `Instance`s keyed by the encoded
/// macro object bytes (`jacl_impl#271` item 5).
fn instance_cache() -> &'static Mutex<HashMap<Vec<u8>, Arc<temen_run::Instance>>> {
    static CACHE: OnceLock<Mutex<HashMap<Vec<u8>, Arc<temen_run::Instance>>>> = OnceLock::new();
    CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

/// Run a staged-macro module on TEMEN and return the result `syn_wire` bytes.
///
/// * `module_bytes` / `module_len` — the temen-encode **object** (v9) from
///   `temen_codegen_staged_macro` + `irb_to_encoded`. Own-data addresses are inline `data.self`
///   instructions that `link` resolves — no separate relocation table.
/// * `arg_wire` / `arg_len` — the argument wire (one version byte, then the N parameter
///   syntax values back-to-back), fed to the module on stdin.
/// * `out_ptr` / `out_len` — on success, receive a heap buffer of result-wire bytes; free it
///   with `jacl_temen_stage_free`.
///
/// Returns 0 on success, non-zero on error (nothing is written to the out-params on error).
///
/// # Safety
/// All pointers must be valid for their stated lengths.
#[no_mangle]
pub unsafe extern "C" fn jacl_temen_stage(
    module_bytes: *const u8,
    module_len: usize,
    arg_wire: *const u8,
    arg_len: usize,
    out_ptr: *mut *mut u8,
    out_len: *mut usize,
) -> c_int {
    if module_bytes.is_null() || module_len == 0 || out_ptr.is_null() || out_len.is_null() {
        return 1;
    }
    let module_bytes = std::slice::from_raw_parts(module_bytes, module_len);
    let stdin_bytes: &[u8] = if arg_len == 0 || arg_wire.is_null() {
        &[]
    } else {
        std::slice::from_raw_parts(arg_wire, arg_len)
    };

    match stage_run(module_bytes, stdin_bytes) {
        Ok(bytes) => {
            let mut boxed = bytes.into_boxed_slice();
            *out_len = boxed.len();
            *out_ptr = boxed.as_mut_ptr();
            std::mem::forget(boxed); // ownership transfers to C; reclaimed via jacl_temen_stage_free
            0
        }
        Err(e) => {
            // The C side only sees the code; name the cause where a failing build can read it.
            eprintln!("jacl_temen_stage: {e}");
            3
        }
    }
}

/// Free a buffer returned by `jacl_temen_stage`.
///
/// # Safety
/// `ptr`/`len` must be exactly what a prior `jacl_temen_stage` success wrote, or null/0.
#[no_mangle]
pub unsafe extern "C" fn jacl_temen_stage_free(ptr: *mut u8, len: usize) {
    if !ptr.is_null() && len != 0 {
        drop(Box::from_raw(std::slice::from_raw_parts_mut(ptr, len)));
    }
}

fn get_or_build_instance(module_bytes: &[u8]) -> Result<Arc<temen_run::Instance>, String> {
    if let Some(inst) = instance_cache()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .get(module_bytes)
        .cloned()
    {
        return Ok(inst);
    }

    let program = temen_encode::decode_unit(module_bytes).map_err(|e| format!("decode: {e:?}"))?;
    let (rt_module, rt_exports) = staging_runtime()
        .as_ref()
        .ok_or_else(|| "staging runtime translation unavailable".to_string())?;

    let linked = crate::link(&[
        LinkUnit { module: rt_module.clone(), exports: rt_exports.clone(), ..Default::default() },
        LinkUnit {
            module: program,
            exports: vec![("__jacl_entry".to_string(), 0)],
            ..Default::default()
        },
    ])
    .map_err(|e| format!("link: {e:?}"))?;
    let entry = linked
        .resolve_export("__jacl_entry")
        .ok_or_else(|| "entry export missing after link".to_string())?;
    let mut module = temen_ir::synth_manifest_start(linked, entry, true)
        .map_err(|e| format!("powerbox: {e}"))?;
    let _ = crate::prune_linked_image(&mut module, &[])?;

    let imports = crate::default_imports();
    let inst = Arc::new(
        temen_run::instantiate_with_imports(module, imports)
            .map_err(|e| format!("instantiate: {e}"))?,
    );
    instance_cache()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .insert(module_bytes.to_vec(), inst.clone());
    Ok(inst)
}

fn stage_run(module_bytes: &[u8], stdin_bytes: &[u8]) -> Result<Vec<u8>, String> {
    let inst = get_or_build_instance(module_bytes)?;
    let run = inst.call_with_stdin(stdin_bytes).map_err(|e| format!("run: {e}"))?;
    Ok(run.stdout)
}
