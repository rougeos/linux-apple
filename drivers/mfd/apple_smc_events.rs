// SPDX-License-Identifier: GPL-2.0-only
//! On T8142 a switch device needs the SMC notification channel.
//! Retry one explicitly refused enable at probe, before publishing MFD cells.
//! A timeout or a stale reply gives no permission to reuse the command slot.

const EIO: i32 = -5;

fn unavailable(t8142: bool, status: i32, id: u32, reply: u64, retry: impl FnOnce() -> i32) -> bool {
    if !t8142 || status >= 0 {
        return false;
    }
    let matched = u64::from(id) == (reply >> 12) & 15;
    let result = reply as u8;
    if status == EIO && matched && result != 0 && result != 0x18 {
        return retry() < 0;
    }
    true
}

#[cfg(not(test))]
mod linux {
    use core::ffi::c_void;

    unsafe extern "C" {
        fn apple_smc_write(smc: *mut c_void, key: u32, buf: *const u8, size: usize) -> i32;
    }

    /// # Safety
    /// Called by the parent before registering children. The SMC and reply
    /// snapshot belong to the just-completed NTAP enable on this device.
    #[no_mangle]
    pub(crate) unsafe extern "C" fn apple_smc_skip_input(
        smc: *mut c_void,
        t8142: bool,
        status: i32,
        id: u32,
        reply: u64,
    ) -> bool {
        super::unavailable(t8142, status, id, reply, || {
            let enable = 1u8;
            // SAFETY: same device and single-byte value as apple_smc_write_flag.
            // The synchronous provider owns serialization and the next message ID.
            unsafe { apple_smc_write(smc, u32::from_be_bytes(*b"NTAP"), &enable, 1) }
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_confirmed_rejections_are_retried() {
        for id in 0..16 {
            for received in 0..16u64 {
                let reply = received << 12 | 0x84;
                assert_eq!(
                    unavailable(true, EIO, id, reply, || 0),
                    received != u64::from(id)
                );
            }
        }
        assert!(!unavailable(true, EIO, 2, 0x2084, || 1));
        assert!(unavailable(true, EIO, 2, 0x2084, || EIO));
    }
    #[test]
    fn ambiguous_transport_does_not_retry() {
        for (status, id, reply) in [
            (-110, 2, 0x2084),
            (-16, 2, 0x2084),
            (EIO, 2, 0x1084),
            (EIO, 2, 0x2018),
            (EIO, 2, 0x2000),
        ] {
            assert!(unavailable(true, status, id, reply, || panic!(
                "unexpected retry"
            )));
        }
    }
    #[test]
    fn success_and_other_boards_unchanged() {
        for (board, result) in [(true, 0), (true, 1), (false, EIO), (false, -110)] {
            assert!(!unavailable(board, result, 2, 0x2084, || panic!(
                "unexpected retry"
            )));
        }
    }
}
