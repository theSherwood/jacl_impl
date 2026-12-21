//! emit_temen — spike tool (docs/TEMEN_BROWSER_PLAN.md).
//!
//! Runs the JACL frontend+codegen → links against the translated runtime + extern
//! catalog → powerbox `_start` → **encodes** the module to a `.temen` byte image
//! (instead of running it, as `jacl_temen run` does). The image is what the browser
//! `temen-browser` cdylib's `temen_run_pb` decodes and runs.
//!
//!   emit_temen <prog.jacl> <out.temen>
//!
//! The pipeline mirrors `jacl_temen.rs` exactly up to `synth_manifest_start`.

use std::path::PathBuf;
use std::process::Command;

use temen_ir::LinkUnit;

const ROOT: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");

fn build_driver() -> PathBuf {
    let out = std::env::temp_dir().join(format!("emit_temen_driver_{}", std::process::id()));
    let status = Command::new("gcc")
        .args(["-O0", "-w", "-D_DEFAULT_SOURCE"])
        .arg(format!("{ROOT}/codegen/tests/emit_jacl.c"))
        .arg(format!("{ROOT}/codegen/codegen.c"))
        .arg(format!("{ROOT}/codegen/irbuilder.c"))
        .arg("-o")
        .arg(&out)
        .args(["-lm", "-lpthread"])
        .status()
        .expect("spawn gcc");
    assert!(status.success(), "gcc failed to build the codegen driver");
    out
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    // Two input shapes:
    //   emit_temen <prog.jacl> <out.temen>   — compile via the emit-only C driver (no macros), or
    //   emit_temen --ir <prog.ir> <out.temen> — link + encode TEMEN-IR produced elsewhere. The `--ir`
    // form is how the macro-bearing tour is baked: the self-hosted guest (which CAN stage macros)
    // emits the IR, and this path links it against the runtime + powerbox exactly like the C path.
    let (program, out_path) = match args.as_slice() {
        // `--ir` takes what the self-hosted guest emits on stdout (the macro-capable path): a **binary**
        // TEMEN object, or TEMEN-IR **text**. Sniffed by the container magic exactly as `temen_link_run`
        // sniffs the playground's live compile, so either form bakes.
        [flag, ir_path, out] if flag == "--ir" => {
            let bytes = std::fs::read(ir_path).expect("read --ir file");
            let m = if temen_encode::wire::is_module_blob(&bytes) {
                temen_encode::decode_unit(&bytes)
                    .unwrap_or_else(|e| panic!("decode --ir object: {e:?}"))
            } else {
                let text = String::from_utf8(bytes).expect("--ir file is neither an object nor UTF-8 text");
                temen_text::parse_module(&text)
                    .unwrap_or_else(|e| panic!("parse --ir text: {e:?}"))
            };
            (m, PathBuf::from(out))
        }
        // The default path runs the emit-only C driver (binary object → `decode_emitted`); no macros.
        [prog, out] => {
            let driver = build_driver();
            let res = Command::new(&driver)
                .arg("--file")
                .arg(PathBuf::from(prog))
                .output()
                .expect("run emit driver");
            if !res.status.success() {
                eprint!("{}", String::from_utf8_lossy(&res.stderr));
                std::process::exit(1);
            }
            (
                jacl_runtime_harness::decode_emitted(&res.stdout).expect("decode emitted IR"),
                PathBuf::from(out),
            )
        }
        _ => {
            eprintln!("usage: emit_temen <prog.jacl> <out.temen>  |  emit_temen --ir <prog.ir> <out.temen>");
            std::process::exit(2);
        }
    };

    eprintln!("emit_temen: translating runtime + catalog…");
    // Browser cards run on temen_browser.wasm (no Unir host), so link against core / single-threaded
    // runtime directly — avoids pulling in 1.2 MB of unir_cabi (which has data_funcrefs and disables
    // stub_unreachable_funcs, quadrupling tour.temen from ~385 KB to ~1.5 MB).
    let rt = if jacl_runtime_harness::program_uses_concurrency(&program) {
        jacl_runtime_harness::translate_runtime_core()
    } else {
        jacl_runtime_harness::translate_runtime_single_threaded()
    };
    let cat = jacl_runtime_harness::translate_catalog();

    // Read before linking: the linker resolves the data-image funcrefs and clears the list.
    let no_data_funcrefs = [&rt.module, &cat.module, &program]
        .iter()
        .all(|m| m.data_funcrefs.is_empty());
    let mut linked = jacl_runtime_harness::link(&[
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit { module: cat.module, exports: cat.exports, ..Default::default() },
        LinkUnit {
            module: program,
            exports: vec![("__jacl_entry".to_string(), 0)],
            ..Default::default()
        },
    ])
    .expect("link");
    let entry = linked.resolve_export("__jacl_entry").expect("entry export missing after link");
    // Drop what the program cannot reach, as temen's own link-and-run path does
    // (`link_program_multi`). A card is a whole executable, not a library: the runtime's exports
    // resolved the program's calls and are done. Without this every card carries the whole runtime,
    // including unir's `Vat::join`, whose Instantiator ops next to the scheduler's fibers make the
    // bytecode engine refuse the card (instantiate + fiber) — a hello-world became UNSUPPORTED on
    // the browser on-ramp even though it spawns no vat. Skipped when a unit baked a funcidx into
    // its data image, for the reason `stub_unreachable_funcs` documents.
    if no_data_funcrefs {
        linked.exports.retain(|e| e.name == "__jacl_entry");
        let _ = temen_ir::stub_unreachable_funcs(&mut linked, &[entry]);
        let _ = temen_ir::prune_unused_imports(&mut linked);
    }
    let module = temen_ir::synth_manifest_start(linked, entry, true).expect("powerbox");

    let bytes = temen_encode::encode_module(&module);
    std::fs::write(&out_path, &bytes).expect("write .temen");
    eprintln!("emit_temen: wrote {} ({} bytes)", out_path.display(), bytes.len());
}
