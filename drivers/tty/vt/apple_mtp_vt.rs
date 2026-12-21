// SPDX-License-Identifier: GPL-2.0-only
//! Keep a waking MTP keyboard from unblanking fbcon during device resume.
//! Coalesce just the VT poke. DockChannel still acknowledges the FIFO,
//! signals wake and delivers all HID reports while userspace is frozen.

fn defer_keyboard(state: u32, bus: u16, vendor: u16, name: &[u8]) -> bool {
    // PM_SUSPEND_TO_IDLE, BUS_HOST, HOST_VENDOR_ID_APPLE.
    state == 1 && bus == 0x19 && vendor == 0x05ac && name == b"Apple MTP keyboard"
}

#[cfg(not(test))]
mod linux {
    use core::ffi::{c_char, CStr};
    use kernel::bindings as b;

    unsafe extern "C" {
        fn console_lock();
        fn poke_blanked_console();
        fn console_unlock();
    }

    /// # Safety
    /// The VT driver passes its static, initialized work item and a name
    /// borrowed from the input device for the duration of the event callback.
    #[no_mangle]
    pub unsafe extern "C" fn apple_mtp_vt_defer(
        work: *mut b::work_struct,
        state: u32,
        bus: u16,
        vendor: u16,
        name: *const c_char,
    ) -> bool {
        if state != 1 || name.is_null() {
            return false;
        }
        // SAFETY: the input core holds the device and its NUL-terminated name.
        let name = unsafe { CStr::from_ptr(name) };
        if !super::defer(state, bus, vendor, name.to_bytes()) {
            return false;
        }
        // SAFETY: the static item runs only on this queue and cannot be
        // removed while pending. A false return means the poke is already
        // pending. Both outcomes defer the wake, including repeated keys.
        unsafe {
            b::queue_work_on(
                b::wq_misc_consts_WORK_CPU_UNBOUND as i32,
                b::system_freezable_wq,
                work,
            );
        }
        true
    }

    /// Run the same request as kbd_event once freezable work is allowed.
    #[no_mangle]
    pub extern "C" fn apple_mtp_vt_poke(_work: *mut b::work_struct) {
        // SAFETY: normal workqueue context may sleep. Take the same console
        // lock as the VT callback, without sharing its pending-event flag.
        unsafe {
            console_lock();
            poke_blanked_console();
            console_unlock();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::defer;
    #[test]
    fn only_mtp_keyboard_in_s2idle() {
        for state in 0..=4 {
            for bus in [3, 5, 0x19] {
                for vendor in [0, 0x05ac] {
                    for name in [
                        &b"Apple MTP keyboard"[..],
                        b"Apple MTP multi-touch",
                        b"",
                        b"Apple MTP keyboard 2",
                    ] {
                        assert_eq!(
                            defer(state, bus, vendor, name),
                            state == 1
                                && bus == 0x19
                                && vendor == 0x05ac
                                && name == b"Apple MTP keyboard"
                        );
                    }
                }
            }
        }
    }
}

// The staged macsmc-input driver registers KEY_POWER on the same input
// device as SW_LID. The VT handler therefore also sees EV_SW and SYN_REPORT
// from its PM complete callback. Keep both on the existing freezable work
// item so the console cannot restart DCP while workqueues are frozen.
fn defer(state: u32, bus: u16, vendor: u16, name: &[u8]) -> bool {
    defer_keyboard(state, bus, vendor, name)
        || (state == 1 && bus == 0 && vendor == 0 && name == b"Apple SMC power/lid events")
}

#[cfg(test)]
mod switch_tests {
    use super::defer;
    #[test]
    fn limit_to_the_known_switch_during_s2idle() {
        for state in 0..=4 {
            for bus in [0, 3, 0x19] {
                for vendor in [0, 0x05ac] {
                    for name in [
                        &b"Apple SMC power/lid events"[..],
                        b"Apple SMC power/lid events 2",
                        b"Power Button",
                        b"",
                    ] {
                        assert_eq!(
                            defer(state, bus, vendor, name),
                            state == 1
                                && bus == 0
                                && vendor == 0
                                && name == b"Apple SMC power/lid events"
                        );
                    }
                }
            }
        }
    }
}
