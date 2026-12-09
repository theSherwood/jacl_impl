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
}
