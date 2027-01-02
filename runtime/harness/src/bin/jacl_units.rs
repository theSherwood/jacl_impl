//! `jacl_units <prog.jacl> <outdir> [--app-heap]` writes the link units an application links a JACL
//! program into its own temen program with (#290). The application's linker, `temen-link`, links
//! them as libraries beside its own units, and its code calls `__jacl_entry` to run the program:
//!
//! - `<outdir>/jaclrt.temeno`: the runtime with its unir layer, as a link unit
//!   ([`jacl_runtime_harness::translate_runtime`]). Its calls into unir's C ABI stay symbols.
//! - `<outdir>/<prog>.temeno`: the program's object. It exports `__jacl_entry`, which runs the
//!   program's top level on the runtime's scheduler and returns its value.
//! - `<outdir>/unir_cabi.temeno`: unir's C ABI, the unit the runtime was built against
//!   (`runtime/unir/UNIR_REV`). The application links one copy of unir's unit, this one or its
//!   own of the same unir, so one unit serves both.
//!
//! The unit's heap, `unir_host_alloc` and `unir_host_free`, is defined once. The runtime defines
//! it, over a pool sized for its channels, unless `--app-heap` says the application serves it, as
//! one keeping a store in the unit must (#301): then the runtime leaves it out
//! (`JACL_UNIR_APP_HEAP`), and its own allocations go to the application's.
//!
//! `examples/app/build.sh` is an application's build with them.
use std::path::Path;

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let app_heap = args.iter().any(|a| a == "--app-heap");
    let pic = args.iter().any(|a| a == "--pic");
    let core = args.iter().any(|a| a == "--core");
    let repl = args.iter().any(|a| a == "--repl");
    args.retain(|a| a != "--app-heap" && a != "--pic" && a != "--core" && a != "--repl");
    let [prog, out] = args.as_slice() else {
        eprintln!(
            "usage: jacl_units <prog.jacl> <outdir> [--core] [--repl] [--app-heap] [--pic]"
        );
        std::process::exit(2)
    };
    let (prog, out) = (Path::new(prog), Path::new(out));
    let stem = prog.file_stem().and_then(|s| s.to_str()).unwrap_or("prog");
    std::fs::create_dir_all(out).unwrap_or_else(|e| panic!("{}: {e}", out.display()));

    let program = jacl_runtime_harness::emit_program(prog).unwrap_or_else(|e| {
        eprintln!("jacl_units: {e}");
        std::process::exit(1)
    });
    write(&out.join(format!("{stem}.temeno")), &temen_encode::encode_unit(&program));
    let rt = if repl {
        jacl_runtime_harness::repl::translate_shell_runtime()
    } else if core {
        jacl_runtime_harness::translate_runtime_core()
    } else if app_heap {
        jacl_runtime_harness::translate_runtime_with(&["JACL_UNIR_APP_HEAP"])
    } else {
        jacl_runtime_harness::translate_runtime()
    };
    let rt_bytes = temen_encode::encode_unit(&rt.module);
    write(
        &out.join(if repl { "jaclrt_repl.temeno" } else { "jaclrt.temeno" }),
        &rt_bytes,
    );
    write(
        &out.join("libtemen_gc.temeno"),
        temen_runtime::LIBTEMEN_GC_BYTES,
    );
    if pic {
        write(&out.join("libjaclrt.temeno"), &rt_bytes);
        write(
            &out.join("libtemen_alloc.temeno"),
            temen_runtime::LIBTEMEN_ALLOC_BYTES,
        );
    }
    if !core {
        let unit = concat!(env!("CARGO_MANIFEST_DIR"), "/../unir/unir_cabi.temeno");
        let bytes = std::fs::read(unit).unwrap_or_else(|e| panic!("{unit}: {e}"));
        write(&out.join("unir_cabi.temeno"), &bytes);
        let dd_unit = concat!(env!("CARGO_MANIFEST_DIR"), "/../unir/libunir_dd.temeno");
        let dd_bytes = std::fs::read(dd_unit).unwrap_or_else(|e| panic!("{dd_unit}: {e}"));
        write(&out.join("libunir_dd.temeno"), &dd_bytes);
    }
}

fn write(path: &Path, bytes: &[u8]) {
    std::fs::write(path, bytes).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
}
