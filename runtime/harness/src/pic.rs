//! Stage 4 compile-once PIC shared library cache for JACL guests (`jacl_impl#304`, `#352`, `#353`).
//!
//! Compiles shared runtime/library `.temeno` units (`libtemen_alloc`, `libtemen_gc`,
//! `libjaclrt_core`, `libjaclrt`, `libjaclrt_repl`, `unir_cabi`) **once** per engine into
//! domain-independent PIC [`CompiledLibrary`] artifacts — backed by temen's persistent on-disk
//! `CodeDir v5` and zero-AST wire PIC replay (`temen#3458`, `#3470`, `#3478`) — and dynamically
//! links guest modules against them via per-domain GOTs so executable code pages are shared
//! (`CompiledLibrary::shares_code`) with zero per-domain recompilation.

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::Arc;

use temen_ir::{cap_id, LinkUnit, Module};
use temen_runtime::{
    compile_library_bytecode, compile_library_cranelift_with_opts,
    compile_library_from_wire_bytecode, compile_library_from_wire_cranelift_with_opts,
    link_libraries, link_libraries_closed, BuildError, CapHandler, CapRouter, CodeDir,
    CompiledLibrary, GrantKind, InitialGrant, JitGrantConfig, LibraryCompileOpts,
    LibraryLinkError, LinkedProgram, RunConfig, RunMode, StdPowerbox, LIBTEMEN_ALLOC_BYTES,
    LIBTEMEN_GC_BYTES,
};

/// Execution engine used when compiling Stage 4 PIC libraries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PicEngine {
    /// Native Cranelift JIT PIC code (`CompiledLibrary::Cranelift`).
    Cranelift,
    /// Portable bytecode PIC code (`CompiledLibrary::Bytecode`).
    Bytecode,
}

/// Runtime library stack dynamically linked behind a JACL guest program (`#353`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum PicRuntimeProfile {
    /// Automatically select `Unir` if the program imports `unir_*` symbols, else `Core`.
    #[default]
    Auto,
    /// Pure language core (`libtemen_gc` + `libjaclrt_core`).
    Core,
    /// Unir-layered runtime (`libtemen_gc` + `unir_cabi` + `libjaclrt`).
    Unir,
    /// REPL/shell runtime (`libtemen_gc` + `unir_cabi` + `libjaclrt_repl` + §22 `Jit`).
    Repl,
}

/// Options for running a JACL program dynamically linked against Stage 4 PIC libraries (`#353`).
pub struct PicRunOpts {
    pub stdin: Vec<u8>,
    pub env: Vec<Vec<u8>>,
    pub profile: PicRuntimeProfile,
    /// Optional confined filesystem capability (`fs` + `fs.msg` grant via [`host_fs_grant`] or [`mem_fs_grant`]).
    pub fs_grant: Option<GrantKind>,
    /// Optional allowlisted subprocess capability (`exec` + `exec.msg` grant via [`host_exec_grant`]).
    pub exec_grant: Option<GrantKind>,
    /// Additional named host capability handlers routed on `cap_id::GUEST_IMPL_BASE`.
    pub host_caps: Vec<(String, Arc<dyn CapHandler>)>,
    /// Additional non-host [`InitialGrant`]s (e.g. `Instantiator`, `LinkedProgram`, `BudgetLimits`).
    pub extra_grants: Vec<InitialGrant>,
    /// Optional §22 `Jit` dispatch-table reservation (`log2` slots). Defaults to `Some(10)` for
    /// `PicRuntimeProfile::Repl` and `None` otherwise.
    pub jit_table_log2: Option<u8>,
    /// Execution mode (default: `RunMode::Cooperative`).
    pub mode: RunMode,
}

fn vtable_from_ops(
    ops: Vec<(String, temen_ir::FuncType)>,
) -> Arc<(Vec<String>, Vec<temen_ir::FuncType>)> {
    let (names, sigs) = ops.into_iter().unzip();
    Arc::new((names, sigs))
}

/// Builds a Universal B `fs` + `fs.msg` [`GrantKind`] rooted at host directory `root`.
pub fn host_fs_grant(root: PathBuf) -> GrantKind {
    GrantKind::HostVtableWithMsg {
        type_id: cap_id::GUEST_IMPL_BASE,
        vtable: vtable_from_ops(temen_fs::fs_iface_ops()),
        msg_size: temen_fs::FS_MSG_REGION_SIZE,
        make: Arc::new(move |region| temen_run::fs::host_fs_cap_handler(root.clone(), region)),
    }
}

/// Builds a Universal B `fs` + `fs.msg` [`GrantKind`] backed by an in-memory [`temen_fs::MemFsHandle`].
pub fn mem_fs_grant(handle: temen_fs::MemFsHandle) -> GrantKind {
    GrantKind::HostVtableWithMsg {
        type_id: cap_id::GUEST_IMPL_BASE,
        vtable: vtable_from_ops(temen_fs::fs_iface_ops()),
        msg_size: temen_fs::FS_MSG_REGION_SIZE,
        make: Arc::new(move |region| handle.cap_handler(region)),
    }
}

/// Builds a Universal B `exec` + `exec.msg` [`GrantKind`] attenuated by `allowlist`.
pub fn host_exec_grant(allowlist: &[&str]) -> GrantKind {
    let allow: Vec<String> = allowlist.iter().map(|s| (*s).to_string()).collect();
    GrantKind::HostVtableWithMsg {
        type_id: cap_id::GUEST_IMPL_BASE,
        vtable: vtable_from_ops(temen_run::exec::exec_iface_ops()),
        msg_size: temen_run::exec::EXEC_MSG_SIZE,
        make: Arc::new(move |region| {
            let refs: Vec<&str> = allow.iter().map(String::as_str).collect();
            temen_run::exec::host_exec_cap_handler(&refs, region)
        }),
    }
}

impl Default for PicRunOpts {
    fn default() -> Self {
        Self {
            stdin: Vec::new(),
            env: Vec::new(),
            profile: PicRuntimeProfile::Auto,
            fs_grant: None,
            exec_grant: None,
            host_caps: Vec::new(),
            extra_grants: Vec::new(),
            jit_table_log2: None,
            mode: RunMode::Cooperative,
        }
    }
}

/// Errors raised while compiling or dynamically linking Stage 4 PIC libraries.
#[derive(Debug)]
pub enum PicError {
    /// Failed to compile a [`LinkUnit`] into a PIC [`CompiledLibrary`].
    Compile(BuildError),
    /// Failed to link a guest module against cached [`CompiledLibrary`] units.
    Link(LibraryLinkError),
}

impl From<BuildError> for PicError {
    fn from(e: BuildError) -> Self {
        Self::Compile(e)
    }
}

impl From<LibraryLinkError> for PicError {
    fn from(e: LibraryLinkError) -> Self {
        Self::Link(e)
    }
}

/// Wraps a verified [`Module`] as a [`LinkUnit`] exporting all of its declared exports.
pub fn link_unit_from_module(module: Module) -> LinkUnit {
    let exports = module
        .exports
        .iter()
        .map(|e| (e.name.clone(), e.func))
        .collect();
    let data_exports = module.data_exports.clone();
    LinkUnit {
        module,
        exports,
        data_exports,
    }
}

/// Canonical Stage 4 PIC library name for Temen's shared guest allocator (`temen#3271`).
pub const LIB_TEMEN_ALLOC: &str = "libtemen_alloc";

/// Canonical Stage 4 PIC library name for Temen's shared non-moving GC (`temen#3427`).
pub const LIB_TEMEN_GC: &str = "libtemen_gc";

/// Canonical Stage 4 PIC library name for the Unir C ABI (`unir_cabi.temeno`).
pub const LIB_UNIR_CABI: &str = "unir_cabi";

/// Canonical Stage 4 PIC library name for the Unir Differential Dataflow runtime (`libunir_dd.temeno`).
pub const LIB_UNIR_DD: &str = "libunir_dd";

/// Canonical Stage 4 PIC library name for the JACL runtime (`jacl_impl#250`).
pub const LIB_JACLRT: &str = "libjaclrt";

/// Canonical Stage 4 PIC library name for the pure-core JACL runtime (`jacl_impl#241`, `#334`).
pub const LIB_JACLRT_CORE: &str = "libjaclrt_core";

/// Canonical Stage 4 PIC library name for the REPL/shell JACL runtime (`jacl_impl#353`).
pub const LIB_JACLRT_REPL: &str = "libjaclrt_repl";

/// Default §22 `Jit` dispatch-table reservation (`2^10 = 1024` slots) for Stage 4 PIC REPL vats.
pub const PIC_REPL_JIT_TABLE_LOG2: u8 = 10;

/// Output captured from running a JACL program dynamically linked against Stage 4 PIC `libjaclrt`.
#[derive(Debug)]
pub struct PicRunOutput {
    pub stdout: Vec<u8>,
    pub stderr: Vec<u8>,
    pub exit: temen_kernel::ContextExit,
    pub exit_code: Option<i32>,
    pub fault_addr: Option<u64>,
}

/// Host-side compile-once cache of Stage 4 PIC [`CompiledLibrary`] artifacts keyed by name,
/// optionally backed by temen's persistent on-disk `CodeDir v5` (`#352`, `temen#3458`, `#3470`).
pub struct PicLibraryCache {
    cranelift: BTreeMap<String, CompiledLibrary>,
    bytecode: BTreeMap<String, CompiledLibrary>,
    code_dir: Option<CodeDir>,
    lazy: bool,
    freezable: bool,
    compiles: u64,
    disk_replays: u64,
}

impl Default for PicLibraryCache {
    fn default() -> Self {
        Self {
            cranelift: BTreeMap::new(),
            bytecode: BTreeMap::new(),
            code_dir: None,
            lazy: false,
            freezable: true,
            compiles: 0,
            disk_replays: 0,
        }
    }
}

impl PicLibraryCache {
    /// Creates an empty in-memory PIC library cache.
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a PIC library cache backed by temen's persistent on-disk `CodeDir v5` (`#352`) so
    /// validated Cranelift PIC machine code replays across processes with zero recompilation.
    pub fn kept_in(dir: impl Into<PathBuf>) -> std::io::Result<Self> {
        let code_dir = CodeDir::open(dir)?;
        Ok(Self {
            code_dir: Some(code_dir),
            lazy: true,
            freezable: false,
            ..Self::default()
        })
    }

    /// Opens the default persistent `CodeDir v5` under `harness_cache_dir()/codedir` (lazy,
    /// non-freezable), falling back to an in-memory cache if the directory cannot be opened.
    pub fn open_default() -> Self {
        let dir = crate::harness_cache_dir().join("codedir");
        Self::kept_in(dir).unwrap_or_else(|_| Self::new().with_lazy(true).with_freezable(false))
    }

    /// Enables or disables lazy per-function Cranelift compilation and sparse `CodeDir` persistence.
    pub fn with_lazy(mut self, lazy: bool) -> Self {
        self.lazy = lazy;
        self
    }

    /// Enables or disables §12 freeze stubs at safepoints (`false` cuts code size ~3×).
    pub fn with_freezable(mut self, freezable: bool) -> Self {
        self.freezable = freezable;
        self
    }

    /// Total number of compilations performed (in-process cache hits and `CodeDir` disk replays do
    /// not increment this counter).
    pub fn compile_count(&self) -> u64 {
        self.compiles
    }

    /// Total number of Cranelift PIC libraries replayed from the persistent on-disk `CodeDir v5`.
    pub fn disk_replay_count(&self) -> u64 {
        self.disk_replays
    }

    /// Persists any newly lazily-compiled functions across cached Cranelift libraries into the
    /// on-disk `CodeDir v5`. No-op when not disk-backed or eager.
    pub fn flush_code_dir(&self) {
        if self.code_dir.is_none() {
            return;
        }
        for lib in self.cranelift.values() {
            lib.flush_code_dir();
        }
    }

    fn cranelift_opts(&self) -> LibraryCompileOpts<'_> {
        LibraryCompileOpts {
            lazy: self.lazy,
            freezable: self.freezable,
            code_dir: self.code_dir.as_ref(),
        }
    }

    /// Compiles `unit` once for `(engine, name)` or returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile(
        &mut self,
        engine: PicEngine,
        name: &str,
        unit: &LinkUnit,
    ) -> Result<CompiledLibrary, PicError> {
        let map = match engine {
            PicEngine::Cranelift => &self.cranelift,
            PicEngine::Bytecode => &self.bytecode,
        };
        if let Some(lib) = map.get(name) {
            return Ok(lib.clone());
        }
        let compiled = match engine {
            PicEngine::Cranelift => compile_library_cranelift_with_opts(unit, self.cranelift_opts())?,
            PicEngine::Bytecode => compile_library_bytecode(unit)?,
        };
        self.record_and_insert(engine, name, compiled)
    }

    /// Compiles a wire-encoded `.temeno` unit once for `(engine, name)` without upfront AST
    /// decoding or IR re-encoding, replaying validated Cranelift PIC machine code directly from
    /// `CodeDir v5` on warm runs (`#352`, `temen#3470`).
    pub fn get_or_compile_wire(
        &mut self,
        engine: PicEngine,
        name: &str,
        wire: Arc<[u8]>,
    ) -> Result<CompiledLibrary, PicError> {
        let map = match engine {
            PicEngine::Cranelift => &self.cranelift,
            PicEngine::Bytecode => &self.bytecode,
        };
        if let Some(lib) = map.get(name) {
            return Ok(lib.clone());
        }
        let compiled = match engine {
            PicEngine::Cranelift => {
                compile_library_from_wire_cranelift_with_opts(wire, self.cranelift_opts())?
            }
            PicEngine::Bytecode => compile_library_from_wire_bytecode(wire)?,
        };
        self.record_and_insert(engine, name, compiled)
    }

    fn record_and_insert(
        &mut self,
        engine: PicEngine,
        name: &str,
        compiled: CompiledLibrary,
    ) -> Result<CompiledLibrary, PicError> {
        if compiled.replayed_from_code_dir() {
            self.disk_replays += 1;
        } else {
            self.compiles += 1;
        }
        let map = match engine {
            PicEngine::Cranelift => &mut self.cranelift,
            PicEngine::Bytecode => &mut self.bytecode,
        };
        map.insert(name.to_string(), compiled.clone());
        Ok(compiled)
    }

    /// Compiles Temen's embedded Stage 4 PIC allocator (`libtemen_alloc`, `temen#3271`) once per
    /// engine via zero-AST wire replay and returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile_alloc(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_TEMEN_ALLOC, Arc::from(LIBTEMEN_ALLOC_BYTES))
    }

    /// Compiles Temen's embedded Stage 4 PIC GC (`libtemen_gc`, `temen#3427`) once per engine via
    /// zero-AST wire replay and returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile_gc(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_TEMEN_GC, Arc::from(LIBTEMEN_GC_BYTES))
    }

    /// Compiles the vendored Unir C ABI (`unir_cabi.temeno`) once per engine via zero-AST wire
    /// replay (`#353`).
    pub fn get_or_compile_unir_cabi(
        &mut self,
        engine: PicEngine,
    ) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_UNIR_CABI, crate::unir_cabi_wire())
    }

    /// Compiles the vendored Unir Differential Dataflow runtime (`libunir_dd.temeno`) once per
    /// engine via zero-AST wire replay (`#395`).
    pub fn get_or_compile_unir_dd(
        &mut self,
        engine: PicEngine,
    ) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_UNIR_DD, crate::unir_dd_wire())
    }

    /// Compiles the Unir-layered JACL runtime (`libjaclrt`) once per engine via zero-AST wire
    /// replay (`jacl_impl#250`, `#352`, `#353`).
    pub fn get_or_compile_jaclrt(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_JACLRT, crate::runtime_wire())
    }

    /// Compiles the pure-core JACL runtime (`libjaclrt_core`, without `JACL_UNIR`) once per engine
    /// via zero-AST wire replay (`#241`, `#334`, `#352`).
    pub fn get_or_compile_jaclrt_core(
        &mut self,
        engine: PicEngine,
    ) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_JACLRT_CORE, crate::runtime_core_wire())
    }

    /// Compiles the REPL/shell JACL runtime (`libjaclrt_repl`: jaclrt + Unir + compiler + REPL
    /// bridge) once per engine via zero-AST wire replay (`#353`).
    pub fn get_or_compile_jaclrt_repl(
        &mut self,
        engine: PicEngine,
    ) -> Result<CompiledLibrary, PicError> {
        self.get_or_compile_wire(engine, LIB_JACLRT_REPL, crate::repl::shell_runtime_wire())
    }

    /// Resolves `PicRuntimeProfile::Auto` against `program`'s imports.
    pub fn resolve_profile(profile: PicRuntimeProfile, program: &Module) -> PicRuntimeProfile {
        match profile {
            PicRuntimeProfile::Auto => {
                if crate::program_uses_unir(program) {
                    PicRuntimeProfile::Unir
                } else {
                    PicRuntimeProfile::Core
                }
            }
            other => other,
        }
    }

    /// Compiles only the user JACL `program` and dynamically links it against the cached Stage 4
    /// PIC runtime libraries (`libtemen_gc` + optional `unir_cabi`/`libunir_dd` + `libjaclrt*`),
    /// returning a [`LinkedProgram`] ready to run directly (`run_linked`) or grant as a child vat
    /// via `HostCap::linked_program` (`#353`, `#395`, `temen#3471`).
    pub fn link_jacl_program(
        &mut self,
        engine: PicEngine,
        mut program: Module,
        profile: PicRuntimeProfile,
    ) -> Result<LinkedProgram, PicError> {
        let profile = Self::resolve_profile(profile, &program);
        let gc_lib = self.get_or_compile_gc(engine)?;
        let (unir_lib, dd_lib, jaclrt) = match profile {
            PicRuntimeProfile::Core => (None, None, self.get_or_compile_jaclrt_core(engine)?),
            PicRuntimeProfile::Unir => (
                Some(self.get_or_compile_unir_cabi(engine)?),
                Some(self.get_or_compile_unir_dd(engine)?),
                self.get_or_compile_jaclrt(engine)?,
            ),
            PicRuntimeProfile::Repl => (
                Some(self.get_or_compile_unir_cabi(engine)?),
                Some(self.get_or_compile_unir_dd(engine)?),
                self.get_or_compile_jaclrt_repl(engine)?,
            ),
            PicRuntimeProfile::Auto => unreachable!("resolved above"),
        };

        // Ensure the linked window has headroom above all static data segments for the upward-
        // growing data stack above `entry_sp` (and for REPL compiler buffers when `Repl`).
        let base_min = if profile == PicRuntimeProfile::Repl {
            26
        } else {
            22
        };
        let rt_log2 = jaclrt.memory_size_log2().unwrap_or(20);
        let unir_log2 = unir_lib
            .as_ref()
            .and_then(|u| u.memory_size_log2())
            .unwrap_or(0);
        let dd_log2 = dd_lib
            .as_ref()
            .and_then(|d| d.memory_size_log2())
            .unwrap_or(0);
        let min_log2 = rt_log2
            .max(unir_log2)
            .max(dd_log2)
            .saturating_add(1)
            .max(base_min);
        match &mut program.memory {
            Some(m) => m.size_log2 = m.size_log2.max(min_log2),
            None => {
                program.memory = Some(temen_ir::Memory {
                    size_log2: min_log2,
                });
            }
        }

        let prog_unit = LinkUnit {
            module: program,
            exports: vec![("__jacl_entry".to_string(), 0)],
            data_exports: Vec::new(),
        };
        let prog_lib = match engine {
            PicEngine::Cranelift => {
                compile_library_cranelift_with_opts(&prog_unit, self.cranelift_opts())?
            }
            PicEngine::Bytecode => compile_library_bytecode(&prog_unit)?,
        };

        // Put `gc_lib`, optional `unir_cabi`/`libunir_dd`, and `jaclrt*` before `prog_lib` so
        // `prog_lib`'s local offset-0 data segments are rebased clear of `[0, POWERBOX_NULL_GUARD)`.
        let mut libs = Vec::with_capacity(5);
        libs.push(gc_lib);
        if let Some(u) = unir_lib {
            libs.push(u);
        }
        if let Some(d) = dd_lib {
            libs.push(d);
        }
        libs.push(jaclrt);
        libs.push(prog_lib);
        Ok(link_libraries(&libs, Some("__jacl_entry"))?)
    }

    /// Compiles only the user JACL `program`, dynamically links it against the cached Stage 4 PIC
    /// runtime stack selected by `opts.profile`, wires explicit capability grants (`fs`, `exec`,
    /// custom host caps, `Jit`, etc.), runs `__jacl_entry`, and flushes newly compiled lazy
    /// functions to `CodeDir v5` (`#352`, `#353`).
    pub fn run_jacl_program_with_opts(
        &mut self,
        engine: PicEngine,
        _program_name: &str,
        program: Module,
        opts: PicRunOpts,
    ) -> Result<PicRunOutput, PicError> {
        let profile = Self::resolve_profile(opts.profile, &program);
        let linked = self.link_jacl_program(engine, program, profile)?;

        let pb = StdPowerbox::new(opts.stdin);
        let args_blob = (!opts.env.is_empty()).then(|| {
            let env_refs: Vec<&[u8]> = opts.env.iter().map(Vec::as_slice).collect();
            temen_ir::write_args_blob(&[], &env_refs)
        });
        let jit_log2 = opts.jit_table_log2.or_else(|| {
            (profile == PicRuntimeProfile::Repl).then_some(PIC_REPL_JIT_TABLE_LOG2)
        });

        let mut cfg = RunConfig {
            mode: opts.mode,
            limits: temen_kernel::Limits {
                fuel: u64::MAX,
                mem: 512 * 1024 * 1024,
                tasks: 256,
                ..temen_kernel::Limits::default()
            },
            reserved_size_log2: Some(temen_ir::default_reserved_log2()),
            args_blob,
            ..RunConfig::default()
        };

        let mut router = CapRouter::new();
        let mut next_inner: i32 = 1;
        let mut add_host_cap = |name: String, handler: Arc<dyn CapHandler>| {
            let inner = next_inner;
            next_inner += 1;
            router.route_handle(cap_id::GUEST_IMPL_BASE, inner, handler);
            cfg.initial_grants.push(InitialGrant {
                name,
                kind: GrantKind::Host {
                    type_id: cap_id::GUEST_IMPL_BASE,
                    inner_handle: inner,
                },
            });
        };
        for (name, handler) in opts.host_caps {
            add_host_cap(name, handler);
        }
        if let Some(fs) = opts.fs_grant {
            cfg.initial_grants.push(InitialGrant {
                name: "fs".to_string(),
                kind: fs,
            });
        }
        if let Some(exec) = opts.exec_grant {
            cfg.initial_grants.push(InitialGrant {
                name: "exec".to_string(),
                kind: exec,
            });
        }
        if next_inner > 1 {
            cfg.caps = Arc::new(router);
        }
        cfg.initial_grants.extend(opts.extra_grants);
        if let Some(log2) = jit_log2 {
            cfg.jit_table_log2 = cfg.jit_table_log2.max(log2);
            if !cfg.initial_grants.iter().any(|g| g.name == "jit") {
                cfg.initial_grants.push(InitialGrant {
                    name: "jit".to_string(),
                    kind: GrantKind::Jit(JitGrantConfig::new(log2)),
                });
            }
        }
        pb.configure_run(&mut cfg);

        let sp = linked.entry_sp() as i64;
        let out = temen_runtime::run_linked(&linked, &[sp], cfg);
        self.flush_code_dir();

        Ok(PicRunOutput {
            stdout: pb.take_stdout(),
            stderr: pb.take_stderr(),
            exit: out.exit,
            exit_code: pb.exit_code(),
            fault_addr: out.fault_addr,
        })
    }

    /// Compiles only the user JACL `program`, dynamically links it against the cached Stage 4 PIC
    /// `libtemen_gc` + `libjaclrt*` (with zero runtime/GC recompilation across calls), and
    /// runs `__jacl_entry` with standard powerbox I/O and `AddressSpace` grants (`#334`, `#339`).
    pub fn run_jacl_program(
        &mut self,
        engine: PicEngine,
        program_name: &str,
        program: Module,
        stdin: Vec<u8>,
        env: Vec<Vec<u8>>,
    ) -> Result<PicRunOutput, PicError> {
        self.run_jacl_program_with_opts(
            engine,
            program_name,
            program,
            PicRunOpts {
                stdin,
                env,
                ..PicRunOpts::default()
            },
        )
    }

    /// Dynamically links `program` against cached `libs` (closed: all imports must resolve).
    pub fn link_closed(
        &mut self,
        engine: PicEngine,
        program_name: &str,
        program: &LinkUnit,
        libs: &[CompiledLibrary],
        entry: Option<&str>,
    ) -> Result<LinkedProgram, PicError> {
        let app_lib = self.get_or_compile(engine, program_name, program)?;
        let mut all = Vec::with_capacity(1 + libs.len());
        all.push(app_lib);
        all.extend(libs.iter().cloned());
        Ok(link_libraries_closed(&all, entry)?)
    }

    /// Dynamically links `program` against cached `libs`, leaving host-manifest imports open.
    pub fn link(
        &mut self,
        engine: PicEngine,
        program_name: &str,
        program: &LinkUnit,
        libs: &[CompiledLibrary],
        entry: Option<&str>,
    ) -> Result<LinkedProgram, PicError> {
        let app_lib = self.get_or_compile(engine, program_name, program)?;
        let mut all = Vec::with_capacity(1 + libs.len());
        all.push(app_lib);
        all.extend(libs.iter().cloned());
        Ok(link_libraries(&all, entry)?)
    }

    /// Dynamically links `program` against the cached `libtemen_alloc` plus `extra_libs`, leaving
    /// host-manifest capability imports (`vm_map`, `vm_unmap`, `vm_page_size`, …) open.
    pub fn link_with_alloc(
        &mut self,
        engine: PicEngine,
        program_name: &str,
        program: &LinkUnit,
        extra_libs: &[CompiledLibrary],
        entry: Option<&str>,
    ) -> Result<LinkedProgram, PicError> {
        let alloc = self.get_or_compile_alloc(engine)?;
        let mut libs = Vec::with_capacity(1 + extra_libs.len());
        libs.push(alloc);
        libs.extend(extra_libs.iter().cloned());
        self.link(engine, program_name, program, &libs, entry)
    }
}
