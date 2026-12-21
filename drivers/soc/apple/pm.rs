// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! System sleep. A Touch ID capture runs on a non-freezable workqueue and keeps
//! talking to the sensor over SPI, so one left running into a suspend is still
//! active while devices go down. A J313 that suspended with the lock screen's
//! capture in flight did not wake. Before the system suspends, end any capture
//! in progress and hold new ones until it has resumed. The hwrng fill thread
//! is not frozen either, so entropy requests are held over the same window.
//! The notifier itself is in `pm_shim.c`; the capture and entropy handling is
//! on [`SepData`].
//!
//! On a firmware-driven suspend the enclave also saves its state and gates its
//! own power domain when asked, as the sleep powers it down, and has to be
//! started again after a wake. See [`SleepGate`] and `SepData::sleep_enter`.

use core::sync::atomic::{AtomicPtr, Ordering};

use kernel::error::to_result;
use kernel::prelude::*;
use kernel::sync::atomic::{Acquire, Atomic, Release};
use kernel::sync::Arc;
use kernel::types::ForeignOwnable;

use crate::{proto, SepData};

/// The notifier has no context pointer, so `SepData` is reached through this
/// global, as in `trusted.rs`. Holds the [`ForeignOwnable::into_foreign`]
/// pointer while registered; `null` otherwise.
static SEP: AtomicPtr<c_void> = AtomicPtr::new(core::ptr::null_mut());

// The restored device tree still describes the enclave from the saved
// image. Invalidate it before rebind, including for deferred probe retries.
// An aborted hibernation or an in-place test_resume keeps the same enclave.
static HANDOFF_INVALIDATED_BY_HIBERNATION: Atomic<bool> = Atomic::new(false);

fn note_hibernation_phase(invalidated: &Atomic<bool>, phase: c_int) {
    if phase == 2 {
        invalidated.store(true, Release);
    }
}

pub(crate) fn handoff_invalidated() -> bool {
    HANDOFF_INVALIDATED_BY_HIBERNATION.load(Acquire)
}

extern "C" {
    fn sep_pm_register(
        dev: *mut c_void,
        event: unsafe extern "C" fn(bool),
        hib: unsafe extern "C" fn(c_int),
        sleep: unsafe extern "C" fn() -> c_int,
        wake: unsafe extern "C" fn(),
        told: unsafe extern "C" fn() -> bool,
        shutdown: unsafe extern "C" fn(),
    ) -> c_int;
    fn sep_pm_unregister();
    fn sep_pm_veto_register(dev: *mut c_void, silent: unsafe extern "C" fn() -> bool) -> c_int;
    fn sep_pm_veto_unregister();
    fn sep_pm_keep_domains(dev: *mut c_void) -> c_int;
    fn sep_pm_clear_dev_disable(dev: *mut c_void) -> c_int;
    fn sep_pm_dart_restore(dev: *mut c_void);
    fn sep_pm_dart_prepare(dev: *mut c_void) -> c_int;
    fn sep_pm_wait_gated(dev: *mut c_void, timeout_ms: c_uint) -> c_int;
    fn sep_pm_platform_commit() -> bool;
    fn sep_pm_commit_prepare(
        dev: *mut c_void,
        mbox: *mut c_void,
        msg0: u64,
        msg1: u32,
        reply: u64,
        mask: u64,
        ap_sleep_ready: bool,
    ) -> c_int;
    fn sep_pm_commit_finish(dev: *mut c_void) -> c_int;
    fn sep_pm_rebind(dev: *mut c_void) -> c_int;
    pub(crate) static sep_pm_ops: kernel::bindings::dev_pm_ops;
}

/// Who may use the mailbox around a firmware-driven suspend.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SleepGate {
    /// Anyone.
    Open = 0,
    /// Replies to what the enclave asked, and the sleep request itself.
    Draining = 1,
    /// Nobody until the wake: the enclave is gated or about to be.
    Told = 2,
    /// Nobody: a previous wake failed. New firmware sleeps refuse until reboot.
    Lost = 3,
}

impl SleepGate {
    pub(crate) fn from_u32(v: u32) -> SleepGate {
        match v {
            0 => SleepGate::Open,
            1 => SleepGate::Draining,
            2 => SleepGate::Told,
            _ => SleepGate::Lost,
        }
    }

    pub(crate) fn may_request(self) -> bool {
        self == SleepGate::Open
    }

    pub(crate) fn may_reply(self) -> bool {
        matches!(self, SleepGate::Open | SleepGate::Draining)
    }

    /// The enclave may be gated, so a wake has to look.
    pub(crate) fn needs_wake(self) -> bool {
        matches!(self, SleepGate::Told | SleepGate::Lost)
    }
}

/// Stages `request` for the irreversible commit, with RX held until physical wake.
/// Unsupported providers/transports refuse here; device suspend never sends SLEEP.
pub(crate) fn leave_for_commit(
    dev: &kernel::device::Device,
    mbox: *mut kernel::bindings::apple_mbox,
    request: kernel::soc::apple::mailbox::Message,
    reply: u64,
    mask: u64,
    ap_sleep_ready: bool,
) -> Result<()> {
    // SAFETY: `dev` is the bound SEP device and `mbox` its mailbox, which outlives the sleep:
    // `commit_finish` takes the request back at the resume.
    let rc = unsafe {
        sep_pm_commit_prepare(
            dev.as_raw().cast(),
            mbox.cast(),
            request.msg0,
            request.msg1,
            reply,
            mask,
            ap_sleep_ready,
        )
    };
    if rc == 0 {
        Ok(())
    } else {
        Err(Error::from_errno(rc))
    }
}

/// Strictly tracks the 8 non-power-managed SEP endpoints (`cntl`, `log `,
/// `arts`, `artr`, `xarm`, `debu`, `pair`, `unit`) separately from
/// power-managed endpoints (`sks `, `scrd`, `sbio`, `stac`, `hibe`, `xars`, ...),
/// including per-endpoint active PM transaction counts and sleep hold gating.
#[derive(Clone, Copy)]
pub(crate) struct EndpointPmTracker {
    pm_managed: [u64; 4],
    non_pm: [u64; 4],
    held: [u64; 4],
    per_ep_active: [u8; 64],
    active_pm_count: u32,
}

impl EndpointPmTracker {
    pub(crate) const fn new() -> Self {
        let mut tracker = EndpointPmTracker {
            pm_managed: [0; 4],
            non_pm: [0; 4],
            held: [0; 4],
            per_ep_active: [0; 64],
            active_pm_count: 0,
        };
        // Pre-classify fixed non-PM endpoints (`cntl` 0x00, `xarm` 0x13, and
        // static 0xFD/0xFE/0xFF) before dynamic discovery arrives.
        tracker.set_bit_non_pm(proto::EP_CONTROL);
        tracker.set_bit_non_pm(proto::EP_XARM);
        tracker.set_bit_non_pm(proto::EP_DISCOVER);
        tracker.set_bit_non_pm(proto::EP_SHMEM);
        tracker.set_bit_non_pm(proto::EP_BOOT);
        tracker
    }

    const fn set_bit_non_pm(&mut self, id: u8) {
        let word = (id >> 6) as usize;
        let mask = 1u64 << (id & 0x3f);
        self.non_pm[word] |= mask;
        self.pm_managed[word] &= !mask;
    }

    fn set_bit(bits: &mut [u64; 4], id: u8) {
        bits[(id >> 6) as usize] |= 1u64 << (id & 0x3f);
    }

    fn clear_bit(bits: &mut [u64; 4], id: u8) {
        bits[(id >> 6) as usize] &= !(1u64 << (id & 0x3f));
    }

    fn test_bit(bits: &[u64; 4], id: u8) -> bool {
        (bits[(id >> 6) as usize] & (1u64 << (id & 0x3f))) != 0
    }

    /// Classifies a dynamically discovered endpoint by its 4CC name.
    /// Returns `true` if the endpoint is power-managed, `false` if it belongs
    /// to the 8 non-power-managed endpoints or static system endpoints.
    pub(crate) fn register_discovered(&mut self, id: u8, fourcc: u32) -> bool {
        if id >= proto::EP_DISCOVER || proto::is_non_pm_endpoint_name(fourcc) {
            Self::set_bit(&mut self.non_pm, id);
            Self::clear_bit(&mut self.pm_managed, id);
            Self::clear_bit(&mut self.held, id);
            false
        } else {
            Self::set_bit(&mut self.pm_managed, id);
            Self::clear_bit(&mut self.non_pm, id);
            true
        }
    }

    pub(crate) fn is_power_managed(&self, id: u8) -> bool {
        if Self::test_bit(&self.non_pm, id) {
            return false;
        }
        if Self::test_bit(&self.pm_managed, id) {
            return true;
        }
        // Fallback for known static PM endpoints prior to descriptor arrival.
        matches!(
            id,
            proto::EP_SBIO
                | proto::EP_SCRD
                | proto::EP_SKS
                | crate::xars::EP_XARS
                | crate::stac::EP_STAC
                | crate::hdcp::EP_HDCP
                | crate::pnon::EP_PNON
                | crate::sse::EP_SSE
                | crate::hibe::EP_HIBE
                | crate::skdl::EP_SKDL
                | crate::srep::EP_SREP
        )
    }

    /// Starts an active transaction on `ep`. Non-PM endpoints are ignored so
    /// they never block runtime idle Nap.
    pub(crate) fn begin_txn(&mut self, ep: u8) -> bool {
        if !self.is_power_managed(ep) {
            return false;
        }
        if (ep as usize) < self.per_ep_active.len() {
            self.per_ep_active[ep as usize] = self.per_ep_active[ep as usize].saturating_add(1);
        }
        self.active_pm_count = self.active_pm_count.saturating_add(1);
        true
    }

    /// Completes an active transaction on `ep`. Non-PM endpoints are no-ops.
    pub(crate) fn end_txn(&mut self, ep: u8) {
        if !self.is_power_managed(ep) {
            return;
        }
        if (ep as usize) < self.per_ep_active.len() {
            self.per_ep_active[ep as usize] = self.per_ep_active[ep as usize].saturating_sub(1);
        }
        self.active_pm_count = self.active_pm_count.saturating_sub(1);
    }

    #[allow(dead_code)]
    pub(crate) fn active_pm_txns(&self) -> u32 {
        self.active_pm_count
    }

    pub(crate) fn all_pm_idle(&self) -> bool {
        self.active_pm_count == 0
    }

    /// Places all discovered power-managed endpoints in sleep hold; the 8
    /// non-PM endpoints are never held.
    pub(crate) fn hold_for_sleep(&mut self) {
        self.held = self.pm_managed;
    }

    pub(crate) fn unhold_after_sleep(&mut self) {
        self.held = [0; 4];
    }

    pub(crate) fn is_held(&self, ep: u8) -> bool {
        if !self.is_power_managed(ep) {
            return false;
        }
        Self::test_bit(&self.held, ep)
    }
}

/// Runtime idle Nap power state of SEP (`EP_CONTROL` `0x12`/`0x13`/`0x0D`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum NapState {
    /// SEP power state 2: active.
    Awake = 0,
    /// AP sent `NAP` (`0x13`), awaiting `NAP_OK` (`0x12`) / reply.
    NapPending = 1,
    /// SEP power state 1: runtime idle Nap (power-gated).
    Napping = 2,
    /// AP is waking SEP with `WAKE` (`0x0D`, up to 5 x 1000 ms).
    Waking = 3,
    /// All wake retries timed out; runtime Nap disabled until recovery.
    WakeFailed = 4,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct NapPolicy {
    pub(crate) enabled: bool,
    pub(crate) ap_sleep_ready: bool,
    pub(crate) wake_timebase_sync: bool,
    pub(crate) idle_ms: u32,
    pub(crate) wake_timeout_ms: u32,
    pub(crate) wake_max_retries: u32,
}

impl NapPolicy {
    #[allow(dead_code)]
    pub(crate) const fn safe_default() -> Self {
        NapPolicy {
            enabled: false,
            ap_sleep_ready: false,
            wake_timebase_sync: true,
            idle_ms: 1000,
            wake_timeout_ms: proto::NAP_WAKE_TIMEOUT_MS,
            wake_max_retries: proto::NAP_WAKE_MAX_RETRIES,
        }
    }
}

#[allow(dead_code)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct NapStats {
    pub(crate) nap_entries: u32,
    pub(crate) nap_refusals: u32,
    pub(crate) wake_attempts: u32,
    pub(crate) wake_successes: u32,
    pub(crate) wake_timeouts: u32,
    pub(crate) ap_sleep_ready_sent: u32,
    pub(crate) timebase_syncs_sent: u32,
}

/// Ordered wire steps executed during SEP S2R quiesce.
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum S2rStep {
    HoldPmEndpoints,
    WakeFromNap(u32),
    SendSleep(u64),
    SendApSleepReady(u64),
}

pub(crate) struct NapMachine {
    endpoints: EndpointPmTracker,
    state: NapState,
    policy: NapPolicy,
    ap_nap_unsupported: bool,
    stats: NapStats,
}

impl NapMachine {
    pub(crate) const fn new(policy: NapPolicy) -> Self {
        NapMachine {
            endpoints: EndpointPmTracker::new(),
            state: NapState::Awake,
            policy,
            ap_nap_unsupported: false,
            stats: NapStats {
                nap_entries: 0,
                nap_refusals: 0,
                wake_attempts: 0,
                wake_successes: 0,
                wake_timeouts: 0,
                ap_sleep_ready_sent: 0,
                timebase_syncs_sent: 0,
            },
        }
    }

    #[inline(never)]
    pub(crate) fn new_boxed(policy: NapPolicy) -> Result<KBox<Self>> {
        Ok(KBox::new(Self::new(policy), GFP_KERNEL)?)
    }

    pub(crate) fn state(&self) -> NapState {
        self.state
    }

    pub(crate) fn policy(&self) -> NapPolicy {
        self.policy
    }

    pub(crate) fn ap_nap_unsupported(&self) -> bool {
        self.ap_nap_unsupported
    }

    #[allow(dead_code)]
    pub(crate) fn stats(&self) -> NapStats {
        self.stats
    }

    pub(crate) fn endpoints(&self) -> &EndpointPmTracker {
        &self.endpoints
    }

    pub(crate) fn endpoints_mut(&mut self) -> &mut EndpointPmTracker {
        &mut self.endpoints
    }

    pub(crate) fn register_discovered(&mut self, id: u8, fourcc: u32) -> bool {
        self.endpoints.register_discovered(id, fourcc)
    }

    pub(crate) fn can_enter_nap(&self, gate: SleepGate) -> bool {
        self.policy.enabled
            && self.state == NapState::Awake
            && gate == SleepGate::Open
            && self.endpoints.all_pm_idle()
    }

    /// Whether AP-initiated runtime Nap (`0x13`) may be attempted.
    pub(crate) fn can_enter_ap_nap(&self, gate: SleepGate) -> bool {
        !self.ap_nap_unsupported && self.can_enter_nap(gate)
    }

    /// Initiates AP-driven runtime Nap (`EP_CONTROL` `0x13`).
    pub(crate) fn begin_nap(
        &mut self,
        gate: SleepGate,
        tag: u8,
    ) -> Result<kernel::soc::apple::mailbox::Message> {
        if !self.policy.enabled
            || self.state == NapState::WakeFailed
            || self.ap_nap_unsupported
        {
            return Err(EOPNOTSUPP);
        }
        if !self.can_enter_nap(gate) {
            self.stats.nap_refusals = self.stats.nap_refusals.saturating_add(1);
            return Err(EBUSY);
        }
        self.state = NapState::NapPending;
        Ok(proto::encode_control(&proto::op_nap(), tag))
    }

    /// Completes AP-initiated Nap once SEP acknowledges (`0x12` `NAP_OK` or control reply).
    pub(crate) fn complete_nap(&mut self) {
        if self.state == NapState::NapPending {
            self.state = NapState::Napping;
            self.stats.nap_entries = self.stats.nap_entries.saturating_add(1);
        }
    }

    /// Cancels a pending Nap attempt that timed out or was refused.
    pub(crate) fn cancel_nap(&mut self) {
        if self.state == NapState::NapPending {
            self.state = NapState::Awake;
            self.stats.nap_refusals = self.stats.nap_refusals.saturating_add(1);
        }
    }

    /// Cancels a pending AP-initiated Nap attempt after firmware did not
    /// acknowledge `OP_NAP` (`0x13`) and latches `ap_nap_unsupported` so AP
    /// stops retrying `0x13` while passive SEP-initiated Nap stays enabled.
    /// Returns `true` on the first transition to unsupported.
    pub(crate) fn cancel_nap_unsupported(&mut self) -> bool {
        if self.state == NapState::NapPending {
            self.state = NapState::Awake;
            self.stats.nap_refusals = self.stats.nap_refusals.saturating_add(1);
        }
        let first = !self.ap_nap_unsupported;
        self.ap_nap_unsupported = true;
        first
    }

    /// Handles an unsolicited SEP `NAP` (`0x13`) request on `EP_CONTROL`.
    /// Returns `Some(NAP_OK 0x12)` when all PM endpoints are idle and Nap is
    /// enabled; otherwise refuses (`None`) and keeps SEP awake.
    pub(crate) fn on_sep_nap_request(
        &mut self,
        gate: SleepGate,
        tag: u8,
    ) -> Option<kernel::soc::apple::mailbox::Message> {
        if !self.can_enter_nap(gate) {
            self.stats.nap_refusals = self.stats.nap_refusals.saturating_add(1);
            return None;
        }
        self.state = NapState::Napping;
        self.stats.nap_entries = self.stats.nap_entries.saturating_add(1);
        Some(proto::encode_control(&proto::op_nap_ok(), tag))
    }

    /// Whether sending on `ep` requires waking SEP from Nap first.
    /// Non-PM endpoints do not require waking for PM transaction gating unless
    /// an explicit wake is requested.
    pub(crate) fn needs_wake_for(&self, ep: u8) -> bool {
        self.endpoints.is_power_managed(ep)
            && matches!(self.state, NapState::Napping | NapState::NapPending)
    }

    /// Runs the `1 s x 5` retry wake loop (`EP_CONTROL` `0x0D` `WAKE`) using
    /// `attempt_wake(attempt_1_based, wake_msg, timeout_ms) -> answered`.
    pub(crate) fn wake_with<F>(&mut self, tag: u8, mut attempt_wake: F) -> Result<u32>
    where
        F: FnMut(u32, kernel::soc::apple::mailbox::Message, u32) -> bool,
    {
        if self.state == NapState::Awake {
            return Ok(0);
        }
        if self.state == NapState::WakeFailed {
            return Err(EIO);
        }
        let max_retries = core::cmp::max(1, self.policy.wake_max_retries);
        let timeout_ms = self.policy.wake_timeout_ms;
        let wake_msg = proto::encode_control(&proto::op_wake(), tag);
        self.state = NapState::Waking;

        for attempt in 1..=max_retries {
            self.stats.wake_attempts = self.stats.wake_attempts.saturating_add(1);
            if attempt_wake(attempt, wake_msg, timeout_ms) {
                self.state = NapState::Awake;
                self.stats.wake_successes = self.stats.wake_successes.saturating_add(1);
                return Ok(attempt);
            }
        }

        self.state = NapState::WakeFailed;
        self.policy.enabled = false;
        self.stats.wake_timeouts = self.stats.wake_timeouts.saturating_add(1);
        Err(ETIMEDOUT)
    }

    /// Recovers from `WakeFailed` once liveness is re-established (e.g. via
    /// successful control ping or S2R resume).
    #[allow(dead_code)]
    pub(crate) fn recover_after_timeout(&mut self, reenable_nap: bool) {
        if self.state == NapState::WakeFailed {
            self.state = NapState::Awake;
            self.policy.enabled = reenable_nap;
        }
    }

    /// Drives the S2R quiesce wire ordering:
    /// 1. Hold power-managed endpoints (excluding the 8 non-PM endpoints)
    /// 2. Wake from Nap if currently napping (`0x0D`, up to 5 x 1000 ms)
    /// 3. Send `SLEEP` (`0x0C`) and require ACK
    /// 4. If `policy.ap_sleep_ready`, emit fire-and-forget `AP_SLEEP_READY` (`0x2A`)
    #[allow(dead_code)]
    pub(crate) fn run_s2r_sequence<FWake, FSend>(
        &mut self,
        wake_tag: u8,
        sleep_msg: kernel::soc::apple::mailbox::Message,
        mut attempt_wake: FWake,
        mut on_step: FSend,
    ) -> Result<()>
    where
        FWake: FnMut(u32, kernel::soc::apple::mailbox::Message, u32) -> bool,
        FSend: FnMut(S2rStep) -> Result<()>,
    {
        self.endpoints.hold_for_sleep();
        on_step(S2rStep::HoldPmEndpoints)?;

        if matches!(self.state, NapState::Napping | NapState::NapPending) {
            let attempts = self.wake_with(wake_tag, &mut attempt_wake)?;
            on_step(S2rStep::WakeFromNap(attempts))?;
        }

        on_step(S2rStep::SendSleep(sleep_msg.msg0))?;

        if self.policy.ap_sleep_ready {
            let ready = proto::encode_ap_sleep_ready();
            self.stats.ap_sleep_ready_sent = self.stats.ap_sleep_ready_sent.saturating_add(1);
            on_step(S2rStep::SendApSleepReady(ready.msg0))?;
        }
        Ok(())
    }

    pub(crate) fn on_s2r_resume(&mut self) {
        self.endpoints.unhold_after_sleep();
        if self.state != NapState::WakeFailed {
            self.state = NapState::Awake;
        }
    }

    /// Completes S2R resume: unholds power-managed endpoints, returns the
    /// post-wake `EP 0xFE` (`opcode = 0x01`) timebase sync message when
    /// `real_wake` is true and `policy.wake_timebase_sync` is enabled, and
    /// restores `NapState::Awake`.
    pub(crate) fn on_s2r_resume_message(
        &mut self,
        real_wake: bool,
    ) -> Option<kernel::soc::apple::mailbox::Message> {
        self.on_s2r_resume();
        if real_wake && self.policy.wake_timebase_sync {
            self.stats.timebase_syncs_sent = self.stats.timebase_syncs_sent.saturating_add(1);
            Some(proto::encode_timebase_sync(0))
        } else {
            None
        }
    }
}

/// Finishes a staged request. A sent request requires a real firmware return;
/// the C boundary terminates an impossible sent-without-sleep unwind. `None` if unstaged.
pub(crate) fn commit_finish(dev: &kernel::device::Device) -> Option<bool> {
    // SAFETY: `dev` is the bound SEP device.
    let rc = unsafe { sep_pm_commit_finish(dev.as_raw().cast()) };
    if rc < 0 {
        None
    } else {
        Some(rc > 0)
    }
}

/// Puts the enclave's DART back if it lost its state, before the doorbell.
/// How long the enclave gets to gate its domain once it has answered (told at suspend).
const GATE_TIMEOUT_MS: u32 = 5000;

/// Whether a sleep core commit sends the staged SLEEP; if not, it is sent at device suspend.
pub(crate) fn platform_commit() -> bool {
    // SAFETY: only reads the sleep core's state.
    unsafe { sep_pm_platform_commit() }
}

/// Whether the enclave gated itself within the bound.
pub(crate) fn wait_gated(dev: &kernel::device::Device) -> bool {
    // SAFETY: `dev` is the bound SEP device.
    unsafe { sep_pm_wait_gated(dev.as_raw().cast(), GATE_TIMEOUT_MS) == 0 }
}

/// Saves the enclave's DART while it can be read, before the enclave is told.
pub(crate) fn dart_prepare(dev: &kernel::device::Device) -> Result<()> {
    // SAFETY: `dev` is the bound SEP device.
    let rc = unsafe { sep_pm_dart_prepare(dev.as_raw().cast()) };
    if rc != 0 {
        return Err(Error::from_errno(rc));
    }
    Ok(())
}

pub(crate) fn dart_restore(dev: &kernel::device::Device) {
    // SAFETY: `dev` is the bound SEP device.
    unsafe { sep_pm_dart_restore(dev.as_raw().cast()) };
}

/// Lets a gated enclave start again. Writes only if the bit is set.
pub(crate) fn clear_dev_disable(dev: &kernel::device::Device) -> Result<()> {
    // SAFETY: `dev` is the bound SEP device.
    let rc = unsafe { sep_pm_clear_dev_disable(dev.as_raw().cast()) };
    if rc != 0 {
        return Err(Error::from_errno(rc));
    }
    Ok(())
}

/// Attaches every power domain of a multi-domain SEP node and keeps them on
/// across system sleep; see `pm_shim.c`. Must run before the enclave is first
/// spoken to.
pub(crate) fn keep_domains(dev: &kernel::device::Device) -> Result<()> {
    // SAFETY: `dev` is the bound SEP device; the shim ties what it attaches to
    // that device's lifetime through devres.
    let rc = unsafe { sep_pm_keep_domains(dev.as_raw().cast()) };
    if rc != 0 {
        return Err(Error::from_errno(rc));
    }
    Ok(())
}

/// Whether a request ended without the answer it waited for. One that was held back for a
/// sleep or ended by an unbind says nothing about the enclave.
pub(crate) fn unanswered<T>(result: &Result<Option<T>>) -> bool {
    match result {
        Ok(reply) => reply.is_none(),
        Err(e) => *e != EAGAIN && *e != ENODEV,
    }
}

/// Whether a deep sleep would wait in vain for the enclave's answer to the sleep request, which
/// is a panic once the request was sent.
///
/// Only an enclave that left a request unanswered in this boot (`suspect`) is asked, and only
/// with a request that it answered at bring-up (`answered_before`). Its answer now decides, so
/// one that was only late, or lost one service, still sleeps deeply.
pub(crate) fn silent(
    suspect: bool,
    answered_before: bool,
    gate: SleepGate,
    ask: impl FnOnce() -> bool,
) -> bool {
    suspect && answered_before && gate.may_request() && !ask()
}

/// The holds a sleep event takes and releases, on [`SepData`].
trait SleepHolds {
    /// Holds entropy requests, once any in flight is answered.
    fn hold_entropy(&self);
    /// Ends any Touch ID capture and holds new ones.
    fn hold_captures(&self);
    fn release_captures(&self);
    fn release_entropy(&self);
}

impl SleepHolds for SepData {
    fn hold_entropy(&self) {
        self.rng_sleep_prepare();
    }
    fn hold_captures(&self) {
        self.sleep_prepare()
    }
    fn release_captures(&self) {
        self.sleep_finished();
    }
    fn release_entropy(&self) {
        self.rng_sleep_finished();
    }
}

/// `entering`: the system is about to sleep; otherwise it has resumed, or
/// the suspend was aborted.
fn sleep_event(sep: &impl SleepHolds, entering: bool) {
    if entering {
        sep.hold_entropy();
        sep.hold_captures();
    } else {
        sep.release_captures();
        sep.release_entropy();
    }
}

/// # Safety
/// Called by `pm_shim.c` from the PM notifier chain, in process context.
unsafe extern "C" fn pm_event(entering: bool) {
    let ptr = SEP.load(Ordering::Acquire);
    if ptr.is_null() {
        return;
    }
    // SAFETY: produced by `into_foreign` in `register`, and reclaimed by
    // `unregister` only after `sep_pm_unregister` has waited out any running
    // notifier call, so it is live for this borrow.
    let sep = unsafe { <Arc<SepData> as ForeignOwnable>::borrow(ptr) };
    sleep_event(&*sep, entering);
}

/// Runs `f` on the registered instance. Only for callbacks that
/// `sep_pm_unregister` waits for or that the bound device excludes.
fn with_sep<R>(none: R, f: impl FnOnce(&SepData) -> R) -> R {
    let ptr = SEP.load(Ordering::Acquire);
    if ptr.is_null() {
        return none;
    }
    // SAFETY: as in `pm_event`.
    let sep = unsafe { <Arc<SepData> as ForeignOwnable>::borrow(ptr) };
    f(&*sep)
}

/// # Safety
/// Called by `pm_shim.c` from the device's suspend callback.
unsafe extern "C" fn pm_sleep() -> c_int {
    with_sep(0, |sep| match sep.sleep_enter() {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    })
}

/// # Safety
/// Called by `pm_shim.c` from the device's resume callback.
unsafe extern "C" fn pm_wake() {
    let ptr = SEP.load(Ordering::Acquire);
    if ptr.is_null() {
        return;
    }
    // SAFETY: as in `pm_event`.
    let sep = unsafe { <Arc<SepData> as ForeignOwnable>::borrow(ptr) };
    if sep.sleep_exit() {
        // The enclave slept and is back: report the accessory service online
        // again, as macOS does right after the wake.
        SepData::queue_stac_online(sep.into());
    }
}

/// # Safety
/// Called by `pm_shim.c` before a deep sleep starts, in process context, under the lock that
/// `sep_pm_veto_unregister` takes.
unsafe extern "C" fn pm_silent() -> bool {
    with_sep(false, SepData::silent_before_sleep)
}

/// # Safety
/// Called by `pm_shim.c`, whether or not the device suspended.
unsafe extern "C" fn pm_told() -> bool {
    with_sep(false, |sep| sep.sleep_gate() == SleepGate::Told)
}

/// # Safety
/// Called by `pm_shim.c` from the blocking reboot notifier chain, in process context.
unsafe extern "C" fn pm_shutdown() {
    with_sep((), |sep| sep.xars_shutdown_barrier());
}

/// # Safety
/// Called by `pm_shim.c` from the PM notifier chain, in process context.
/// `phase`: 0 entering hibernation, 1 leaving it, 2 leaving it on a resume
/// from a saved image (the enclave was re-booted by the boot loader).
unsafe extern "C" fn pm_hibernation(phase: c_int) {
    note_hibernation_phase(&HANDOFF_INVALIDATED_BY_HIBERNATION, phase);
    let ptr = SEP.load(Ordering::Acquire);
    if ptr.is_null() {
        return;
    }
    // SAFETY: as in `pm_event`.
    let sep = unsafe { <Arc<SepData> as ForeignOwnable>::borrow(ptr) };
    match phase {
        0 => sep.hibe_flow_enter(),
        2 => {
            sep.hibe_flow_leave();
            SepData::resume_after_hibernation(sep.into());
        }
        _ => sep.hibe_flow_leave(),
    }
}

/// Bind the driver to the enclave's device again, from a thread of its own:
/// the unbind waits for this driver's work, and the caller may be the PM
/// notifier.
pub(crate) fn rebind(dev: &kernel::device::Device) -> Result<()> {
    // SAFETY: `dev` is a live device; the shim takes its own reference.
    to_result(unsafe { sep_pm_rebind(dev.as_raw().cast()) })
}

pub(crate) fn register(sep: Arc<SepData>) -> Result<()> {
    let dev: *mut c_void = sep.dev.as_raw().cast();
    let ptr = sep.into_foreign();

    if SEP
        .compare_exchange(
            core::ptr::null_mut(),
            ptr,
            Ordering::AcqRel,
            Ordering::Acquire,
        )
        .is_err()
    {
        // SAFETY: `ptr` was just produced by `into_foreign` and never published.
        drop(unsafe { <Arc<SepData> as ForeignOwnable>::from_foreign(ptr) });
        return Err(EBUSY);
    }

    // SAFETY: `dev` is the device being bound; `unregister` takes the callback back.
    let mut rc = unsafe { sep_pm_veto_register(dev, pm_silent) };
    if rc == 0 {
        // SAFETY: the shim stores the callbacks and registers notifier blocks
        // that live for the module's lifetime.
        rc = unsafe {
            sep_pm_register(
                dev,
                pm_event,
                pm_hibernation,
                pm_sleep,
                pm_wake,
                pm_told,
                pm_shutdown,
            )
        };
    }
    if rc != 0 {
        // SAFETY: no preconditions; the callback must not outlive the pointer below.
        unsafe { sep_pm_veto_unregister() };
        let raw = SEP.swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !raw.is_null() {
            // SAFETY: `raw` is the pointer we published; no notifier is wired.
            drop(unsafe { <Arc<SepData> as ForeignOwnable>::from_foreign(raw) });
        }
        return Err(Error::from_errno(rc));
    }
    Ok(())
}

/// Safe to call even if [`register`] never ran. Unregisters the notifier,
/// which waits for a running call to finish, before reclaiming the `Arc`.
pub(crate) fn unregister() {
    if SEP.load(Ordering::Acquire).is_null() {
        return;
    }
    // SAFETY: no preconditions; matched with `sep_pm_register` above.
    unsafe { sep_pm_unregister() };
    // SAFETY: no preconditions; matched with `sep_pm_veto_register` above.
    unsafe { sep_pm_veto_unregister() };

    let ptr = SEP.swap(core::ptr::null_mut(), Ordering::AcqRel);
    if !ptr.is_null() {
        // SAFETY: `ptr` came from `into_foreign` in `register`, and the
        // notifier can no longer call `pm_event`.
        drop(unsafe { <Arc<SepData> as ForeignOwnable>::from_foreign(ptr) });
    }
}

#[kernel::macros::kunit_tests(apple_sep_pm)]
mod tests {
    use super::*;
    use core::cell::{Cell, RefCell};

    const HOLD_ENTROPY: u8 = 1;
    const HOLD_CAPTURES: u8 = 2;
    const RELEASE_CAPTURES: u8 = 3;
    const RELEASE_ENTROPY: u8 = 4;

    struct Calls {
        made: RefCell<[u8; 8]>,
        count: Cell<usize>,
    }

    impl Calls {
        fn new() -> Self {
            Calls {
                made: RefCell::new([0; 8]),
                count: Cell::new(0),
            }
        }
        fn call(&self, which: u8) {
            let n = self.count.get();
            self.made.borrow_mut()[n] = which;
            self.count.set(n + 1);
        }
        fn made(&self) -> [u8; 8] {
            *self.made.borrow()
        }
    }

    impl SleepHolds for Calls {
        fn hold_entropy(&self) {
            self.call(HOLD_ENTROPY);
        }
        fn hold_captures(&self) {
            self.call(HOLD_CAPTURES);
        }
        fn release_captures(&self) {
            self.call(RELEASE_CAPTURES);
        }
        fn release_entropy(&self) {
            self.call(RELEASE_ENTROPY);
        }
    }

    #[test]
    fn only_cold_restore_invalidates_handoff_and_it_stays_invalid() {
        let invalidated = Atomic::new(false);
        for phase in [0, 1, 0] {
            note_hibernation_phase(&invalidated, phase);
            assert!(!invalidated.load(Acquire));
        }
        for phase in [2, 0, 1, 2] {
            note_hibernation_phase(&invalidated, phase);
            assert!(invalidated.load(Acquire));
        }
    }

    #[test]
    fn the_gate_lets_replies_out_until_the_enclave_is_told() {
        assert!(SleepGate::Open.may_request());
        assert!(SleepGate::Open.may_reply());
        assert!(!SleepGate::Draining.may_request());
        assert!(SleepGate::Draining.may_reply());
        assert!(!SleepGate::Told.may_request());
        assert!(!SleepGate::Told.may_reply());
        assert!(!SleepGate::Lost.may_request());
        assert!(!SleepGate::Lost.may_reply());
    }

    #[test]
    fn only_a_told_or_lost_enclave_needs_waking() {
        assert!(!SleepGate::Open.needs_wake());
        assert!(!SleepGate::Draining.needs_wake());
        assert!(SleepGate::Told.needs_wake());
        assert!(SleepGate::Lost.needs_wake());
    }

    #[test]
    fn only_a_silent_enclave_vetoes_a_deep_sleep() {
        assert!(silent(true, true, SleepGate::Open, || false));
        // A late answer, or one service that is gone: the enclave itself answers.
        assert!(!silent(true, true, SleepGate::Open, || true));
    }

    #[test]
    fn a_healthy_enclave_is_not_even_asked() {
        let asked = Cell::new(0);
        let ask = || {
            asked.set(asked.get() + 1);
            false
        };
        assert!(!silent(false, true, SleepGate::Open, ask));
        // This firmware never answered the question, so no answer now means nothing.
        assert!(!silent(true, false, SleepGate::Open, ask));
        // Asleep or lost already: the suspend callback decides, as before.
        for gate in [SleepGate::Draining, SleepGate::Told, SleepGate::Lost] {
            assert!(!silent(true, true, gate, ask));
        }
        assert_eq!(asked.get(), 0);
    }

    #[test]
    fn a_held_or_ended_request_is_not_unanswered() {
        assert!(!unanswered(&Ok(Some(()))));
        assert!(!unanswered::<()>(&Err(EAGAIN)));
        assert!(!unanswered::<()>(&Err(ENODEV)));
        assert!(unanswered::<()>(&Ok(None)));
        // No room in its mailbox, or every tag lost to requests it never answered.
        assert!(unanswered::<()>(&Err(ETIMEDOUT)));
        assert!(unanswered::<()>(&Err(EBUSY)));
    }

    #[test]
    fn the_gate_round_trips() {
        for gate in [SleepGate::Open, SleepGate::Draining, SleepGate::Told, SleepGate::Lost] {
            assert_eq!(SleepGate::from_u32(gate as u32), gate);
        }
    }

    #[test]
    fn going_to_sleep_holds_entropy_then_captures() {
        let calls = Calls::new();
        sleep_event(&calls, true);
        assert_eq!(
            calls.made(),
            [HOLD_ENTROPY, HOLD_CAPTURES, 0, 0, 0, 0, 0, 0]
        );
    }

    #[test]
    fn sleep_holds_stay_until_the_post_event() {
        let calls = Calls::new();
        sleep_event(&calls, true);
        assert_eq!(calls.count.get(), 2);
        sleep_event(&calls, false);
        assert_eq!(
            calls.made(),
            [HOLD_ENTROPY, HOLD_CAPTURES, RELEASE_CAPTURES, RELEASE_ENTROPY, 0, 0, 0, 0]
        );
    }

    #[test]
    fn waking_releases_captures_then_entropy() {
        let calls = Calls::new();
        sleep_event(&calls, false);
        assert_eq!(
            calls.made(),
            [RELEASE_CAPTURES, RELEASE_ENTROPY, 0, 0, 0, 0, 0, 0]
        );
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_idle_nap)]
mod nap_tests {
    use super::*;

    fn enabled_policy(ap_sleep_ready: bool) -> NapPolicy {
        NapPolicy {
            enabled: true,
            ap_sleep_ready,
            wake_timebase_sync: true,
            idle_ms: 1000,
            wake_timeout_ms: proto::NAP_WAKE_TIMEOUT_MS,
            wake_max_retries: proto::NAP_WAKE_MAX_RETRIES,
        }
    }

    #[test]
    fn eight_non_pm_endpoints_are_tracked_separately_and_never_held() {
        let mut tracker = EndpointPmTracker::new();

        let non_pm = [
            (0x00u8, *b"cntl"),
            (0x01u8, *b"log "),
            (0x02u8, *b"arts"),
            (0x03u8, *b"artr"),
            (0x13u8, *b"xarm"),
            (0x04u8, *b"debu"),
            (0x05u8, *b"pair"),
            (0x06u8, *b"unit"),
        ];
        for (id, name) in non_pm {
            assert!(!tracker.register_discovered(id, u32::from_be_bytes(name)));
            assert!(!tracker.is_power_managed(id));
        }

        let pm = [
            (0x08u8, *b"sbio"),
            (0x0au8, *b"scrd"),
            (0x10u8, *b"xars"),
            (0x12u8, *b"sks "),
            (0x14u8, *b"hibe"),
            (0x18u8, *b"stac"),
        ];
        for (id, name) in pm {
            assert!(tracker.register_discovered(id, u32::from_be_bytes(name)));
            assert!(tracker.is_power_managed(id));
        }

        tracker.hold_for_sleep();
        for (id, _) in non_pm {
            assert!(!tracker.is_held(id));
        }
        for (id, _) in pm {
            assert!(tracker.is_held(id));
        }

        tracker.unhold_after_sleep();
        for (id, _) in pm {
            assert!(!tracker.is_held(id));
        }
    }

    #[test]
    fn nap_enters_when_all_pm_endpoints_are_idle() {
        let mut nap = NapMachine::new(enabled_policy(false));
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));
        nap.register_discovered(0x08, u32::from_be_bytes(*b"sbio"));
        nap.register_discovered(0x01, u32::from_be_bytes(*b"log "));

        assert!(nap.can_enter_nap(SleepGate::Open));
        let msg = nap.begin_nap(SleepGate::Open, 0x22).unwrap();
        let f = proto::decode(&msg);
        assert_eq!(f.ep, proto::EP_CONTROL);
        assert_eq!(f.tag, 0x22);
        assert_eq!(f.ty, proto::OP_NAP);
        assert_eq!(nap.state(), NapState::NapPending);

        nap.complete_nap();
        assert_eq!(nap.state(), NapState::Napping);
        assert_eq!(nap.stats().nap_entries, 1);

        // SEP-initiated Nap request returns NAP_OK (0x12) when idle.
        let mut sep_nap = NapMachine::new(enabled_policy(false));
        let reply = sep_nap.on_sep_nap_request(SleepGate::Open, 0x33).unwrap();
        let rf = proto::decode(&reply);
        assert_eq!(rf.ep, proto::EP_CONTROL);
        assert_eq!(rf.tag, 0x33);
        assert_eq!(rf.ty, proto::OP_NAP_OK);
        assert_eq!(sep_nap.state(), NapState::Napping);
    }

    #[test]
    fn active_pm_endpoint_blocks_nap_while_non_pm_endpoints_do_not() {
        let mut nap = NapMachine::new(enabled_policy(false));
        nap.register_discovered(0x01, u32::from_be_bytes(*b"log "));
        nap.register_discovered(0x13, u32::from_be_bytes(*b"xarm"));
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));
        nap.register_discovered(0x08, u32::from_be_bytes(*b"sbio"));

        // Non-PM endpoint activity must NOT block Nap entry.
        assert!(!nap.endpoints_mut().begin_txn(0x01));
        assert!(!nap.endpoints_mut().begin_txn(0x13));
        assert!(nap.endpoints().all_pm_idle());
        assert!(nap.can_enter_nap(SleepGate::Open));

        // Active PM endpoint transaction MUST block both AP- and SEP-initiated Nap.
        assert!(nap.endpoints_mut().begin_txn(0x12));
        assert_eq!(nap.endpoints().active_pm_txns(), 1);
        assert!(!nap.can_enter_nap(SleepGate::Open));
        assert_eq!(nap.begin_nap(SleepGate::Open, 0x10).err(), Some(EBUSY));
        assert!(nap.on_sep_nap_request(SleepGate::Open, 0x11).is_none());
        assert_eq!(nap.state(), NapState::Awake);

        // Second PM endpoint keeps Nap blocked until BOTH finish.
        assert!(nap.endpoints_mut().begin_txn(0x08));
        nap.endpoints_mut().end_txn(0x12);
        assert!(!nap.can_enter_nap(SleepGate::Open));
        nap.endpoints_mut().end_txn(0x08);
        assert!(nap.can_enter_nap(SleepGate::Open));
        assert!(nap.begin_nap(SleepGate::Open, 0x12).is_ok());
    }

    #[test]
    fn wake_retries_five_times_at_one_second_and_recovers_on_success() {
        let mut nap = NapMachine::new(enabled_policy(false));
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));
        nap.register_discovered(0x13, u32::from_be_bytes(*b"xarm"));

        assert!(nap.begin_nap(SleepGate::Open, 0x20).is_ok());
        nap.complete_nap();
        assert_eq!(nap.state(), NapState::Napping);

        // Incoming PM transaction requires wake; non-PM does not.
        assert!(nap.needs_wake_for(0x12));
        assert!(!nap.needs_wake_for(0x13));

        // Fail attempts 1..3, succeed on attempt 4; verify 0x0D opcode & 1000 ms timeout.
        let mut seen_attempts = 0u32;
        let attempts = nap
            .wake_with(0x21, |attempt, msg, timeout_ms| {
                seen_attempts = attempt;
                let f = proto::decode(&msg);
                assert_eq!(f.ep, proto::EP_CONTROL);
                assert_eq!(f.ty, proto::OP_WAKE);
                assert_eq!(timeout_ms, 1000);
                attempt == 4
            })
            .unwrap();
        assert_eq!(attempts, 4);
        assert_eq!(seen_attempts, 4);
        assert_eq!(nap.state(), NapState::Awake);
        assert_eq!(nap.stats().wake_attempts, 4);
        assert_eq!(nap.stats().wake_successes, 1);
        assert_eq!(nap.stats().wake_timeouts, 0);
    }

    #[test]
    fn wake_timeout_after_five_retries_disables_nap_and_recovers_cleanly() {
        let mut nap = NapMachine::new(enabled_policy(false));
        assert!(nap.begin_nap(SleepGate::Open, 0x30).is_ok());
        nap.complete_nap();

        let mut tries = 0u32;
        let res = nap.wake_with(0x31, |_attempt, _msg, timeout_ms| {
            tries += 1;
            assert_eq!(timeout_ms, proto::NAP_WAKE_TIMEOUT_MS);
            false
        });
        assert_eq!(res, Err(ETIMEDOUT));
        assert_eq!(tries, proto::NAP_WAKE_MAX_RETRIES);
        assert_eq!(nap.state(), NapState::WakeFailed);
        assert!(!nap.policy().enabled);
        assert_eq!(nap.stats().wake_timeouts, 1);

        // Further Nap attempts are refused while WakeFailed.
        assert_eq!(nap.begin_nap(SleepGate::Open, 0x32).err(), Some(EOPNOTSUPP));

        // Explicit recovery returns to Awake without re-enabling Nap unless requested.
        nap.recover_after_timeout(false);
        assert_eq!(nap.state(), NapState::Awake);
        assert!(!nap.policy().enabled);
    }

    #[test]
    fn ap_nap_timeout_latches_unsupported_but_keeps_sep_initiated_nap() {
        let mut nap = NapMachine::new(enabled_policy(false));
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));

        assert!(!nap.ap_nap_unsupported());
        assert!(nap.can_enter_ap_nap(SleepGate::Open));
        assert!(nap.begin_nap(SleepGate::Open, 0x35).is_ok());
        assert_eq!(nap.state(), NapState::NapPending);

        // Firmware did not acknowledge AP-initiated OP_NAP (0x13).
        assert!(nap.cancel_nap_unsupported());
        assert!(!nap.cancel_nap_unsupported());
        assert!(nap.ap_nap_unsupported());
        assert_eq!(nap.state(), NapState::Awake);
        assert_eq!(nap.stats().nap_refusals, 1);

        // Subsequent AP-initiated Nap attempts are blocked with EOPNOTSUPP.
        assert!(!nap.can_enter_ap_nap(SleepGate::Open));
        assert_eq!(nap.begin_nap(SleepGate::Open, 0x36).err(), Some(EOPNOTSUPP));
        assert_eq!(nap.state(), NapState::Awake);

        // Passive SEP-initiated OP_NAP (0x13) still succeeds and replies NAP_OK (0x12).
        assert!(nap.can_enter_nap(SleepGate::Open));
        let reply = nap.on_sep_nap_request(SleepGate::Open, 0x37).unwrap();
        let rf = proto::decode(&reply);
        assert_eq!(rf.ep, proto::EP_CONTROL);
        assert_eq!(rf.tag, 0x37);
        assert_eq!(rf.ty, proto::OP_NAP_OK);
        assert_eq!(nap.state(), NapState::Napping);
        assert_eq!(nap.stats().nap_entries, 1);
    }

    #[test]
    fn ap_sleep_ready_ordering_during_s2r_follows_sleep_ack() {
        let mut nap = NapMachine::new(enabled_policy(true));
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));
        nap.register_discovered(0x13, u32::from_be_bytes(*b"xarm"));
        assert!(nap.begin_nap(SleepGate::Open, 0x40).is_ok());
        nap.complete_nap();

        let sleep_msg = proto::encode_control(&proto::op_sleep(), proto::TAG_SLEEP);
        let mut steps = [None; 4];
        let mut count = 0usize;

        nap.run_s2r_sequence(
            0x41,
            sleep_msg,
            |_attempt, msg, _ms| proto::decode(&msg).ty == proto::OP_WAKE,
            |step| {
                steps[count] = Some(step);
                count += 1;
                Ok(())
            },
        )
        .unwrap();

        assert_eq!(count, 4);
        assert_eq!(steps[0], Some(S2rStep::HoldPmEndpoints));
        assert_eq!(steps[1], Some(S2rStep::WakeFromNap(1)));
        assert_eq!(steps[2], Some(S2rStep::SendSleep(sleep_msg.msg0)));
        assert_eq!(
            steps[3],
            Some(S2rStep::SendApSleepReady(0x0000_0000_002a_0000))
        );
        assert!(nap.endpoints().is_held(0x12));
        assert!(!nap.endpoints().is_held(0x13));
        assert_eq!(nap.stats().ap_sleep_ready_sent, 1);

        // Resume releases PM holds cleanly.
        nap.on_s2r_resume();
        assert!(!nap.endpoints().is_held(0x12));
        assert_eq!(nap.state(), NapState::Awake);

        // If SLEEP fails, AP_SLEEP_READY (0x2A) must NOT be sent.
        let mut fail_nap = NapMachine::new(enabled_policy(true));
        let mut sent_ready = false;
        let err = fail_nap.run_s2r_sequence(
            0x42,
            sleep_msg,
            |_, _, _| true,
            |step| match step {
                S2rStep::SendSleep(_) => Err(ETIMEDOUT),
                S2rStep::SendApSleepReady(_) => {
                    sent_ready = true;
                    Ok(())
                }
                _ => Ok(()),
            },
        );
        assert_eq!(err, Err(ETIMEDOUT));
        assert!(!sent_ready);
        assert_eq!(fail_nap.stats().ap_sleep_ready_sent, 0);

        // Safe default policy keeps runtime Nap and AP_SLEEP_READY opt-in (off).
        let default_nap = NapMachine::new(NapPolicy::safe_default());
        assert!(!default_nap.policy().enabled);
        assert!(!default_nap.policy().ap_sleep_ready);
        assert!(default_nap.policy().wake_timebase_sync);
        assert!(!default_nap.can_enter_nap(SleepGate::Open));
    }

    #[test]
    fn post_wake_timebase_sync_emits_ep_fe_opcode_01_only_on_real_resume() {
        let mut nap = NapMachine::new(NapPolicy::safe_default());
        nap.register_discovered(0x12, u32::from_be_bytes(*b"sks "));
        nap.endpoints_mut().hold_for_sleep();

        // Aborted sleep (not a real firmware wake) unholds PM endpoints without emitting EP 0xFE.
        assert!(nap.on_s2r_resume_message(false).is_none());
        assert!(!nap.endpoints().is_held(0x12));
        assert_eq!(nap.stats().timebase_syncs_sent, 0);

        // Real firmware wake emits EP 0xFE opcode 0x01 timebase sync message.
        nap.endpoints_mut().hold_for_sleep();
        let msg = nap.on_s2r_resume_message(true).unwrap();
        assert_eq!(msg.msg0, 0x0000_0000_0001_00fe);
        assert_eq!(msg.msg1, 0);
        let f = proto::decode(&msg);
        assert_eq!(f.ep, proto::EP_TIMEBASE);
        assert_eq!(f.ty, proto::OP_TIMEBASE_SYNC);
        assert_eq!(nap.stats().timebase_syncs_sent, 1);
        assert!(!nap.endpoints().is_held(0x12));

        // Explicit policy disable suppresses emission cleanly.
        let mut disabled_pol = NapPolicy::safe_default();
        disabled_pol.wake_timebase_sync = false;
        let mut nap_off = NapMachine::new(disabled_pol);
        assert!(nap_off.on_s2r_resume_message(true).is_none());
        assert_eq!(nap_off.stats().timebase_syncs_sent, 0);
    }
}
