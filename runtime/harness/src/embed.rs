//! Host-embedded JACL engine API (`include/jacl_embed.h`, `jacl_impl#309`).
//!
//! Provides a reusable, confined JACL scripting / Lens engine on TEMEN without taking over
//! `main`:
//! - Compile & instantiate a JACL module once (`jacl_vm_load_module` / `EmbedVm::load_module`),
//!   enforcing pure/confined capability checks (`JACL_EMBED_PURE`) and supporting `--app-heap`
//!   (`JACL_EMBED_APP_HEAP`, `#301`).
//! - Invoke named top-level `proc`s repeatedly (`jacl_vm_call` / `EmbedVm::call`) with canonical
//!   `value.usc` structured arguments and replies (`runtime/unir/value.usc`), under a
//!   deterministic TEMEN instruction `fuel_budget`.
//! - Register host callbacks (`jacl_vm_register_host_fn`) callable from loaded JACL modules via
//!   `[host-call "name" $args]`, exchanging canonical `value.usc` frames.
//! - Traps, JACL error values, and fuel exhaustion return bounded `JaclEmbedStatus` error codes
//!   without crashing the host, leaving the VM healthy for subsequent calls.

use std::collections::HashMap;
use std::ffi::{CStr, c_char, c_void};
use std::path::PathBuf;
use std::process::Command;
use std::sync::{Arc, Mutex, OnceLock};

use temen_run::{Backend, HostCap, Instance, Limits, RunConfig};

/// Status codes matching `include/jacl_embed.h`.
pub const JACL_EMBED_OK: i32 = 0;
pub const JACL_EMBED_ERR_INVALID: i32 = -1;
pub const JACL_EMBED_ERR_COMPILE: i32 = -2;
pub const JACL_EMBED_ERR_DENIED: i32 = -3;
pub const JACL_EMBED_ERR_NOT_FOUND: i32 = -4;
pub const JACL_EMBED_ERR_FUEL: i32 = -5;
pub const JACL_EMBED_ERR_TRAP: i32 = -6;
pub const JACL_EMBED_ERR_TOO_SMALL: i32 = -7;
pub const JACL_EMBED_ERR_OOM: i32 = -8;

/// VM / module flags matching `include/jacl_embed.h`.
pub const JACL_EMBED_PURE: u32 = 1 << 0;
pub const JACL_EMBED_APP_HEAP: u32 = 1 << 1;

/// Default bounded fuel per embedded call when caller passes `fuel_budget == 0`.
pub const DEFAULT_EMBED_FUEL: u64 = 10_000_000;

/// Wire ops on the `"embed"` host capability (must match `runtime/embedcap.c`).
const JEMBED_OP_REQ: u32 = 0;
const JEMBED_OP_REPLY: u32 = 1;
const JEMBED_OP_HOST_CALL: u32 = 2;

/// Canonical `value.usc` variant tags (`runtime/unir/value.usc`).
pub const VAL_NIL: u8 = 0;
pub const VAL_BOOL: u8 = 1;
pub const VAL_I32: u8 = 2;
pub const VAL_I64: u8 = 3;
pub const VAL_U32: u8 = 4;
pub const VAL_U64: u8 = 5;
pub const VAL_F32: u8 = 6;
pub const VAL_F64: u8 = 7;
pub const VAL_TEXT: u8 = 8;
pub const VAL_BYTES: u8 = 9;
pub const VAL_VEC: u8 = 10;
pub const VAL_MAP: u8 = 11;
pub const VAL_ERROR: u8 = 12;
pub const VAL_CAP: u8 = 13;

const JV_HEAD: usize = 16;
const JV_ENTRY: usize = 32;
const JV_MAX_DEPTH: usize = 128;

/// Ambient capability builtins disallowed under `JACL_EMBED_PURE` unless explicitly whitelisted.
const AMBIENT_CAP_BUILTINS: &[&str] = &[
    "read-file",
    "write-file",
    "append-file",
    "delete-file",
    "file-exists?",
    "list-dir",
    "file-info",
    "exec",
    "signal",
    "cancel",
    "spawn",
    "await",
    "parallel",
    "race",
    "interpret",
    "interpret-prelude",
    "repl-eval",
    "clock",
    "entropy",
    "service",
    "service-call",
    "service-event",
    "service-send",
    "service-schema",
    "home",
    "home-limits",
    "home-put",
    "home-next",
    "home-ended",
    "job-wait",
    "region",
    "region-present",
    "region-next",
    "region-close",
    "full-screen",
    "read-line",
    "try-read-line",
    "handler-open",
    "legacy-job",
    "caps",
    "bins",
    "cap-label",
];

/// Host callback signature matching `JaclEmbedHostFn` in `include/jacl_embed.h`.
pub type JaclEmbedHostFn = unsafe extern "C" fn(
    user_data: *mut c_void,
    args_value_usc: *const u8,
    args_len: usize,
    out_value_usc: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32;

/// Canonical structured value matching `runtime/unir/value.usc`.
#[derive(Debug, Clone, PartialEq)]
pub enum EmbedValue {
    Nil,
    Bool(bool),
    I32(i32),
    I64(i64),
    U32(u32),
    U64(u64),
    F32(f32),
    F64(f64),
    Text(String),
    Bytes(Vec<u8>),
    Vec(Vec<EmbedValue>),
    Map(Vec<(EmbedValue, EmbedValue)>),
    Error(Box<EmbedValue>),
    Cap { handle: u32, type_id: u32 },
}

impl EmbedValue {
    /// Encodes `self` into a canonical LP64 little-endian `value.usc` frame (`runtime/value.c`).
    pub fn encode(&self) -> Result<Vec<u8>, String> {
        let mut size = JV_HEAD;
        self.measure(0, &mut size)?;
        let mut buf = vec![0u8; size];
        let mut tail = JV_HEAD;
        self.write_at(&mut buf, 0, &mut tail, 0)?;
        debug_assert_eq!(tail, size);
        Ok(buf)
    }

    fn measure(&self, depth: usize, len: &mut usize) -> Result<(), String> {
        if depth > JV_MAX_DEPTH || (depth == JV_MAX_DEPTH && !matches!(self, EmbedValue::Nil)) {
            return Err("value: nested too deeply".into());
        }
        match self {
            EmbedValue::Nil
            | EmbedValue::Bool(_)
            | EmbedValue::I32(_)
            | EmbedValue::I64(_)
            | EmbedValue::U32(_)
            | EmbedValue::U64(_)
            | EmbedValue::F32(_)
            | EmbedValue::F64(_)
            | EmbedValue::Cap { .. } => Ok(()),
            EmbedValue::Text(s) => {
                if !s.is_empty() {
                    let off = (*len + 7) & !7;
                    *len = off + s.len();
                }
                Ok(())
            }
            EmbedValue::Bytes(b) => {
                if !b.is_empty() {
                    let off = (*len + 7) & !7;
                    *len = off + b.len();
                }
                Ok(())
            }
            EmbedValue::Vec(items) => {
                if !items.is_empty() {
                    let off = (*len + 7) & !7;
                    *len = off + items.len() * JV_HEAD;
                    for item in items {
                        item.measure(depth + 2, len)?;
                    }
                }
                Ok(())
            }
            EmbedValue::Map(entries) => {
                if !entries.is_empty() {
                    let off = (*len + 7) & !7;
                    *len = off + entries.len() * JV_ENTRY;
                    for (k, v) in entries {
                        k.measure(depth + 3, len)?;
                        v.measure(depth + 3, len)?;
                    }
                }
                Ok(())
            }
            EmbedValue::Error(inner) => {
                let off = (*len + 7) & !7;
                *len = off + JV_HEAD;
                inner.measure(depth + 2, len)
            }
        }
    }

    fn write_at(
        &self,
        buf: &mut [u8],
        at: usize,
        tail: &mut usize,
        depth: usize,
    ) -> Result<(), String> {
        let u = at + 8;
        match self {
            EmbedValue::Nil => Ok(()),
            EmbedValue::Bool(b) => {
                buf[at] = VAL_BOOL;
                buf[u] = u8::from(*b);
                Ok(())
            }
            EmbedValue::I32(x) => {
                buf[at] = VAL_I32;
                buf[u..u + 4].copy_from_slice(&x.to_le_bytes());
                Ok(())
            }
            EmbedValue::I64(x) => {
                buf[at] = VAL_I64;
                buf[u..u + 8].copy_from_slice(&x.to_le_bytes());
                Ok(())
            }
            EmbedValue::U32(x) => {
                buf[at] = VAL_U32;
                buf[u..u + 4].copy_from_slice(&x.to_le_bytes());
                Ok(())
            }
            EmbedValue::U64(x) => {
                buf[at] = VAL_U64;
                buf[u..u + 8].copy_from_slice(&x.to_le_bytes());
                Ok(())
            }
            EmbedValue::F32(x) => {
                buf[at] = VAL_F32;
                buf[u..u + 4].copy_from_slice(&x.to_bits().to_le_bytes());
                Ok(())
            }
            EmbedValue::F64(x) => {
                buf[at] = VAL_F64;
                buf[u..u + 8].copy_from_slice(&x.to_bits().to_le_bytes());
                Ok(())
            }
            EmbedValue::Cap { handle, type_id } => {
                buf[at] = VAL_CAP;
                buf[u..u + 4].copy_from_slice(&handle.to_le_bytes());
                buf[u + 4..u + 8].copy_from_slice(&type_id.to_le_bytes());
                Ok(())
            }
            EmbedValue::Text(s) => {
                buf[at] = VAL_TEXT;
                let b = s.as_bytes();
                if !b.is_empty() {
                    let off = (*tail + 7) & !7;
                    *tail = off + b.len();
                    buf[u..u + 4].copy_from_slice(&(off as u32).to_le_bytes());
                    buf[u + 4..u + 8].copy_from_slice(&(b.len() as u32).to_le_bytes());
                    buf[off..off + b.len()].copy_from_slice(b);
                }
                Ok(())
            }
            EmbedValue::Bytes(b) => {
                buf[at] = VAL_BYTES;
                if !b.is_empty() {
                    let off = (*tail + 7) & !7;
                    *tail = off + b.len();
                    buf[u..u + 4].copy_from_slice(&(off as u32).to_le_bytes());
                    buf[u + 4..u + 8].copy_from_slice(&(b.len() as u32).to_le_bytes());
                    buf[off..off + b.len()].copy_from_slice(b);
                }
                Ok(())
            }
            EmbedValue::Vec(items) => {
                buf[at] = VAL_VEC;
                if !items.is_empty() {
                    let off = (*tail + 7) & !7;
                    *tail = off + items.len() * JV_HEAD;
                    buf[u..u + 4].copy_from_slice(&(off as u32).to_le_bytes());
                    buf[u + 4..u + 8].copy_from_slice(&(items.len() as u32).to_le_bytes());
                    for (i, item) in items.iter().enumerate() {
                        item.write_at(buf, off + i * JV_HEAD, tail, depth + 2)?;
                    }
                }
                Ok(())
            }
            EmbedValue::Map(entries) => {
                buf[at] = VAL_MAP;
                if !entries.is_empty() {
                    let off = (*tail + 7) & !7;
                    *tail = off + entries.len() * JV_ENTRY;
                    buf[u..u + 4].copy_from_slice(&(off as u32).to_le_bytes());
                    buf[u + 4..u + 8].copy_from_slice(&(entries.len() as u32).to_le_bytes());
                    for (i, (k, v)) in entries.iter().enumerate() {
                        let ent = off + i * JV_ENTRY;
                        k.write_at(buf, ent, tail, depth + 3)?;
                        v.write_at(buf, ent + JV_HEAD, tail, depth + 3)?;
                    }
                }
                Ok(())
            }
            EmbedValue::Error(inner) => {
                buf[at] = VAL_ERROR;
                let off = (*tail + 7) & !7;
                *tail = off + JV_HEAD;
                buf[u..u + 4].copy_from_slice(&(off as u32).to_le_bytes());
                buf[u + 4..u + 8].copy_from_slice(&1u32.to_le_bytes());
                inner.write_at(buf, off, tail, depth + 2)
            }
        }
    }

    /// Decodes a canonical `value.usc` frame with fail-closed validation.
    pub fn decode(frame: &[u8]) -> Result<Self, String> {
        if frame.len() < JV_HEAD {
            return Err("value: frame shorter than 16-byte head".into());
        }
        Self::decode_at(frame, 0, 0)
    }

    fn decode_at(f: &[u8], at: usize, depth: usize) -> Result<Self, String> {
        if depth > JV_MAX_DEPTH {
            return Err("value: max depth exceeded".into());
        }
        if at + JV_HEAD > f.len() {
            return Err("value: head out of bounds".into());
        }
        // Bytes [at+1 .. at+8) are padding after the u8 tag and must be zero.
        if f[at + 1..at + 8].iter().any(|&b| b != 0) {
            return Err("value: non-zero padding in head".into());
        }
        let u = at + 8;
        let read_u32 = |p: usize| u32::from_le_bytes([f[p], f[p + 1], f[p + 2], f[p + 3]]);
        let read_u64 = |p: usize| {
            u64::from_le_bytes([
                f[p], f[p + 1], f[p + 2], f[p + 3], f[p + 4], f[p + 5], f[p + 6], f[p + 7],
            ])
        };
        let slice_slot = |elem_size: usize| -> Result<(usize, usize), String> {
            let off = read_u32(u) as usize;
            let count = read_u32(u + 4) as usize;
            if count == 0 {
                if off != 0 {
                    return Err("value: non-zero offset for empty slot".into());
                }
                return Ok((0, 0));
            }
            if off % 8 != 0 {
                return Err("value: unaligned segment offset".into());
            }
            let bytes = count
                .checked_mul(elem_size)
                .ok_or_else(|| "value: segment overflow".to_string())?;
            let end = off
                .checked_add(bytes)
                .ok_or_else(|| "value: segment end overflow".to_string())?;
            if end > f.len() {
                return Err("value: segment out of bounds".into());
            }
            Ok((off, count))
        };

        match f[at] {
            VAL_NIL => {
                if f[u..u + 8].iter().any(|&b| b != 0) {
                    return Err("value: non-zero Nil payload".into());
                }
                Ok(EmbedValue::Nil)
            }
            VAL_BOOL => {
                if f[u] > 1 || f[u + 1..u + 8].iter().any(|&b| b != 0) {
                    return Err("value: malformed Bool".into());
                }
                Ok(EmbedValue::Bool(f[u] != 0))
            }
            VAL_I32 => {
                if f[u + 4..u + 8].iter().any(|&b| b != 0) {
                    return Err("value: non-zero I32 padding".into());
                }
                Ok(EmbedValue::I32(read_u32(u) as i32))
            }
            VAL_I64 => Ok(EmbedValue::I64(read_u64(u) as i64)),
            VAL_U32 => {
                if f[u + 4..u + 8].iter().any(|&b| b != 0) {
                    return Err("value: non-zero U32 padding".into());
                }
                Ok(EmbedValue::U32(read_u32(u)))
            }
            VAL_U64 => Ok(EmbedValue::U64(read_u64(u))),
            VAL_F32 => {
                if f[u + 4..u + 8].iter().any(|&b| b != 0) {
                    return Err("value: non-zero F32 padding".into());
                }
                Ok(EmbedValue::F32(f32::from_bits(read_u32(u))))
            }
            VAL_F64 => Ok(EmbedValue::F64(f64::from_bits(read_u64(u)))),
            VAL_TEXT => {
                let (off, n) = slice_slot(1)?;
                let s = std::str::from_utf8(&f[off..off + n])
                    .map_err(|_| "value: invalid UTF-8 in Text".to_string())?;
                Ok(EmbedValue::Text(s.to_string()))
            }
            VAL_BYTES => {
                let (off, n) = slice_slot(1)?;
                Ok(EmbedValue::Bytes(f[off..off + n].to_vec()))
            }
            VAL_VEC => {
                let (off, n) = slice_slot(JV_HEAD)?;
                let mut out = Vec::with_capacity(n);
                for i in 0..n {
                    out.push(Self::decode_at(f, off + i * JV_HEAD, depth + 2)?);
                }
                Ok(EmbedValue::Vec(out))
            }
            VAL_MAP => {
                let (off, n) = slice_slot(JV_ENTRY)?;
                let mut out = Vec::with_capacity(n);
                for i in 0..n {
                    let ent = off + i * JV_ENTRY;
                    let k = Self::decode_at(f, ent, depth + 3)?;
                    let v = Self::decode_at(f, ent + JV_HEAD, depth + 3)?;
                    out.push((k, v));
                }
                Ok(EmbedValue::Map(out))
            }
            VAL_ERROR => {
                let (off, n) = slice_slot(JV_HEAD)?;
                if n != 1 {
                    return Err("value: Error payload must have length 1".into());
                }
                let inner = Self::decode_at(f, off, depth + 2)?;
                Ok(EmbedValue::Error(Box::new(inner)))
            }
            VAL_CAP => Ok(EmbedValue::Cap {
                handle: read_u32(u),
                type_id: read_u32(u + 4),
            }),
            tag => Err(format!("value: unknown tag {tag}")),
        }
    }
}

/// Top-level `proc` signature discovered in a loaded JACL module.
#[derive(Debug, Clone)]
struct ProcSpec {
    name: String,
    fixed_params: usize,
    variadic: bool,
}

/// Registered host callback (either a C function pointer + user_data or a Rust closure).
#[derive(Clone)]
enum HostBinding {
    C {
        fn_ptr: JaclEmbedHostFn,
        user_data: usize,
    },
    Rust(Arc<dyn Fn(&[u8]) -> Result<Vec<u8>, String> + Send + Sync>),
}

/// Reusable, confined JACL VM instance (`JaclEmbedVm` in `include/jacl_embed.h`).
pub struct EmbedVm {
    init_flags: u32,
    module: Option<LoadedModule>,
    host_fns: HashMap<String, HostBinding>,
}

struct LoadedModule {
    instance: Instance,
    procs: Vec<ProcSpec>,
}

/// Cached emit_jacl binary built once per process so repeated `load_module` calls are fast.
fn cached_emit_driver() -> Result<&'static PathBuf, String> {
    static DRIVER: OnceLock<Result<PathBuf, String>> = OnceLock::new();
    match DRIVER.get_or_init(|| {
        let root = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");
        let driver = std::env::temp_dir().join(format!("jacl_embed_emit_{}", std::process::id()));
        let status = Command::new("gcc")
            .args(["-O1", "-w", "-D_DEFAULT_SOURCE"])
            .arg(format!("{root}/codegen/tests/emit_jacl.c"))
            .arg(format!("{root}/codegen/codegen.c"))
            .arg(format!("{root}/codegen/irbuilder.c"))
            .arg("-o")
            .arg(&driver)
            .args(["-lm", "-lpthread"])
            .status()
            .map_err(|e| format!("gcc: {e}"))?;
        if !status.success() {
            return Err("gcc failed to build emit_jacl driver".into());
        }
        Ok(driver)
    }) {
        Ok(p) => Ok(p),
        Err(e) => Err(e.clone()),
    }
}

fn emit_source_cached(source: &str) -> Result<temen_ir::Module, String> {
    let driver = cached_emit_driver()?;
    let tag = format!(
        "{}_{:?}_{}",
        std::process::id(),
        std::thread::current().id(),
        source.len()
    );
    let tag: String = tag
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || *c == '_')
        .collect();
    let tmp = std::env::temp_dir().join(format!("jacl_embed_mod_{tag}.jacl"));
    std::fs::write(&tmp, source).map_err(|e| format!("write temp jacl: {e}"))?;
    let out = Command::new(driver).arg("--file").arg(&tmp).output();
    let _ = std::fs::remove_file(&tmp);
    let out = out.map_err(|e| format!("emit_jacl: {e}"))?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    crate::decode_emitted(&out.stdout).map_err(|e| format!("decode IR: {e}"))
}

fn cached_app_heap_runtime() -> temen_llvm::Translated {
    static CACHE: OnceLock<temen_llvm::Translated> = OnceLock::new();
    let t = CACHE.get_or_init(|| crate::translate_runtime_with(&["JACL_UNIR_APP_HEAP"]));
    temen_llvm::Translated {
        module: t.module.clone(),
        entry_sp: t.entry_sp,
        exports: t.exports.clone(),
        data_symbols: t.data_symbols.clone(),
    }
}

fn cached_app_heap_unit() -> temen_llvm::Translated {
    static CACHE: OnceLock<temen_llvm::Translated> = OnceLock::new();
    let t = CACHE.get_or_init(|| {
        let src = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/app_heap.c");
        crate::translate_c_unit(src)
    });
    temen_llvm::Translated {
        module: t.module.clone(),
        entry_sp: t.entry_sp,
        exports: t.exports.clone(),
        data_symbols: t.data_symbols.clone(),
    }
}

/// Checks `source` for disallowed ambient capability invocations in `JACL_EMBED_PURE` mode.
fn check_pure_confinement(source: &str, allowed_caps: &[&str]) -> Result<(), String> {
    let bytes = source.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        let b = bytes[i];
        // Skip comments (`# ... \n`).
        if b == b'#' {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        // Skip string literals (`"..."`).
        if b == b'"' {
            i += 1;
            while i < bytes.len() {
                if bytes[i] == b'\\' && i + 1 < bytes.len() {
                    i += 2;
                    continue;
                }
                if bytes[i] == b'"' {
                    i += 1;
                    break;
                }
                i += 1;
            }
            continue;
        }
        if is_ident_start(b) {
            let start = i;
            // Skip variable refs (`$foo`) and field accesses (`->foo`).
            let prev = if start > 0 { bytes[start - 1] } else { b' ' };
            while i < bytes.len() && is_ident_cont(bytes[i]) {
                i += 1;
            }
            if prev == b'$' || prev == b'>' {
                continue;
            }
            let word = &source[start..i];
            if AMBIENT_CAP_BUILTINS.contains(&word) && !allowed_caps.contains(&word) {
                return Err(format!(
                    "pure confinement denied ambient capability '{word}'"
                ));
            }
            continue;
        }
        i += 1;
    }
    Ok(())
}

fn is_ident_start(b: u8) -> bool {
    b.is_ascii_alphabetic() || b == b'_'
}

fn is_ident_cont(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-' | b'?' | b'!')
}

/// Extracts top-level `proc <name> {<params>} ...` signatures from JACL source.
fn extract_top_level_procs(source: &str) -> Vec<ProcSpec> {
    let bytes = source.as_bytes();
    let mut i = 0;
    let mut brace_depth = 0usize;
    let mut bracket_depth = 0usize;
    let mut out = Vec::new();
    while i < bytes.len() {
        let b = bytes[i];
        if b == b'#' {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if b == b'"' {
            i += 1;
            while i < bytes.len() {
                if bytes[i] == b'\\' && i + 1 < bytes.len() {
                    i += 2;
                    continue;
                }
                if bytes[i] == b'"' {
                    i += 1;
                    break;
                }
                i += 1;
            }
            continue;
        }
        match b {
            b'{' => {
                brace_depth += 1;
                i += 1;
                continue;
            }
            b'}' => {
                brace_depth = brace_depth.saturating_sub(1);
                i += 1;
                continue;
            }
            b'[' => {
                bracket_depth += 1;
                i += 1;
                continue;
            }
            b']' => {
                bracket_depth = bracket_depth.saturating_sub(1);
                i += 1;
                continue;
            }
            _ => {}
        }
        if brace_depth == 0 && bracket_depth == 0 && is_ident_start(b) {
            let start = i;
            while i < bytes.len() && is_ident_cont(bytes[i]) {
                i += 1;
            }
            if &source[start..i] == "proc" {
                // Skip whitespace before proc name.
                while i < bytes.len() && matches!(bytes[i], b' ' | b'\t') {
                    i += 1;
                }
                let name_start = i;
                while i < bytes.len() && is_ident_cont(bytes[i]) {
                    i += 1;
                }
                let name = source[name_start..i].to_string();
                if name.is_empty() {
                    continue;
                }
                while i < bytes.len() && matches!(bytes[i], b' ' | b'\t') {
                    i += 1;
                }
                if i < bytes.len() && bytes[i] == b'{' {
                    i += 1;
                    let param_start = i;
                    let mut pdepth = 1usize;
                    while i < bytes.len() && pdepth > 0 {
                        if bytes[i] == b'{' {
                            pdepth += 1;
                        } else if bytes[i] == b'}' {
                            pdepth -= 1;
                        }
                        if pdepth > 0 {
                            i += 1;
                        }
                    }
                    let param_str = &source[param_start..i];
                    if i < bytes.len() && bytes[i] == b'}' {
                        i += 1;
                    }
                    let (fixed_params, variadic) = parse_param_spec(param_str);
                    if !out.iter().any(|p: &ProcSpec| p.name == name) {
                        out.push(ProcSpec {
                            name,
                            fixed_params,
                            variadic,
                        });
                    }
                }
            }
            continue;
        }
        i += 1;
    }
    out
}

/// Counts parameters in a JACL proc parameter list (`{a b}`, `{i64 a, i64 b}`, `{a ..rest}`).
fn parse_param_spec(param_str: &str) -> (usize, bool) {
    let trimmed = param_str.trim();
    if trimmed.is_empty() {
        return (0, false);
    }
    let type_keywords = [
        "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64", "bool", "str", "dyn",
        "vec", "map",
    ];
    let mut fixed = 0usize;
    let mut variadic = false;
    let tokens: Vec<&str> = trimmed
        .split(|c: char| c.is_ascii_whitespace() || c == ',' || c == ';')
        .filter(|t| !t.is_empty())
        .collect();
    let mut idx = 0;
    while idx < tokens.len() {
        let tok = tokens[idx];
        if tok.starts_with("..") || tok == "&" {
            variadic = true;
            break;
        }
        // Skip leading type annotation (`i64 a` -> 1 param; `[Vec i64] a` handled by bracket skip).
        if tok.starts_with('[') {
            while idx < tokens.len() && !tokens[idx].ends_with(']') {
                idx += 1;
            }
            idx += 1;
            if idx < tokens.len() {
                fixed += 1;
                idx += 1;
            }
            continue;
        }
        if type_keywords.contains(&tok) && idx + 1 < tokens.len() {
            fixed += 1;
            idx += 2;
        } else {
            fixed += 1;
            idx += 1;
        }
    }
    (fixed, variadic)
}

/// Builds the combined JACL source with the embedded call-dispatch tail appended.
fn build_dispatch_source(user_source: &str, procs: &[ProcSpec]) -> String {
    let mut s = String::with_capacity(user_source.len() + 512);
    s.push_str(user_source);
    s.push_str("\n\n# --- jacl_embed dispatch tail ---\n");
    s.push_str("def __embed_req [embed-req]\n");
    s.push_str("def __embed_fn [vec-get $__embed_req 0]\n");
    s.push_str("def __embed_args [vec-get $__embed_req 1]\n");
    s.push_str("def __embed_res [try {\n");
    if procs.is_empty() {
        s.push_str("  error \"embed: module exports no procs\"\n");
    } else {
        for (idx, p) in procs.iter().enumerate() {
            if idx == 0 {
                s.push_str(&format!("  if {{== $__embed_fn \"{}\"}} {{\n", p.name));
            } else {
                s.push_str(&format!(
                    "  }} else {{ if {{== $__embed_fn \"{}\"}} {{\n",
                    p.name
                ));
            }
            if p.variadic {
                s.push_str(&format!("    {} $__embed_args\n", p.name));
            } else if p.fixed_params == 0 {
                s.push_str(&format!("    {}\n", p.name));
            } else {
                s.push_str(&format!("    {}", p.name));
                for a in 0..p.fixed_params {
                    s.push_str(&format!(" [vec-get $__embed_args {a}]"));
                }
                s.push('\n');
            }
        }
        s.push_str("  } else {\n");
        s.push_str("    error \"embed: unknown proc\"\n");
        s.push_str("  }");
        for _ in 1..procs.len() {
            s.push_str(" }");
        }
        s.push('\n');
    }
    s.push_str("} __embed_err { $__embed_err }]\n");
    s.push_str("embed-reply $__embed_res\n");
    s
}

impl EmbedVm {
    /// Creates a new reusable embedded JACL VM (`jacl_vm_init`).
    pub fn new(init_flags: u32) -> Self {
        Self {
            init_flags,
            module: None,
            host_fns: HashMap::new(),
        }
    }

    /// Registers a Rust closure host callback callable via `[host-call "name" $args]`.
    pub fn register_host_fn_rust<F>(&mut self, name: impl Into<String>, f: F)
    where
        F: Fn(&[u8]) -> Result<Vec<u8>, String> + Send + Sync + 'static,
    {
        self.host_fns
            .insert(name.into(), HostBinding::Rust(Arc::new(f)));
    }

    /// Registers a C ABI `JaclEmbedHostFn` callback (`jacl_vm_register_host_fn`).
    pub fn register_host_fn_c(
        &mut self,
        name: impl Into<String>,
        fn_ptr: JaclEmbedHostFn,
        user_data: *mut c_void,
    ) {
        self.host_fns.insert(
            name.into(),
            HostBinding::C {
                fn_ptr,
                user_data: user_data as usize,
            },
        );
    }

    /// Compiles and loads `source` into `self` once (`jacl_vm_load_module`).
    pub fn load_module(
        &mut self,
        source: &str,
        flags: u32,
        allowed_caps: &[&str],
    ) -> Result<(), (i32, String)> {
        let effective = self.init_flags | flags;
        if (effective & JACL_EMBED_PURE) != 0 {
            if let Err(msg) = check_pure_confinement(source, allowed_caps) {
                return Err((JACL_EMBED_ERR_DENIED, msg));
            }
        }
        let procs = extract_top_level_procs(source);
        let full_src = build_dispatch_source(source, &procs);
        let program = emit_source_cached(&full_src).map_err(|e| (JACL_EMBED_ERR_COMPILE, e))?;

        let linked = if (effective & JACL_EMBED_APP_HEAP) != 0 {
            let rt = cached_app_heap_runtime();
            let app_heap = cached_app_heap_unit();
            crate::link(&[
                temen_ir::LinkUnit {
                    module: rt.module,
                    exports: rt.exports,
                    ..Default::default()
                },
                temen_ir::LinkUnit {
                    module: app_heap.module,
                    exports: app_heap.exports,
                    ..Default::default()
                },
                temen_ir::LinkUnit {
                    module: program,
                    exports: vec![("__jacl_entry".to_string(), 0)],
                    ..Default::default()
                },
            ])
        } else {
            let rt = crate::translate_runtime();
            crate::link(&[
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
        }
        .map_err(|e| (JACL_EMBED_ERR_COMPILE, format!("link: {e:?}")))?;

        let entry = linked
            .resolve_export("__jacl_entry")
            .ok_or_else(|| (JACL_EMBED_ERR_COMPILE, "missing __jacl_entry".to_string()))?;
        let mut image = temen_ir::synth_manifest_start(linked, entry, true)
            .map_err(|e| (JACL_EMBED_ERR_COMPILE, format!("synth_manifest_start: {e}")))?;
        let _ = crate::prune_linked_image(&mut image, &[])
            .map_err(|e| (JACL_EMBED_ERR_COMPILE, e))?;
        let instance = temen_run::instantiate_with_imports(image, crate::default_imports())
            .map_err(|e| (JACL_EMBED_ERR_COMPILE, format!("instantiate: {e}")))?;
        self.module = Some(LoadedModule { instance, procs });
        Ok(())
    }

    /// Calls `proc_name` on the specified TEMEN `backend` (`Backend::Jit` or `Backend::Bytecode`).
    pub fn call_on_backend(
        &self,
        backend: Backend,
        proc_name: &str,
        args_frame: &[u8],
        fuel_budget: u64,
    ) -> Result<Vec<u8>, (i32, String, Option<Vec<u8>>)> {
        let Some(loaded) = &self.module else {
            return Err((JACL_EMBED_ERR_INVALID, "no module loaded".into(), None));
        };
        if !loaded.procs.iter().any(|p| p.name == proc_name) {
            return Err((
                JACL_EMBED_ERR_NOT_FOUND,
                format!("proc '{proc_name}' not found"),
                None,
            ));
        }

        // Validate args_frame (empty slice means zero args `[]`).
        let args_val = if args_frame.is_empty() {
            EmbedValue::Vec(Vec::new())
        } else {
            let v = EmbedValue::decode(args_frame)
                .map_err(|e| (JACL_EMBED_ERR_INVALID, format!("args: {e}"), None))?;
            if !matches!(v, EmbedValue::Vec(_)) {
                return Err((
                    JACL_EMBED_ERR_INVALID,
                    "args_value_usc must be a Vec".into(),
                    None,
                ));
            }
            v
        };
        let req_frame = EmbedValue::Vec(vec![EmbedValue::Text(proc_name.to_string()), args_val])
            .encode()
            .map_err(|e| (JACL_EMBED_ERR_INVALID, e, None))?;

        let reply_slot: Arc<Mutex<Option<Vec<u8>>>> = Arc::new(Mutex::new(None));
        let reply_slot_cap = Arc::clone(&reply_slot);
        let req_bytes = Arc::new(req_frame);
        let bindings = Arc::new(self.host_fns.clone());

        let embed_cap = crate::host_cap(move |op, args, mem| {
            let Some(mem) = mem else {
                return -1;
            };
            match op {
                JEMBED_OP_REQ => {
                    let (buf_ptr, cap) = (args[0] as u64, args[1] as u64);
                    if (req_bytes.len() as u64) > cap {
                        return -1;
                    }
                    if !crate::write_guest(mem, buf_ptr, &req_bytes) {
                        return -1;
                    }
                    req_bytes.len() as i64
                }
                JEMBED_OP_REPLY => {
                    let (buf_ptr, len) = (args[0] as u64, args[1] as u64);
                    let Some(bytes) = crate::read_guest(mem, buf_ptr, len) else {
                        return -1;
                    };
                    *reply_slot_cap.lock().unwrap_or_else(|e| e.into_inner()) = Some(bytes);
                    0
                }
                JEMBED_OP_HOST_CALL => {
                    let (req_ptr, req_len, rep_ptr, rep_cap) =
                        (args[0] as u64, args[1] as u64, args[2] as u64, args[3] as u64);
                    let Some(raw) = crate::read_guest(mem, req_ptr, req_len) else {
                        return -1;
                    };
                    let Ok(EmbedValue::Vec(mut pair)) = EmbedValue::decode(&raw) else {
                        return -1;
                    };
                    if pair.len() != 2 {
                        return -1;
                    }
                    let arg_val = pair.pop().unwrap();
                    let name_val = pair.pop().unwrap();
                    let EmbedValue::Text(fn_name) = name_val else {
                        return -1;
                    };
                    let Some(binding) = bindings.get(&fn_name) else {
                        let err_frame = EmbedValue::Error(Box::new(EmbedValue::Text(format!(
                            "host-call: unregistered function '{fn_name}'"
                        ))))
                        .encode()
                        .unwrap_or_default();
                        if err_frame.len() as u64 <= rep_cap
                            && crate::write_guest(mem, rep_ptr, &err_frame)
                        {
                            return err_frame.len() as i64;
                        }
                        return -1;
                    };
                    let Ok(arg_frame) = arg_val.encode() else {
                        return -1;
                    };
                    let out_frame = match binding {
                        HostBinding::Rust(f) => match f(&arg_frame) {
                            Ok(bytes) => bytes,
                            Err(msg) => EmbedValue::Error(Box::new(EmbedValue::Text(msg)))
                                .encode()
                                .unwrap_or_default(),
                        },
                        HostBinding::C { fn_ptr, user_data } => {
                            let mut out = vec![0u8; (rep_cap as usize).min(65536)];
                            let mut out_len: usize = 0;
                            // SAFETY: callback registered via C ABI `jacl_vm_register_host_fn`
                            // with caller-owned `user_data`; pointers are valid for their lengths.
                            let rc = unsafe {
                                fn_ptr(
                                    *user_data as *mut c_void,
                                    arg_frame.as_ptr(),
                                    arg_frame.len(),
                                    out.as_mut_ptr(),
                                    out.len(),
                                    &mut out_len,
                                )
                            };
                            if rc == JACL_EMBED_OK && out_len <= out.len() {
                                out.truncate(out_len);
                                out
                            } else {
                                EmbedValue::Error(Box::new(EmbedValue::Text(format!(
                                    "host-call '{fn_name}' returned status {rc}"
                                ))))
                                .encode()
                                .unwrap_or_default()
                            }
                        }
                    };
                    if out_frame.is_empty() || (out_frame.len() as u64) > rep_cap {
                        return -1;
                    }
                    if !crate::write_guest(mem, rep_ptr, &out_frame) {
                        return -1;
                    }
                    out_frame.len() as i64
                }
                _ => -1,
            }
        });

        let fuel = if fuel_budget == 0 {
            DEFAULT_EMBED_FUEL
        } else {
            fuel_budget
        };
        let cfg = RunConfig {
            limits: Limits {
                fuel: Some(fuel),
                ..Limits::default()
            },
            ..RunConfig::default()
        };
        let caps: Vec<(&str, HostCap)> = vec![("embed", embed_cap)];

        match loaded.instance.run_with_caps(backend, &cfg, &caps) {
            Ok(_) => {
                let maybe = reply_slot.lock().unwrap_or_else(|e| e.into_inner()).take();
                let Some(bytes) = maybe else {
                    return Err((
                        JACL_EMBED_ERR_TRAP,
                        "module returned without embed-reply".into(),
                        None,
                    ));
                };
                if let Ok(EmbedValue::Error(inner)) = EmbedValue::decode(&bytes) {
                    let msg = match inner.as_ref() {
                        EmbedValue::Text(t) => t.clone(),
                        other => format!("{other:?}"),
                    };
                    return Err((JACL_EMBED_ERR_TRAP, msg, Some(bytes)));
                }
                Ok(bytes)
            }
            Err(e) => {
                let msg = format!("{e}");
                let lower = msg.to_ascii_lowercase();
                if lower.contains("fuel") || lower.contains("outoffuel") || lower.contains("budget")
                {
                    Err((JACL_EMBED_ERR_FUEL, msg, None))
                } else {
                    Err((JACL_EMBED_ERR_TRAP, msg, None))
                }
            }
        }
    }

    /// Calls `proc_name` on TEMEN's JIT (`jacl_vm_call`).
    pub fn call(
        &self,
        proc_name: &str,
        args_frame: &[u8],
        fuel_budget: u64,
    ) -> Result<Vec<u8>, (i32, String, Option<Vec<u8>>)> {
        self.call_on_backend(Backend::Jit, proc_name, args_frame, fuel_budget)
    }
}

// ---- C ABI exports (`include/jacl_embed.h`) ----

unsafe fn write_err(err_buf: *mut c_char, err_cap: usize, msg: &str) {
    if err_buf.is_null() || err_cap == 0 {
        return;
    }
    let bytes = msg.as_bytes();
    let n = bytes.len().min(err_cap - 1);
    std::ptr::copy_nonoverlapping(bytes.as_ptr(), err_buf as *mut u8, n);
    *err_buf.add(n) = 0;
}

/// # Safety
/// Returns an owned pointer to be released with [`jacl_vm_destroy`].
#[no_mangle]
pub unsafe extern "C" fn jacl_vm_init(flags: u32) -> *mut EmbedVm {
    Box::into_raw(Box::new(EmbedVm::new(flags)))
}

/// # Safety
/// `vm` must be null or a pointer returned by [`jacl_vm_init`].
#[no_mangle]
pub unsafe extern "C" fn jacl_vm_destroy(vm: *mut EmbedVm) {
    if !vm.is_null() {
        drop(Box::from_raw(vm));
    }
}

/// # Safety
/// `vm` must be a valid handle from [`jacl_vm_init`]; `name` must be a NUL-terminated UTF-8 string.
#[no_mangle]
pub unsafe extern "C" fn jacl_vm_register_host_fn(
    vm: *mut EmbedVm,
    name: *const c_char,
    fn_ptr: Option<JaclEmbedHostFn>,
    user_data: *mut c_void,
) -> i32 {
    if vm.is_null() || name.is_null() {
        return JACL_EMBED_ERR_INVALID;
    }
    let Some(fn_ptr) = fn_ptr else {
        return JACL_EMBED_ERR_INVALID;
    };
    let Ok(name_str) = CStr::from_ptr(name).to_str() else {
        return JACL_EMBED_ERR_INVALID;
    };
    (*vm).register_host_fn_c(name_str, fn_ptr, user_data);
    JACL_EMBED_OK
}

/// # Safety
/// All non-null pointers must be valid for their declared lengths.
#[no_mangle]
pub unsafe extern "C" fn jacl_vm_load_module(
    vm: *mut EmbedVm,
    source: *const c_char,
    source_len: usize,
    flags: u32,
    allowed_caps: *const *const c_char,
    ncaps: usize,
    err_buf: *mut c_char,
    err_cap: usize,
) -> i32 {
    if vm.is_null() || (source.is_null() && source_len > 0) {
        write_err(err_buf, err_cap, "invalid vm or source pointer");
        return JACL_EMBED_ERR_INVALID;
    }
    let slice = if source_len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(source as *const u8, source_len)
    };
    let Ok(src_str) = std::str::from_utf8(slice) else {
        write_err(err_buf, err_cap, "source is not valid UTF-8");
        return JACL_EMBED_ERR_INVALID;
    };
    let mut caps = Vec::with_capacity(ncaps);
    if !allowed_caps.is_null() && ncaps > 0 {
        for i in 0..ncaps {
            let p = *allowed_caps.add(i);
            if p.is_null() {
                continue;
            }
            if let Ok(s) = CStr::from_ptr(p).to_str() {
                caps.push(s);
            }
        }
    }
    match (*vm).load_module(src_str, flags, &caps) {
        Ok(()) => JACL_EMBED_OK,
        Err((code, msg)) => {
            write_err(err_buf, err_cap, &msg);
            code
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for their declared lengths.
#[no_mangle]
pub unsafe extern "C" fn jacl_vm_call(
    vm: *mut EmbedVm,
    proc_name: *const c_char,
    args_value_usc: *const u8,
    args_len: usize,
    fuel_budget: u64,
    out_value_usc: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
    err_buf: *mut c_char,
    err_cap: usize,
) -> i32 {
    if vm.is_null() || proc_name.is_null() {
        write_err(err_buf, err_cap, "invalid vm or proc_name");
        return JACL_EMBED_ERR_INVALID;
    }
    let Ok(name_str) = CStr::from_ptr(proc_name).to_str() else {
        write_err(err_buf, err_cap, "proc_name is not valid UTF-8");
        return JACL_EMBED_ERR_INVALID;
    };
    let args_slice = if args_value_usc.is_null() || args_len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(args_value_usc, args_len)
    };
    match (*vm).call(name_str, args_slice, fuel_budget) {
        Ok(bytes) => {
            if !out_len.is_null() {
                *out_len = bytes.len();
            }
            if bytes.len() > out_cap {
                write_err(err_buf, err_cap, "output buffer too small");
                return JACL_EMBED_ERR_TOO_SMALL;
            }
            if !out_value_usc.is_null() && !bytes.is_empty() {
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_value_usc, bytes.len());
            }
            JACL_EMBED_OK
        }
        Err((code, msg, maybe_err_frame)) => {
            if let Some(frame) = maybe_err_frame {
                if !out_len.is_null() {
                    *out_len = frame.len();
                }
                if !out_value_usc.is_null() && frame.len() <= out_cap {
                    std::ptr::copy_nonoverlapping(frame.as_ptr(), out_value_usc, frame.len());
                }
            }
            write_err(err_buf, err_cap, &msg);
            code
        }
    }
}
