//! `link_runtime [--core | --unir] <out.temen>` writes the runtime a host links programs against
//! as one library (`runtime/build.sh`, #241):
//!
//! - `--core` (default): the pure language core (`jaclrt.temen`, built without `JACL_UNIR` and
//!   holding zero `unir_*` symbols — shipped by the playground and non-Unir programs).
//! - `--unir`: the Unir-layered runtime (`jaclrt_unir.temen`, built with `JACL_UNIR` from
//!   `runtime/unir/` and linked against `unir_cabi.temeno` with unreachable C ABI functions
//!   stubbed as traps, #267).
fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let unir = args.iter().any(|a| a == "--unir");
    let st = args.iter().any(|a| a == "--single-threaded");
    args.retain(|a| a != "--unir" && a != "--core" && a != "--single-threaded");
    let [out] = args.as_slice() else {
        eprintln!("usage: link_runtime [--core | --single-threaded | --unir] <out.temen>");
        std::process::exit(2);
    };
    let rt = if unir {
        jacl_runtime_harness::translate_runtime()
    } else if st {
        jacl_runtime_harness::translate_runtime_single_threaded()
    } else {
        jacl_runtime_harness::translate_runtime_core()
    };
    let linked = jacl_runtime_harness::link(&[temen_ir::LinkUnit {
        module: rt.module,
        exports: rt.exports,
        ..Default::default()
    }])
    .unwrap_or_else(|e| panic!("link the runtime: {e:?}"));
    if !unir {
        assert!(
            !linked.exports.iter().any(|e| e.name.starts_with("unir_")),
            "core jaclrt.temen must not export unir_* symbols"
        );
        assert!(
            !linked.imports.iter().any(|i| i.name.starts_with("unir_")),
            "core jaclrt.temen must not import unir_* symbols"
        );
    }
    std::fs::write(out, temen_encode::encode_module(&linked))
        .unwrap_or_else(|e| panic!("{out}: {e}"));
}
