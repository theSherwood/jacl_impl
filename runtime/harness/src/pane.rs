//! A JACL program in a terminal pane (#203; theSherwood/unir#102, decision 81): unir's store vat
//! (`runtime/unir/unir_store_vat.temen`) run as `shell SOURCE LOG2 ROWS COLS [PROGRAM…]`. The vat is
//! the root; it spawns the terminal vat and the dangling view from its own image (granted as
//! `store-self`), and the program from the client image (granted as `store-client`), granted the
//! store as `store`, the pane as `pane`, the Jit capability, and the programs it may run as
//! `bin.PROGRAM`. Only the terminal vat holds the terminal: the root's stdin after the vat's
//! command, its stdout, and stdin's bell, which wakes the vat when the terminal has bytes
//! (theSherwood/unir#259). The store lives in `dir/store.log`.

use std::path::Path;
use std::sync::Arc;

use temen_run::{Backend, RunConfig};

use crate::bell::{self, Bell};
use crate::node::store_images;

/// A pane's size, in character cells.
#[derive(Clone, Copy, Debug)]
pub struct Size {
    pub rows: u16,
    pub cols: u16,
}

/// The `shell` mode's report, the last line of its output: the statuses of the terminal vat,
/// the viewer, the view and the client, in that order (unir's `e2e/temen/store/src/shell.rs`).
/// `None` if there is none.
pub fn report(out: &str) -> Option<Vec<i64>> {
    let line = out
        .lines()
        .rev()
        .find_map(|l| l.trim().strip_prefix("shell [terminal, viewer, view, client] ["))?;
    line.strip_suffix(']')?
        .split(", ")
        .map(|n| n.parse::<i64>().ok())
        .collect()
}

/// Runs `client` (a JACL program compiled as a child image, its window `2^log2` bytes) in a pane
/// of `size` on `backend`, and returns everything the terminal was sent, then the vat's report.
/// The client may run `programs` (child images, by name). `setup` sees the root's [`RunConfig`]
/// before the run, to attach the terminal (`stdin_source`, `stdout_tee`). The caller rings `bell`
/// whenever stdin may have bytes: the terminal vat waits on it rather than polling stdin.
pub fn run(
    client: &temen_ir::Module,
    _log2: u8,
    programs: &[(&str, temen_ir::Module)],
    backend: Backend,
    dir: &Path,
    size: Size,
    bell: &Arc<Bell>,
    setup: &mut dyn FnMut(&mut RunConfig),
) -> String {
    let (vat, helper) = store_images();
    let vat_log2 = vat.memory.map(|m| m.size_log2).expect("a window") + 8;
    let inst = temen_run::instantiate(vat).expect("instantiate the store vat");
    let mut config = RunConfig {
        memory_size_log2: Some(vat_log2),
        stdin: programs
            .iter()
            .fold(
                format!("shell 1 {} {}", size.rows, size.cols),
                |s, (name, _)| format!("{s} {name}"),
            )
            .into_bytes(),
        jit_code: Some(crate::node::code_cache()),
        ..Default::default()
    };
    setup(&mut config);
    let mut owned_caps: Vec<(String, temen_run::HostCap)> = vec![
        ("fs".into(), temen_run::fs::host_fs(dir.to_path_buf())),
        ("stdin.bell".into(), bell::capability(bell)),
        ("store-client".into(), temen_run::HostCap::module(Arc::new(client.clone()))),
        ("store-self".into(), temen_run::HostCap::module(Arc::new(helper))),
        ("instantiator".into(), temen_run::HostCap::instantiator()),
        ("budget".into(), temen_run::HostCap::budget(None, None, None)),
    ];
    for (name, image) in programs {
        owned_caps.push((format!("bin.{name}"), temen_run::HostCap::module(Arc::new(image.clone()))));
    }
    let caps: Vec<(&str, temen_run::HostCap)> =
        owned_caps.into_iter().map(|(k, v)| (Box::leak(k.into_boxed_str()) as &str, v)).collect();
    match inst.run_with_caps(backend, &config, &caps) {
        Ok(run) => String::from_utf8_lossy(&run.stdout).into_owned(),
        Err(e) => format!("run failed: {e}\n"),
    }
}
