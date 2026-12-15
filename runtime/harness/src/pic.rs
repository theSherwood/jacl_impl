//! Stage 4 compile-once PIC shared library cache for JACL guests (`jacl_impl#304`, `temen#3192`).
//!
//! Compiles shared runtime/library `LinkUnit`s (`libjaclrt`, `libtemen_alloc`, `libunir_core`,
//! `libunir_fs`, `libunir_ui`) **once** per engine into domain-independent PIC [`CompiledLibrary`]
//! artifacts and dynamically links guest modules against them via per-domain GOTs so executable
//! code pages are shared (`CompiledLibrary::shares_code`) with zero per-domain recompilation.

use std::collections::BTreeMap;

use temen_ir::{LinkUnit, Module};
use temen_runtime::{
    compile_library_bytecode, compile_library_cranelift, link_libraries, link_libraries_closed,
    BuildError, CompiledLibrary, LibraryLinkError, LinkedProgram,
};

/// Execution engine used when compiling Stage 4 PIC libraries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PicEngine {
    /// Native Cranelift JIT PIC code (`CompiledLibrary::Cranelift`).
    Cranelift,
    /// Portable bytecode PIC code (`CompiledLibrary::Bytecode`).
    Bytecode,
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

/// Canonical Stage 4 PIC library name for the JACL runtime (`jacl_impl#250`).
pub const LIB_JACLRT: &str = "libjaclrt";

/// Canonical Stage 4 PIC library name for the pure-core JACL runtime (`jacl_impl#241`, `#334`).
pub const LIB_JACLRT_CORE: &str = "libjaclrt_core";

/// Output captured from running a JACL program dynamically linked against Stage 4 PIC `libjaclrt`.
#[derive(Debug)]
pub struct PicRunOutput {
    pub stdout: Vec<u8>,
    pub stderr: Vec<u8>,
    pub exit: temen_kernel::ContextExit,
    pub exit_code: Option<i32>,
    pub fault_addr: Option<u64>,
}

/// Host-side compile-once cache of Stage 4 PIC [`CompiledLibrary`] artifacts keyed by name.
#[derive(Default)]
pub struct PicLibraryCache {
    cranelift: BTreeMap<String, CompiledLibrary>,
    bytecode: BTreeMap<String, CompiledLibrary>,
    compiles: u64,
}

impl PicLibraryCache {
    /// Creates an empty PIC library cache.
    pub fn new() -> Self {
        Self::default()
    }

    /// Total number of compilations performed (cache hits do not increment this counter).
    pub fn compile_count(&self) -> u64 {
        self.compiles
    }

    /// Compiles `unit` once for `(engine, name)` or returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile(
        &mut self,
        engine: PicEngine,
        name: &str,
        unit: &LinkUnit,
    ) -> Result<CompiledLibrary, PicError> {
        let map = match engine {
            PicEngine::Cranelift => &mut self.cranelift,
            PicEngine::Bytecode => &mut self.bytecode,
        };
        if let Some(lib) = map.get(name) {
            return Ok(lib.clone());
        }
        let compiled = match engine {
            PicEngine::Cranelift => compile_library_cranelift(unit)?,
            PicEngine::Bytecode => compile_library_bytecode(unit)?,
        };
        self.compiles += 1;
        map.insert(name.to_string(), compiled.clone());
        Ok(compiled)
    }

    /// Compiles Temen's embedded Stage 4 PIC allocator (`libtemen_alloc`, `temen#3271`) once per
    /// engine and returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile_alloc(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        let unit = temen_runtime::alloc_library_unit();
        self.get_or_compile(engine, LIB_TEMEN_ALLOC, unit)
    }

    /// Compiles Temen's embedded Stage 4 PIC GC (`libtemen_gc`, `temen#3427`) once per engine
    /// and returns the cached shared [`CompiledLibrary`].
    pub fn get_or_compile_gc(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        let unit = temen_runtime::gc_library_unit();
        self.get_or_compile(engine, LIB_TEMEN_GC, unit)
    }

    /// Compiles the translated JACL runtime (`libjaclrt`) once per engine into a domain-independent
    /// Stage 4 PIC [`CompiledLibrary`] shared across guest domains (`jacl_impl#250`).
    pub fn get_or_compile_jaclrt(&mut self, engine: PicEngine) -> Result<CompiledLibrary, PicError> {
        let rt = crate::translate_runtime();
        let unit = LinkUnit {
            module: rt.module,
            exports: rt.exports,
            data_exports: Vec::new(),
        };
        self.get_or_compile(engine, LIB_JACLRT, &unit)
    }

    /// Compiles the pure-core JACL runtime (without `JACL_UNIR` / `unir_cabi`) once per engine
    /// into a Stage 4 PIC [`CompiledLibrary`] shared across guest domains (`#241`, `#334`).
    pub fn get_or_compile_jaclrt_core(
        &mut self,
        engine: PicEngine,
    ) -> Result<CompiledLibrary, PicError> {
        let rt = crate::translate_runtime_core();
        let unit = LinkUnit {
            module: rt.module,
            exports: rt.exports,
            data_exports: Vec::new(),
        };
        self.get_or_compile(engine, LIB_JACLRT_CORE, &unit)
    }

    /// Compiles only the user JACL `program`, dynamically links it against the cached Stage 4 PIC
    /// `libtemen_gc` + `libjaclrt_core` (with zero runtime/GC recompilation across calls), and
    /// runs `__jacl_entry` with standard powerbox I/O and `AddressSpace` grants (`#334`, `#339`).
    pub fn run_jacl_program(
        &mut self,
        engine: PicEngine,
        program_name: &str,
        mut program: Module,
        stdin: Vec<u8>,
        env: Vec<Vec<u8>>,
    ) -> Result<PicRunOutput, PicError> {
        let gc_lib = self.get_or_compile_gc(engine)?;
        let jaclrt = self.get_or_compile_jaclrt_core(engine)?;
        // `pic_link` only adds `POWERBOX_STACK_RESERVE` above `entry_sp` when a library uses
        // `data.top`; JACL passes `sp` explicitly into `__jacl_entry`, so ensure the window is
        // at least one power-of-two larger than `jaclrt`'s static data (min 4 MiB) to leave
        // headroom for the upward-growing data stack above `entry_sp`.
        let min_log2 = jaclrt.memory_size_log2().unwrap_or(20).saturating_add(1).max(22);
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
            PicEngine::Cranelift => compile_library_cranelift(&prog_unit)?,
            PicEngine::Bytecode => compile_library_bytecode(&prog_unit)?,
        };
        let _ = program_name;
        // Put `gc_lib` and `jaclrt` first so `prog_lib`'s local offset-0 data segments are rebased
        // well clear of the `[0, POWERBOX_NULL_GUARD)` unmapped guard.
        let linked = link_libraries(&[gc_lib, jaclrt, prog_lib], Some("__jacl_entry"))?;

        let pb = temen_runtime::StdPowerbox::new(stdin);
        let args_blob = (!env.is_empty()).then(|| {
            let env_refs: Vec<&[u8]> = env.iter().map(Vec::as_slice).collect();
            temen_ir::write_args_blob(&[], &env_refs)
        });
        let mut cfg = temen_runtime::RunConfig {
            mode: temen_runtime::RunMode::Cooperative,
            limits: temen_kernel::Limits {
                fuel: u64::MAX,
                mem: 512 * 1024 * 1024,
                tasks: 256,
                ..temen_kernel::Limits::default()
            },
            reserved_size_log2: Some(temen_ir::default_reserved_log2()),
            args_blob,
            ..temen_runtime::RunConfig::default()
        };
        pb.configure_run(&mut cfg);
        let sp = linked.entry_sp() as i64;
        let out = temen_runtime::run_linked(&linked, &[sp], cfg);
        Ok(PicRunOutput {
            stdout: pb.take_stdout(),
            stderr: pb.take_stderr(),
            exit: out.exit,
            exit_code: pb.exit_code(),
            fault_addr: out.fault_addr,
        })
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
