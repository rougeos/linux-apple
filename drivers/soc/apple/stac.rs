// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Ryan Murray

//! The enclave's trusted-accessory endpoint (`stac`).
//!
//! The service behind it pairs and authorises accessories with their own
//! biometric sensor, such as a keyboard with Touch ID. Linux has no such
//! accessory stack yet, so the driver does only what the host owes the
//! service to keep its state as macOS keeps it: it tells the service that
//! the system is online once the enclave has come up, and again each time the
//! enclave comes back from a sleep. Recorded on a J616s under macOS, that is
//! one exchange right after the enclave's wake messages:
//!
//! ```text
//! TX 0x0000_0000_000f_fc18   endpoint 0x18, first packet, opcode 0x0f, sequence 0
//! RX 0x0000_0000_000f_fc18   the same word back: the opcode echoed, success
//! ```
//!
//! The request travels in the endpoint's out-of-line buffer in the generic
//! transfer framing that `sbio` uses (see `transfer.rs`): one packet whose body
//! is a single little-endian word, 1 for online. The answer is a packet with no
//! body and a zero status.
//!
//! Nothing here is reachable from userspace. No other operation of the service
//! is sent, and a message the driver did not ask for is counted as unhandled.

use super::*;
use crate::proto::*;
use kernel::prelude::*;
use kernel::soc::apple::mailbox::Message;

pub(crate) const EP_STAC: u8 = 0x18;

/// The name in the endpoint's discovery descriptor (upper half of `msg0`).
pub(crate) const STAC_NAME: u32 = u32::from_be_bytes(*b"stac");

/// The buffer layout the endpoint advertises in its discovery configuration
/// word on every SEP we have booted (M1 Pro, M2, M4 Pro, A18 Pro): two pages
/// each way. The driver talks to the endpoint only when it advertises this.
pub(crate) const STAC_LAYOUT: u32 = 0x0202_0202;

/// Each out-of-line buffer: two 16 KiB enclave pages, as the layout says.
pub(crate) const OOL_SIZE_STAC: usize = 0x8000;

/// The power-state operation.
pub(crate) const OP_POWER_STATE: u16 = 0x0f;

/// Trusted-accessory `'TACP'` tunnel operation over `EP_STAC`.
pub(crate) const OP_TACP_FORWARD: u16 = 0x10;

/// `'TACP'` framing constants and strict bounds (see `include/linux/apple-sep-stac.h`).
pub(crate) const TACP_MAGIC: u32 = u32::from_le_bytes(*b"TACP");
pub(crate) const TACP_PROTOCOL_VERSION_MIN: u16 = 1;
pub(crate) const TACP_HDR_LEN: usize = 24;
pub(crate) const P256_PUBKEY_LEN: usize = 65;
pub(crate) const MAX_ATTESTATION_LEN: usize = 1536;
pub(crate) const MAX_CERT_LEN: usize = 2048;
pub(crate) const MAX_MANIFEST_LEN: usize = 2560;
pub(crate) const MAX_TACP_FRAME_LEN: usize = TACP_HDR_LEN + MAX_MANIFEST_LEN;

pub(crate) const TACP_MSG_ESTABLISH_PROTO: u16 = 0x0001;
pub(crate) const TACP_MSG_GET_PUBKEY: u16 = 0x0002;
pub(crate) const TACP_MSG_QUERY_PAIRING: u16 = 0x0003;
pub(crate) const TACP_MSG_QUERY_AUTH: u16 = 0x0004;
pub(crate) const TACP_MSG_GENERATE_KEYPAIR: u16 = 0x0005;
pub(crate) const TACP_MSG_PAIR: u16 = 0x0006;
pub(crate) const TACP_MSG_ATTESTATION: u16 = 0x0007;
pub(crate) const TACP_MSG_CERTIFICATE: u16 = 0x0008;
pub(crate) const TACP_MSG_MANIFEST: u16 = 0x0009;
pub(crate) const TACP_MSG_COMPUTE_SESSION_KEY: u16 = 0x000a;
pub(crate) const TACP_MSG_KEY_ROLL: u16 = 0x000b;
pub(crate) const TACP_MSG_BIO_TUNNEL: u16 = 0x000c;
pub(crate) const TACP_MSG_HIBERNATE_WAKE: u16 = 0x000d;

/// The power state the host reports after the enclave comes up or wakes.
pub(crate) const POWER_STATE_ONLINE: u32 = 1;

pub(crate) const POWER_STATE_BODY_LEN: usize = 4;
pub(crate) const POWER_STATE_REQUEST_LEN: usize = transfer::HEADER_LEN + POWER_STATE_BODY_LEN;
static_assert!(POWER_STATE_REQUEST_LEN <= OOL_SIZE_STAC);
static_assert!(transfer::HEADER_LEN + MAX_TACP_FRAME_LEN <= OOL_SIZE_STAC);
static_assert!(TACP_MAGIC == 0x5043_4154);

/// How long the enclave gets to answer power-state requests.
pub(crate) const STAC_TIMEOUT_MS: u32 = 2000;

/// GenericTransfer transaction timeout for `'TACP'` accessory exchanges (10 s).
pub(crate) const STAC_TACP_TIMEOUT_MS: u32 = 10_000;

/// Validated `'TACP'` frame header (24 bytes, little-endian).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct TacpHeader {
    pub(crate) magic: u32,
    pub(crate) protocol_version: u16,
    pub(crate) msg_type: u16,
    pub(crate) seq: u32,
    pub(crate) boot_nonce: u64,
    pub(crate) payload_len: u16,
    pub(crate) flags: u16,
}

pub(crate) fn validate_p256_pubkey(key: &[u8]) -> Result<()> {
    if key.len() != P256_PUBKEY_LEN {
        return Err(EINVAL);
    }
    if key[0] != 0x04 {
        return Err(EPROTO);
    }
    if key[1..33].iter().all(|&b| b == 0) || key[33..65].iter().all(|&b| b == 0) {
        return Err(EPROTO);
    }
    Ok(())
}

pub(crate) fn max_payload_for_msg(msg_type: u16) -> Option<usize> {
    match msg_type {
        TACP_MSG_ESTABLISH_PROTO => Some(16),
        TACP_MSG_GET_PUBKEY | TACP_MSG_QUERY_PAIRING | TACP_MSG_GENERATE_KEYPAIR => {
            Some(P256_PUBKEY_LEN)
        }
        TACP_MSG_QUERY_AUTH | TACP_MSG_HIBERNATE_WAKE => Some(64),
        TACP_MSG_COMPUTE_SESSION_KEY | TACP_MSG_KEY_ROLL => Some(128),
        TACP_MSG_PAIR | TACP_MSG_ATTESTATION => Some(MAX_ATTESTATION_LEN),
        TACP_MSG_CERTIFICATE => Some(MAX_CERT_LEN),
        TACP_MSG_MANIFEST | TACP_MSG_BIO_TUNNEL => Some(MAX_MANIFEST_LEN),
        _ => None,
    }
}

pub(crate) fn validate_tacp_frame(raw: &[u8]) -> Result<TacpHeader> {
    if raw.len() < TACP_HDR_LEN {
        return Err(EPROTO);
    }
    if raw.len() > MAX_TACP_FRAME_LEN {
        return Err(EMSGSIZE);
    }
    let hdr = TacpHeader {
        magic: u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]),
        protocol_version: u16::from_le_bytes([raw[4], raw[5]]),
        msg_type: u16::from_le_bytes([raw[6], raw[7]]),
        seq: u32::from_le_bytes([raw[8], raw[9], raw[10], raw[11]]),
        boot_nonce: u64::from_le_bytes([
            raw[12], raw[13], raw[14], raw[15], raw[16], raw[17], raw[18], raw[19],
        ]),
        payload_len: u16::from_le_bytes([raw[20], raw[21]]),
        flags: u16::from_le_bytes([raw[22], raw[23]]),
    };
    if hdr.magic != TACP_MAGIC || hdr.protocol_version < TACP_PROTOCOL_VERSION_MIN {
        return Err(EPROTO);
    }
    let payload_len = usize::from(hdr.payload_len);
    if TACP_HDR_LEN + payload_len != raw.len() {
        return Err(EPROTO);
    }
    let Some(max_len) = max_payload_for_msg(hdr.msg_type) else {
        return Err(EPROTO);
    };
    if payload_len > max_len {
        return Err(EMSGSIZE);
    }
    let payload = &raw[TACP_HDR_LEN..];
    match hdr.msg_type {
        TACP_MSG_GET_PUBKEY | TACP_MSG_GENERATE_KEYPAIR if !payload.is_empty() => {
            validate_p256_pubkey(payload)?;
        }
        TACP_MSG_PAIR if !payload.is_empty() => {
            if payload.len() < P256_PUBKEY_LEN {
                return Err(EPROTO);
            }
            validate_p256_pubkey(&payload[..P256_PUBKEY_LEN])?;
        }
        _ => {}
    }
    Ok(hdr)
}

const fn encode_stac(opcode: u16, marker: u8, seq: u16) -> Message {
    Message {
        msg0: (EP_STAC as u64)
            | ((marker as u64) << MSG_TAG_SHIFT)
            | ((opcode as u64) << MSG_TYPE_SHIFT)
            | ((seq as u64) << 48),
        msg1: 0,
    }
}

// The request word in the recording.
static_assert!(
    encode_stac(OP_POWER_STATE, transfer::MARKER_FIRST, 0).msg0 == 0x0000_0000_000f_fc18
);

/// The message that hands the enclave the power-state packet.
pub(crate) const fn power_state_message() -> Message {
    encode_stac(OP_POWER_STATE, transfer::MARKER_FIRST, 0)
}

/// The out-of-line bytes of a power-state request: the packet header and the
/// state word.
pub(crate) fn power_state_request(state: u32) -> [u8; POWER_STATE_REQUEST_LEN] {
    let mut out = [0u8; POWER_STATE_REQUEST_LEN];
    let packet = transfer::Packet {
        version: transfer::VERSION,
        total: POWER_STATE_BODY_LEN as u32,
        offset: 0,
        flags: 0,
        err: 0,
        opcode: u32::from(OP_POWER_STATE),
        chunk: POWER_STATE_BODY_LEN as u32,
    };
    // The buffer is exactly one header and one word long.
    let _ = packet.encode(&mut out);
    out[transfer::HEADER_LEN..].copy_from_slice(&state.to_le_bytes());
    out
}

/// What a `stac` message is, before its out-of-line header is looked at.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Arrival {
    /// A data packet for `opcode`, or an error report for it.
    Reply { opcode: u16, error: bool },
    /// Anything else: an announcement, flow control, another endpoint's word.
    Other,
}

pub(crate) fn classify(msg: &Message) -> Arrival {
    let f = decode(msg);
    if f.ep != EP_STAC {
        return Arrival::Other;
    }
    let opcode = u16::from(f.ty) | (u16::from(f.param) << 8);
    match f.tag {
        transfer::MARKER_FIRST => Arrival::Reply {
            opcode,
            error: false,
        },
        transfer::MARKER_ERROR => Arrival::Reply {
            opcode,
            error: true,
        },
        _ => Arrival::Other,
    }
}

/// The result of one power-state exchange.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Outcome {
    /// The service took the state.
    Accepted,
    /// The enclave answered with this nonzero status, or an error report.
    Refused(u32),
    /// The answer was not the one asked for, or its header did not check out.
    Malformed,
    /// No answer within [`STAC_TIMEOUT_MS`].
    NoReply,
}

/// Checks the answer to a power-state request. `error` is whether it came as an
/// error report, `packet` the header the enclave wrote.
pub(crate) fn check_reply(error: bool, packet: &transfer::Packet) -> Outcome {
    if error {
        // An error report carries only the status word.
        return Outcome::Refused(packet.err);
    }
    if packet.version != transfer::VERSION || packet.opcode != u32::from(OP_POWER_STATE) {
        return Outcome::Malformed;
    }
    if packet.err != 0 {
        return Outcome::Refused(packet.err);
    }
    // The answer has no body; one that has is not this answer.
    if packet.total != 0 || packet.chunk != 0 || packet.offset != 0 {
        return Outcome::Malformed;
    }
    Outcome::Accepted
}

/// The single exchange the endpoint can have in flight.
pub(crate) struct Exchange {
    waiting: bool,
    expected_opcode: u16,
    generation: u64,
    outcome: Option<Outcome>,
    payload: KVec<u8>,
}

impl Exchange {
    pub(crate) fn new() -> Exchange {
        Exchange {
            waiting: false,
            expected_opcode: OP_POWER_STATE,
            generation: 0,
            outcome: None,
            payload: KVec::new(),
        }
    }

    /// Starts a power-state exchange; returns its number.
    pub(crate) fn begin(&mut self) -> u64 {
        self.begin_op(OP_POWER_STATE)
    }

    /// Starts an exchange for `opcode`; returns its generation number.
    pub(crate) fn begin_op(&mut self, opcode: u16) -> u64 {
        self.generation = self.generation.wrapping_add(1);
        self.waiting = true;
        self.expected_opcode = opcode;
        self.outcome = None;
        self.payload = KVec::new();
        self.generation
    }

    /// The exchange a message arriving now can answer, if one is waiting.
    pub(crate) fn current(&self) -> Option<u64> {
        if self.waiting {
            Some(self.generation)
        } else {
            None
        }
    }

    /// The `(generation, expected_opcode)` of the exchange currently waiting.
    pub(crate) fn current_op(&self) -> Option<(u64, u16)> {
        if self.waiting {
            Some((self.generation, self.expected_opcode))
        } else {
            None
        }
    }

    /// Records the answer to exchange `generation`. `false` if it is not the
    /// one waiting: it timed out, or an answer was already taken.
    pub(crate) fn answer(&mut self, generation: u64, outcome: Outcome) -> bool {
        self.answer_with_payload(generation, outcome, KVec::new())
    }

    pub(crate) fn answer_with_payload(
        &mut self,
        generation: u64,
        outcome: Outcome,
        payload: KVec<u8>,
    ) -> bool {
        if !self.waiting || generation != self.generation || self.outcome.is_some() {
            return false;
        }
        self.outcome = Some(outcome);
        self.payload = payload;
        true
    }

    pub(crate) fn take(&mut self) -> Option<Outcome> {
        let outcome = self.outcome.take();
        if outcome.is_some() {
            self.waiting = false;
            self.payload = KVec::new();
        }
        outcome
    }

    pub(crate) fn take_with_payload(&mut self) -> Option<(Outcome, KVec<u8>)> {
        let outcome = self.outcome.take()?;
        self.waiting = false;
        let payload = core::mem::take(&mut self.payload);
        Some((outcome, payload))
    }

    pub(crate) fn end(&mut self) {
        self.waiting = false;
        self.outcome = None;
        self.payload = KVec::new();
    }
}

/// The reply header in the `stac` outbound buffer, as [`transfer::take_header`]
/// samples it.
struct StacHeader<'a>(&'a SepData);

impl transfer::HeaderSlot for StacHeader<'_> {
    fn sample(&self, header: &mut [u8; transfer::HEADER_LEN]) -> bool {
        self.0.ool_peek(&self.0.ool_stac, 0, header)
    }

    fn repoison(&self) {
        self.0
            .ool_repoison(&self.0.ool_stac, 0, transfer::HEADER_LEN);
    }

    fn pause(&self) {
        let poll = kernel::time::Delta::from_millis(i64::from(OOL_WRITE_POLL_MS));
        kernel::time::delay::fsleep(poll);
    }
}

impl SepData {
    /// Whether the enclave offers the endpoint with the buffer layout the
    /// driver knows.
    fn stac_offered(&self) -> bool {
        self.endpoint_present(EP_STAC)
            && self.stac_named.load(Relaxed)
            && self.stac_layout.load(Relaxed) == STAC_LAYOUT
    }

    /// Records the discovery messages of the endpoint.
    pub(crate) fn stac_discovered(&self, f: &Fields) {
        if f.param != EP_STAC {
            return;
        }
        match f.ty {
            DISCOVER_TYPE_DESCRIPTOR => self.stac_named.store(f.data_lo == STAC_NAME, Relaxed),
            DISCOVER_TYPE_CONFIG => self.stac_layout.store(f.data_lo, Relaxed),
            _ => {}
        }
    }

    /// Queues the power-state report: after the bring-up, and after each wake
    /// of the enclave. Runs on a freezable queue, so a suspend waits for an
    /// exchange in flight and none starts while devices are down.
    pub(crate) fn queue_stac_online(this: Arc<SepData>) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        // Already queued: that run reports the same state.
        let _ = workqueue::system_freezable().enqueue::<Arc<SepData>, STAC_WORK_ID>(this);
    }

    pub(crate) fn run_stac_online(&self) {
        if self.shutting_down.load(Relaxed) {
            return;
        }
        if !self.stac_offered() {
            if self.endpoint_present(EP_STAC) && !self.stac_absent_logged.xchg(true, Relaxed) {
                dev_info_ratelimited!(
                    self.dev,
                    "stac: the endpoint advertises layout {:#010x}, not {:#010x}; left alone\n",
                    self.stac_layout.load(Relaxed),
                    STAC_LAYOUT
                );
            }
            diag::stac(diag::Stac::Absent);
            return;
        }
        if let Err(e) = self.register_ool(&self.ool_stac) {
            dev_err_ratelimited!(
                self.dev,
                "stac: out-of-line buffer registration failed ({:?})\n",
                e
            );
            diag::stac(diag::Stac::Failed);
            return;
        }
        let outcome = self.stac_power_state(POWER_STATE_ONLINE);
        match outcome {
            Ok(Outcome::Accepted) => {
                diag::stac(diag::Stac::Online);
                dev_dbg!(self.dev, "stac: the accessory service is online\n");
                self.stac_sync_bio_if_needed();
            }
            Ok(outcome) => {
                diag::stac(diag::Stac::Failed);
                dev_err_ratelimited!(
                    self.dev,
                    "stac: the accessory service did not take the online state ({:?})\n",
                    outcome
                );
            }
            // Shutting down, or a sleep started: the next wake reports again.
            Err(e) => {
                diag::stac(diag::Stac::Failed);
                dev_dbg!(self.dev, "stac: online report not sent ({:?})\n", e);
            }
        }
    }

    pub(crate) fn stac_available(&self) -> bool {
        !self.shutting_down.load(Relaxed) && self.stac_offered()
    }

    pub(crate) fn stac_accessory_present(&self) -> bool {
        self.stac_accessory_present.load(Acquire)
    }

    pub(crate) fn stac_sync_bio_if_needed(&self) {
        if self.sbio_ready.load(Relaxed) && self.stac_bio_sync_pending.xchg(false, Acquire) {
            let _ = self.sync_device_view();
        }
    }

    fn on_stac_accessory_event(&self, event: u32, present: bool) {
        self.stac_accessory_present.store(present, Release);
        self.stac_bio_sync_pending.store(true, Release);
        dev_info_ratelimited!(
            self.dev,
            "stac: external Magic Keyboard Touch ID event {} (present={})\n",
            event,
            present
        );
        if let Some(dev) = self.bio_dev.lock().as_ref() {
            dev.wake();
        }
    }

    fn stac_power_state(&self, state: u32) -> Result<Outcome> {
        let _exchange = self.stac_exchange_lock.lock();
        self.stac_rx.lock().begin();
        let sent = self
            .ool_write(&self.ool_stac, 0, &power_state_request(state))
            .and_then(|()| {
                // The last answer's header must not be taken for this one's.
                transfer::send_for_reply(&StacHeader(self), || self.send(power_state_message()))
            });
        if let Err(e) = sent {
            self.stac_rx.lock().end();
            return Err(e);
        }

        let mut remaining = time::msecs_to_jiffies(STAC_TIMEOUT_MS);
        let mut guard = self.stac_rx.lock();
        loop {
            if self.shutting_down.load(Relaxed) {
                guard.end();
                return Err(ENODEV);
            }
            if let Some(outcome) = guard.take() {
                return Ok(outcome);
            }
            if remaining == 0 {
                guard.end();
                return Ok(Outcome::NoReply);
            }
            // Uninterruptible, as the other reply waits: a pending signal
            // would otherwise end the wait at once, every time.
            match self.stac_wq.wait_timeout(&mut guard, remaining) {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => remaining = 0,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }

    /// Forwards a validated `'TACP'` packet over the `stac` GenericTransfer
    /// OOL channel (`OOL_SIZE_STAC = 32 KiB`). All packet buffers live on the
    /// heap to keep kernel stack frames small.
    #[inline(never)]
    fn stac_transact(&self, opcode: u16, req: &[u8], resp: &mut [u8]) -> Result<usize> {
        if self.shutting_down.load(Relaxed) || !self.stac_offered() {
            return Err(ENODEV);
        }
        if opcode == OP_TACP_FORWARD {
            validate_tacp_frame(req)?;
        }
        let total_req = transfer::HEADER_LEN + req.len();
        if total_req > OOL_SIZE_STAC {
            return Err(EMSGSIZE);
        }

        let _exchange = self.stac_exchange_lock.lock();
        self.register_ool(&self.ool_stac)?;

        let mut pkt_buf = KVec::with_capacity(total_req, GFP_KERNEL)?;
        pkt_buf.resize(total_req, 0, GFP_KERNEL)?;
        let packet = transfer::Packet {
            version: transfer::VERSION,
            total: req.len() as u32,
            offset: 0,
            flags: 0,
            err: 0,
            opcode: u32::from(opcode),
            chunk: req.len() as u32,
        };
        packet.encode(&mut pkt_buf)?;
        pkt_buf[transfer::HEADER_LEN..].copy_from_slice(req);

        self.stac_rx.lock().begin_op(opcode);
        let sent = self.ool_write(&self.ool_stac, 0, &pkt_buf).and_then(|()| {
            transfer::send_for_reply(&StacHeader(self), || {
                self.send(encode_stac(opcode, transfer::MARKER_FIRST, 0))
            })
        });
        drop(pkt_buf);
        if let Err(e) = sent {
            self.stac_rx.lock().end();
            return Err(e);
        }

        let mut remaining = time::msecs_to_jiffies(STAC_TACP_TIMEOUT_MS);
        let mut guard = self.stac_rx.lock();
        loop {
            if self.shutting_down.load(Relaxed) {
                guard.end();
                return Err(ENODEV);
            }
            if let Some((outcome, payload)) = guard.take_with_payload() {
                return match outcome {
                    Outcome::Accepted => {
                        if payload.len() > resp.len() {
                            return Err(EMSGSIZE);
                        }
                        if !payload.is_empty() {
                            resp[..payload.len()].copy_from_slice(&payload);
                        }
                        Ok(payload.len())
                    }
                    Outcome::Refused(_) => Err(EACCES),
                    Outcome::Malformed => Err(EPROTO),
                    Outcome::NoReply => Err(ETIMEDOUT),
                };
            }
            if remaining == 0 {
                guard.end();
                return Err(ETIMEDOUT);
            }
            match self.stac_wq.wait_timeout(&mut guard, remaining) {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => remaining = 0,
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }

    pub(crate) fn on_stac(&self, msg: Message) {
        let Arrival::Reply { opcode, error } = classify(&msg) else {
            self.stac_unexpected(&msg);
            return;
        };
        // Sampled before the header is read: an exchange that times out
        // meanwhile and is followed by another must not take this answer.
        let Some((generation, expected_opcode)) = self.stac_rx.lock().current_op() else {
            self.stac_unexpected(&msg);
            return;
        };
        if opcode != expected_opcode {
            self.stac_unexpected(&msg);
            return;
        }
        let marker = if error {
            transfer::MARKER_ERROR
        } else {
            transfer::MARKER_FIRST
        };
        let (outcome, payload) = match transfer::take_header(
            &StacHeader(self),
            marker,
            OOL_POISON_OUTBOUND,
            OOL_WRITE_POLL_ATTEMPTS,
        ) {
            Ok(packet) if expected_opcode == OP_POWER_STATE => {
                (check_reply(error, &packet), KVec::new())
            }
            Ok(packet) => self.stac_take_reply_payload(error, expected_opcode, &packet),
            Err(_) => (Outcome::Malformed, KVec::new()),
        };
        if self.stac_rx.lock().answer_with_payload(generation, outcome, payload) {
            self.stac_wq.notify_all();
        }
    }

    fn stac_take_reply_payload(
        &self,
        error: bool,
        expected_opcode: u16,
        packet: &transfer::Packet,
    ) -> (Outcome, KVec<u8>) {
        if error {
            return (Outcome::Refused(packet.err), KVec::new());
        }
        if packet.version != transfer::VERSION || packet.opcode != u32::from(expected_opcode) {
            return (Outcome::Malformed, KVec::new());
        }
        if packet.err != 0 {
            return (Outcome::Refused(packet.err), KVec::new());
        }
        if packet.offset != 0 || packet.chunk != packet.total {
            return (Outcome::Malformed, KVec::new());
        }
        let chunk = packet.chunk as usize;
        if chunk == 0 {
            return (Outcome::Accepted, KVec::new());
        }
        if chunk > OOL_SIZE_STAC - transfer::HEADER_LEN {
            return (Outcome::Malformed, KVec::new());
        }
        if !self.ool_await_written(&self.ool_stac, transfer::HEADER_LEN, chunk) {
            return (Outcome::Malformed, KVec::new());
        }
        let Ok(mut payload) = KVec::with_capacity(chunk, GFP_KERNEL) else {
            return (Outcome::Malformed, KVec::new());
        };
        if payload.resize(chunk, 0, GFP_KERNEL).is_err() {
            return (Outcome::Malformed, KVec::new());
        }
        if !self.ool_peek(&self.ool_stac, transfer::HEADER_LEN, &mut payload) {
            return (Outcome::Malformed, KVec::new());
        }
        (Outcome::Accepted, payload)
    }

    pub(crate) fn register_stac_kernel(&self) -> Result {
        let context = core::ptr::from_ref(self).cast_mut().cast::<c_void>();
        // SAFETY: `STAC_KERNEL_OPS` is static and `remove()` unregisters this
        // pointer before the driver's `Arc<SepData>` can be dropped.
        kernel::error::to_result(unsafe { sep_stac_register(context, &STAC_KERNEL_OPS) })
    }

    pub(crate) fn unregister_stac_kernel(&self) {
        let context = core::ptr::from_ref(self).cast_mut().cast::<c_void>();
        // SAFETY: the pointer is the one passed to `sep_stac_register`.
        unsafe { sep_stac_unregister(context) };
    }

    fn stac_unexpected(&self, msg: &Message) {
        if diag::unhandled() <= UNHANDLED_LOG_LIMIT {
            dev_info_ratelimited!(
                self.dev,
                "stac: unexpected message (msg0 {:#018x})\n",
                msg.msg0
            );
        }
    }
}

/// `struct sep_stac_ops` in `shim.h`.
#[repr(C)]
struct StacKernelOps {
    available: unsafe extern "C" fn(*mut c_void) -> bool,
    transact: unsafe extern "C" fn(
        *mut c_void,
        u16,
        *const u8,
        usize,
        *mut u8,
        usize,
        *mut usize,
    ) -> c_int,
    notify_event: unsafe extern "C" fn(*mut c_void, u32, bool),
}

extern "C" {
    fn sep_stac_register(context: *mut c_void, ops: *const StacKernelOps) -> c_int;
    fn sep_stac_unregister(context: *mut c_void);
}

static STAC_KERNEL_OPS: StacKernelOps = StacKernelOps {
    available: stac_kernel_available,
    transact: stac_kernel_transact,
    notify_event: stac_kernel_notify_event,
};

/// # Safety
///
/// `context` is the registered `SepData`; `stac_shim.c` holds its registration
/// read lock for the duration of the call.
unsafe extern "C" fn stac_kernel_available(context: *mut c_void) -> bool {
    // SAFETY: see contract above.
    let sep = unsafe { &*context.cast::<SepData>() };
    sep.stac_available()
}

/// # Safety
///
/// As [`stac_kernel_available`]; `in_ptr` is valid for `in_len` bytes,
/// `out_ptr` is valid for `out_cap` bytes when `out_cap > 0`, and `out_len`
/// is non-null or null.
unsafe extern "C" fn stac_kernel_transact(
    context: *mut c_void,
    opcode: u16,
    in_ptr: *const u8,
    in_len: usize,
    out_ptr: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> c_int {
    // SAFETY: see contract above.
    let sep = unsafe { &*context.cast::<SepData>() };
    let inp = if in_len == 0 {
        &[][..]
    } else if in_ptr.is_null() {
        return EINVAL.to_errno();
    } else {
        // SAFETY: `stac_shim.c` passes a valid kernel buffer of `in_len` bytes.
        unsafe { core::slice::from_raw_parts(in_ptr, in_len) }
    };
    let out = if out_cap == 0 || out_ptr.is_null() {
        &mut [][..]
    } else {
        // SAFETY: `stac_shim.c` passes a valid writable buffer of `out_cap` bytes.
        unsafe { core::slice::from_raw_parts_mut(out_ptr, out_cap) }
    };
    match sep.stac_transact(opcode, inp, out) {
        Ok(n) => {
            if !out_len.is_null() {
                // SAFETY: caller passed a valid `size_t *` pointer.
                unsafe { *out_len = n };
            }
            0
        }
        Err(e) => e.to_errno(),
    }
}

/// # Safety
///
/// As [`stac_kernel_available`].
unsafe extern "C" fn stac_kernel_notify_event(
    context: *mut c_void,
    event: u32,
    present: bool,
) {
    // SAFETY: see contract above.
    let sep = unsafe { &*context.cast::<SepData>() };
    sep.on_stac_accessory_event(event, present);
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_stac)]
mod tests {
    use super::*;

    // Mailbox words recorded on a J616s under macOS 27.0, right after the
    // enclave's wake messages (traces/macos/20261112-sepwire, run 1 and 2).
    const TRACE_TX: u64 = 0x0000_0000_000f_fc18;
    const TRACE_RX: u64 = 0x0000_0000_000f_fc18;
    // The power-state body the host handed the enclave in the same recording.
    const TRACE_BODY: [u8; 4] = [0x01, 0x00, 0x00, 0x00];
    // The endpoint's discovery messages in our Linux boot logs.
    const DISCOVER_NAME: u64 = 0x7374_6163_1800_00fd;
    const DISCOVER_LAYOUT: u64 = 0x0202_0202_1801_00fd;

    fn ok_reply() -> transfer::Packet {
        transfer::Packet {
            version: transfer::VERSION,
            total: 0,
            offset: 0,
            flags: 0,
            err: 0,
            opcode: u32::from(OP_POWER_STATE),
            chunk: 0,
        }
    }

    #[test]
    fn the_request_word_matches_the_recording() {
        let msg = power_state_message();
        assert_eq!(msg.msg0, TRACE_TX);
        assert_eq!(msg.msg1, 0);
    }

    #[test]
    fn the_request_packet_carries_the_online_word() -> Result {
        let bytes = power_state_request(POWER_STATE_ONLINE);
        assert_eq!(&bytes[transfer::HEADER_LEN..], &TRACE_BODY);
        let packet = transfer::Packet::decode(&bytes)?;
        assert_eq!(packet.version, transfer::VERSION);
        assert_eq!(packet.opcode, u32::from(OP_POWER_STATE));
        assert_eq!(packet.total, 4);
        assert_eq!(packet.chunk, 4);
        assert_eq!(packet.offset, 0);
        assert_eq!(packet.err, 0);
        Ok(())
    }

    #[test]
    fn the_recorded_answer_is_a_reply_to_the_request() {
        let arrival = classify(&Message {
            msg0: TRACE_RX,
            msg1: 0,
        });
        assert_eq!(
            arrival,
            Arrival::Reply {
                opcode: OP_POWER_STATE,
                error: false
            }
        );
        assert_eq!(check_reply(false, &ok_reply()), Outcome::Accepted);
    }

    #[test]
    fn the_discovery_words_name_the_endpoint_and_its_layout() {
        let name = decode(&Message {
            msg0: DISCOVER_NAME,
            msg1: 0,
        });
        assert_eq!(name.ep, EP_DISCOVER);
        assert_eq!(name.param, EP_STAC);
        assert_eq!(name.ty, DISCOVER_TYPE_DESCRIPTOR);
        assert_eq!(name.data_lo, STAC_NAME);
        let layout = decode(&Message {
            msg0: DISCOVER_LAYOUT,
            msg1: 0,
        });
        assert_eq!(layout.param, EP_STAC);
        assert_eq!(layout.ty, DISCOVER_TYPE_CONFIG);
        assert_eq!(layout.data_lo, STAC_LAYOUT);
    }

    #[test]
    fn other_words_are_not_replies() {
        // Flow control, a continuation and a notification-range tag.
        for tag in [transfer::MARKER_REQUEST, transfer::MARKER_NEXT, 0x01] {
            let msg = Message {
                msg0: (TRACE_RX & !0xff00) | (u64::from(tag) << MSG_TAG_SHIFT),
                msg1: 0,
            };
            assert_eq!(classify(&msg), Arrival::Other);
        }
        // The same word on another endpoint.
        let sbio = Message {
            msg0: (TRACE_RX & !0xff) | u64::from(EP_SBIO),
            msg1: 0,
        };
        assert_eq!(classify(&sbio), Arrival::Other);
    }

    #[test]
    fn a_refusal_is_reported_with_its_status() {
        let refused = transfer::Packet {
            err: 0x16,
            ..ok_reply()
        };
        assert_eq!(check_reply(false, &refused), Outcome::Refused(0x16));
        assert_eq!(check_reply(true, &refused), Outcome::Refused(0x16));
        // An error report counts as a refusal whatever its status word holds.
        assert_eq!(check_reply(true, &ok_reply()), Outcome::Refused(0));
    }

    #[test]
    fn a_wrong_or_oversized_answer_is_malformed() {
        let wrong_opcode = transfer::Packet {
            opcode: 0x2b,
            ..ok_reply()
        };
        assert_eq!(check_reply(false, &wrong_opcode), Outcome::Malformed);
        let wrong_version = transfer::Packet {
            version: transfer::VERSION + 1,
            ..ok_reply()
        };
        assert_eq!(check_reply(false, &wrong_version), Outcome::Malformed);
        let with_body = transfer::Packet {
            total: 4,
            chunk: 4,
            ..ok_reply()
        };
        assert_eq!(check_reply(false, &with_body), Outcome::Malformed);
        let continued = transfer::Packet {
            total: 8,
            ..ok_reply()
        };
        assert_eq!(check_reply(false, &continued), Outcome::Malformed);
    }

    #[test]
    fn a_late_answer_does_not_complete_the_next_exchange() {
        let mut rx = Exchange::new();
        assert_eq!(rx.current(), None);
        let first = rx.begin();
        assert_eq!(rx.current(), Some(first));
        // The first exchange times out; a second begins before its answer lands.
        rx.end();
        assert_eq!(rx.current(), None);
        let second = rx.begin();
        assert!(!rx.answer(first, Outcome::Accepted));
        assert_eq!(rx.take(), None);
        assert!(rx.answer(second, Outcome::Accepted));
        // A second answer to the same exchange is dropped.
        assert!(!rx.answer(second, Outcome::Refused(1)));
        assert_eq!(rx.take(), Some(Outcome::Accepted));
        assert_eq!(rx.current(), None);
        // Nothing is waiting now.
        assert!(!rx.answer(second, Outcome::Accepted));
    }

    #[test]
    fn tacp_wire_bounds_and_p256_pubkey_validation() -> Result {
        // Heap-allocated frame buffer keeps test stack frame small (< 512 B).
        let mut frame = KVec::with_capacity(MAX_TACP_FRAME_LEN + 8, GFP_KERNEL)?;
        frame.resize(TACP_HDR_LEN + MAX_MANIFEST_LEN, 0x5a, GFP_KERNEL)?;
        frame[0..4].copy_from_slice(&TACP_MAGIC.to_le_bytes());
        frame[4..6].copy_from_slice(&1u16.to_le_bytes());
        frame[6..8].copy_from_slice(&TACP_MSG_MANIFEST.to_le_bytes());
        frame[8..12].copy_from_slice(&7u32.to_le_bytes());
        frame[12..20].copy_from_slice(&0x1122_3344_5566_7788u64.to_le_bytes());
        frame[20..22].copy_from_slice(&(MAX_MANIFEST_LEN as u16).to_le_bytes());
        frame[22..24].copy_from_slice(&0u16.to_le_bytes());

        let hdr = validate_tacp_frame(&frame)?;
        assert_eq!(hdr.magic, 0x5043_4154);
        assert_eq!(hdr.protocol_version, 1);
        assert_eq!(hdr.msg_type, TACP_MSG_MANIFEST);
        assert_eq!(hdr.payload_len as usize, MAX_MANIFEST_LEN);

        // Oversized manifest (+1) must fail.
        frame.push(0xaa, GFP_KERNEL)?;
        frame[20..22].copy_from_slice(&((MAX_MANIFEST_LEN + 1) as u16).to_le_bytes());
        assert!(validate_tacp_frame(&frame).is_err());

        // Bad magic must fail.
        frame.truncate(TACP_HDR_LEN);
        frame[20..22].copy_from_slice(&0u16.to_le_bytes());
        frame[0] ^= 0xff;
        assert!(validate_tacp_frame(&frame).is_err());

        // Strict 65-byte uncompressed P-256 pubkey check.
        let mut key = [0x22u8; P256_PUBKEY_LEN];
        key[0] = 0x04;
        assert!(validate_p256_pubkey(&key).is_ok());
        assert!(validate_p256_pubkey(&key[..64]).is_err());
        key[0] = 0x02;
        assert!(validate_p256_pubkey(&key).is_err());
        key[0] = 0x04;
        key[1..33].fill(0);
        assert!(validate_p256_pubkey(&key).is_err());

        assert_eq!(max_payload_for_msg(TACP_MSG_ATTESTATION), Some(1536));
        assert_eq!(max_payload_for_msg(TACP_MSG_CERTIFICATE), Some(2048));
        assert_eq!(max_payload_for_msg(TACP_MSG_MANIFEST), Some(2560));
        assert_eq!(max_payload_for_msg(0x00ff), None);
        Ok(())
    }

    #[test]
    fn tacp_forward_exchange_carries_payload_and_checks_opcode() -> Result {
        let mut rx = Exchange::new();
        let gen1 = rx.begin_op(OP_TACP_FORWARD);
        assert_eq!(rx.current_op(), Some((gen1, OP_TACP_FORWARD)));

        let mut payload = KVec::with_capacity(4, GFP_KERNEL)?;
        payload.extend_from_slice(b"TACP", GFP_KERNEL)?;
        assert!(rx.answer_with_payload(gen1, Outcome::Accepted, payload));

        let taken = rx.take_with_payload();
        assert!(taken.is_some());
        if let Some((outcome, bytes)) = taken {
            assert_eq!(outcome, Outcome::Accepted);
            assert_eq!(&bytes[..], b"TACP");
        }
        assert_eq!(rx.current_op(), None);
        Ok(())
    }
}
