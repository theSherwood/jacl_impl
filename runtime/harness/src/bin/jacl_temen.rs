//! jacl-temen — the TEMEN-backend CLI (phase 3 of `docs/TEMEN_FS_DESIGN.md`).
//!
//! Compile-and-run a `.jacl` program with explicit capability grants, and build the
//! shippable fs data images those grants can mount:
//!
//! ```text
//! jacl_temen run <prog.jacl> [--fs-root DIR | --fs-image FILE | --no-fs] [--exec PROG[,PROG…]] [--interp] [--workers N]
//! jacl_temen bundle <assets-dir> -o <out.fsimg>
//! ```
//!
//! Grants are **explicit and default-deny** (TEMEN_FS_DESIGN.md, design rule 1): with no
//! flag (or `--no-fs`) the program gets no filesystem authority and the runtime's
//! pure-guest VFS serves. `--fs-root DIR` grants the real filesystem **confined to DIR**
//! (`host_fs` — the program's `/` is DIR; it cannot name anything outside it; `DIR/tmp`
//! is created to mirror the language's baseline directory model). `--fs-image FILE`
//! mounts a `bundle`-built data image as an in-memory fs — reads see the bundled assets,
//! writes are discarded when the run ends (the portable / browser-shaped grant).
//!
//! The pipeline is the parity harness's: frontend+codegen emit driver (macros staged on TEMEN) → temen-ir link
//! against the translated runtime (+ extern catalog) → powerbox → run. Default backend
//! is the JIT; `--interp` runs the tree-walking interpreter instead.

use std::path::PathBuf;
use std::process::Command;

use temen_ir::LinkUnit;

/// Build the codegen driver: the frontend and codegen with the macro-staging bridge, so a program's
/// `defmacro`s expand on TEMEN, as the harness tests build it. It goes beside this binary, in
/// `target/<profile>`, which holds the staticlib it links.
fn build_driver() -> PathBuf {
    let exe = std::env::current_exe().unwrap_or_else(|e| die(&format!("current_exe: {e}")));
    let profile_dir = exe.parent().unwrap_or_else(|| die("current_exe has no directory"));
    jacl_runtime_harness::staged_driver(profile_dir).unwrap_or_else(|e| die(&e))
}

fn die(msg: &str) -> ! {
    eprintln!("jacl-temen: {msg}");
    std::process::exit(1);
}

/// `bundle <assets-dir> -o <out.fsimg>` — walk a host directory into an fs seed and
/// serialize it as a data image (`temen-fs` `read_host_dir` + `encode_image`). The image is
/// what `run --fs-image` (or any embedder via `mem_fs_from_archive`) mounts.
fn cmd_bundle(args: &[String]) {
    let mut dir: Option<PathBuf> = None;
    let mut out: Option<PathBuf> = None;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "-o" => out = it.next().map(PathBuf::from),
            other if dir.is_none() => dir = Some(PathBuf::from(other)),
            other => die(&format!("bundle: unexpected argument '{other}'")),
        }
    }
    let dir = dir.unwrap_or_else(|| die("bundle: missing <assets-dir>"));
    let out = out.unwrap_or_else(|| die("bundle: missing -o <out.fsimg>"));
    let (files, dirs) = temen_run::fs::read_host_dir(&dir)
        .unwrap_or_else(|e| die(&format!("bundle: read {}: {e}", dir.display())));
    let bytes: usize = files.iter().map(|(_, b)| b.len()).sum();
    let img = temen_run::fs::encode_image(&files, &dirs);
    std::fs::write(&out, &img)
        .unwrap_or_else(|e| die(&format!("bundle: write {}: {e}", out.display())));
    eprintln!(
        "jacl-temen: bundled {} file(s), {} dir(s), {} content byte(s) -> {} ({} bytes)",
        files.len(),
        dirs.len(),
        bytes,
        out.display(),
        img.len()
    );
}

enum FsGrant {
    None,
    Root(PathBuf),
    Image(PathBuf),
}

/// `run <prog.jacl> [--fs-root DIR | --fs-image FILE | --no-fs] [--exec PROG[,PROG…]] [--interp] [--bytecode] [--pic | --static] [--workers N]`.
fn cmd_run(args: &[String]) -> ! {
    let mut prog: Option<PathBuf> = None;
    let mut exec_allow: Option<Vec<String>> = None;
    let mut workers: Option<u32> = None;
    let mut grant = FsGrant::None;
    let mut interp = false;
    let mut bytecode = false;
    let mut force_static = false;
    let mut force_pic = false;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--fs-root" => {
                grant = FsGrant::Root(it.next().map(PathBuf::from).unwrap_or_else(|| die("--fs-root needs DIR")))
            }
            "--fs-image" => {
                grant = FsGrant::Image(it.next().map(PathBuf::from).unwrap_or_else(|| die("--fs-image needs FILE")))
            }
            "--no-fs" => grant = FsGrant::None,
            // Shell-out (`!cmd`) is default-deny like the filesystem: this grants temen-run's real
            // subprocess backend attenuated to exactly these programs (jacl #171). Without it a
            // `!cmd` is a catchable error value.
            "--exec" => {
                exec_allow = Some(
                    it.next()
                        .map(|l| l.split(',').filter(|p| !p.is_empty()).map(String::from).collect())
                        .filter(|l: &Vec<String>| !l.is_empty())
                        .unwrap_or_else(|| die("--exec needs PROG[,PROG…]")),
                )
            }
            "--interp" => interp = true,
            "--bytecode" => bytecode = true,
            "--pic" => force_pic = true,
            "--static" => force_static = true,
            // The scheduler's pool size for this run (jacl #152): passed as `JACL_WORKERS=N` in the
            // §3e environment, which `sched_init` reads. Absent, the runtime's default (1) stands.
            "--workers" => {
                workers = Some(
                    it.next()
                        .and_then(|n| n.parse().ok())
                        .filter(|&n| n >= 1)
                        .unwrap_or_else(|| die("--workers needs a count >= 1")),
                )
            }
            other if prog.is_none() => prog = Some(PathBuf::from(other)),
            other => die(&format!("run: unexpected argument '{other}'")),
        }
    }
    let prog = prog.unwrap_or_else(|| die("run: missing <prog.jacl>"));

    // Compile: frontend + TEMEN codegen via the cached emit driver.
    let driver = build_driver();
    let out = Command::new(&driver)
        .env("JACL_STAGE_ON_TEMEN", "1")
        .arg("--file")
        .arg(&prog)
        .output()
        .expect("run emit driver");
    if !out.status.success() {
        eprint!("{}", String::from_utf8_lossy(&out.stderr));
        std::process::exit(1);
    }
    let program = jacl_runtime_harness::decode_emitted(&out.stdout)
        .unwrap_or_else(|e| die(&format!("decode emitted IR: {e}")));

    let env_vars: Vec<Vec<u8>> = workers
        .map(|n| format!("JACL_WORKERS={n}").into_bytes())
        .into_iter()
        .collect();

    // Stage 4 PIC path (#334, #352, #353): compile only the user program and dynamically link
    // against persistent CodeDir v5 cached `libtemen_gc` + (`unir_cabi` +) `libjaclrt*`. Only
    // `--static` and programs importing the `t_*` extern test catalog use the static escape hatch.
    let has_extern_cat = program.imports.iter().any(|i| i.name.starts_with("t_"));
    let can_pic = !force_static && !has_extern_cat;
    if force_pic || can_pic {
        let engine = if bytecode || interp {
            jacl_runtime_harness::pic::PicEngine::Bytecode
        } else {
            jacl_runtime_harness::pic::PicEngine::Cranelift
        };
        let fs_grant = match &grant {
            FsGrant::None => None,
            FsGrant::Root(dir) => {
                std::fs::create_dir_all(dir.join("tmp"))
                    .unwrap_or_else(|e| die(&format!("--fs-root {}: {e}", dir.display())));
                Some(jacl_runtime_harness::pic::host_fs_grant(dir.clone()))
            }
            FsGrant::Image(file) => {
                let bytes = std::fs::read(file)
                    .unwrap_or_else(|e| die(&format!("--fs-image {}: {e}", file.display())));
                let (files, dirs) = temen_run::fs::decode_image(&bytes)
                    .unwrap_or_else(|e| die(&format!("--fs-image {}: {e}", file.display())));
                Some(jacl_runtime_harness::pic::mem_fs_grant(
                    temen_fs::MemFsHandle::seeded(&files, &dirs),
                ))
            }
        };
        let exec_grant = exec_allow.as_ref().map(|allow| {
            let refs: Vec<&str> = allow.iter().map(String::as_str).collect();
            jacl_runtime_harness::pic::host_exec_grant(&refs)
        });
        let mut cache = jacl_runtime_harness::pic::PicLibraryCache::open_default();
        let opts = jacl_runtime_harness::pic::PicRunOpts {
            env: env_vars,
            fs_grant,
            exec_grant,
            ..Default::default()
        };
        let res = cache
            .run_jacl_program_with_opts(engine, &prog.to_string_lossy(), program, opts)
            .unwrap_or_else(|e| die(&format!("pic run: {e:?}")));
        use std::io::Write;
        std::io::stdout().write_all(&res.stdout).ok();
        std::io::stderr().write_all(&res.stderr).ok();
        if let Some(code) = res.exit_code {
            std::process::exit(code);
        }
        match res.exit {
            temen_kernel::ContextExit::Exited(c) => std::process::exit(c),
            temen_kernel::ContextExit::Returned(v) => std::process::exit(match v.first() {
                Some(&x) if (x as u64) & (1 << 61) != 0 => 1,
                _ => 0,
            }),
            temen_kernel::ContextExit::Trapped(t) => die(&format!("trapped: {t:?}")),
        }
    }

    // Whole-program static escape hatch (Unir programs, --fs-root/--fs-image/--exec, --static),
    // backed by the persistent on-disk CodeDir cache (#334) and cached runtime .temeno (#249).
    let rt = jacl_runtime_harness::runtime_for_program(&program, false);
    let cat = jacl_runtime_harness::translate_catalog();
    // Retain the runtime's manifest capability imports through link (post-IMPORTS.md-phase-4;
    // docs/TEMEN_IMPORT_MIGRATION_ASK.md), wrap the program entry (its func 0) in the paramless
    // powerbox `_start`, and bind the powerbox names.
    let linked = jacl_runtime_harness::link(&[
        LinkUnit { module: rt.module, exports: rt.exports, ..Default::default() },
        LinkUnit { module: cat.module, exports: cat.exports, ..Default::default() },
        LinkUnit {
            module: program,
            exports: vec![("__jacl_entry".to_string(), 0)],
            ..Default::default()
        },
    ])
    .unwrap_or_else(|e| die(&format!("link: {e:?}")));
    let entry = linked
        .resolve_export("__jacl_entry")
        .unwrap_or_else(|| die("entry export missing after link"));
    let mut module = temen_ir::synth_manifest_start(linked, entry, true)
        .unwrap_or_else(|e| die(&format!("powerbox: {e}")));
    let _ = jacl_runtime_harness::prune_linked_image(&mut module, &[])
        .unwrap_or_else(|e| die(&e));
    let imports = jacl_runtime_harness::default_imports();
    let inst = temen_run::instantiate_with_imports(module, imports)
        .unwrap_or_else(|e| die(&format!("instantiate: {e}")));

    // The grant (TEMEN_FS_DESIGN.md host-policy ladder). Explicit, default-deny.
    let mut caps: Vec<(&str, temen_run::HostCap)> = match &grant {
        FsGrant::None => Vec::new(),
        FsGrant::Root(dir) => {
            // The program's `/` is DIR; create it (and DIR/tmp, the language's baseline
            // directory model — the guest VFS models `/` and `/tmp` as existing).
            std::fs::create_dir_all(dir.join("tmp"))
                .unwrap_or_else(|e| die(&format!("--fs-root {}: {e}", dir.display())));
            vec![("fs", temen_run::fs::host_fs(dir.clone()))]
        }
        FsGrant::Image(file) => {
            let bytes = std::fs::read(file)
                .unwrap_or_else(|e| die(&format!("--fs-image {}: {e}", file.display())));
            let cap = temen_run::fs::mem_fs_from_archive(&bytes)
                .unwrap_or_else(|e| die(&format!("--fs-image {}: {e}", file.display())));
            vec![("fs", cap)]
        }
    };
    if let Some(allow) = &exec_allow {
        let allow: Vec<&str> = allow.iter().map(String::as_str).collect();
        caps.push(("exec", temen_run::exec::host_exec(&allow)));
    }
    caps.push(("stdin", temen_run::HostCap::stdin()));

    let backend = match (bytecode, interp) {
        (true, _) | (false, true) => temen_run::Backend::Bytecode,
        (false, false) => temen_run::Backend::Jit,
    };
    let cfg = temen_run::RunConfig {
        env: env_vars,
        jit_code: Some(jacl_runtime_harness::open_disk_code_cache()),
        ..Default::default()
    };
    let run = inst
        .run_with_caps(backend, &cfg, &caps)
        .unwrap_or_else(|e| die(&format!("run: {e}")));
    use std::io::Write;
    std::io::stdout().write_all(&run.stdout).ok();
    std::io::stderr().write_all(&run.stderr).ok();
    match run.outcome {
        temen_run::Outcome::Exited(c) => std::process::exit(c),
        // A program that ends in an uncaught error (a failed assert, a panic) fails; the runtime
        // has printed it. The error flag is JaclVal bit 61 (runtime/jaclrt.h JACL_FLAG_ERROR).
        temen_run::Outcome::Returned(v) => std::process::exit(match v.first() {
            Some(temen_kernel::Value::I64(x)) if (*x as u64) & (1 << 61) != 0 => 1,
            _ => 0,
        }),
    }
}

/// `check --caps <prog.jacl>` — run post-macro typechecking + static capability footprint
/// analysis (`#373`), enforcing any `# caps: [...]` header fail-closed and printing the JSON
/// capability manifest to stdout.
fn cmd_check(args: &[String]) {
    let mut caps = false;
    let mut prog: Option<PathBuf> = None;
    for a in args {
        match a.as_str() {
            "--caps" => caps = true,
            other if prog.is_none() => prog = Some(PathBuf::from(other)),
            other => die(&format!("check: unexpected argument '{other}'")),
        }
    }
    let prog = prog.unwrap_or_else(|| die("check: missing <prog.jacl>"));
    let driver = build_driver();
    let mut cmd = Command::new(&driver);
    if caps {
        cmd.arg("--caps");
    }
    let out = cmd
        .arg("--file")
        .arg(&prog)
        .output()
        .unwrap_or_else(|e| die(&format!("emit_jacl: {e}")));
    use std::io::Write;
    if !out.status.success() {
        std::io::stderr().write_all(&out.stderr).ok();
        std::process::exit(out.status.code().unwrap_or(1));
    }
    if caps {
        std::io::stdout().write_all(&out.stdout).ok();
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        Some("run") => cmd_run(&args[1..]),
        Some("bundle") => cmd_bundle(&args[1..]),
        Some("check") => cmd_check(&args[1..]),
        _ => die("usage: jacl_temen run <prog.jacl> [--fs-root DIR | --fs-image FILE | --no-fs] [--exec PROG[,PROG…]] [--interp] [--bytecode] [--pic | --static] [--workers N]\n       jacl_temen check [--caps] <prog.jacl>\n       jacl_temen bundle <assets-dir> -o <out.fsimg>"),
    }
}
