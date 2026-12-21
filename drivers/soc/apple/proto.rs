// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

use kernel::prelude::*;
use kernel::soc::apple::mailbox::Message;

pub(crate) const EP_CONTROL: u8 = 0x00;
pub(crate) const EP_DISCOVER: u8 = 0xFD;
pub(crate) const EP_SHMEM: u8 = 0xFE;
pub(crate) const EP_TIMEBASE: u8 = EP_SHMEM;
pub(crate) const EP_BOOT: u8 = 0xFF;
pub(crate) const EP_XARM: u8 = 0x13;
pub(crate) const EP_SBIO: u8 = 0x08;
pub(crate) const EP_SCRD: u8 = 0x0a;
pub(crate) const EP_SKS: u8 = 0x12;

/// Post-wake timebase synchronization opcode on fixed endpoint `0xFE`.
pub(crate) const OP_TIMEBASE_SYNC: u8 = 0x01;

/// Dynamic endpoint 4CC names (big-endian ASCII words on `EP 0xFD` `opcode 0x00`).
pub(crate) const NAME_CNTL: u32 = u32::from_be_bytes(*b"cntl");
pub(crate) const NAME_XARM: u32 = u32::from_be_bytes(*b"xarm");
pub(crate) const NAME_XARS: u32 = u32::from_be_bytes(*b"xars");
pub(crate) const NAME_SBIO: u32 = u32::from_be_bytes(*b"sbio");
pub(crate) const NAME_SKS: u32 = u32::from_be_bytes(*b"sks ");
pub(crate) const NAME_SCRD: u32 = u32::from_be_bytes(*b"scrd");
pub(crate) const NAME_STAC: u32 = u32::from_be_bytes(*b"stac");
pub(crate) const NAME_HDCP: u32 = u32::from_be_bytes(*b"hdcp");
pub(crate) const NAME_PNON: u32 = u32::from_be_bytes(*b"pnon");
pub(crate) const NAME_SSE: u32 = u32::from_be_bytes(*b"sse ");
pub(crate) const NAME_HIBE: u32 = u32::from_be_bytes(*b"hibe");
pub(crate) const NAME_SKDL: u32 = u32::from_be_bytes(*b"skdl");
pub(crate) const NAME_SREP: u32 = u32::from_be_bytes(*b"srep");

/// Driver-handled dynamic SEP endpoint roles mapped from `EP 0xFD` 4CC names.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum EndpointRole {
    Control,
    Xarm,
    Xars,
    Sbio,
    Sks,
    Scrd,
    Stac,
    Hdcp,
    Pnon,
    Sse,
    Hibe,
    Skdl,
    Srep,
}

impl EndpointRole {
    pub(crate) const fn from_name(name: u32) -> Option<Self> {
        match name {
            NAME_CNTL => Some(Self::Control),
            NAME_XARM => Some(Self::Xarm),
            NAME_XARS => Some(Self::Xars),
            NAME_SBIO => Some(Self::Sbio),
            NAME_SKS => Some(Self::Sks),
            NAME_SCRD => Some(Self::Scrd),
            NAME_STAC => Some(Self::Stac),
            NAME_HDCP => Some(Self::Hdcp),
            NAME_PNON => Some(Self::Pnon),
            NAME_SSE => Some(Self::Sse),
            NAME_HIBE => Some(Self::Hibe),
            NAME_SKDL => Some(Self::Skdl),
            NAME_SREP => Some(Self::Srep),
            _ => None,
        }
    }

    pub(crate) const fn default_id(self) -> u8 {
        match self {
            Self::Control => EP_CONTROL,
            Self::Xarm => EP_XARM,
            Self::Xars => 0x10,
            Self::Sbio => EP_SBIO,
            Self::Sks => EP_SKS,
            Self::Scrd => EP_SCRD,
            Self::Stac => 0x18,
            Self::Hdcp => 0x0e,
            Self::Pnon => 0x15,
            Self::Sse => 0x0c,
            Self::Hibe => 0x14,
            Self::Skdl => 0x17,
            Self::Srep => 0x1b,
        }
    }

    pub(crate) const fn from_default_id(id: u8) -> Option<Self> {
        match id {
            EP_CONTROL => Some(Self::Control),
            EP_XARM => Some(Self::Xarm),
            0x10 => Some(Self::Xars),
            EP_SBIO => Some(Self::Sbio),
            EP_SKS => Some(Self::Sks),
            EP_SCRD => Some(Self::Scrd),
            0x18 => Some(Self::Stac),
            0x0e => Some(Self::Hdcp),
            0x15 => Some(Self::Pnon),
            0x0c => Some(Self::Sse),
            0x14 => Some(Self::Hibe),
            0x17 => Some(Self::Skdl),
            0x1b => Some(Self::Srep),
            _ => None,
        }
    }
}

pub(crate) const MAX_ENDPOINTS: usize = 64;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct EndpointEntry {
    pub(crate) id: u8,
    pub(crate) name: Option<u32>,
    pub(crate) role: Option<EndpointRole>,
    pub(crate) configured: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum DiscoverResult {
    Registered,
    Duplicate,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum DiscoverError {
    ReservedOrInvalid,
    IdConflict {
        id: u8,
        existing_name: u32,
        new_name: u32,
    },
    NameConflict {
        name: u32,
        existing_id: u8,
        new_id: u8,
    },
    TableFull,
}

/// Strict 1:1 dynamic endpoint directory populated by `EP 0xFD` discovery.
///
/// Rejects conflicting `(id, 4CC)` re-advertisements and resolves RX/TX routing
/// dynamically without falling back to a reassigned static ID.
pub(crate) struct EndpointTable {
    pub(crate) eps: KVec<EndpointEntry>,
    conflicts: u32,
}

impl EndpointTable {
    pub(crate) fn new() -> Self {
        EndpointTable {
            eps: KVec::new(),
            conflicts: 0,
        }
    }

    #[allow(dead_code)]
    pub(crate) fn conflicts(&self) -> u32 {
        self.conflicts
    }

    pub(crate) fn slot(&mut self, id: u8) -> Result<usize> {
        if let Some(i) = self.eps.iter().position(|e| e.id == id) {
            return Ok(i);
        }
        if self.eps.len() >= MAX_ENDPOINTS {
            return Err(ENOSPC);
        }
        self.eps.push(
            EndpointEntry {
                id,
                name: None,
                role: None,
                configured: false,
            },
            GFP_KERNEL,
        )?;
        Ok(self.eps.len() - 1)
    }

    pub(crate) fn register_descriptor(
        &mut self,
        id: u8,
        name: u32,
    ) -> core::result::Result<DiscoverResult, DiscoverError> {
        if id >= EP_DISCOVER || name == 0 {
            self.conflicts = self.conflicts.saturating_add(1);
            return Err(DiscoverError::ReservedOrInvalid);
        }

        if let Some(existing_idx) = self.eps.iter().position(|e| e.id == id) {
            if let Some(existing_name) = self.eps[existing_idx].name {
                if existing_name == name {
                    return Ok(DiscoverResult::Duplicate);
                }
                self.conflicts = self.conflicts.saturating_add(1);
                return Err(DiscoverError::IdConflict {
                    id,
                    existing_name,
                    new_name: name,
                });
            }
            if let Some(other) = self.eps.iter().find(|e| e.name == Some(name) && e.id != id) {
                self.conflicts = self.conflicts.saturating_add(1);
                return Err(DiscoverError::NameConflict {
                    name,
                    existing_id: other.id,
                    new_id: id,
                });
            }
            self.eps[existing_idx].name = Some(name);
            self.eps[existing_idx].role = EndpointRole::from_name(name);
            return Ok(DiscoverResult::Registered);
        }

        if let Some(other) = self.eps.iter().find(|e| e.name == Some(name)) {
            self.conflicts = self.conflicts.saturating_add(1);
            return Err(DiscoverError::NameConflict {
                name,
                existing_id: other.id,
                new_id: id,
            });
        }

        if self.eps.len() >= MAX_ENDPOINTS {
            return Err(DiscoverError::TableFull);
        }
        self.eps
            .push(
                EndpointEntry {
                    id,
                    name: Some(name),
                    role: EndpointRole::from_name(name),
                    configured: false,
                },
                GFP_KERNEL,
            )
            .map_err(|_| DiscoverError::TableFull)?;
        Ok(DiscoverResult::Registered)
    }

    pub(crate) fn register_config(
        &mut self,
        id: u8,
    ) -> core::result::Result<Option<EndpointRole>, DiscoverError> {
        if id >= EP_DISCOVER {
            self.conflicts = self.conflicts.saturating_add(1);
            return Err(DiscoverError::ReservedOrInvalid);
        }
        if let Some(entry) = self.eps.iter_mut().find(|e| e.id == id) {
            entry.configured = true;
            return Ok(entry.role);
        }
        if self.eps.len() >= MAX_ENDPOINTS {
            return Err(DiscoverError::TableFull);
        }
        self.eps
            .push(
                EndpointEntry {
                    id,
                    name: None,
                    role: None,
                    configured: true,
                },
                GFP_KERNEL,
            )
            .map_err(|_| DiscoverError::TableFull)?;
        Ok(None)
    }

    /// Resolves an incoming dynamic mailbox endpoint ID to its driver role.
    /// If `id` was bound to a 4CC name via `EP 0xFD`, that binding is
    /// authoritative (never falling back to an unrelated static ID). Otherwise,
    /// falls back to the static default ID only if that role has not been
    /// dynamically assigned to a different ID.
    pub(crate) fn resolve_rx(&self, id: u8) -> Option<EndpointRole> {
        if id >= EP_DISCOVER {
            return None;
        }
        if let Some(entry) = self.eps.iter().find(|e| e.id == id) {
            if entry.name.is_some() {
                return entry.role;
            }
        }
        let default_role = EndpointRole::from_default_id(id)?;
        if self
            .eps
            .iter()
            .any(|e| e.role == Some(default_role) && e.id != id)
        {
            return None;
        }
        Some(default_role)
    }

    /// Returns the dynamically discovered ID for `role`, or its static default
    /// before discovery completes.
    pub(crate) fn id_for_role(&self, role: EndpointRole) -> u8 {
        self.eps
            .iter()
            .find(|e| e.role == Some(role))
            .map_or(role.default_id(), |e| e.id)
    }

    pub(crate) fn has_id(&self, id: u8) -> bool {
        self.eps.iter().any(|e| e.id == id)
    }

    #[allow(dead_code)]
    pub(crate) fn has_role(&self, role: EndpointRole) -> bool {
        self.eps.iter().any(|e| e.role == Some(role))
    }
}

/// The exact 8 dynamic SEP endpoints excluded from per-endpoint power
/// management: `cntl`, `log `, `arts`, `artr`, `xarm`,
/// `debu`, `pair`, `unit`. All other discovered endpoints are power-managed.
pub(crate) const NON_PM_ENDPOINT_NAMES: [u32; 8] = [
    u32::from_be_bytes(*b"cntl"),
    u32::from_be_bytes(*b"log "),
    u32::from_be_bytes(*b"arts"),
    u32::from_be_bytes(*b"artr"),
    u32::from_be_bytes(*b"xarm"),
    u32::from_be_bytes(*b"debu"),
    u32::from_be_bytes(*b"pair"),
    u32::from_be_bytes(*b"unit"),
];

pub(crate) const fn is_non_pm_endpoint_name(name: u32) -> bool {
    name == NON_PM_ENDPOINT_NAMES[0]
        || name == NON_PM_ENDPOINT_NAMES[1]
        || name == NON_PM_ENDPOINT_NAMES[2]
        || name == NON_PM_ENDPOINT_NAMES[3]
        || name == NON_PM_ENDPOINT_NAMES[4]
        || name == NON_PM_ENDPOINT_NAMES[5]
        || name == NON_PM_ENDPOINT_NAMES[6]
        || name == NON_PM_ENDPOINT_NAMES[7]
}

pub(crate) const DISCOVER_TYPE_DESCRIPTOR: u8 = 0x00;
pub(crate) const DISCOVER_TYPE_CONFIG: u8 = 0x01;

pub(crate) const MSG_TAG_SHIFT: u32 = 8;
pub(crate) const MSG_TYPE_SHIFT: u32 = 16;
pub(crate) const MSG_PARAM_SHIFT: u32 = 24;
pub(crate) const MSG_DATA_SHIFT: u32 = 32;

// Boot-endpoint (EP_BOOT) message types for the cold-boot handshake: send TZ0,
// then hand over the firmware image (IMG4) and the shared-memory table.
pub(crate) const MSG_BOOT_TZ0: u64 = 0x5;
pub(crate) const MSG_BOOT_IMG4: u64 = 0x6;
pub(crate) const MSG_SET_SHMEM: u64 = 0x18;
pub(crate) const MSG_BOOT_TZ0_ACK1: u64 = 0x69;
pub(crate) const MSG_BOOT_TZ0_ACK2: u64 = 0xd2;
pub(crate) const MSG_BOOT_IMG4_ACK: u64 = 0x6a;
/// SEPROM / SEPOS fatal boot errors and streamed panic log opcode (`EP 0xFF`).
pub(crate) const MSG_BOOT_ERR_C6: u64 = 0xc6;
pub(crate) const MSG_BOOT_ERR_C9: u64 = 0xc9;
pub(crate) const MSG_BOOT_PANIC_LOG: u64 = 0xca;

pub(crate) const PANIC_LINE_MAX: usize = 128;

/// Bounded line decoder for `EP 0xFF` `opcode = 0xCA` SEPROM/SEPOS panic words.
///
/// Accumulates 4-byte little-endian ASCII chunks into a fixed 128-byte line
/// buffer, sanitizing non-printable bytes to `.`, skipping NUL/CR padding, and
/// invoking caller callbacks whenever a newline or line-length bound is reached.
pub(crate) struct PanicLogDecoder {
    buf: [u8; PANIC_LINE_MAX],
    len: usize,
    words: u32,
    lines_flushed: u32,
}

impl PanicLogDecoder {
    pub(crate) const fn new() -> Self {
        PanicLogDecoder {
            buf: [0u8; PANIC_LINE_MAX],
            len: 0,
            words: 0,
            lines_flushed: 0,
        }
    }

    #[inline(never)]
    pub(crate) fn new_boxed() -> Result<KBox<Self>> {
        Ok(KBox::new(Self::new(), GFP_KERNEL)?)
    }

    #[allow(dead_code)]
    pub(crate) fn words(&self) -> u32 {
        self.words
    }

    #[allow(dead_code)]
    pub(crate) fn lines_flushed(&self) -> u32 {
        self.lines_flushed
    }

    /// Feeds one `0xCA` mailbox word (`data_lo`, 4 LE ASCII bytes) and emits any
    /// completed lines via `emit`.
    pub(crate) fn push_word<F: FnMut(&str)>(&mut self, data_lo: u32, mut emit: F) {
        self.words = self.words.saturating_add(1);
        for byte in data_lo.to_le_bytes() {
            match byte {
                0 | b'\r' => {}
                b'\n' => self.flush(&mut emit),
                b => {
                    let clean = if b.is_ascii_graphic() || b == b' ' || b == b'\t' {
                        b
                    } else {
                        b'.'
                    };
                    self.buf[self.len] = clean;
                    self.len += 1;
                    if self.len == PANIC_LINE_MAX {
                        self.flush(&mut emit);
                    }
                }
            }
        }
    }

    /// Flushes any buffered partial panic line via `emit`.
    pub(crate) fn flush<F: FnMut(&str)>(&mut self, mut emit: F) {
        if self.len == 0 {
            return;
        }
        if let Ok(line) = core::str::from_utf8(&self.buf[..self.len]) {
            emit(line);
        }
        self.len = 0;
        self.lines_flushed = self.lines_flushed.saturating_add(1);
    }
}

// 4 KiB units even though CPU pages are 16 KiB
pub(crate) const IOVA_SHIFT: u32 = 12;

#[derive(Clone, Copy)]
pub(crate) struct Fields {
    pub(crate) ep: u8,
    pub(crate) tag: u8,
    pub(crate) ty: u8,
    pub(crate) param: u8,
    pub(crate) data_lo: u32,
}

pub(crate) fn decode(msg: &Message) -> Fields {
    Fields {
        ep: msg.msg0 as u8,
        tag: (msg.msg0 >> MSG_TAG_SHIFT) as u8,
        ty: (msg.msg0 >> MSG_TYPE_SHIFT) as u8,
        param: (msg.msg0 >> MSG_PARAM_SHIFT) as u8,
        data_lo: (msg.msg0 >> MSG_DATA_SHIFT) as u32,
    }
}

pub(crate) const fn encode_registration_msg0(iova: u64, size: usize) -> u64 {
    (EP_SHMEM as u64)
        | (((size as u64) >> IOVA_SHIFT) << MSG_TYPE_SHIFT)
        | ((iova >> IOVA_SHIFT) << MSG_DATA_SHIFT)
}

static_assert!(encode_registration_msg0(0xBEE0_0000, 0x4_0000) == 0x000b_ee00_0040_00fe);

pub(crate) fn shmem_registration(iova: u64, size: usize) -> Result<Message> {
    let unit = 1u64 << IOVA_SHIFT;

    if size == 0 || (size as u64) & (unit - 1) != 0 {
        return Err(EINVAL);
    }
    if iova & (unit - 1) != 0 {
        return Err(EINVAL);
    }

    let size_field = (size as u64) >> IOVA_SHIFT;
    if size_field > 0xFF {
        return Err(EINVAL);
    }

    let iova_field = iova >> IOVA_SHIFT;
    if iova_field > u64::from(u32::MAX) {
        return Err(EINVAL);
    }

    Ok(Message {
        msg0: encode_registration_msg0(iova, size),
        msg1: 0,
    })
}

pub(crate) const CONTROL_REPLY_TYPE: u8 = 0x01;

pub(crate) const TAG_ENTROPY: u8 = 0xE7;

/// The tag of the sleep request, kept out of the pool.
pub(crate) const TAG_SLEEP: u8 = 0x08;

/// The sleep request's answer, in the bits [`SLEEP_REPLY_MASK`] keeps: the control endpoint,
/// its tag and the reply type.
pub(crate) const SLEEP_REPLY: u64 = (EP_CONTROL as u64)
    | ((TAG_SLEEP as u64) << MSG_TAG_SHIFT)
    | ((CONTROL_REPLY_TYPE as u64) << MSG_TYPE_SHIFT);
pub(crate) const SLEEP_REPLY_MASK: u64 = (1 << MSG_PARAM_SHIFT) - 1;

// The answer in the trace, 0x0000_0000_0001_0800.
static_assert!(0x0000_0000_0001_0800 & SLEEP_REPLY_MASK == SLEEP_REPLY);

/// 15 s sleep ack timeout.
pub(crate) const SLEEP_TIMEOUT_MS: u32 = 15_000;

/// Encodes a post-wake timebase synchronization message on fixed `EP 0xFE` (`opcode = 0x01`).
pub(crate) const fn encode_timebase_sync(data: u32) -> Message {
    Message {
        msg0: (EP_TIMEBASE as u64)
            | ((OP_TIMEBASE_SYNC as u64) << MSG_TYPE_SHIFT)
            | ((data as u64) << MSG_DATA_SHIFT),
        msg1: 0,
    }
}

static_assert!(encode_timebase_sync(0).msg0 == 0x0000_0000_0001_00fe);

/// The first message macOS sends a gated enclave after a sleep. The contents
/// vary from sleep to sleep, so it is taken to be a doorbell. This is one of them.
pub(crate) const WAKE_KICK: Message = Message {
    msg0: 0xffff_ffff_a482_9303,
    msg1: 0,
};

/// The control messages a woken enclave sends without being asked, in order.
pub(crate) const WAKE_TYPES: [u8; 2] = [0x0d, 0x10];

/// Control endpoint (`EP_CONTROL`) runtime Nap, Wake, and S2R ready opcodes.
pub(crate) const OP_WAKE: u8 = 0x0d;
pub(crate) const OP_NAP_OK: u8 = 0x12;
pub(crate) const OP_NAP: u8 = 0x13;
pub(crate) const OP_AP_SLEEP_READY: u8 = 0x2a;

/// Per-attempt timeout and retry limit when waking SEP from runtime Nap (1 s x 5).
pub(crate) const NAP_WAKE_TIMEOUT_MS: u32 = 1000;
pub(crate) const NAP_WAKE_MAX_RETRIES: u32 = 5;

pub(crate) const CONTROL_TIMEOUT_MS: u32 = 2000;

pub(crate) const TAG_POOL_FIRST: u8 = 0x01;
pub(crate) const TAG_POOL_LAST: u8 = 0x7e;

static_assert!(TAG_POOL_FIRST > 0);
static_assert!(TAG_POOL_LAST < TAG_ENTROPY);
static_assert!(TAG_SLEEP >= TAG_POOL_FIRST && TAG_SLEEP <= TAG_POOL_LAST);

pub(crate) struct ControlOp {
    ty: u8,
    param: u8,
    data: u32,
    expect_reply: bool,
    timeout_ms: u32,
    reserved_tag: bool,
    name: &'static CStr,
}

impl ControlOp {
    pub(crate) fn expects_reply(&self) -> bool {
        self.expect_reply
    }
    pub(crate) fn timeout_ms(&self) -> u32 {
        self.timeout_ms
    }
    pub(crate) fn uses_reserved_tag(&self) -> bool {
        self.reserved_tag
    }
    pub(crate) fn name(&self) -> &'static CStr {
        self.name
    }
}

pub(crate) fn op_nop(param: u8) -> ControlOp {
    ControlOp {
        ty: 0x00,
        param,
        data: 0,
        expect_reply: true,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: false,
        name: c"NOP",
    }
}

pub(crate) fn op_security_mode() -> ControlOp {
    ControlOp {
        ty: 0x14,
        param: 0x00,
        data: 0,
        expect_reply: true,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: false,
        name: c"SECMODE",
    }
}

// no op for control 0x18: it wedges the control endpoint

pub(crate) fn op_get_entropy() -> ControlOp {
    ControlOp {
        ty: 0x36,
        param: 0x00,
        data: 0,
        expect_reply: true,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: true,
        name: c"GET_ENTROPY",
    }
}

/// Asks the enclave to save its state and gate its own power domain.
pub(crate) fn op_sleep() -> ControlOp {
    ControlOp {
        ty: 0x0c,
        param: 0x02,
        data: 0,
        expect_reply: true,
        timeout_ms: SLEEP_TIMEOUT_MS,
        reserved_tag: false,
        name: c"SLEEP",
    }
}

/// Asks the enclave to save its state for a resume from a saved image and
/// gate its own power domain. The sleep-type (`param`) is the only difference
/// from [`op_sleep`]: a plain sleep keeps the enclave resident; a hibernation
/// tells it the host is about to write an image it will resume from a cold
/// boot, after which the enclave is re-booted rather than woken.
pub(crate) fn op_hibernate() -> ControlOp {
    ControlOp {
        ty: 0x0c,
        param: 0x03,
        data: 0,
        expect_reply: true,
        timeout_ms: SLEEP_TIMEOUT_MS,
        reserved_tag: false,
        name: c"HIBERNATE",
    }
}

/// Wakes SEP from runtime idle Nap (retried up to `NAP_WAKE_MAX_RETRIES` x `NAP_WAKE_TIMEOUT_MS`).
pub(crate) fn op_wake() -> ControlOp {
    ControlOp {
        ty: OP_WAKE,
        param: 0x00,
        data: 0,
        expect_reply: true,
        timeout_ms: NAP_WAKE_TIMEOUT_MS,
        reserved_tag: false,
        name: c"WAKE",
    }
}

/// Acknowledges a SEP runtime Nap request (`0x12`, `NAP_OK`).
pub(crate) fn op_nap_ok() -> ControlOp {
    ControlOp {
        ty: OP_NAP_OK,
        param: 0x00,
        data: 0,
        expect_reply: false,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: false,
        name: c"NAP_OK",
    }
}

/// Requests SEP to enter runtime idle Nap (`0x13`, `NAP`).
pub(crate) fn op_nap() -> ControlOp {
    ControlOp {
        ty: OP_NAP,
        param: 0x00,
        data: 0,
        expect_reply: true,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: false,
        name: c"NAP",
    }
}

/// Fire-and-forget notification sent immediately before AP enters S2R (`0x2A`, `AP_SLEEP_READY`).
pub(crate) fn op_ap_sleep_ready() -> ControlOp {
    ControlOp {
        ty: OP_AP_SLEEP_READY,
        param: 0x00,
        data: 0,
        expect_reply: false,
        timeout_ms: 0,
        reserved_tag: false,
        name: c"AP_SLEEP_READY",
    }
}

pub(crate) const fn encode_ap_sleep_ready() -> Message {
    Message {
        msg0: (EP_CONTROL as u64) | ((OP_AP_SLEEP_READY as u64) << MSG_TYPE_SHIFT),
        msg1: 0,
    }
}

static_assert!(encode_ap_sleep_ready().msg0 == 0x0000_0000_002a_0000);

pub(crate) fn encode_control(op: &ControlOp, tag: u8) -> Message {
    Message {
        msg0: u64::from(EP_CONTROL)
            | (u64::from(tag) << MSG_TAG_SHIFT)
            | (u64::from(op.ty) << MSG_TYPE_SHIFT)
            | (u64::from(op.param) << MSG_PARAM_SHIFT)
            | (u64::from(op.data) << MSG_DATA_SHIFT),
        msg1: 0,
    }
}

const OP_OOL_INBOUND_SIZE: u8 = 0x04;
const OP_OOL_INBOUND_ADDR: u8 = 0x02;
const OP_OOL_OUTBOUND_SIZE: u8 = 0x05;
const OP_OOL_OUTBOUND_ADDR: u8 = 0x03;

fn op_ool(ty: u8, endpoint: u8, data: u32, name: &'static CStr) -> ControlOp {
    ControlOp {
        ty,
        param: endpoint,
        data,
        expect_reply: true,
        timeout_ms: CONTROL_TIMEOUT_MS,
        reserved_tag: false,
        name,
    }
}

pub(crate) fn op_ool_inbound_size(endpoint: u8, len: u32) -> ControlOp {
    op_ool(OP_OOL_INBOUND_SIZE, endpoint, len, c"OOL_IN_SIZE")
}

pub(crate) fn op_ool_inbound_addr(endpoint: u8, iova: u64) -> ControlOp {
    op_ool(
        OP_OOL_INBOUND_ADDR,
        endpoint,
        (iova >> IOVA_SHIFT) as u32,
        c"OOL_IN_ADDR",
    )
}

pub(crate) fn op_ool_outbound_size(endpoint: u8, len: u32) -> ControlOp {
    op_ool(OP_OOL_OUTBOUND_SIZE, endpoint, len, c"OOL_OUT_SIZE")
}

pub(crate) fn op_ool_outbound_addr(endpoint: u8, iova: u64) -> ControlOp {
    op_ool(
        OP_OOL_OUTBOUND_ADDR,
        endpoint,
        (iova >> IOVA_SHIFT) as u32,
        c"OOL_OUT_ADDR",
    )
}

/// 64-bit wide-DMA control opcodes (`EP_CONTROL`).
/// Addresses and sizes are transmitted in 4 KiB page units (`>> IOVA_SHIFT`),
/// splitting the 52-bit page frame across LO (bits `[31:0]`, covering DVA
/// `[43:12]`) and HI (bits `[51:32]`, covering DVA `[63:44]`).
pub(crate) const OP_SET_DMA_IN_LO: u8 = 0x1b;
pub(crate) const OP_SET_DMA_OUT_LO: u8 = 0x1c;
pub(crate) const OP_SET_DMA_IN_HI: u8 = 0x1d;
pub(crate) const OP_SET_DMA_OUT_HI: u8 = 0x1e;
pub(crate) const OP_SET_DMA_IN_SIZE: u8 = 0x1f;
pub(crate) const OP_SET_DMA_OUT_SIZE: u8 = 0x20;

/// Maximum valid value of the upper page-frame word (`u64::MAX >> (32 + 12)` = `0x000F_FFFF`).
pub(crate) const DMA_ADDR_HI_MAX: u32 = (u64::MAX >> (32 + IOVA_SHIFT)) as u32;
/// Maximum byte length representable as a 32-bit count of 4 KiB pages.
pub(crate) const DMA_SIZE_MAX: u64 = (u32::MAX as u64) << IOVA_SHIFT;
/// Threshold above which a DVA exceeds the 44-bit `SET_OOL_*_ADDR` window.
pub(crate) const OOL_MAX_DVA_EXCLUSIVE: u64 = 1u64 << (32 + IOVA_SHIFT);

static_assert!(DMA_ADDR_HI_MAX == 0x000f_ffff);

#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum DmaDirection {
    Inbound,
    Outbound,
}

#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum DmaOp {
    AddrLo(u32),
    AddrHi(u32),
    SizePages(u32),
}

/// Validated 64-bit DMA buffer window for `SET_DMA_{IN,OUT}` (`0x1B..0x20`).
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct DmaWindow {
    pub(crate) endpoint: u8,
    pub(crate) direction: DmaDirection,
    pub(crate) dva: u64,
    pub(crate) size: u64,
}

#[allow(dead_code)]
impl DmaWindow {
    pub(crate) fn new(endpoint: u8, direction: DmaDirection, dva: u64, size: u64) -> Result<Self> {
        let page_mask = (1u64 << IOVA_SHIFT) - 1;
        if endpoint >= EP_DISCOVER {
            return Err(EINVAL);
        }
        if dva == 0 || (dva & page_mask) != 0 {
            return Err(EINVAL);
        }
        if size == 0 || (size & page_mask) != 0 || size > DMA_SIZE_MAX {
            return Err(EINVAL);
        }
        if dva.checked_add(size).is_none() {
            return Err(EINVAL);
        }
        Ok(Self {
            endpoint,
            direction,
            dva,
            size,
        })
    }

    /// True if any byte of this window lies at or above the 44-bit legacy OOL DVA limit.
    pub(crate) const fn requires_wide_dma(&self) -> bool {
        self.dva >= OOL_MAX_DVA_EXCLUSIVE
            || self.dva.saturating_add(self.size) > OOL_MAX_DVA_EXCLUSIVE
    }

    pub(crate) const fn addr_lo_pages(&self) -> u32 {
        (self.dva >> IOVA_SHIFT) as u32
    }

    pub(crate) const fn addr_hi_pages(&self) -> u32 {
        (self.dva >> (32 + IOVA_SHIFT)) as u32
    }

    pub(crate) const fn size_pages(&self) -> u32 {
        (self.size >> IOVA_SHIFT) as u32
    }

    pub(crate) fn encode_ops(&self) -> [ControlOp; 3] {
        match self.direction {
            DmaDirection::Inbound => [
                op_dma_in_lo(self.endpoint, self.dva),
                op_dma_in_hi(self.endpoint, self.dva),
                op_dma_in_size(self.endpoint, self.size),
            ],
            DmaDirection::Outbound => [
                op_dma_out_lo(self.endpoint, self.dva),
                op_dma_out_hi(self.endpoint, self.dva),
                op_dma_out_size(self.endpoint, self.size),
            ],
        }
    }

    pub(crate) fn encode_messages(&self, tags: [u8; 3]) -> [Message; 3] {
        let ops = self.encode_ops();
        [
            encode_control(&ops[0], tags[0]),
            encode_control(&ops[1], tags[1]),
            encode_control(&ops[2], tags[2]),
        ]
    }
}

#[allow(dead_code)]
pub(crate) fn op_dma_in_lo(endpoint: u8, dva: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_IN_LO,
        endpoint,
        (dva >> IOVA_SHIFT) as u32,
        c"DMA_IN_LO",
    )
}

#[allow(dead_code)]
pub(crate) fn op_dma_in_hi(endpoint: u8, dva: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_IN_HI,
        endpoint,
        (dva >> (32 + IOVA_SHIFT)) as u32,
        c"DMA_IN_HI",
    )
}

#[allow(dead_code)]
pub(crate) fn op_dma_in_size(endpoint: u8, size: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_IN_SIZE,
        endpoint,
        (size >> IOVA_SHIFT) as u32,
        c"DMA_IN_SIZE",
    )
}

#[allow(dead_code)]
pub(crate) fn op_dma_out_lo(endpoint: u8, dva: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_OUT_LO,
        endpoint,
        (dva >> IOVA_SHIFT) as u32,
        c"DMA_OUT_LO",
    )
}

#[allow(dead_code)]
pub(crate) fn op_dma_out_hi(endpoint: u8, dva: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_OUT_HI,
        endpoint,
        (dva >> (32 + IOVA_SHIFT)) as u32,
        c"DMA_OUT_HI",
    )
}

#[allow(dead_code)]
pub(crate) fn op_dma_out_size(endpoint: u8, size: u64) -> ControlOp {
    op_ool(
        OP_SET_DMA_OUT_SIZE,
        endpoint,
        (size >> IOVA_SHIFT) as u32,
        c"DMA_OUT_SIZE",
    )
}

/// Decodes a single `SET_DMA_{IN,OUT}` (`0x1B..0x20`) control message.
#[allow(dead_code)]
pub(crate) fn decode_dma_control(msg: &Message) -> Option<(u8, DmaDirection, DmaOp)> {
    if msg.msg1 != 0 {
        return None;
    }
    let f = decode(msg);
    if f.ep != EP_CONTROL || f.param >= EP_DISCOVER {
        return None;
    }
    let (dir, op) = match f.ty {
        OP_SET_DMA_IN_LO => (DmaDirection::Inbound, DmaOp::AddrLo(f.data_lo)),
        OP_SET_DMA_IN_HI => (DmaDirection::Inbound, DmaOp::AddrHi(f.data_lo)),
        OP_SET_DMA_IN_SIZE => (DmaDirection::Inbound, DmaOp::SizePages(f.data_lo)),
        OP_SET_DMA_OUT_LO => (DmaDirection::Outbound, DmaOp::AddrLo(f.data_lo)),
        OP_SET_DMA_OUT_HI => (DmaDirection::Outbound, DmaOp::AddrHi(f.data_lo)),
        OP_SET_DMA_OUT_SIZE => (DmaDirection::Outbound, DmaOp::SizePages(f.data_lo)),
        _ => return None,
    };
    Some((f.param, dir, op))
}

/// Decodes and validates a 3-message `[LO, HI, SIZE]` `SET_DMA_{IN,OUT}` sequence.
#[allow(dead_code)]
pub(crate) fn decode_dma_window(msgs: &[Message; 3]) -> Result<DmaWindow> {
    let (ep0, dir0, op0) = decode_dma_control(&msgs[0]).ok_or(EINVAL)?;
    let (ep1, dir1, op1) = decode_dma_control(&msgs[1]).ok_or(EINVAL)?;
    let (ep2, dir2, op2) = decode_dma_control(&msgs[2]).ok_or(EINVAL)?;
    if ep0 != ep1 || ep0 != ep2 || dir0 != dir1 || dir0 != dir2 {
        return Err(EINVAL);
    }
    let (DmaOp::AddrLo(lo), DmaOp::AddrHi(hi), DmaOp::SizePages(pages)) = (op0, op1, op2) else {
        return Err(EINVAL);
    };
    if hi > DMA_ADDR_HI_MAX || pages == 0 {
        return Err(EINVAL);
    }
    let page_frame = u64::from(lo) | (u64::from(hi) << 32);
    let dva = page_frame << IOVA_SHIFT;
    let size = u64::from(pages) << IOVA_SHIFT;
    DmaWindow::new(ep0, dir0, dva, size)
}

pub(crate) struct FieldCursor<'a> {
    body: &'a [u8],
    at: usize,
}

impl<'a> FieldCursor<'a> {
    pub(crate) fn new(body: &'a [u8]) -> FieldCursor<'a> {
        FieldCursor { body, at: 0 }
    }

    pub(crate) fn i32(&mut self) -> Option<i32> {
        let end = self.at.checked_add(4)?;
        let v = i32::from_le_bytes(self.body.get(self.at..end)?.try_into().ok()?);
        self.at = end;
        Some(v)
    }

    // blob = u32 len + bytes + zero pad to 4-byte boundary; 0x45 reply has two in a row
    pub(crate) fn blob(&mut self) -> Option<&'a [u8]> {
        let len_end = self.at.checked_add(4)?;
        let len = u32::from_le_bytes(self.body.get(self.at..len_end)?.try_into().ok()?) as usize;
        let end = len_end.checked_add(len)?;
        let bytes = self.body.get(len_end..end)?;
        let pad = len.wrapping_neg() % 4;
        let next = end.checked_add(pad)?;
        if self.body.get(end..next)?.iter().any(|byte| *byte != 0) {
            return None;
        }
        self.at = next;
        Some(bytes)
    }
}

#[derive(Clone, Copy)]
pub(crate) struct ControlReply {
    pub(crate) tag: u8,
    pub(crate) data_lo: u32,
}

impl ControlReply {
    pub(crate) fn from_message(msg: &Message) -> ControlReply {
        let f = decode(msg);
        ControlReply {
            tag: f.tag,
            data_lo: f.data_lo,
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_proto)]
mod tests {
    use super::*;

    #[test]
    fn control_message_round_trips() {
        let op = op_ool_inbound_size(EP_SBIO, 0x1234_5678);
        let msg = encode_control(&op, 0x42);
        assert_eq!(msg.msg1, 0);
        let f = decode(&msg);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.tag, 0x42);
        assert_eq!(f.ty, OP_OOL_INBOUND_SIZE);
        assert_eq!(f.param, EP_SBIO);
        assert_eq!(f.data_lo, 0x1234_5678);
    }

    #[test]
    fn sleep_request_matches_the_trace() {
        let msg = encode_control(&op_sleep(), TAG_SLEEP);
        assert_eq!(msg.msg0, 0x0000_0000_020c_0800);
        assert_eq!(msg.msg1, 0);
    }

    #[test]
    fn hibernate_request_differs_only_in_the_sleep_type() {
        // Same endpoint, tag and opcode as a plain sleep; only the sleep-type
        // (param) rises from 2 to 3.
        let msg = encode_control(&op_hibernate(), TAG_SLEEP);
        assert_eq!(msg.msg0, 0x0000_0000_030c_0800);
        assert_eq!(msg.msg1, 0);
    }

    #[test]
    fn its_answer_matches_the_trace() {
        let reply = Message {
            msg0: 0x0000_0000_0001_0800,
            msg1: 0,
        };
        let f = decode(&reply);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.ty, CONTROL_REPLY_TYPE);
        assert_eq!(f.tag, TAG_SLEEP);
    }

    #[test]
    fn wake_messages_match_the_trace() {
        for (raw, ty) in [(0x000d_0000u64, WAKE_TYPES[0]), (0x0010_0000u64, WAKE_TYPES[1])] {
            let f = decode(&Message { msg0: raw, msg1: 0 });
            assert_eq!(f.ep, EP_CONTROL);
            assert_eq!(f.ty, ty);
        }
    }

    #[test]
    fn only_entropy_uses_the_reserved_tag() {
        assert!(op_get_entropy().uses_reserved_tag());
        assert!(!op_nop(0).uses_reserved_tag());
        assert!(!op_security_mode().uses_reserved_tag());
        assert!(TAG_ENTROPY > TAG_POOL_LAST);
    }

    #[test]
    fn shmem_registration_encodes_iova_and_size() -> Result {
        let msg = shmem_registration(0xBEE0_0000, 0x4_0000)?;
        assert_eq!(msg.msg0, 0x000b_ee00_0040_00fe);
        assert_eq!(msg.msg1, 0);
        let f = decode(&msg);
        assert_eq!(f.ep, EP_SHMEM);
        assert_eq!(f.ty, 0x40);
        Ok(())
    }

    #[test]
    fn shmem_registration_takes_the_largest_encodable_window() -> Result {
        let iova = u64::from(u32::MAX) << IOVA_SHIFT;
        let msg = shmem_registration(iova, 0xff << IOVA_SHIFT)?;
        let f = decode(&msg);
        assert_eq!(f.ty, 0xff);
        assert_eq!(f.data_lo, u32::MAX);
        Ok(())
    }

    #[test]
    fn shmem_registration_rejects_unencodable_windows() {
        // Empty, or not a whole number of pages.
        assert!(shmem_registration(0xBEE0_0000, 0).is_err());
        assert!(shmem_registration(0xBEE0_0000, 0x4_0800).is_err());
        assert!(shmem_registration(0xBEE0_0800, 0x4_0000).is_err());
        // The size field is eight bits of pages.
        assert!(shmem_registration(0xBEE0_0000, 0x100 << IOVA_SHIFT).is_err());
        // The IOVA field is 32 bits of pages.
        assert!(shmem_registration(1u64 << (32 + IOVA_SHIFT), 0x1000).is_err());
    }

    #[test]
    fn nap_wake_and_ap_sleep_ready_encode_wire_opcodes() {
        let nap = encode_control(&op_nap(), 0x11);
        let f = decode(&nap);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.tag, 0x11);
        assert_eq!(f.ty, OP_NAP);
        assert_eq!(f.param, 0);
        assert_eq!(f.data_lo, 0);

        let nap_ok = encode_control(&op_nap_ok(), 0x12);
        let f = decode(&nap_ok);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.tag, 0x12);
        assert_eq!(f.ty, OP_NAP_OK);
        assert!(!op_nap_ok().expects_reply());

        let wake = encode_control(&op_wake(), 0x13);
        let f = decode(&wake);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.tag, 0x13);
        assert_eq!(f.ty, OP_WAKE);
        assert_eq!(op_wake().timeout_ms(), NAP_WAKE_TIMEOUT_MS);
        assert_eq!(NAP_WAKE_TIMEOUT_MS, 1000);
        assert_eq!(NAP_WAKE_MAX_RETRIES, 5);

        let ready = encode_ap_sleep_ready();
        assert_eq!(ready.msg0, 0x0000_0000_002a_0000);
        assert_eq!(ready.msg1, 0);
        let f = decode(&ready);
        assert_eq!(f.ep, EP_CONTROL);
        assert_eq!(f.ty, OP_AP_SLEEP_READY);
        assert_eq!(f.param, 0);
        assert!(!op_ap_sleep_ready().expects_reply());
    }

    #[test]
    fn exactly_eight_non_pm_endpoints_are_classified() {
        let non_pm = [
            *b"cntl", *b"log ", *b"arts", *b"artr", *b"xarm", *b"debu", *b"pair", *b"unit",
        ];
        for name in non_pm {
            assert!(is_non_pm_endpoint_name(u32::from_be_bytes(name)));
        }
        let pm = [
            *b"sks ", *b"scrd", *b"sbio", *b"stac", *b"hibe", *b"xars", *b"hdcp", *b"pnon",
            *b"sse ", *b"skdl", *b"srep", *b"hilo",
        ];
        for name in pm {
            assert!(!is_non_pm_endpoint_name(u32::from_be_bytes(name)));
        }
    }

    #[test]
    fn sleep_timeout_and_wake_timebase_sync_constants() {
        assert_eq!(SLEEP_TIMEOUT_MS, 15_000);
        assert_eq!(op_sleep().timeout_ms(), 15_000);
        assert_eq!(op_hibernate().timeout_ms(), 15_000);

        let tb = encode_timebase_sync(0);
        assert_eq!(tb.msg0, 0x0000_0000_0001_00fe);
        assert_eq!(tb.msg1, 0);
        let f = decode(&tb);
        assert_eq!(f.ep, EP_TIMEBASE);
        assert_eq!(f.tag, 0);
        assert_eq!(f.ty, OP_TIMEBASE_SYNC);
        assert_eq!(f.param, 0);
        assert_eq!(f.data_lo, 0);

        let tb_data = encode_timebase_sync(0x1234_5678);
        let fd = decode(&tb_data);
        assert_eq!(fd.ep, EP_TIMEBASE);
        assert_eq!(fd.ty, OP_TIMEBASE_SYNC);
        assert_eq!(fd.data_lo, 0x1234_5678);
    }

    #[test]
    fn dynamic_endpoint_table_routes_renumbered_ids_and_rejects_conflicts() {
        let mut table = EndpointTable::new();

        // Before discovery, default static IDs resolve cleanly.
        assert_eq!(table.resolve_rx(EP_SBIO), Some(EndpointRole::Sbio));
        assert_eq!(table.id_for_role(EndpointRole::Sbio), EP_SBIO);

        // Renumber `sbio` dynamically from 0x08 -> 0x20 and bind old 0x08 to `hilo`.
        assert_eq!(
            table.register_descriptor(0x20, NAME_SBIO),
            Ok(DiscoverResult::Registered)
        );
        assert_eq!(table.resolve_rx(0x20), Some(EndpointRole::Sbio));
        assert_eq!(table.id_for_role(EndpointRole::Sbio), 0x20);
        // Old default ID 0x08 must no longer misroute to Sbio once Sbio moved!
        assert_eq!(table.resolve_rx(EP_SBIO), None);

        assert_eq!(
            table.register_descriptor(EP_SBIO, u32::from_be_bytes(*b"hilo")),
            Ok(DiscoverResult::Registered)
        );
        assert_eq!(table.resolve_rx(EP_SBIO), None);

        // Idempotent duplicate advertisement is accepted cleanly.
        assert_eq!(
            table.register_descriptor(0x20, NAME_SBIO),
            Ok(DiscoverResult::Duplicate)
        );
        assert_eq!(table.conflicts(), 0);

        // Conflicting ID reuse (0x20 -> `sks `) MUST be rejected without overwriting.
        assert_eq!(
            table.register_descriptor(0x20, NAME_SKS),
            Err(DiscoverError::IdConflict {
                id: 0x20,
                existing_name: NAME_SBIO,
                new_name: NAME_SKS,
            })
        );
        assert_eq!(table.resolve_rx(0x20), Some(EndpointRole::Sbio));

        // Conflicting 4CC name re-binding (`sbio` -> 0x21) MUST be rejected.
        assert_eq!(
            table.register_descriptor(0x21, NAME_SBIO),
            Err(DiscoverError::NameConflict {
                name: NAME_SBIO,
                existing_id: 0x20,
                new_id: 0x21,
            })
        );
        assert_eq!(table.resolve_rx(0x21), None);

        // Reserved fixed endpoints (0xFD, 0xFE, 0xFF) and zero name MUST be rejected.
        assert_eq!(
            table.register_descriptor(EP_DISCOVER, NAME_SKS),
            Err(DiscoverError::ReservedOrInvalid)
        );
        assert_eq!(
            table.register_descriptor(0x22, 0),
            Err(DiscoverError::ReservedOrInvalid)
        );
        assert_eq!(table.conflicts(), 4);
    }

    #[test]
    fn panic_log_decoder_streams_lines_sanitizes_and_bounds() {
        let mut dec = PanicLogDecoder::new();
        let mut line_count = 0u32;
        let mut first = [0u8; 32];
        let mut first_len = 0usize;
        let mut second = [0u8; 32];
        let mut second_len = 0usize;

        // "SEPOS panic\n\x1bOK" packed in 4-byte LE words with NUL tail padding.
        let words = [
            u32::from_le_bytes(*b"SEPO"),
            u32::from_le_bytes(*b"S pa"),
            u32::from_le_bytes(*b"nic\r"),
            u32::from_le_bytes(*b"\n\x1bOK"),
            u32::from_le_bytes(*b"!\0\0\0"),
        ];
        for w in words {
            dec.push_word(w, |line| {
                if line_count == 0 {
                    first_len = line.len();
                    first[..first_len].copy_from_slice(line.as_bytes());
                }
                line_count += 1;
            });
        }
        assert_eq!(line_count, 1);
        assert_eq!(&first[..first_len], b"SEPOS panic");

        dec.flush(|line| {
            second_len = line.len();
            second[..second_len].copy_from_slice(line.as_bytes());
            line_count += 1;
        });
        assert_eq!(line_count, 2);
        assert_eq!(&second[..second_len], b".OK!");
        assert_eq!(dec.words(), 5);
        assert_eq!(dec.lines_flushed(), 2);

        // Overlong line (> PANIC_LINE_MAX) splits cleanly at 128 bytes.
        let mut splits = 0u32;
        let mut split_len = 0usize;
        let fill = u32::from_le_bytes(*b"AAAA");
        for _ in 0..33 {
            dec.push_word(fill, |line| {
                splits += 1;
                split_len = line.len();
            });
        }
        assert_eq!(splits, 1);
        assert_eq!(split_len, PANIC_LINE_MAX);
        let mut tail_len = 0usize;
        dec.flush(|line| tail_len = line.len());
        assert_eq!(tail_len, 4);
    }

    #[test]
    fn set_dma_in_out_64bit_wide_dva_round_trips() -> Result {
        // Wide > 44-bit DVA (bits [51:44] nonzero) for Inbound (0x1B/0x1D/0x1F).
        let wide_in = DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x0001_2345_6789_a000, 0x8000)?;
        assert!(wide_in.requires_wide_dma());
        assert_eq!(wide_in.addr_lo_pages(), 0x3456_789a);
        assert_eq!(wide_in.addr_hi_pages(), 0x0000_0012);
        assert_eq!(wide_in.size_pages(), 8);
        let in_msgs = wide_in.encode_messages([0x10, 0x11, 0x12]);
        assert_eq!(decode(&in_msgs[0]).ty, OP_SET_DMA_IN_LO);
        assert_eq!(decode(&in_msgs[1]).ty, OP_SET_DMA_IN_HI);
        assert_eq!(decode(&in_msgs[2]).ty, OP_SET_DMA_IN_SIZE);
        assert_eq!(decode_dma_window(&in_msgs)?, wide_in);

        // Outbound (0x1C/0x1E/0x20) at top of 64-bit aligned space without wraparound.
        let high_dva = 0xffff_ffff_fff0_0000u64;
        let wide_out = DmaWindow::new(EP_SBIO, DmaDirection::Outbound, high_dva, 0x10_0000 - 0x1000)?;
        assert!(wide_out.requires_wide_dma());
        assert_eq!(wide_out.addr_hi_pages(), DMA_ADDR_HI_MAX);
        let out_msgs = wide_out.encode_messages([0x20, 0x21, 0x22]);
        assert_eq!(decode(&out_msgs[0]).ty, OP_SET_DMA_OUT_LO);
        assert_eq!(decode(&out_msgs[1]).ty, OP_SET_DMA_OUT_HI);
        assert_eq!(decode(&out_msgs[2]).ty, OP_SET_DMA_OUT_SIZE);
        assert_eq!(decode_dma_window(&out_msgs)?, wide_out);

        // Sub-44-bit DVA reports requires_wide_dma() == false, and legacy SET_OOL_*
        // byte-count quirk remains intact.
        let low = DmaWindow::new(EP_SBIO, DmaDirection::Inbound, 0x0000_0001_0000_0000, 0x4000)?;
        assert!(!low.requires_wide_dma());
        let legacy = encode_control(&op_ool_inbound_size(EP_SBIO, 0x8000), 0x33);
        assert_eq!(decode(&legacy).data_lo, 0x8000);
        Ok(())
    }

    #[test]
    fn set_dma_rejects_unaligned_zero_overflow_and_mismatched_frames() {
        // Alignment & zero checks.
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0, 0x1000).is_err());
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x1001, 0x1000).is_err());
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x1000, 0).is_err());
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x1000, 0x1800).is_err());
        // Size overflow (> 32-bit page count) and 64-bit wraparound.
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x1000, DMA_SIZE_MAX + 0x1000).is_err());
        assert!(DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0xffff_ffff_ffff_f000, 0x2000).is_err());
        // Fixed/reserved endpoints (0xFD, 0xFE, 0xFF) rejected.
        assert!(DmaWindow::new(EP_DISCOVER, DmaDirection::Inbound, 0x1000, 0x1000).is_err());
        assert!(DmaWindow::new(EP_SHMEM, DmaDirection::Outbound, 0x1000, 0x1000).is_err());
        assert!(DmaWindow::new(EP_BOOT, DmaDirection::Outbound, 0x1000, 0x1000).is_err());

        // Decoder rejects hi > DMA_ADDR_HI_MAX, mixed directions, mixed endpoints, wrong order, msg1 != 0.
        let valid = DmaWindow::new(EP_SKS, DmaDirection::Inbound, 0x0001_0000_0000_0000, 0x4000).unwrap();
        let mut msgs = valid.encode_messages([1, 2, 3]);
        msgs[1] = Message {
            msg0: (msgs[1].msg0 & 0x0000_0000_ffff_ffff) | (u64::from(DMA_ADDR_HI_MAX + 1) << MSG_DATA_SHIFT),
            msg1: 0,
        };
        assert!(decode_dma_window(&msgs).is_err());

        let mut mixed_dir = valid.encode_messages([1, 2, 3]);
        mixed_dir[2] = encode_control(&op_dma_out_size(EP_SKS, 0x4000), 3);
        assert!(decode_dma_window(&mixed_dir).is_err());

        let mut mixed_ep = valid.encode_messages([1, 2, 3]);
        mixed_ep[1] = encode_control(&op_dma_in_hi(EP_SBIO, 0x0001_0000_0000_0000), 2);
        assert!(decode_dma_window(&mixed_ep).is_err());

        let mut bad_order = valid.encode_messages([1, 2, 3]);
        bad_order.swap(0, 1);
        assert!(decode_dma_window(&bad_order).is_err());

        let mut bad_msg1 = valid.encode_messages([1, 2, 3]);
        bad_msg1[0].msg1 = 1;
        assert!(decode_dma_window(&bad_msg1).is_err());
    }
}
