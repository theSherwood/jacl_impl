//! Phase 1 runtime test harness.
//!
//! Compiles a C driver from `runtime/tests/` — which `#include`s the JACL runtime
//! (`runtime/jaclrt.h` and, once it exists, the unity `jaclrt.c`) — with
//! `clang -O2 -emit-llvm`, translates the bitcode via `temen-llvm`, verifies, and runs
//! the driver's `run(int)` (module function 0) on **both** the interpreter and the
//! Cranelift JIT, asserting they agree. Returns the i32 result.
//!
//! Whole-program compilation (driver + runtime in one TU) is used deliberately for
//! Phase 1: it sidesteps the separate-artifact symbol-linking question (temen-llvm
//! does not yet expose a name→index export map — a Phase-2 prerequisite) while
//! still building and testing the real runtime code. Separate-artifact linking is
//! proven independently by Spike-1 (`spikes/temen_emit_link`).

use std::path::PathBuf;
use std::process::Command;
use std::sync::{Arc, Mutex};
use temen_ir::ValType;
use temen_kernel::{CapOutcome, ContextExit, ContextId, DomainId, GuestMem};
use temen_run::HostCap;
use temen_runtime::CapHandler;

/// C-ABI bridge (`jacl_temen_stage`) that runs a codegen'd staged-macro module on TEMEN
/// in-process, for the native frontend's `JACL_STAGE_ON_TEMEN` path.
pub mod stage_ffi;

/// Bells a host rings when something arrives for a vat, so the vat waits rather than polls
/// (theSherwood/unir#225, #259).
pub mod bell;

/// One of two machines editing one document over TCP: unir's store vat in peer mode, its editor a
/// JACL program (`unir_node`).
pub mod node;

/// A JACL program in a terminal pane: unir's store vat in its `shell` mode (`jacl_pane`).
pub mod pane;

/// The JACL shell's REPL: the runtime with the compiler linked in (jacl_impl#204).
pub mod repl;

/// Stage 4 compile-once PIC shared library cache (`jacl_impl#304`, `temen#3192`).
pub mod pic;

/// Host-embedded JACL engine API (`include/jacl_embed.h`, `jacl_impl#309`).
pub mod embed;

const RUNTIME_DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/..");

/// Wraps a synchronous host capability closure as a native [`HostCap`].
pub fn host_cap<F>(f: F) -> HostCap
where
    F: Fn(u32, &[i64], Option<&dyn GuestMem>) -> i64 + Send + Sync + 'static,
{
    struct FnCap<F>(F);
    impl<F> CapHandler for FnCap<F>
    where
        F: Fn(u32, &[i64], Option<&dyn GuestMem>) -> i64 + Send + Sync + 'static,
    {
        fn call(
            &self,
            _domain: DomainId,
            _ctx: ContextId,
            _handle: i32,
            _type_id: u32,
            op: u32,
            args: &[i64],
            mem: Option<&dyn GuestMem>,
        ) -> CapOutcome {
            CapOutcome::Ready(vec![(self.0)(op, args, mem)])
        }
    }
    let handler: Arc<dyn CapHandler> = Arc::new(FnCap(f));
    HostCap::cap_handler(0, move || Arc::clone(&handler))
}

/// Reads `len` bytes from guest memory at `ptr`, or `None` if out of bounds.
pub fn read_guest(mem: &dyn GuestMem, ptr: u64, len: u64) -> Option<Vec<u8>> {
    let mut buf = vec![0u8; usize::try_from(len).ok()?];
    mem.read_bytes(ptr, &mut buf).ok()?;
    Some(buf)
}

/// Writes `bytes` into guest memory at `ptr`, returning `true` on success.
pub fn write_guest(mem: &dyn GuestMem, ptr: u64, bytes: &[u8]) -> bool {
    mem.write_bytes(ptr, bytes).is_ok()
}

/// A live terminal's tee: `tee` sees each write to the guest's stdout as it is made.
pub fn stdout_tee(tee: impl FnMut(&[u8]) + Send + 'static) -> temen_run::StdoutTee {
    let tee = Mutex::new(tee);
    temen_run::StdoutTee::new(move |bytes| {
        (tee.lock().unwrap_or_else(|e| e.into_inner()))(bytes);
    })
}

/// Decode the emit driver's default output — a v9 temen-encode **object** (`irb_to_encoded`).
/// The object carries its own `data.self` link-form data addresses and unresolved `call.sym`s,
/// which `link` resolves, so there is no separate relocation table: the returned `Module` is a
/// pre-link unit, fed to `link`/`link_with_manifest` as a `LinkUnit`. Objects decode via
/// `decode_unit` (`decode_module` rejects them). (`emit_jacl --text` still emits temen-text for
/// people and shell diffs; this decoder does not read it.)
pub fn decode_emitted(bytes: &[u8]) -> Result<temen_ir::Module, String> {
    temen_encode::decode_unit(bytes).map_err(|e| format!("decode object: {e:?}"))
}

fn compile_driver(driver_abs: &str) -> PathBuf {
    compile_driver_defs(driver_abs, &[])
}

/// Like `compile_driver`, but with extra `-D` defines (e.g. a smaller `JACL_HEAP_BYTES`
/// so a test exercises the collect-on-pressure path without filling 16 MiB).
fn compile_driver_defs(driver_abs: &str, defines: &[&str]) -> PathBuf {
    let dir = std::env::temp_dir();
    let stem = std::path::Path::new(driver_abs)
        .file_stem().and_then(|s| s.to_str()).unwrap_or("driver");
    let bc = dir.join(format!("jaclrt_{}_{}_{}.bc", stem, defines.len(), std::process::id()));
    let mut cmd = Command::new("clang");
    cmd.args(["-O2", "-emit-llvm", "-c", "-fno-vectorize", "-fno-slp-vectorize", "-DNDEBUG"]);
    for d in defines {
        cmd.arg(format!("-D{d}"));
    }
    let status = cmd
        .arg("-I").arg(RUNTIME_DIR)
        .arg(driver_abs)
        .arg("-o").arg(&bc)
        .status()
        .expect("spawn clang (is clang installed?)");
    assert!(status.success(), "clang failed to compile {driver_abs}");
    bc
}

/// The C at `src` compiled to textual IR as the runtime is compiled: with `JACL_UNIR`, so channels
/// run on Unir edges (docs/UNIR_CHANNELS.md), and `defines` (each a `-D`). Returns the IR's path.
fn compile_unir_c(src: &str, defines: &[&str]) -> PathBuf {
    let tag = format!("{}_{:?}", std::process::id(), std::thread::current().id());
    let tag: String = tag.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
    let stem = std::path::Path::new(src).file_stem().and_then(|s| s.to_str()).unwrap_or("unit");
    let ll = std::env::temp_dir().join(format!("jaclrt_unir_{stem}_{tag}.ll"));
    let status = Command::new("clang")
        .args(["-O2", "-S", "-emit-llvm", "-fno-vectorize", "-fno-slp-vectorize", "-DNDEBUG"])
        .args(["-DJACL_UNIR", "--target=x86_64-unknown-linux-gnu"])
        .args(defines.iter().map(|d| format!("-D{d}")))
        .arg("-I").arg(RUNTIME_DIR)
        .arg(src)
        .arg("-o").arg(&ll)
        .status()
        .expect("spawn clang (is clang installed?)");
    assert!(status.success(), "clang failed to compile {src}");
    ll
}

/// The IR at `ll` translated as a link unit (theSherwood/temen#1746). Its calls into unir's C ABI
/// stay symbols, which [`link`] binds to the C ABI's unit, and the function pointers in its data
/// are recorded, so a call through one reaches the function it names (theSherwood/temen#2308).
pub fn translate_unit(ll: &std::path::Path) -> temen_llvm::Translated {
    let opts = temen_llvm::TranslateOptions { link_unit: true, ..Default::default() };
    temen_llvm::translate_ll_path_with_options(ll, opts)
        .unwrap_or_else(|e| panic!("temen-llvm: translate {} as a link unit: {e:?}", ll.display()))
}

/// unir's C ABI as unir builds it, `runtime/unir/unir_cabi.temeno` (theSherwood/unir decision
/// #126.1), laid out once as the base programs link against (`temen_ir::link_base`,
/// theSherwood/temen#2168), with its exports by name.
struct Base {
    module: temen_ir::Module,
    exports: Vec<(String, temen_ir::FuncIdx)>,
}

fn unir_base() -> &'static Base {
    static BASE: std::sync::OnceLock<Base> = std::sync::OnceLock::new();
    BASE.get_or_init(|| {
        let cabi_path = format!("{RUNTIME_DIR}/unir/unir_cabi.temeno");
        let cabi_bytes = std::fs::read(&cabi_path).unwrap_or_else(|e| panic!("{cabi_path}: {e}"));
        let cabi_mod = temen_encode::decode_unit(&cabi_bytes)
            .unwrap_or_else(|e| panic!("decode {cabi_path}: {e:?}"));
        let cabi_unit = temen_ir::LinkUnit {
            exports: cabi_mod.exports.iter().map(|e| (e.name.clone(), e.func)).collect(),
            data_exports: cabi_mod.data_exports.clone(),
            module: cabi_mod,
        };
        let dd_path = format!("{RUNTIME_DIR}/unir/libunir_dd.temeno");
        let dd_bytes = std::fs::read(&dd_path).unwrap_or_else(|e| panic!("{dd_path}: {e}"));
        let dd_mod = temen_encode::decode_unit(&dd_bytes)
            .unwrap_or_else(|e| panic!("decode {dd_path}: {e:?}"));
        let dd_unit = temen_ir::LinkUnit {
            exports: dd_mod.exports.iter().map(|e| (e.name.clone(), e.func)).collect(),
            data_exports: dd_mod.data_exports.clone(),
            module: dd_mod,
        };
        let module = temen_ir::link_base(&[
            temen_ir::LinkUnitRef::from(&cabi_unit),
            temen_ir::LinkUnitRef::from(&dd_unit),
        ])
        .expect("unir's C ABI and libunir_dd lay out as a base");
        let exports = module.exports.iter().map(|e| (e.name.clone(), e.func)).collect();
        Base { module, exports }
    })
}

/// `units` linked as `temen_ir::link_with_manifest` links them, after unir's C ABI when any of them
/// calls into it: the C ABI's unit is laid out first as a base ([`unir_base`]), and each of its
/// functions none of `units` can reach links as a trap ([`base_live`]), so an image carries what it
/// uses of the C ABI, not all of it (#267, theSherwood/unir decision #409.1). An import no unit
/// exports stays in the module's manifest, for the host to bind.
pub fn link(units: &[temen_ir::LinkUnit]) -> Result<temen_ir::Module, temen_ir::LinkError> {
    let base = unir_base();
    let live = base_live(base, units);
    let base = live.as_deref().map(|live| temen_ir::LinkUnitRef {
        module: &base.module,
        exports: &base.exports,
        data_exports: &base.module.data_exports,
        live: Some(live),
    });
    let needs_gc = units
        .iter()
        .any(|u| u.module.imports.iter().any(|i| i.name.starts_with("temen_gc_")))
        && !units
            .iter()
            .any(|u| u.exports.iter().any(|(n, _)| n == "temen_gc_alloc"));
    let gc = needs_gc.then(|| temen_ir::LinkUnitRef::from(temen_runtime::gc_library_unit()));
    let refs: Vec<_> = base
        .into_iter()
        .chain(gc)
        .chain(units.iter().map(temen_ir::LinkUnitRef::from))
        .collect();
    temen_ir::link_with_manifest_ref(&refs)
}

/// Which of the base's functions `units` can reach, or `None` when they name none of its exports:
/// those they import, or name in their code or data, those the base's own data names (vtables) or
/// offers, and all those call. temen's `base_live` (`browser/src/lib.rs`) over several units, as
/// theSherwood/unir#409 copies it, until theSherwood/temen#2751 moves it into `temen_ir`.
fn base_live(base: &Base, units: &[temen_ir::LinkUnit]) -> Option<Vec<bool>> {
    let export = |name: &str| base.exports.iter().find(|(n, _)| n == name).map(|&(_, f)| f);
    let mut named = Vec::new();
    for unit in units {
        let m = &unit.module;
        let ref_syms = m.funcs.iter().flat_map(|f| {
            f.blocks.iter().flat_map(move |b| f.insts_of(b).iter()).filter_map(move |i| match i {
                temen_ir::Inst::RefSym { name } => std::str::from_utf8(f.sym(*name)).ok(),
                _ => None,
            })
        });
        let names = m.imports.iter().map(|i| i.name.as_str())
            .chain(m.data_funcrefs.iter().map(|r| r.name.as_str()))
            .chain(ref_syms);
        named.extend(names.filter_map(export));
    }
    if named.is_empty() {
        return None;
    }
    let roots = temen_ir::data_funcref_targets(&base.module)
        .into_iter()
        .flatten()
        .chain(base.module.impl_exports.iter().flat_map(|e| e.ops.iter().copied()))
        .chain(named);
    Some(
        temen_ir::reachable_funcs(&base.module, roots)
            .unwrap_or_else(|_| vec![true; base.module.funcs.len()]),
    )
}

/// The JACL program at `path`, compiled as a child image a vat spawns (the frontend and codegen's
/// emit driver, built with gcc as `jacl_temen`'s is, linked with the translated runtime), and its
/// window's size, log2.
pub fn child_image(path: &std::path::Path) -> Result<(temen_ir::Module, u8), String> {
    link_image(emit_program(path)?, translate_runtime(), true)
}

/// The JACL program at `path`, compiled as a root image with the Unir runtime.
pub fn root_image(path: &std::path::Path) -> Result<(temen_ir::Module, u8), String> {
    link_image(emit_program(path)?, translate_runtime(), false)
}

/// Directory for persistent content-keyed runtime/driver/CodeDir caches (`jacl_impl#249`, `#334`).
/// Honors `JACL_CACHE_DIR` when set; otherwise uses `<harness>/target/jacl-cache`.
pub fn harness_cache_dir() -> PathBuf {
    let dir = std::env::var_os("JACL_CACHE_DIR")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/target/jacl-cache"))
        });
    let _ = std::fs::create_dir_all(&dir);
    dir
}

/// Process-wide [`temen_run::JitCodeCache`] backed by an on-disk `CodeDir` so validated
/// Cranelift machine code replays across invocations with zero recompilation (`#334`).
pub fn open_disk_code_cache() -> temen_run::JitCodeCache {
    static CACHE: std::sync::OnceLock<temen_run::JitCodeCache> = std::sync::OnceLock::new();
    CACHE
        .get_or_init(|| {
            let dir = harness_cache_dir().join("codedir");
            temen_run::JitCodeCache::kept_in(&dir)
                .unwrap_or_else(|_| temen_run::JitCodeCache::new())
                .with_lazy(true)
                .with_freezable(false)
        })
        .clone()
}

fn fnv1a_update(h: &mut u64, bytes: &[u8]) {
    for &b in bytes {
        *h ^= b as u64;
        *h = h.wrapping_mul(0x100000001b3);
    }
}

fn collect_source_files(dir: &std::path::Path, out: &mut Vec<PathBuf>) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    for entry in rd.flatten() {
        let p = entry.path();
        let Some(name) = p.file_name().and_then(|s| s.to_str()) else { continue };
        if p.is_file()
            && (name.ends_with(".c")
                || name.ends_with(".h")
                || name == "UNIR_REV"
                || name.ends_with(".temeno"))
        {
            out.push(p);
        }
    }
}

/// Fast deterministic fingerprint over file paths, sizes, and mtimes so cached build artifacts
/// invalidate immediately whenever any input source changes (`#249`).
pub(crate) fn fingerprint_inputs(tag: &str, dirs: &[&std::path::Path], extra_files: &[&std::path::Path]) -> String {
    let mut files = Vec::new();
    for d in dirs {
        collect_source_files(d, &mut files);
    }
    for f in extra_files {
        if f.is_file() {
            files.push((*f).to_path_buf());
        }
    }
    files.sort();
    files.dedup();
    let mut h: u64 = 0xcbf29ce484222325;
    fnv1a_update(&mut h, tag.as_bytes());
    for p in files {
        fnv1a_update(&mut h, p.to_string_lossy().as_bytes());
        if let Ok(meta) = std::fs::metadata(&p) {
            fnv1a_update(&mut h, &meta.len().to_le_bytes());
            if let Ok(mt) = meta.modified() {
                if let Ok(dur) = mt.duration_since(std::time::UNIX_EPOCH) {
                    fnv1a_update(&mut h, &dur.as_secs().to_le_bytes());
                    fnv1a_update(&mut h, &dur.subsec_nanos().to_le_bytes());
                }
            }
        }
    }
    format!("{h:016x}")
}

fn frontend_driver_fingerprint(tag: &str, extra: &[&std::path::Path]) -> String {
    let root = std::path::Path::new(concat!(env!("CARGO_MANIFEST_DIR"), "/../.."));
    let src = root.join("src");
    let cg = root.join("codegen");
    let staging = root.join("codegen/selfhost/macro_staging");
    let emit = root.join("codegen/tests/emit_jacl.c");
    let mut extras = vec![emit.as_path()];
    extras.extend_from_slice(extra);
    fingerprint_inputs(tag, &[&src, &cg, &staging], &extras)
}

/// The JACL program at `path`, compiled by the frontend and codegen's emit driver (cached by input
/// fingerprint so repeated calls do not re-invoke `gcc`, `#249`), unlinked.
pub fn emit_program(path: &std::path::Path) -> Result<temen_ir::Module, String> {
    let root = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");
    let cache = harness_cache_dir();
    let fp = frontend_driver_fingerprint("emit_plain_v1", &[]);
    let driver = cache.join(format!("jacl_emit_plain_{fp}"));
    if !driver.exists() {
        let tmp = cache.join(format!(
            "jacl_emit_plain_{fp}.{}.{:?}",
            std::process::id(),
            std::thread::current().id()
        ));
        let tmp = PathBuf::from(
            tmp.to_string_lossy()
                .chars()
                .map(|c| if c.is_ascii_alphanumeric() || "/._-".contains(c) { c } else { '_' })
                .collect::<String>(),
        );
        let status = Command::new("gcc")
            .args(["-O0", "-w", "-D_DEFAULT_SOURCE"])
            .arg(format!("{root}/codegen/tests/emit_jacl.c"))
            .arg(format!("{root}/codegen/codegen.c"))
            .arg(format!("{root}/codegen/irbuilder.c"))
            .arg("-o")
            .arg(&tmp)
            .args(["-lm", "-lpthread"])
            .status()
            .map_err(|e| format!("gcc: {e}"))?;
        if !status.success() {
            let _ = std::fs::remove_file(&tmp);
            return Err("gcc failed to build the codegen driver".into());
        }
        let _ = std::fs::rename(&tmp, &driver);
    }
    let out = Command::new(&driver)
        .arg("--file")
        .arg(path)
        .output()
        .map_err(|e| format!("emit driver: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "{}: {}",
            path.display(),
            String::from_utf8_lossy(&out.stderr)
        ));
    }
    decode_emitted(&out.stdout).map_err(|e| format!("decode emitted IR: {e}"))
}

fn any_rs_newer_than(dir: &std::path::Path, target: std::time::SystemTime) -> bool {
    let Ok(rd) = std::fs::read_dir(dir) else { return true };
    for entry in rd.flatten() {
        let p = entry.path();
        if p.is_dir() {
            if any_rs_newer_than(&p, target) {
                return true;
            }
        } else if p.extension().and_then(|s| s.to_str()) == Some("rs") {
            if p.metadata().and_then(|m| m.modified()).map_or(true, |mt| mt > target) {
                return true;
            }
        }
    }
    false
}

/// The frontend and codegen's emit driver built with the macro-staging bridge, so a `defmacro`'s body
/// runs on TEMEN (run it with `JACL_STAGE_ON_TEMEN=1`). Cached by input fingerprint beside the
/// staticlib so warm invocations skip both `cargo build --lib` and `gcc` (`#249`, `#334`).
pub fn staged_driver(profile_dir: &std::path::Path) -> Result<PathBuf, String> {
    let root = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");
    let staticlib = profile_dir.join("libjacl_runtime_harness.a");
    let need_staticlib = match staticlib.metadata().and_then(|m| m.modified()) {
        Ok(mt) => any_rs_newer_than(
            std::path::Path::new(concat!(env!("CARGO_MANIFEST_DIR"), "/src")),
            mt,
        ),
        Err(_) => true,
    };
    if need_staticlib {
        let mut cargo = Command::new(env!("CARGO"));
        cargo.args(["build", "--lib"]).current_dir(env!("CARGO_MANIFEST_DIR"));
        if profile_dir.file_name().and_then(|s| s.to_str()) == Some("release") {
            cargo.arg("--release");
        }
        let st = cargo.status().map_err(|e| format!("cargo build --lib: {e}"))?;
        if !st.success() || !staticlib.exists() {
            return Err(format!("could not build {} for the staged driver", staticlib.display()));
        }
    }
    let out = profile_dir.join("jacl_emit_staged");
    let fp_file = profile_dir.join("jacl_emit_staged.fp");
    let fp = frontend_driver_fingerprint("emit_staged_v1", &[&staticlib]);
    if out.exists() && std::fs::read_to_string(&fp_file).ok().as_deref() == Some(fp.as_str()) {
        return Ok(out);
    }
    let tmp = profile_dir.join(format!("jacl_emit_staged.{}", std::process::id()));
    let status = Command::new("gcc")
        .args(["-DJACL_STAGE_ON_TEMEN_BUILD", "-std=gnu11", "-O1", "-w", "-D_GNU_SOURCE"])
        .arg("-I")
        .arg(format!("{root}/codegen"))
        .arg(format!("{root}/codegen/tests/emit_jacl.c"))
        .arg(format!("{root}/codegen/codegen.c"))
        .arg(format!("{root}/codegen/irbuilder.c"))
        .arg(format!("{root}/codegen/selfhost/macro_staging/stage_bridge.c"))
        .arg("-L")
        .arg(profile_dir)
        // The Rust staticlib pulls in libstd's system deps.
        .args([
            "-ljacl_runtime_harness", "-lgcc_s", "-lutil", "-lrt", "-lpthread", "-lm", "-ldl", "-lc",
        ])
        .arg("-o")
        .arg(&tmp)
        .status()
        .map_err(|e| format!("gcc: {e}"))?;
    if !status.success() {
        let _ = std::fs::remove_file(&tmp);
        return Err("gcc failed to build the TEMEN-staged codegen driver".into());
    }
    std::fs::rename(&tmp, &out).map_err(|e| format!("move the staged driver into place: {e}"))?;
    let _ = std::fs::write(&fp_file, &fp);
    Ok(out)
}

/// Standard capability imports required by the JACL runtime (`write`, `read`, `exit`, `stdin`,
/// and `AddressSpace` ops for dynamic heap/stack growth and Unir channels).
pub fn default_imports() -> temen_run::Imports {
    temen_run::Imports::new()
        .provide("write", temen_run::HostCap::stdout())
        .provide("read", temen_run::HostCap::stdin())
        .provide("exit", temen_run::HostCap::exit())
        .provide("stdin", temen_run::HostCap::stdin())
        .provide("vm_map", temen_run::HostCap::memory(0))
        .provide("vm_unmap", temen_run::HostCap::memory(1))
        .provide("vm_protect", temen_run::HostCap::memory(2))
        .provide("vm_page_size", temen_run::HostCap::memory(3))
        .provide("vm_region_create", temen_run::HostCap::memory(4))
        .provide("vm_map_any", temen_run::HostCap::memory(5))
}

/// Prune unreachable functions (stubbing dead bodies while preserving `FuncIdx`s and moving
/// demoted export names into `DebugInfo::func_names` for backtraces) and drop unused manifest
/// imports (`jacl_impl#250`). Returns `(stubbed_funcs, pruned_imports)`.
pub fn prune_linked_image(
    module: &mut temen_ir::Module,
    keep_exports: &[&str],
) -> Result<(usize, usize), String> {
    let kept = temen_ir::keep_entries(module, keep_exports)
        .map_err(|e| format!("prune unreachable funcs: {e:?}"))?;
    let pruned = temen_ir::prune_unused_imports(module);
    Ok((kept.stubbed, pruned.pruned))
}

/// True if `program`'s imports reference any Unir-backed runtime builtin (channels, pipelines,
/// services, jobs, transcripts, stage stdio/args). Programs that do not use Unir (and are not
/// spawned as detached Unir child stages) link against [`translate_runtime_core`] — omitting
/// `unir_cabi.temeno`'s 2,600+ Rust functions so reachability pruning leaves only the tiny subset
/// the program actually calls (`jacl_impl#250`).
pub fn program_uses_unir(program: &temen_ir::Module) -> bool {
    const PREFIXES: &[&str] = &[
        "jacl_channel",
        "jacl_chan_",
        "jacl_pipe",
        "jacl_service",
        "jacl_schema",
        "jacl_mux",
        "jacl_job",
        "jacl_transcript",
        "jacl_emit",
        "jacl_stdin",
        "jacl_stdout",
        "jacl_stderr",
        "jacl_args",
        "jacl_collect",
        "jacl_unir_",
        "jacl_tui_",
        "jacl_exec",
        "jacl_stage_",
        "jacl_embed_",
        "jacl_host_call",
        "jacl_dd_",
        "unir_",
    ];
    program.imports.iter().any(|imp| {
        PREFIXES.iter().any(|p| imp.name.starts_with(p))
    })
}

/// `program` linked with the runtime `rt` and given its entry: a child's a vat spawns (`child`), or
/// a root's; and its window's size, log2. Prunes unreachable runtime functions before returning
/// (`jacl_impl#250`).
pub fn link_image(
    program: temen_ir::Module,
    rt: temen_llvm::Translated,
    child: bool,
) -> Result<(temen_ir::Module, u8), String> {
    let linked = link(&[
        temen_ir::LinkUnit {
            module: rt.module,
            exports: rt.exports,
            ..Default::default()
        },
        temen_ir::LinkUnit {
            module: program,
            exports: vec![("__jacl_entry".to_string(), 0)],
            ..Default::default()
        },
    ])
    .map_err(|e| format!("link: {e:?}"))?;
    let entry = linked
        .resolve_export("__jacl_entry")
        .ok_or("no entry after link")?;
    let mut image = if child {
        temen_ir::synth_manifest_child_start(linked, entry, true)
    } else {
        temen_ir::synth_manifest_start(linked, entry, true)
    }
    .map_err(|e| format!("entry: {e}"))?;
    let _ = prune_linked_image(&mut image, &[])?;
    let log2 = image
        .memory
        .map(|m| m.size_log2)
        .ok_or("the program has no window")?;
    Ok((image, log2))
}

/// Choose the minimal runtime unit for `program`: full Unir-enabled [`translate_runtime`] when
/// `child` is true or [`program_uses_unir`] holds, else [`translate_runtime_core`].
pub fn runtime_for_program(program: &temen_ir::Module, child: bool) -> temen_llvm::Translated {
    if child || program_uses_unir(program) {
        translate_runtime()
    } else {
        translate_runtime_core()
    }
}

/// Translate the runtime **unity TU** (`runtime/jaclrt.c`, no test driver) on its
/// own, as a link unit — the separately-compiled runtime artifact. The returned `exports` name
/// each `jacl_*` function with its module index, so a program module can resolve a
/// `call.import "jacl_*"` against it through [`link`] (the separate-artifact path: compile the
/// runtime once, link many programs against it), which also links in unir's C ABI. The runtime's
/// capability imports (`write`, …) stay in the linked module's manifest, and the host binds them
/// at `instantiate_with_imports` time.
pub(crate) fn clone_translated(t: &temen_llvm::Translated) -> temen_llvm::Translated {
    temen_llvm::Translated {
        module: t.module.clone(),
        entry_sp: t.entry_sp,
        exports: t.exports.clone(),
        data_symbols: t.data_symbols.clone(),
    }
}

pub(crate) fn translated_from_unit_wire(bytes: &[u8]) -> temen_llvm::Translated {
    let module = temen_encode::decode_unit(bytes).expect("decode cached .temeno unit");
    let exports = module.exports.iter().map(|e| (e.name.clone(), e.func)).collect();
    temen_llvm::Translated {
        module,
        entry_sp: 0,
        exports,
        data_symbols: Vec::new(),
    }
}

pub(crate) fn load_or_build_unit_cache_wire(
    key: &str,
    build: impl FnOnce() -> temen_llvm::Translated,
) -> std::sync::Arc<[u8]> {
    let dir = harness_cache_dir();
    let path = dir.join(format!("{key}.temeno"));
    if let Ok(bytes) = std::fs::read(&path) {
        if temen_encode::scan_unit(&bytes).is_ok() {
            return std::sync::Arc::from(bytes);
        }
    }
    let t = build();
    let encoded = temen_encode::encode_unit(&t.module);
    let tmp = dir.join(format!("{key}.{}.tmp", std::process::id()));
    if std::fs::write(&tmp, &encoded).is_ok() {
        let _ = std::fs::rename(&tmp, &path);
    }
    std::sync::Arc::from(encoded)
}

pub(crate) fn load_or_build_unit_cache(
    key: &str,
    build: impl FnOnce() -> temen_llvm::Translated,
) -> temen_llvm::Translated {
    let wire = load_or_build_unit_cache_wire(key, build);
    translated_from_unit_wire(&wire)
}

/// Raw `.temeno` wire bytes of the vendored `unir_cabi` unit (`runtime/unir/unir_cabi.temeno`)
/// for zero-AST Stage 4 PIC replay (`#352`, `#353`).
pub fn unir_cabi_wire() -> std::sync::Arc<[u8]> {
    static WIRE: std::sync::OnceLock<std::sync::Arc<[u8]>> = std::sync::OnceLock::new();
    std::sync::Arc::clone(WIRE.get_or_init(|| {
        let path = format!("{RUNTIME_DIR}/unir/unir_cabi.temeno");
        let bytes = std::fs::read(&path).unwrap_or_else(|e| panic!("read {path}: {e}"));
        std::sync::Arc::from(bytes)
    }))
}

/// Raw `.temeno` wire bytes of the vendored `libunir_dd` unit (`runtime/unir/libunir_dd.temeno`)
/// for zero-AST Stage 4 PIC replay (`#395`).
pub fn unir_dd_wire() -> std::sync::Arc<[u8]> {
    static WIRE: std::sync::OnceLock<std::sync::Arc<[u8]>> = std::sync::OnceLock::new();
    std::sync::Arc::clone(WIRE.get_or_init(|| {
        let path = format!("{RUNTIME_DIR}/unir/libunir_dd.temeno");
        let bytes = std::fs::read(&path).unwrap_or_else(|e| panic!("read {path}: {e}"));
        std::sync::Arc::from(bytes)
    }))
}

/// Raw `.temeno` wire bytes of the Unir-enabled JACL runtime (`jaclrt`), cached on disk by source
/// fingerprint for zero-AST Stage 4 PIC replay (`#352`, `#353`).
pub fn runtime_wire() -> std::sync::Arc<[u8]> {
    static WIRE: std::sync::OnceLock<std::sync::Arc<[u8]>> = std::sync::OnceLock::new();
    std::sync::Arc::clone(WIRE.get_or_init(|| {
        let rt_dir = std::path::Path::new(RUNTIME_DIR);
        let unir_dir = rt_dir.join("unir");
        let gc_asset = rt_dir.join("../vendor/temen/crates/temen-runtime/assets/libtemen_gc.temeno");
        let fp = fingerprint_inputs("jaclrt_unir_v2", &[rt_dir, &unir_dir], &[&gc_asset]);
        load_or_build_unit_cache_wire(&format!("jaclrt_unir_{fp}"), || {
            translate_runtime_with(&["JACL_LINK_LIBTEMEN_GC"])
        })
    }))
}

pub fn translate_runtime() -> temen_llvm::Translated {
    static CACHE: std::sync::OnceLock<temen_llvm::Translated> = std::sync::OnceLock::new();
    clone_translated(CACHE.get_or_init(|| translated_from_unit_wire(&runtime_wire())))
}

fn compile_core_unit(defines: &[&str]) -> temen_llvm::Translated {
    let tag = format!("core_{}_{:?}", std::process::id(), std::thread::current().id());
    let tag: String = tag.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
    let ll = std::env::temp_dir().join(format!("jaclrt_{tag}.ll"));
    let mut cmd = Command::new("clang");
    cmd.args(["-O2", "-S", "-emit-llvm", "-fno-vectorize", "-fno-slp-vectorize", "-DNDEBUG"])
        .args(["--target=x86_64-unknown-linux-gnu"]);
    for d in defines {
        cmd.arg(format!("-D{d}"));
    }
    let status = cmd
        .arg("-I").arg(RUNTIME_DIR)
        .arg(format!("{RUNTIME_DIR}/jaclrt.c"))
        .arg("-o").arg(&ll)
        .status()
        .expect("spawn clang (is clang installed?)");
    assert!(status.success(), "clang failed to compile core jaclrt.c");
    let t = translate_unit(&ll);
    let _ = std::fs::remove_file(&ll);
    t
}

/// Raw `.temeno` wire bytes of the pure-core JACL runtime (`jaclrt_core`), cached on disk by
/// source fingerprint for zero-AST Stage 4 PIC replay (`#352`, `#353`).
pub fn runtime_core_wire() -> std::sync::Arc<[u8]> {
    static WIRE: std::sync::OnceLock<std::sync::Arc<[u8]>> = std::sync::OnceLock::new();
    std::sync::Arc::clone(WIRE.get_or_init(|| {
        let rt_dir = std::path::Path::new(RUNTIME_DIR);
        let gc_asset = rt_dir.join("../vendor/temen/crates/temen-runtime/assets/libtemen_gc.temeno");
        let fp = fingerprint_inputs("jaclrt_core_v2", &[rt_dir], &[&gc_asset]);
        load_or_build_unit_cache_wire(&format!("jaclrt_core_{fp}"), || {
            compile_core_unit(&["JACL_LINK_LIBTEMEN_GC"])
        })
    }))
}

/// Translate the pure-core JACL runtime (`runtime/jaclrt.c` **without** `-DJACL_UNIR`, linked
/// against TEMEN's `libtemen_gc`) as a link unit (`jacl_impl#250`, `#241`, `#339`).
pub fn translate_runtime_core() -> temen_llvm::Translated {
    static CACHE: std::sync::OnceLock<temen_llvm::Translated> = std::sync::OnceLock::new();
    clone_translated(CACHE.get_or_init(|| translated_from_unit_wire(&runtime_core_wire())))
}

/// Translate the single-threaded pure-core JACL runtime (`-DJACL_SINGLE_THREADED`, zero atomics,
/// zero futexes, zero fibers) for whole-program wasm-tier emission in the browser (`jacl_impl#96`).
pub fn translate_runtime_single_threaded() -> temen_llvm::Translated {
    static CACHE: std::sync::OnceLock<temen_llvm::Translated> = std::sync::OnceLock::new();
    clone_translated(CACHE.get_or_init(|| {
        let rt_dir = std::path::Path::new(RUNTIME_DIR);
        let gc_src = rt_dir.join("../vendor/temen/crates/temen-llvm/gc/libtemen_gc.c");
        let fp = fingerprint_inputs("jaclrt_st_v1", &[rt_dir], &[&gc_src]);
        load_or_build_unit_cache(&format!("jaclrt_st_{fp}"), || {
            compile_core_unit(&["JACL_SINGLE_THREADED"])
        })
    }))
}

/// True when a compiled JACL program imports concurrent/fiber/sleep runtime operations and
/// therefore needs the cooperative/multi-worker scheduler rather than the single-threaded
/// wasm-tier runtime (`jacl_impl#96`).
pub fn program_uses_concurrency(program: &temen_ir::Module) -> bool {
    const CONC: &[&str] = &[
        "jacl_spawn",
        "jacl_await",
        "jacl_parallel",
        "jacl_race",
        "jacl_sleep",
        "jacl_gen_new",
        "jacl_gen_next",
        "jacl_cancel",
        "jacl_suspend",
        "jacl_resume",
        "jacl_timeout_begin",
    ];
    program.imports.iter().any(|imp| CONC.contains(&imp.name.as_str()))
}

/// The runtime as [`translate_runtime`] translates it, compiled with `defines` besides: the build
/// of an application that serves unir's heap itself (`JACL_UNIR_APP_HEAP`, `chan_unir.c`, #301),
/// or a test's, such as one whose scheduler holds its lock longer (`JACL_SCHED_HOLD`, `sched.c`).
pub fn translate_runtime_with(defines: &[&str]) -> temen_llvm::Translated {
    let mut all: Vec<&str> = defines.to_vec();
    if !all.iter().any(|d| *d == "JACL_LINK_LIBTEMEN_GC" || d.starts_with("JACL_SINGLE_THREADED")) {
        all.push("JACL_LINK_LIBTEMEN_GC");
    }
    translate_unir_c(&format!("{RUNTIME_DIR}/jaclrt.c"), &all)
}

/// The C at `src` compiled as the runtime is ([`compile_unir_c`]) and translated as a link unit
/// ([`translate_unit`]).
pub fn translate_c_unit(src: &str) -> temen_llvm::Translated {
    translate_unir_c(src, &[])
}

fn translate_unir_c(src: &str, defines: &[&str]) -> temen_llvm::Translated {
    let ll = compile_unir_c(src, defines);
    let t = translate_unit(&ll);
    // Each is megabytes, written per call: left behind, a test suite's runs fill the disk.
    let _ = std::fs::remove_file(&ll);
    t
}

/// Translate the runtime **plus the staged-macro I/O glue** (`syn_rt` + `synrt_read_arg` /
/// `synrt_write_result`) as one module, so a codegen'd staged-macro program resolves those
/// (and `jacl_*`) by name at link. The glue's `jacl_vec_*` calls are in-unit; only
/// `read`/`write` cross the boundary (the recognized Stream caps). See
/// `docs/TEMEN_MACRO_STAGING_PLAN.md` "final link".
pub fn translate_runtime_staging() -> temen_llvm::Translated {
    static CACHE: std::sync::OnceLock<temen_llvm::Translated> = std::sync::OnceLock::new();
    clone_translated(CACHE.get_or_init(|| {
        let unity = format!("{RUNTIME_DIR}/../codegen/selfhost/macro_staging/jaclrt_staging.c");
        let bc = compile_driver(&unity);
        temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate staging runtime")
    }))
}

/// Translate the test-only native `extern` catalog (`extern_catalog.c`) as its own
/// module. Its exports name `t_sumi` / `t_fill` / `t_xor` so a program module's
/// `call.import "t_*"` (emitted for an `extern` call) resolves against it through
/// `temen_ir::link`. The catalog is pure (no capability imports); it takes raw
/// linear-memory addresses and dereferences them with C semantics — the fidelity
/// point of the flat-buffer decay path (see docs/TEMEN_BUFFERS.md).
pub fn translate_catalog() -> temen_llvm::Translated {
    static CACHE: std::sync::OnceLock<temen_llvm::Translated> = std::sync::OnceLock::new();
    clone_translated(CACHE.get_or_init(|| {
        let cat_src = PathBuf::from(format!("{}/extern_catalog.c", env!("CARGO_MANIFEST_DIR")));
        let fp = fingerprint_inputs("extern_catalog_v1", &[], &[&cat_src]);
        load_or_build_unit_cache(&format!("extern_catalog_{fp}"), || {
            let bc = compile_driver(&cat_src.to_string_lossy());
            temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate extern catalog")
        })
    }))
}

/// Translate the runtime with a custom `JACL_HEAP_BYTES` (a small heap makes the
/// collect-on-pressure path fire after a modest number of allocations).
pub fn translate_runtime_heap(heap_bytes: u32) -> temen_llvm::Translated {
    let def = format!("JACL_HEAP_BYTES={heap_bytes}u");
    let bc = compile_driver_defs(&format!("{RUNTIME_DIR}/jaclrt.c"), &[&def]);
    temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate runtime (small heap)")
}

fn test_run_config(allow_vm_growth: bool) -> temen_runtime::RunConfig {
    let mut cfg = temen_runtime::RunConfig::default();
    if allow_vm_growth {
        cfg.reserved_size_log2 = Some(temen_ir::default_reserved_log2());
    }
    temen_runtime::StdPowerbox::new(Vec::new()).configure_run(&mut cfg);
    cfg
}

/// Compile `runtime/tests/<driver>`, translate via temen-llvm, verify, and run
/// `run(n)` (func 0) on bytecode + JIT. Asserts the two backends agree; returns the
/// i32 result.
pub fn run_test(driver: &str, n: i32) -> i32 {
    let driver_abs = format!("{RUNTIME_DIR}/tests/{driver}");
    let bc = compile_driver(&driver_abs);

    let t = temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate bitcode");
    let module = t.module;
    temen_verify::verify_module(&module).expect("verify translated IR");

    let results = module.funcs[0].results.clone();
    let slots = vec![t.entry_sp as i64, n as i64];

    let interp = temen_runtime::run_module(&module, 0, &slots, test_run_config(true))
        .expect("bytecode run");
    let iv = match interp.exit {
        ContextExit::Returned(s) => match results[0] {
            ValType::I32 => s[0] as i32,
            other => panic!("unexpected result type {other:?}"),
        },
        other => panic!("bytecode did not return: {other:?}"),
    };

    let jit = temen_runtime::run_cranelift(&module, 0, &slots, test_run_config(true))
        .expect("jit run");
    let jv = match jit.exit {
        ContextExit::Returned(s) => match results[0] {
            ValType::I32 => s[0] as i32,
            other => panic!("unexpected result type {other:?}"),
        },
        other => panic!("jit did not return: {other:?}"),
    };

    assert_eq!(iv, jv, "bytecode ({iv}) != jit ({jv}) for {driver} run({n})");
    iv
}

/// Like `run_test`, but for a driver whose **point is that it traps**: returns each backend's
/// outcome as a short string, `("Returned(n)" | "Trap(T)", …)` for (bytecode, JIT).
pub fn run_test_outcome(driver: &str, n: i32) -> (String, String) {
    let driver_abs = format!("{RUNTIME_DIR}/tests/{driver}");
    let bc = compile_driver(&driver_abs);
    let t = temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate bitcode");
    let module = t.module;
    temen_verify::verify_module(&module).expect("verify translated IR");
    let slots = vec![t.entry_sp as i64, n as i64];
    let fmt = |exit: ContextExit| match exit {
        ContextExit::Returned(s) => format!("Returned({})", s.first().copied().unwrap_or(0) as i32),
        ContextExit::Trapped(t) => format!("Trap({t:?})"),
        ContextExit::Exited(c) => format!("Exited({c})"),
    };
    let interp = fmt(
        temen_runtime::run_module(&module, 0, &slots, test_run_config(false))
            .expect("bytecode compile")
            .exit,
    );
    let jit = fmt(
        temen_runtime::run_cranelift(&module, 0, &slots, test_run_config(false))
            .expect("jit compile")
            .exit,
    );
    (interp, jit)
}


/// Run a **powerbox** program (a host-I/O program whose entry is the synthesized `_start`)
/// through temen's frontend-independent embedding API (`instantiate` + `Instance::call`),
/// which resolves the §7 capability imports, grants the fixed powerbox, runs the `_start`
/// entry on interp **and** JIT (enforcing they agree), and captures stdout. Returns the
/// captured stdout bytes.
pub fn run_powerbox(driver: &str) -> Vec<u8> {
    let driver_abs = format!("{RUNTIME_DIR}/tests/{driver}");
    let bc = compile_driver(&driver_abs);
    let t = temen_llvm::translate_bc_path(&bc).expect("temen-llvm: translate bitcode");
    let inst = temen_run::instantiate(t.module).expect("instantiate powerbox module");
    // run_diff runs the powerbox entry (func 0) on interp AND jit, enforcing they agree, and
    // grants the fixed §3e powerbox. (call("_start") would need the entry exported by name;
    // temen-llvm's C output reaches it as the implicit func-0 entry instead.)
    let run = inst.run_diff(&temen_run::RunConfig::default()).expect("run powerbox entry (interp==jit)");
    run.stdout
}
