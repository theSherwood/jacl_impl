//! Bells (theSherwood/unir#225, #259, #349): what a host rings when something arrives for a vat,
//! so the vat waits for it rather than polling. A vat waits on its notification, which a thread of
//! its own signals each time its input's bell rings: a machine's root for its link
//! ([`crate::node`]), and unir's terminal vat for stdin ([`capability`], [`crate::pane`]).
//!
//! Implemented natively on `temen-runtime` via [`CapHandler`] + [`CapOutcome::Park`] +
//! [`DomainControl::notify_object_all`].

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use temen_kernel::{
    CapOutcome, ContextId, DomainControl, DomainId, GuestMem, WaitKey, WaitableId, WakeReason,
};
use temen_run::HostCap;
use temen_runtime::{CapHandler, OpParks};

static NEXT_BELL_WAITABLE: AtomicU64 = AtomicU64::new(0x5210_0000);

fn alloc_waitable() -> WaitableId {
    WaitableId(NEXT_BELL_WAITABLE.fetch_add(1, Ordering::Relaxed))
}

/// How many times the bell has rung, the registered domain controls, and whether anything has
/// waited on it.
#[derive(Default)]
pub struct Bell {
    rung: AtomicU64,
    waited: AtomicBool,
    controls: Mutex<Vec<DomainControl>>,
    waitables: Mutex<Vec<WaitableId>>,
}

pub fn ring(bell: &Bell) {
    bell.rung.fetch_add(1, Ordering::SeqCst);
    let controls: Vec<DomainControl> = bell
        .controls
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .clone();
    let waitables: Vec<WaitableId> = bell
        .waitables
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .clone();
    for ctl in &controls {
        for &wid in &waitables {
            ctl.notify_object_all(wid, WakeReason::Ready);
        }
    }
}

/// Whether anything has waited on `bell`: for an input's, whether the vat reading the input waits
/// for it to ring rather than polling the input.
pub fn waited(bell: &Bell) -> bool {
    bell.waited.load(Ordering::SeqCst)
}

struct DomainWaiter {
    waitable: WaitableId,
    seen: u64,
    parked: usize,
}

struct BellCap {
    bell: Arc<Bell>,
    by_domain: Mutex<HashMap<DomainId, DomainWaiter>>,
    by_waitable: Mutex<HashMap<WaitableId, DomainId>>,
}

impl CapHandler for BellCap {
    fn call(
        &self,
        domain: DomainId,
        _ctx: ContextId,
        _handle: i32,
        _type_id: u32,
        op: u32,
        _args: &[i64],
        _mem: Option<&dyn GuestMem>,
    ) -> CapOutcome {
        match op {
            0 => {
                let mut map = self.by_domain.lock().unwrap_or_else(|e| e.into_inner());
                let w = map.entry(domain).or_insert_with(|| {
                    let wid = alloc_waitable();
                    self.bell
                        .waitables
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .push(wid);
                    self.by_waitable
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .insert(wid, domain);
                    DomainWaiter {
                        waitable: wid,
                        seen: 0,
                        parked: 0,
                    }
                });
                self.bell.waited.store(true, Ordering::SeqCst);
                let now_rung = self.bell.rung.load(Ordering::SeqCst);
                if now_rung != w.seen {
                    w.seen = now_rung;
                    w.parked = w.parked.saturating_sub(1);
                    return CapOutcome::Ready(vec![1]);
                }
                w.parked = w.parked.saturating_add(1);
                CapOutcome::Park {
                    key: WaitKey::Object(w.waitable),
                    deadline: None,
                    interruptible: true,
                }
            }
            1 => {
                ring(&self.bell);
                CapOutcome::Ready(vec![0])
            }
            _ => CapOutcome::Ready(vec![-1]),
        }
    }

    fn still_waiting(&self, key: WaitKey) -> bool {
        let WaitKey::Object(wid) = key else {
            return true;
        };
        let Some(domain) = self
            .by_waitable
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .get(&wid)
            .copied()
        else {
            return true;
        };
        let map = self.by_domain.lock().unwrap_or_else(|e| e.into_inner());
        let Some(w) = map.get(&domain) else {
            return false;
        };
        self.bell.rung.load(Ordering::SeqCst) == w.seen
    }

    fn has_in_flight_for_domain(&self, domain: DomainId) -> bool {
        let map = self.by_domain.lock().unwrap_or_else(|e| e.into_inner());
        map.get(&domain).is_some_and(|w| w.parked > 0)
    }

    fn handler_parks(&self, _handle: i32, _type_id: u32) -> OpParks {
        OpParks::OnHost
    }

    fn host_procs_park(&self) -> OpParks {
        OpParks::OnHost
    }

    fn bind_control(&self, _domain: DomainId, ctl: DomainControl) {
        let waitables: Vec<WaitableId> = {
            let mut ctls = self.bell.controls.lock().unwrap_or_else(|e| e.into_inner());
            ctls.push(ctl.clone());
            self.bell
                .waitables
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .clone()
        };
        for wid in waitables {
            ctl.notify_object_all(wid, WakeReason::Ready);
        }
    }
}

/// `bell` as a capability a vat passes on to its children (theSherwood/unir#259): op 0 waits until
/// it rings, op 1 rings it. Each domain holding it waits as a waiter of its own.
pub fn capability(bell: &Arc<Bell>) -> HostCap {
    let cap = Arc::new(BellCap {
        bell: Arc::clone(bell),
        by_domain: Mutex::new(HashMap::new()),
        by_waitable: Mutex::new(HashMap::new()),
    });
    HostCap::cap_handler(0, move || Arc::clone(&cap) as Arc<dyn CapHandler>)
}
