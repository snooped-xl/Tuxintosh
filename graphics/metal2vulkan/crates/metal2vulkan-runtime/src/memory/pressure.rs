// SPDX-License-Identifier: GPL-3.0-or-later
//! Per-device pacing for advisory VK_EXT_memory_budget queries.
use std::sync::atomic::{AtomicU64, Ordering};

const INTERVAL_NS: u64 = 250_000_000;

pub(super) fn due(next: &AtomicU64, now: u64) -> bool {
    let at = next.load(Ordering::Relaxed);
    now >= at
        && next
            .compare_exchange(
                at,
                now.saturating_add(INTERVAL_NS),
                Ordering::Relaxed,
                Ordering::Relaxed,
            )
            .is_ok()
}

// Only the heap behind the requested memory type can satisfy this allocation.
// A zero budget provides no useful estimate on some drivers.
pub(super) fn trim(size: u64, budget: u64, used: u64, request: u64, unit: u64) -> bool {
    let limit = budget.min(size);
    limit != 0 && limit.saturating_sub(used) < request.saturating_add(unit)
}

#[test]
fn changing_budget_is_advisory_and_clamped() {
    assert!(!trim(8192, 0, 6000, 64, 16));
    assert!(!trim(8192, 6080, 6000, 64, 16));
    assert!(trim(8192, 6079, 6000, 64, 16));
    assert!(trim(8192, 5000, 6000, 64, 16));
    assert!(trim(8192, 9000, 8150, 64, 16));
    assert!(!trim(8192, 7600, 6000, 64, 16));
    assert!(trim(8192, 7600, 6000, u64::MAX, 16));
}

#[test]
fn polls_are_bounded_per_device() {
    let next = AtomicU64::new(0);
    assert!(due(&next, 0));
    assert!(!due(&next, 1));
    assert!(!due(&next, INTERVAL_NS - 1));
    assert!(due(&next, INTERVAL_NS));
}
