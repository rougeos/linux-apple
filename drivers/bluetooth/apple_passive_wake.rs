// SPDX-License-Identifier: GPL-2.0-only
//! Passive wait for an outstanding wake completion during J813 resume.
//! The caller keeps the transport paused and owns the existing wake request.
//! The 250 ms budget is provisional pending physical wake latency measurements.

const TIMEOUT: i32 = -110;
const GRACE_NS: i64 = 250_000_000;

fn finish(
    board: bool,
    result: i32,
    mut now: impl FnMut() -> i64,
    mut read: impl FnMut() -> Option<u32>,
    mut wait: impl FnMut(),
) -> i32 {
    if result != TIMEOUT || !board {
        return result;
    }
    let deadline = now().saturating_add(GRACE_NS);
    loop {
        let status = read();
        if now() >= deadline {
            return TIMEOUT;
        }
        match status {
            Some(0 | 1) => return 0,
            Some(3) => wait(),
            _ => return TIMEOUT,
        }
    }
}

#[cfg(not(test))]
mod linux {
    use core::ffi::c_void;

    unsafe extern "C" {
        fn rust_helper_readl(addr: *const c_void) -> u32;
        fn rust_helper_dma_rmb();
        fn ktime_get() -> i64;
        fn _printk(fmt: *const core::ffi::c_char, ...) -> i32;
        fn usleep_range_state(min: usize, max: usize, state: u32);
    }

    /// # Safety
    /// Called from cen_resume in sleepable context while the device, BAR0,
    /// and aligned little-endian coherent sleep_status word remain live.
    /// The caller serializes PM and owns poll restart and error handling.
    #[no_mangle]
    pub(crate) unsafe extern "C" fn apple_passive_finish_wake(
        board: bool,
        result: i32,
        bar: *const u8,
        status: *const u32,
    ) -> i32 {
        // SAFETY: These are the same two read-only state words checked by
        // cen_transport_state. Verify them again after the coherent read.
        let live = || unsafe {
            rust_helper_readl(bar.add(0x18).cast()) == 2 && rust_helper_readl(bar.cast()) == 2
        };
        // SAFETY: The coherent word is owned by firmware. Match the parent
        // READ_ONCE and dma_rmb before permitting any ring accesses.
        unsafe {
            let outcome = super::finish(
                board,
                result,
                || ktime_get(),
                || {
                    if !live() {
                        return None;
                    }
                    let observed = u32::from_le(status.read_volatile());
                    rust_helper_dma_rmb();
                    live().then_some(observed)
                },
                || usleep_range_state(1000, 2000, 2),
            );
            if board && result == super::TIMEOUT {
                // Only the exceptional PM path emits a diagnostic. The format
                // string is static and the one argument is a signed C int.
                _printk(
                    c"\x016btcentauri: J813 late wake result=%d\n".as_ptr(),
                    outcome,
                );
            }
            outcome
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;

    #[test]
    fn untouched_paths_never_touch_hardware() {
        for (board, result) in [(false, TIMEOUT), (true, 0), (true, -5), (true, -16)] {
            assert_eq!(
                finish(board, result, || panic!(), || panic!(), || panic!()),
                result
            );
        }
    }

    #[test]
    fn late_wake_can_only_complete_on_live_controller() {
        for (last, expected) in [
            (Some(0), 0),
            (Some(1), 0),
            (Some(2), TIMEOUT),
            (None, TIMEOUT),
            (Some(!0), TIMEOUT),
        ] {
            let mut states = [Some(3), Some(3), last].into_iter();
            let mut waits = 0;
            assert_eq!(
                finish(
                    true,
                    TIMEOUT,
                    || 100,
                    || states.next().unwrap(),
                    || waits += 1
                ),
                expected
            );
            assert_eq!(waits, 2);
        }
    }

    #[test]
    fn deadline_includes_scheduling_and_last_sample() {
        for (advance, expected) in [
            (GRACE_NS - 1, 0),
            (GRACE_NS, TIMEOUT),
            (GRACE_NS + 1, TIMEOUT),
        ] {
            let time = Cell::new(0);
            let mut states = [Some(3), Some(0)].into_iter();
            assert_eq!(
                finish(
                    true,
                    TIMEOUT,
                    || time.get(),
                    || states.next().unwrap(),
                    || time.set(time.get() + advance)
                ),
                expected
            );
        }
        let time = Cell::new(0);
        assert_eq!(
            finish(
                true,
                TIMEOUT,
                || time.get(),
                || Some(3),
                || time.set(time.get() + 1_000_000)
            ),
            TIMEOUT
        );
        assert_eq!(time.get(), GRACE_NS);
    }
}
