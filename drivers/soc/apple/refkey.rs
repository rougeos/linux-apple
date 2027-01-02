// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
//! Machine ref-key: Secure-Enclave key sealing, signing, and attestation.
//!
//! A ref-key (op `0x22`) is an EC keypair the enclave keeps; the private half
//! never leaves the SEP. The host-side ECIES encrypt lives in [`refkey_seal`];
//! every half that needs the private key runs in the enclave.

use crate::{image, keybag, profile, proto, refkey_seal, shim};
use crate::{LockState, MachineRefKey, SepData, SksRequest};
use kernel::prelude::*;
use kernel::sync::atomic::Relaxed;

pub(crate) const REFKEY_ENVELOPE_VERSION: u32 = 2;

/// System key types allowed by read-only system-key queries (`oskgp`, `oskc2`)
/// and ref-key attestation (`oska`).
pub(crate) const SYSKEY_SIK: u32 = 1;
pub(crate) const ATTEST_KEY_UIK: u32 = 2;
pub(crate) const SYSKEY_OIK: u32 = 6;
pub(crate) const ATTEST_KEY_DAK: u32 = 9;
pub(crate) const SYSKEY_SDAK: u32 = 10;
/// System key generations allowed for read-only queries: factory (1, SIK only)
/// and committed (2, UIK/OIK/DAK/SDAK). Proposed (3) is never admitted.
pub(crate) const SYSKEY_GEN_FACTORY: u32 = 1;
pub(crate) const ATTEST_GEN_COMMITTED: u32 = 2;

/// Strict read-only `(skt, skg)` allowlist for `oskgp` and `oskc2`.
/// Never permits generation 3 (proposed) or unknown key types.
pub(crate) const fn syskey_readonly_allowed(skt: u32, skg: u32) -> bool {
    matches!(
        (skt, skg),
        (SYSKEY_SIK, SYSKEY_GEN_FACTORY)
            | (ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED)
            | (SYSKEY_OIK, ATTEST_GEN_COMMITTED)
            | (ATTEST_KEY_DAK, ATTEST_GEN_COMMITTED)
            | (SYSKEY_SDAK, ATTEST_GEN_COMMITTED)
    )
}

/// Builds the canonical key-sorted DER `SET OF SEQUENCE` for read-only SKS
/// system-key public-key lookup (`o = "oskgp"`).
pub(crate) fn build_syskey_pub_der(skt: u32, skg: u32) -> Result<KVec<u8>> {
    use crate::der::RefKeyValue as RV;

    if !syskey_readonly_allowed(skt, skg) {
        return Err(EINVAL);
    }
    crate::der::encode_refkey_set(&[
        (b"o".as_slice(), RV::Utf8(b"oskgp")),
        (b"skg".as_slice(), RV::Integer(skg)),
        (b"skt".as_slice(), RV::Integer(skt)),
    ])
}

/// Builds the canonical key-sorted DER `SET OF SEQUENCE` for read-only SKS
/// system-key certification (`o = "oskc2"`) with an optional bounded `salt`.
pub(crate) fn build_syskey_cert_der(skt: u32, skg: u32, salt: &[u8]) -> Result<KVec<u8>> {
    use crate::der::RefKeyValue as RV;

    if !syskey_readonly_allowed(skt, skg) || salt.len() > crate::key::ATTEST_SALT_MAX {
        return Err(EINVAL);
    }
    let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
    items.push((b"o", RV::Utf8(b"oskc2")), GFP_KERNEL)?;
    items.push((b"skt", RV::Integer(skt)), GFP_KERNEL)?;
    items.push((b"skg", RV::Integer(skg)), GFP_KERNEL)?;
    if !salt.is_empty() {
        items.push((b"salt", RV::Octets(salt)), GFP_KERNEL)?;
    }
    crate::der::encode_refkey_set(&items)
}

/// Builds the canonical key-sorted DER `SET OF SEQUENCE` for read-only SKS
/// system-key attestation (`o = "oska"`) of a validated ref-key record.
///
/// Mutating SKS operations (`osko`, key creation, keybag updates) have no
/// representation here; only committed UIK (`skt = 2, skg = 2`) and DAK
/// (`skt = 9, skg = 2`) are admitted.
pub(crate) fn build_refkey_attest_der(
    skt: u32,
    skg: u32,
    refkey_blob: &[u8],
    salt: &[u8],
    data: &[u8],
) -> Result<KVec<u8>> {
    use crate::der::RefKeyValue as RV;

    if !matches!(skt, ATTEST_KEY_UIK | ATTEST_KEY_DAK) || skg != ATTEST_GEN_COMMITTED {
        return Err(EINVAL);
    }
    if refkey_blob.is_empty()
        || salt.len() > crate::key::ATTEST_SALT_MAX
        || data.len() > crate::key::ATTEST_DATA_MAX
    {
        return Err(EINVAL);
    }

    let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
    items.push((b"o", RV::Utf8(b"oska")), GFP_KERNEL)?;
    items.push((b"skt", RV::Integer(skt)), GFP_KERNEL)?;
    items.push((b"skg", RV::Integer(skg)), GFP_KERNEL)?;
    items.push((b"rk", RV::Der(refkey_blob)), GFP_KERNEL)?;
    if !salt.is_empty() {
        items.push((b"salt", RV::Octets(salt)), GFP_KERNEL)?;
    }
    if !data.is_empty() {
        items.push((b"d", RV::Octets(data)), GFP_KERNEL)?;
    }
    crate::der::encode_refkey_set(&items)
}

/// Host-state store key for the monotonic `SEP_KEY_CLEAR` epoch and pinned
/// active machine ref-key digest. Uses `kind = 0xf5` with a dedicated UUID so
/// it never collides with SBIO lockout or `PersistentAttempts` records.
pub(crate) const MACHINE_SECRET_EPOCH_KEY: crate::store::Key = crate::store::Key {
    kind: 0xf5,
    uuid: *b"AURORA-SEP-MSE01",
};

const EPOCH_MAGIC: [u8; 8] = *b"AURMSE01";
const EPOCH_VERSION: u32 = 1;
const EPOCH_RECORD_LEN: usize = 52; // magic(8) + ver(4) + gen(4) + pinned(1) + pad(1) + crc(2) + sha256(32)

/// Monotonic clear generation and pinned active machine ref-key SHA-256 digest.
///
/// Once `SEP_KEY_CLEAR` rotates the identity keybag secret and mints a fresh
/// machine ref-key, this epoch record pins the post-clear ref-key digest in
/// `host_store` so replaying a backed-up pre-clear `aurora-sep-refkey.bin`
/// file onto disk fails closed with `EKEYREJECTED`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct MachineSecretEpoch {
    generation: u32,
    pinned_refkey_hash: Option<[u8; crate::image::SHA256_LEN]>,
    corrupt: bool,
}

impl MachineSecretEpoch {
    pub(crate) const fn new() -> Self {
        Self {
            generation: 0,
            pinned_refkey_hash: None,
            corrupt: false,
        }
    }

    #[allow(dead_code)]
    pub(crate) const fn generation(&self) -> u32 {
        self.generation
    }

    pub(crate) const fn is_corrupt(&self) -> bool {
        self.corrupt
    }

    /// Checks whether a candidate machine ref-key blob is permitted under this
    /// epoch. Fails closed with `EKEYREJECTED` if the epoch record is corrupt
    /// or if a pinned post-clear digest does not match `blob_sha256`.
    pub(crate) fn admit_refkey_hash(&self, blob_sha256: &[u8; crate::image::SHA256_LEN]) -> Result<()> {
        if self.corrupt {
            return Err(EKEYREJECTED);
        }
        if let Some(expected) = &self.pinned_refkey_hash {
            let mut diff = 0u8;
            for (&a, &b) in expected.iter().zip(blob_sha256.iter()) {
                diff |= a ^ b;
            }
            if diff != 0 {
                return Err(EKEYREJECTED);
            }
        }
        Ok(())
    }

    /// Advances the clear generation monotonically and optionally pins the
    /// SHA-256 digest of the newly minted machine ref-key.
    pub(crate) fn advance(&mut self, new_refkey_hash: Option<[u8; crate::image::SHA256_LEN]>) -> u32 {
        self.generation = self.generation.saturating_add(1);
        if let Some(hash) = new_refkey_hash {
            self.pinned_refkey_hash = Some(hash);
        }
        self.corrupt = false;
        self.generation
    }

    pub(crate) fn encode(&self) -> [u8; EPOCH_RECORD_LEN] {
        let mut out = [0u8; EPOCH_RECORD_LEN];
        out[0..8].copy_from_slice(&EPOCH_MAGIC);
        out[8..12].copy_from_slice(&EPOCH_VERSION.to_le_bytes());
        out[12..16].copy_from_slice(&self.generation.to_le_bytes());
        if let Some(hash) = &self.pinned_refkey_hash {
            out[16] = 1;
            out[20..52].copy_from_slice(hash);
        }
        // CRC-16-CCITT-FALSE over [0..18] || [20..52].
        let mut crc_in = [0u8; EPOCH_RECORD_LEN - 2];
        crc_in[0..18].copy_from_slice(&out[0..18]);
        crc_in[18..50].copy_from_slice(&out[20..52]);
        let crc = crate::store::crc16_ccitt_false(&crc_in);
        out[18..20].copy_from_slice(&crc.to_le_bytes());
        out
    }

    pub(crate) fn decode(bytes: &[u8]) -> Result<Self> {
        if bytes.len() != EPOCH_RECORD_LEN || bytes[0..8] != EPOCH_MAGIC {
            return Err(EIO);
        }
        let version = u32::from_le_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]);
        if version != EPOCH_VERSION {
            return Err(EIO);
        }
        let generation = u32::from_le_bytes([bytes[12], bytes[13], bytes[14], bytes[15]]);
        let pinned_flag = bytes[16];
        if (pinned_flag != 0 && pinned_flag != 1) || bytes[17] != 0 {
            return Err(EIO);
        }
        let stored_crc = u16::from_le_bytes([bytes[18], bytes[19]]);
        let mut crc_in = [0u8; EPOCH_RECORD_LEN - 2];
        crc_in[0..18].copy_from_slice(&bytes[0..18]);
        crc_in[18..50].copy_from_slice(&bytes[20..52]);
        if crate::store::crc16_ccitt_false(&crc_in) != stored_crc {
            return Err(EIO);
        }
        let mut hash = [0u8; crate::image::SHA256_LEN];
        hash.copy_from_slice(&bytes[20..52]);
        let pinned_refkey_hash = if pinned_flag == 1 {
            Some(hash)
        } else {
            if hash.iter().any(|&b| b != 0) {
                return Err(EIO);
            }
            None
        };
        Ok(Self {
            generation,
            pinned_refkey_hash,
            corrupt: false,
        })
    }

    pub(crate) fn load_from_store<S: crate::store::StoreSource>(
        store: &mut crate::store::Store<S>,
    ) -> Self {
        match store.read(&MACHINE_SECRET_EPOCH_KEY) {
            Ok(Some(bytes)) => match Self::decode(&bytes) {
                Ok(epoch) => epoch,
                Err(_) => Self {
                    generation: 0,
                    pinned_refkey_hash: None,
                    corrupt: true,
                },
            },
            Ok(None) => Self::new(),
            Err(_) => Self {
                generation: 0,
                pinned_refkey_hash: None,
                corrupt: true,
            },
        }
    }

    pub(crate) fn save_to_store<S: crate::store::StoreSource>(
        &self,
        store: &mut crate::store::Store<S>,
    ) -> Result<()> {
        let encoded = self.encode();
        store.write(&MACHINE_SECRET_EPOCH_KEY, &encoded)
    }
}

/// The EC ref-key type the enclave accepts under `key_store`: type 4 on the
/// 13.5 store (`KeyStore::Sepos13`, M1/M2), type 5 on Variant 5.
pub(crate) const fn refkey_key_type(key_store: profile::KeyStore) -> u32 {
    match key_store {
        profile::KeyStore::Sepos13 { .. } => 4,
        profile::KeyStore::Variant5 => 5,
    }
}

fn refkey_target(key_store: profile::KeyStore, keybag: i32) -> Result<(i32, u32)> {
    match key_store {
        // Explicit user designations retain their own bag on the 13.5 protocol.
        profile::KeyStore::Sepos13 { .. } if keybag <= -crate::sks::SKS_DESIGNATE_USER_MIN => {
            Ok((keybag, 3))
        }
        profile::KeyStore::Sepos13 { .. } => {
            // Identity calls use the designated session. A loaded source
            // handle and class F with -1 did not persist correctly on J313.
            let user = crate::sks::DesignateUser::new(crate::SBIO_PROBE_USER_ID)
                .ok_or(EINVAL)?;
            Ok((user.special_handle().value(), 3))
        }
        profile::KeyStore::Variant5 => Ok((keybag, REFKEY_ENVELOPE_VERSION)),
    }
}

/// Validates a `DEVICE_STATE_TRANSITION` response body and clears any stale
/// refusal via `clear_refusal` so a subsequent loader run probes again. `Ready`
/// stays tied to a successful trusted-key unseal.
fn record_identity_unlock_with(body: &[u8], clear_refusal: impl FnOnce()) -> bool {
    if body.len() == 20 && body[..4] == [0; 4] {
        clear_refusal();
        true
    } else {
        false
    }
}

fn record_identity_unlock(body: &[u8]) -> bool {
    record_identity_unlock_with(body, crate::diag::clear_trusted_refusal)
}

fn is_corrupt_keybag_error(err: Error) -> bool {
    err == EINVAL || err == EEXIST || err == EBADMSG || err == ENOTSYNC
}

fn classify_corrupt_state(sks_healthy: bool) -> Error {
    if sks_healthy {
        EKEYREJECTED
    } else {
        EIO
    }
}

fn reinit_require_absent(read_result: Result<keybag::State>) -> Result<()> {
    match read_result {
        Ok(keybag::State::Absent(_)) => Ok(()),
        Ok(keybag::State::Present(_)) => Err(EEXIST),
        Err(e) if is_corrupt_keybag_error(e) => Err(EEXIST),
        Err(e) => Err(e),
    }
}

impl SepData {
    fn read_identity_keybag(&self) -> Result<keybag::StoredKeyBag> {
        match keybag::read(keybag::Slot::Identity) {
            Ok(keybag::State::Present(stored)) => Ok(stored),
            Ok(keybag::State::Absent(_)) => Err(ENODEV),
            Err(e) if is_corrupt_keybag_error(e) => Err(classify_corrupt_state(
                self.sks_health_check(c"corrupt identity keybag").is_some(),
            )),
            Err(e) => Err(e),
        }
    }

    /// Keep only decoded bytes across switch-root, never an open initrd file.
    fn with_identity_keybag<T>(
        &self,
        f: impl FnOnce(&keybag::StoredKeyBag) -> Result<T>,
    ) -> Result<T> {
        let mut cache = self.identity_keybag.lock();
        if self.keystore_only.load(Relaxed) {
            if cache.is_none() {
                let stored = self.read_identity_keybag()?;
                *cache = Some(stored);
            }
            return f(cache.as_ref().ok_or(ENODEV)?);
        }
        drop(cache);
        let stored = self.read_identity_keybag()?;
        f(&stored)
    }

    fn sks_req_refkey(&self, keybag: i32, der_set: &[u8]) -> Result<SksRequest> {
        let (keybag, envelope) = refkey_target(self.profile.key_store, keybag)?;
        let mut body = image::Body::new();
        body.put_u32(0)?;
        body.put_u64(crate::sks::SKS_CLIENT_ID)?;
        body.put_i32(keybag)?;
        body.put_u32(envelope)?;
        body.put_blob(der_set)?;
        let img = image::build_request(image::Version::V1, self.sks_timestamp_us(), &body)?;
        let len = self.sks_image_len(&img)?;
        let msg =
            crate::sks::encode_sks_perform_operation(self.sks_next_seq(), len).ok_or(EINVAL)?;
        Ok(SksRequest {
            name: crate::sks::SKS_PERFORM_OP_NAME,
            msg,
            img,
        })
    }

    fn sks_prepare_identity_refkey(
        &self,
        handle: crate::sks::KeyBagHandle,
        secret: &[u8],
    ) -> Result<()> {
        if !self.keybag_designated.load(Relaxed) {
            if let Err(e) = self.sks_designate_user_keybag_result(handle, secret) {
                dev_warn_ratelimited!(self.dev, "sks: ref-key identity designation failed ({:?})\n", e);
                return Err(e);
            }
        }
        if !self.keybag_designated.load(Relaxed) {
            dev_warn_ratelimited!(self.dev, "sks: ref-key identity designation failed\n");
            return Err(EIO);
        }
        self.sks_unlock_designated_identity(secret)
    }

    fn sks_unlock_designated_identity(&self, secret: &[u8]) -> Result<()> {
        let user = crate::sks::DesignateUser::new(crate::SBIO_PROBE_USER_ID).ok_or(EINVAL)?;
        let healthy = self
            .sks_health_check(c"ref-key identity unlock")
            .ok_or(EIO)?;
        let Some(out) = self.sks_send(self.sks_req_unlock_special(
            user.special_handle(),
            secret,
            healthy,
        )) else {
            dev_warn_ratelimited!(self.dev, "sks: ref-key identity unlock got no reply\n");
            return Err(EIO);
        };
        dev_dbg!(
            self.dev,
            "sks: ref-key identity unlock mailbox status {}\n",
            out.reply.status
        );
        if out.reply.status != 0 {
            dev_warn_ratelimited!(
                self.dev,
                "sks: ref-key identity unlock refused (status {})\n",
                out.reply.status
            );
            // An answer, not a lost reply: the enclave decided on this bag.
            // diag/trusted lets readers stop on it instead of asking again.
            crate::diag::trusted(crate::diag::Trusted::Refused(out.reply.status));
            return Err(EKEYREJECTED);
        }
        let body = self
            .sks_report_response(c"DEVICE_STATE_TRANSITION", &out)
            .ok_or(EIO)?;
        if body.len() != 20 {
            return Err(EIO);
        }
        if !record_identity_unlock(body) {
            return Err(EKEYREJECTED);
        }
        Ok(())
    }

    fn sks_create_refkey_result(
        &self,
        handle: crate::sks::KeyBagHandle,
        secret: &[u8],
        acl: Option<&[u8]>,
    ) -> Result<KVec<u8>> {
        // J313 accepted protection class 9 and the 13.5 EC key type (4) for
        // creation, same-boot unseal, and post-reboot unseal; Variant 5 uses
        // class 9 and key type 5.
        let (protection_class, key_type) = (9, refkey_key_type(self.profile.key_store));

        // On a first boot where machine-secret runs before Touch ID, continue
        // the bounded first-activation setup window across the initial
        // designate/unlock; on later boots with an existing identity bag and
        // missing machine ref-key, use the boot's one policy window instead.
        // Drop both before creating the ref-key so a newly created key belongs
        // strictly to the current boot policy.
        let prepared: Result<()> = {
            let _first_setup = crate::xart_guard::FirstActivationWindow::enter();
            if self.profile.key_store == profile::KeyStore::Variant5 {
                // On variant 5 the ref-key is bound to the unlocked identity bag.
                crate::xart_guard::policy_window(|| {
                    self.sks_unlock_variant5_result(handle, secret, c"ref-key create")
                })
            } else {
                crate::xart_guard::policy_window(|| {
                    self.sks_prepare_identity_refkey(handle, secret)
                })
            }
        };
        // A ref-key created this boot belongs to the current boot policy.
        crate::xart_guard::close_policy_window();
        crate::xart_guard::close_reinit_window();
        prepared?;

        self.sks_create_refkey_at(handle.value(), protection_class, key_type, acl)
            .ok_or(EIO)
    }

    /// The ref-key create itself, with `handle` as the outer key-bag handle:
    /// a loaded bag, or a designated user's special handle `-uid` (the bag a
    /// macOS Secure Enclave key lives under). The bag must already be
    /// unlocked.
    fn sks_create_refkey_at(
        &self,
        handle: i32,
        protection_class: u32,
        key_type: u32,
        acl: Option<&[u8]>,
    ) -> Option<KVec<u8>> {
        use crate::der::RefKeyValue as RV;
        let create_der = {
            let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
            if items.push((b"o", RV::Utf8(b"oc")), GFP_KERNEL).is_err()
                || items
                    .push((b"bc", RV::Integer(protection_class)), GFP_KERNEL)
                    .is_err()
                || items
                    .push((b"kt", RV::Integer(key_type)), GFP_KERNEL)
                    .is_err()
            {
                return None;
            }
            // `ed` carries the key's access-control list; the enclave keeps it
            // in the record and enforces it on every later operation.
            if let Some(acl) = acl {
                items.push((b"ed", RV::Der(acl)), GFP_KERNEL).ok()?;
            }
            crate::der::encode_refkey_set(&items).ok()?
        };
        let cout = match self.sks_send(self.sks_req_refkey(handle, &create_der)) {
            Some(out) => out,
            None => {
                dev_warn_ratelimited!(self.dev, "sks: ref-key create got no usable reply\n");
                return None;
            }
        };
        dev_dbg!(
            self.dev,
            "sks: ref-key create mailbox status {}, response {} bytes\n",
            cout.reply.status,
            cout.response.len()
        );
        if cout.reply.status != 0 {
            return None;
        }
        let cbody = self.sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &cout)?;
        let mut cf = proto::FieldCursor::new(cbody);
        let (Some(version), Some(cblob)) = (cf.i32(), cf.blob()) else {
            dev_warn_ratelimited!(self.dev, "sks: ref-key create reply was malformed\n");
            return None;
        };
        if version != 0 {
            dev_warn_ratelimited!(self.dev, "sks: ref-key create reply version {}\n", version);
            return None;
        }
        let mut refkey_blob: KVec<u8> = KVec::new();
        refkey_blob.extend_from_slice(cblob, GFP_KERNEL).ok()?;
        Some(refkey_blob)
    }

    fn refkey_pub(blob: &[u8]) -> Option<&[u8]> {
        let rk_tlv = crate::der::refkey_find(blob, b"rk")?;
        let pub_raw =
            crate::der::refkey_find(rk_tlv, b"pub").and_then(crate::der::octet_string_body)?;
        (pub_raw.len() == refkey_seal::POINT_LEN).then_some(pub_raw)
    }

    fn machine_refkey_path() -> &'static CStr {
        const MACHINE_REFKEY_PATH: &CStr = c"/var/lib/aurora-sep-refkey.bin";
        const MACHINE_REFKEY_V2_PATH: &CStr = c"/var/lib/aurora-sep-refkey-v2.bin";
        if crate::module_parameters::refkey_v2.value() != 0 {
            MACHINE_REFKEY_V2_PATH
        } else {
            MACHINE_REFKEY_PATH
        }
    }

    /// Loads an existing persisted machine ref-key read-only without ever
    /// provisioning new material. Returns `Err(ENOENT)` only when no file
    /// exists at the active path, and `Err(EKEYREJECTED)` if the on-disk blob
    /// fails the post-clear epoch pin check or is corrupt/malformed while SKS
    /// is healthy.
    pub(crate) fn load_cached_machine_refkey(&self) -> Result<()> {
        if self.machine_refkey.lock().is_some() {
            return Ok(());
        }
        let f = shim::StoreFile::open_readonly(Self::machine_refkey_path())?;
        let sz = f.size().map_err(|_| EIO)?;
        if !(1..=8192).contains(&sz) {
            return Err(classify_corrupt_state(
                self.sks_health_check(c"corrupt machine ref-key").is_some(),
            ));
        }
        let mut blob: KVec<u8> = KVec::new();
        blob.resize(sz as usize, 0u8, GFP_KERNEL)?;
        f.read_exact(0, &mut blob).map_err(|_| EIO)?;
        let hash = image::sha256(&blob)?;
        if self.machine_secret_epoch.lock().admit_refkey_hash(&hash).is_err() {
            dev_err_ratelimited!(
                self.dev,
                "sks: machine ref-key rejected by post-clear epoch pin; refusing replayed blob\n"
            );
            return Err(EKEYREJECTED);
        }
        if self.cache_machine_refkey(blob) {
            return Ok(());
        }
        Err(classify_corrupt_state(
            self.sks_health_check(c"corrupt machine ref-key").is_some(),
        ))
    }

    pub(crate) fn sks_machine_refkey(
        &self,
        handle: crate::sks::KeyBagHandle,
        secret: &[u8],
    ) -> Result<()> {
        self.sks_machine_refkey_inner(handle, secret, false)
    }

    fn sks_machine_refkey_inner(
        &self,
        handle: crate::sks::KeyBagHandle,
        secret: &[u8],
        force_mint: bool,
    ) -> Result<()> {
        let path = Self::machine_refkey_path();
        if !force_mint {
            match self.load_cached_machine_refkey() {
                Ok(()) => return Ok(()),
                Err(ENOENT) => {}
                Err(EKEYREJECTED) => return Err(EKEYREJECTED),
                Err(error) => {
                    dev_err_ratelimited!(
                        self.dev,
                        "sks: cannot read existing machine ref-key: {:?}; refusing replacement\n",
                        error
                    );
                    return Err(error);
                }
            }
        }

        if self.keystore_only.load(Relaxed) {
            // A missing initrd copy is never permission to replace an identity.
            return Err(EROFS);
        }
        let blob = match self.sks_create_refkey_result(handle, secret, None) {
            Ok(blob) => blob,
            Err(e) => {
                dev_warn_ratelimited!(
                    self.dev,
                    "sks: could not create the machine ref-key ({:?}); trusted-key sealing is unavailable this boot.\n",
                    e
                );
                return Err(e);
            }
        };
        let f = if force_mint {
            shim::StoreFile::open_trunc(path)
        } else {
            shim::StoreFile::open(path)
        };
        let Ok(f) = f else {
            dev_err_ratelimited!(self.dev, "sks: could not persist machine ref-key\n");
            return Err(EIO);
        };
        if f.write_all(0, &blob).is_err() || f.sync().is_err() {
            dev_err_ratelimited!(self.dev, "sks: machine ref-key persistence failed\n");
            return Err(EIO);
        }
        let _ = f.sync_parent();
        if !self.cache_machine_refkey(blob) {
            return Err(EIO);
        }
        Ok(())
    }

    fn cache_machine_refkey(&self, blob: KVec<u8>) -> bool {
        let Some(pubv) = Self::refkey_pub(&blob) else {
            return false;
        };
        let mut pub_raw: KVec<u8> = KVec::new();
        if pub_raw.extend_from_slice(pubv, GFP_KERNEL).is_err() {
            return false;
        }
        *self.machine_refkey.lock() = Some(MachineRefKey { blob, pub_raw });
        true
    }

    fn ensure_machine_refkey(&self) -> Result<()> {
        if self.machine_refkey.lock().is_some() {
            return Ok(());
        }
        if !self.sks_ready() {
            return Err(ENODEV);
        }
        // The identity bag is loaded, used and unloaded under
        // `key_bag_lock`, as `with_identity_bag` does: /dev/sep-key calls run
        // concurrently, and an unload here must not end the handle one of
        // them is using.
        let _bag = self.key_bag_lock.lock();
        self.with_identity_keybag(|stored| {
            let (handle, _uuid) = self.sks_recover_result(stored)?;
            let res = self.sks_machine_refkey(handle, stored.secret());
            let _ = self.sks_send(self.sks_req_unload_keybag(handle));
            res
        })?;
        if self.machine_refkey.lock().is_some() {
            Ok(())
        } else {
            Err(EIO)
        }
    }

    pub(crate) fn refkey_seal_trusted(&self, key: &[u8]) -> Result<KVec<u8>> {
        self.check_trusted_ready()?;
        self.ensure_machine_refkey()?;
        let sealed = {
            let guard = self.machine_refkey.lock();
            let mk = guard.as_ref().ok_or(ENODEV)?;
            refkey_seal::ecies_seal(&mk.pub_raw, key)?
        };

        // The cached public key can still encrypt after the identity bag
        // stops admitting its private ref-key. Do not return a new trusted
        // blob unless this bag can recover it. Release the cache lock before
        // unsealing, which acquires that lock again.
        let recovered = crate::Secret(self.refkey_unseal_trusted(&sealed)?);
        if &*recovered != key {
            dev_err_ratelimited!(self.dev, "trusted-keys: refusing a new blob whose private-key round trip failed\n");
            return Err(EIO);
        }
        Ok(sealed)
    }

    pub(crate) fn refkey_unseal_trusted(&self, sealed: &[u8]) -> Result<KVec<u8>> {
        let refusals = self.keystore_write_refusals.load(Relaxed);
        let recovered = self.refkey_unseal_cached(sealed)?;
        if !crate::attach::unseal_allowed(refusals, self.keystore_write_refusals.load(Relaxed)) {
            drop(crate::Secret(recovered));
            return Err(EIO); // trusted.rs maps every unseal rejection to EBADMSG.
        }
        // A seal's round trip ends here too.
        crate::diag::trusted(crate::diag::Trusted::Ready);
        Ok(recovered)
    }

    fn refkey_unseal_cached(&self, sealed: &[u8]) -> Result<KVec<u8>> {
        self.check_trusted_ready()?;
        self.ensure_machine_refkey()?;
        let blob = {
            let guard = self.machine_refkey.lock();
            let mk = guard.as_ref().ok_or(ENODEV)?;
            let mut b: KVec<u8> = KVec::new();
            b.extend_from_slice(&mk.blob, GFP_KERNEL)?;
            b
        };
        // See `ensure_machine_refkey`.
        let _bag = self.key_bag_lock.lock();
        self.with_identity_keybag(|stored| {
            let (handle, _uuid) = self.sks_recover_result(stored)?;
            // The first unlock under a changed boot policy rewrites one session
            // record; see crate::xart_guard.
            let unlock = || -> Result<()> {
                if self.profile.key_store == profile::KeyStore::Variant5 {
                    self.sks_unlock_variant5_result(handle, stored.secret(), c"trusted-key unseal")
                } else {
                    self.sks_prepare_identity_refkey(handle, stored.secret())
                }
            };
            // Do not consume the real root's one policy window in the initrd.
            let unlocked = if self.keystore_only.load(Relaxed) {
                unlock()
            } else {
                crate::xart_guard::policy_window(unlock)
            };
            if let Err(e) = unlocked {
                let _ = self.sks_send(self.sks_req_unload_keybag(handle));
                return Err(e);
            }
            let recovered = self.sks_refkey_unseal(handle, &blob, sealed);
            let _ = self.sks_send(self.sks_req_unload_keybag(handle));
            recovered.ok_or(EIO)
        })
    }

    /// Op `osgn`: ECDSA-P256 over `challenge` as the pre-computed digest.
    /// `acm` is the credential context an access-controlled key's operation
    /// is checked against (`acmh`). `EKEYREJECTED` when the enclave refuses
    /// the operation (a record another SEP or key bag made, or an access-
    /// control list the context does not satisfy), `EIO` for no or a
    /// malformed reply. The enclave's status is logged and kept in
    /// `last_key_status` for the self-test.
    fn sks_refkey_sign(
        &self,
        handle: crate::sks::KeyBagHandle,
        refkey_blob: &[u8],
        challenge: &[u8],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        use crate::der::RefKeyValue as RV;
        let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
        items.push((b"o", RV::Utf8(b"osgn")), GFP_KERNEL)?;
        items.push((b"d", RV::Octets(challenge)), GFP_KERNEL)?;
        items.push((b"rk", RV::Der(refkey_blob)), GFP_KERNEL)?;
        if let Some(acm) = acm {
            items.push((b"acmh", RV::Octets(acm)), GFP_KERNEL)?;
        }
        let der = crate::der::encode_refkey_set(&items)?;
        let Some(out) = self.sks_send(self.sks_req_refkey(handle.value(), &der)) else {
            self.last_key_status.store(i32::MIN as u32, Relaxed);
            return Err(EIO);
        };
        self.last_key_status.store(i32::from(out.reply.status) as u32, Relaxed);
        if out.reply.status != 0 {
            dev_info_refusal!(
                self.dev,
                "sks: ref-key sign refused by the enclave (status {}{})\n",
                out.reply.status,
                (if acm.is_some() { ", with a credential context" } else { "" })
            );
            return Err(EKEYREJECTED);
        }
        let body = self
            .sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out)
            .ok_or(EIO)?;
        let mut f = proto::FieldCursor::new(body);
        let (Some(0), Some(sig)) = (f.i32(), f.blob()) else {
            return Err(EIO);
        };
        // Enclave wraps the sig in OCTET STRING { SEQUENCE { r, s } }; strip to inner DER.
        let der_sig = crate::der::octet_string_body(sig).unwrap_or(sig);
        let mut owned: KVec<u8> = KVec::new();
        owned.extend_from_slice(der_sig, GFP_KERNEL)?;
        Ok(owned)
    }

    /// Attestation of key possession by signing proof; op `oa` (attestation-chained)
    /// needs the SEP device attestation key, absent on a Linux-attached SEP.
    pub(crate) fn refkey_attest_sign(&self, challenge: &[u8]) -> Result<(KVec<u8>, KVec<u8>)> {
        self.ensure_machine_refkey()?;
        let (blob, pubk) = {
            let guard = self.machine_refkey.lock();
            let mk = guard.as_ref().ok_or(ENODEV)?;
            let mut b: KVec<u8> = KVec::new();
            b.extend_from_slice(&mk.blob, GFP_KERNEL)?;
            let mut p: KVec<u8> = KVec::new();
            p.extend_from_slice(&mk.pub_raw, GFP_KERNEL)?;
            (b, p)
        };
        // See `ensure_machine_refkey`.
        let _bag = self.key_bag_lock.lock();
        let stored = self.read_identity_keybag()?;
        let (handle, _uuid) = self.sks_recover_result(&stored)?;
        crate::xart_guard::policy_window(|| {
            if let Some(healthy) = self.sks_health_check(c"ref-key attest") {
                let _ = self.sks_send(self.sks_req_change_lock_state(
                    handle,
                    LockState::Unlocked,
                    stored.secret(),
                    healthy,
                ));
            }
        });
        let sig = self.sks_refkey_sign(handle, &blob, challenge, None);
        let _ = self.sks_send(self.sks_req_unload_keybag(handle));
        Ok((sig?, pubk))
    }

    /// Runs `op` with the identity key bag loaded and unlocked, as a trusted
    /// key unseal does, and unloads the bag afterwards whatever `op` returns.
    /// Called only from `/dev/sep-key` ioctls (outside `key_construction_mutex`),
    /// so waiting for bring-up completion is safe here.
    fn with_identity_bag<T>(
        &self,
        op: impl FnOnce(crate::sks::KeyBagHandle, &[u8]) -> Result<T>,
    ) -> Result<T> {
        self.wait_for_trusted_ready()?;
        let _bag = self.key_bag_lock.lock();
        let stored = self.read_identity_keybag()?;
        let (handle, _uuid) = self.sks_recover_result(&stored)?;
        let unlocked = {
            let _first_setup = crate::xart_guard::FirstActivationWindow::enter();
            crate::xart_guard::policy_window(|| -> Result<()> {
                if self.profile.key_store == profile::KeyStore::Variant5 {
                    self.sks_unlock_variant5_result(handle, stored.secret(), c"sep-key unlock")
                } else {
                    self.sks_prepare_identity_refkey(handle, stored.secret())
                }
            })
        };
        let result = match unlocked {
            Ok(()) => op(handle, stored.secret()),
            Err(e) => Err(e),
        };
        let _ = self.sks_send(self.sks_req_unload_keybag(handle));
        result
    }

    /// `/dev/sep-key` create: a new enclave P-256 ref-key under the identity
    /// key bag. Returns its record and public point; the private half stays
    /// in the enclave. With `acl` the record carries that access-control
    /// list (see `bio_acl`).
    pub(crate) fn user_key_create(
        &self,
        acl: Option<&[u8]>,
    ) -> Result<(KVec<u8>, [u8; refkey_seal::POINT_LEN])> {
        let blob = self.with_identity_bag(|handle, secret| {
            self.sks_create_refkey_result(handle, secret, acl)
        })?;
        let mut point = [0u8; refkey_seal::POINT_LEN];
        point.copy_from_slice(Self::refkey_pub(&blob).ok_or(EIO)?);
        Ok((blob, point))
    }

    /// Test only (`key_selftest`): a ref-key under the designated user bag
    /// `user` (outer handle `-uid`), which the caller has unlocked. The key
    /// type follows the key store, as for identity-bag keys: the 13.5 store
    /// makes EC type 4 under a designated user bag as it does under the
    /// identity bag.
    pub(crate) fn user_key_create_in_bag(
        &self,
        user: crate::sks::DesignateUser,
        acl: Option<&[u8]>,
    ) -> Result<KVec<u8>> {
        if !self.profile.per_user_keybags() {
            return Err(EOPNOTSUPP);
        }
        self.userbag_key_admitted(user)?;
        let key_type = refkey_key_type(self.profile.key_store);
        crate::xart_guard::close_policy_window();
        self.sks_create_refkey_at(user.special_handle().value(), 9, key_type, acl).ok_or(EIO)
    }

    /// Unseal (enclave `ock` + kernel decrypt, as `user_key_unseal`) with a
    /// ref-key under the designated user bag `user`.
    pub(crate) fn user_key_unseal_in_bag(
        &self,
        user: crate::sks::DesignateUser,
        blob: &[u8],
        sealed: &[u8],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        self.userbag_key_admitted(user)?;
        let eph = refkey_seal::sealed_ephemeral(sealed)?;
        let handle = crate::sks::KeyBagHandle::from_load_reply(user.special_handle().value());
        let shared = crate::Secret(self.sks_refkey_key_exchange(handle, blob, eph, acm)?);
        refkey_seal::ecies_open_with_shared(&shared, sealed)
    }

    /// Sign with a ref-key under the designated user bag `user`.
    pub(crate) fn user_key_sign_in_bag(
        &self,
        user: crate::sks::DesignateUser,
        blob: &[u8],
        digest: &[u8; 32],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        self.userbag_key_admitted(user)?;
        let handle = crate::sks::KeyBagHandle::from_load_reply(user.special_handle().value());
        self.sks_refkey_sign(handle, blob, digest, acm)
    }

    /// The public point recorded in a ref-key record; no enclave round trip.
    pub(crate) fn user_key_public(blob: &[u8]) -> Result<[u8; refkey_seal::POINT_LEN]> {
        let mut point = [0u8; refkey_seal::POINT_LEN];
        point.copy_from_slice(Self::refkey_pub(blob).ok_or(EINVAL)?);
        Ok(point)
    }

    /// `/dev/sep-key` sign: the enclave's ECDSA-P256 over `digest` with the
    /// key in `blob`, checked against the credential context `acm` when one
    /// is given. A record this SEP and key bag did not make, or an access-
    /// control list `acm` does not satisfy, is refused by the enclave
    /// (`EKEYREJECTED`).
    pub(crate) fn user_key_sign(
        &self,
        blob: &[u8],
        digest: &[u8; 32],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        // A record without a public point is not a ref-key record at all.
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        self.with_identity_bag(|handle, _secret| self.sks_refkey_sign(handle, blob, digest, acm))
    }

    /// Executes a strictly read-only SKS `PERFORM_OP` DER query (`oska`,
    /// `oskgp`, or `oskc2`) under the identity bag and returns its raw reply
    /// blob. Never creates keys, bumps generations, or mutates xART/keybags.
    fn sks_readonly_blob_op(
        &self,
        handle: crate::sks::KeyBagHandle,
        op_name: &str,
        skt: u32,
        skg: u32,
        der: &[u8],
    ) -> Result<KVec<u8>> {
        let Some(out) = self.sks_send(self.sks_req_refkey(handle.value(), der)) else {
            self.last_key_status.store(i32::MIN as u32, Relaxed);
            return Err(EIO);
        };
        self.last_key_status.store(i32::from(out.reply.status) as u32, Relaxed);
        if out.reply.status != 0 {
            dev_info_refusal!(
                self.dev,
                "sks: {} (skt {}, skg {}) refused by the enclave (status {})\n",
                op_name,
                skt,
                skg,
                out.reply.status
            );
            return Err(EKEYREJECTED);
        }
        let body = self
            .sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out)
            .ok_or(EIO)?;
        let mut f = proto::FieldCursor::new(body);
        let Some(op_status) = f.i32() else {
            return Err(EIO);
        };
        if op_status != 0 {
            self.last_key_status.store(op_status as u32, Relaxed);
            dev_info_refusal!(
                self.dev,
                "sks: {} (skt {}, skg {}) operation failed (status {})\n",
                op_name,
                skt,
                skg,
                op_status
            );
            return Err(EKEYREJECTED);
        }
        let Some(reply_blob) = f.blob() else {
            return Err(EIO);
        };
        if reply_blob.is_empty() {
            return Err(EIO);
        }
        let mut owned: KVec<u8> = KVec::new();
        owned.extend_from_slice(reply_blob, GFP_KERNEL)?;
        Ok(owned)
    }

    fn sks_unlock_variant5_result(
        &self,
        handle: crate::sks::KeyBagHandle,
        secret: &[u8],
        why: &CStr,
    ) -> Result<()> {
        let Some(healthy) = self.sks_health_check(why) else {
            dev_warn_ratelimited!(self.dev, "sks: {}: health check failed\n", why);
            return Err(EIO);
        };
        let Some(out) = self.sks_send(self.sks_req_change_lock_state(
            handle,
            LockState::Unlocked,
            secret,
            healthy,
        )) else {
            dev_warn_ratelimited!(self.dev, "sks: {}: unlock got no reply\n", why);
            return Err(EIO);
        };
        if !crate::attest::variant5_unlock_ok(out.reply.status) {
            dev_warn_ratelimited!(
                self.dev,
                "sks: {}: unlock refused (status {}, {} B)\n",
                why,
                out.reply.status,
                out.response.len()
            );
            return Err(EKEYREJECTED);
        }
        Ok(())
    }

    /// Attestation borrows a previously provisioned machine key without
    /// provisioning missing material. Prepares and unlocks the existing
    /// identity keybag inside the boot policy window (matching
    /// `with_identity_bag`) and unloads the recovered handle on every exit.
    pub(crate) fn attest_cached_machine(&self, salt: &[u8]) -> Result<KVec<u8>> {
        crate::attest::validate_dak_salt(salt)?;
        self.load_cached_machine_refkey()?;
        let der = {
            let cache = self.machine_refkey.lock();
            crate::attest::dak_der(&cache.as_ref().ok_or(ENOENT)?.blob, salt)?
        };
        self.wait_for_trusted_ready()?;
        let _bag = self.key_bag_lock.lock();
        self.with_identity_keybag(|stored| {
            let (handle, _) = match self.sks_recover_result(stored) {
                Ok(pair) => pair,
                Err(e) => {
                    dev_warn_ratelimited!(
                        self.dev,
                        "sks: machine attest could not recover identity keybag ({:?})\n",
                        e
                    );
                    return Err(e);
                }
            };
            let unlock = || match self.profile.key_store {
                profile::KeyStore::Variant5 => {
                    self.sks_unlock_variant5_result(handle, stored.secret(), c"attest unlock")
                }
                profile::KeyStore::Sepos13 { .. } => {
                    self.sks_prepare_identity_refkey(handle, stored.secret())
                }
            };
            // As in refkey_unseal_cached, reserve the policy window for real root.
            let unlocked = if self.keystore_only.load(Relaxed) {
                unlock()
            } else {
                crate::xart_guard::policy_window(unlock)
            };
            let result = match unlocked {
                Ok(()) => self.sks_readonly_blob_op(
                    handle, "machine attest", ATTEST_KEY_DAK, ATTEST_GEN_COMMITTED, &der,
                ),
                Err(e) => Err(e),
            };
            let _ = self.sks_send(self.sks_req_unload_keybag(handle));
            result
        })
    }

    /// `/dev/sep-key` attest: strictly read-only system-key (`oska`)
    /// attestation of a validated identity-bag ref-key record.
    pub(crate) fn user_key_attest(
        &self,
        blob: &[u8],
        skt: u32,
        skg: u32,
        salt: &[u8],
        data: &[u8],
    ) -> Result<KVec<u8>> {
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        let der = build_refkey_attest_der(skt, skg, blob, salt, data)?;
        self.with_identity_bag(|handle, _secret| {
            self.sks_readonly_blob_op(handle, "ref-key attest", skt, skg, &der)
        })
    }

    /// `/dev/sep-key` syskey public key: strictly read-only `oskgp` query for
    /// an allowlisted committed/factory system key.
    pub(crate) fn user_syskey_pub(&self, skt: u32, skg: u32) -> Result<KVec<u8>> {
        let der = build_syskey_pub_der(skt, skg)?;
        self.with_identity_bag(|handle, _secret| {
            self.sks_readonly_blob_op(handle, "syskey pub", skt, skg, &der)
        })
    }

    /// `/dev/sep-key` syskey certification: strictly read-only `oskc2` query
    /// for an allowlisted committed/factory system key.
    pub(crate) fn user_syskey_cert(&self, skt: u32, skg: u32, salt: &[u8]) -> Result<KVec<u8>> {
        let der = build_syskey_cert_der(skt, skg, salt)?;
        self.with_identity_bag(|handle, _secret| {
            self.sks_readonly_blob_op(handle, "syskey cert", skt, skg, &der)
        })
    }

    /// Volume-key sealing: a ref-key without an access-control list under
    /// the designated user bag `user` (outer handle `-(USER_BAG_BASE + uid)`),
    /// protection class 9, so the enclave uses it only while that bag is
    /// unlocked. The caller has unlocked the bag with the user's password.
    /// Uses key type 4 on `KeyStore::Sepos13` (M1/M2) and key type 5 on
    /// `KeyStore::Variant5`.
    pub(crate) fn fde_key_create(&self, user: crate::sks::DesignateUser) -> Result<KVec<u8>> {
        if !self.profile.per_user_keybags() {
            return Err(EOPNOTSUPP);
        }
        self.userbag_key_admitted(user)?;
        let key_type = refkey_key_type(self.profile.key_store);
        crate::xart_guard::close_policy_window();
        let blob = self
            .sks_create_refkey_at(user.special_handle().value(), 9, key_type, None)
            .ok_or(EACCES)?;
        Self::refkey_pub(&blob).ok_or(EIO)?;
        Ok(blob)
    }

    /// The OS install this kernel runs as (the explicit `os_uuid_hi/lo`
    /// identity, else `/chosen/apfs-preboot-uuid`), which FDE secrets are
    /// bound to, as FileVault binds a volume key to its volume.
    fn fde_os_identity(&self) -> Result<[u8; 16]> {
        self.xarm.lock().os_uuid.ok_or(ENOKEY)
    }

    /// ECIES-encrypts `secret`, framed with this OS install's identity, to the
    /// sealing key in `record` and has the enclave open the result once before
    /// returning it, so a sealed blob this bag cannot open is never handed
    /// out. `ENOKEY` when this kernel has no OS identity.
    pub(crate) fn fde_seal(
        &self,
        user: crate::sks::DesignateUser,
        record: &[u8],
        secret: &[u8],
    ) -> Result<KVec<u8>> {
        let os = self.fde_os_identity()?;
        let framed = crate::Secret(crate::userbag::fde_bind(&os, secret)?);
        let sealed = refkey_seal::ecies_seal(Self::refkey_pub(record).ok_or(EINVAL)?, &framed)?;
        let recovered = crate::Secret(self.fde_unseal(user, record, &sealed)?);
        if &*recovered != secret {
            dev_err_ratelimited!(self.dev, "fde: refusing a sealed volume secret whose round trip failed\n");
            return Err(EIO);
        }
        Ok(sealed)
    }

    /// Has the enclave open `sealed` with the sealing key in `record`. It
    /// does so only on the Mac whose enclave made the key and only while
    /// `user`'s bag is unlocked; any refusal is `EKEYREJECTED`. The secret is
    /// returned only to the OS install it was sealed under: `EXDEV` for
    /// another install, `ENOKEY` when this kernel has no OS identity.
    pub(crate) fn fde_unseal(
        &self,
        user: crate::sks::DesignateUser,
        record: &[u8],
        sealed: &[u8],
    ) -> Result<KVec<u8>> {
        if !self.profile.per_user_keybags() {
            return Err(EOPNOTSUPP);
        }
        self.userbag_key_admitted(user).map_err(|_| EKEYREJECTED)?;
        Self::refkey_pub(record).ok_or(EINVAL)?;
        let os = self.fde_os_identity()?;
        let handle = crate::sks::KeyBagHandle::from_load_reply(user.special_handle().value());
        let framed =
            crate::Secret(self.sks_refkey_unseal(handle, record, sealed).ok_or(EKEYREJECTED)?);
        let secret = crate::userbag::fde_unbind(&os, &framed)?;
        let mut out = KVec::with_capacity(secret.len(), GFP_KERNEL)?;
        out.extend_from_slice(secret, GFP_KERNEL)?;
        Ok(out)
    }

    /// Hardware-bound P-256 ECDH (`op 0x22 "ock"`) using the kernel-managed
    /// machine ref-key (`aurora-sep-refkey.bin`). Returns the 32-byte shared X
    /// coordinate without exposing the private scalar to the AP.
    pub(crate) fn refkey_derive_machine(
        &self,
        peer_point: &[u8; refkey_seal::POINT_LEN],
    ) -> Result<[u8; 32]> {
        refkey_seal::validate_p256_point(peer_point)?;
        self.wait_for_trusted_ready()?;
        if self.machine_secret_epoch.lock().is_corrupt() {
            return Err(EKEYREJECTED);
        }
        self.ensure_machine_refkey()?;
        let blob = {
            let guard = self.machine_refkey.lock();
            let mk = guard.as_ref().ok_or(ENODEV)?;
            let mut b: KVec<u8> = KVec::new();
            b.extend_from_slice(&mk.blob, GFP_KERNEL)?;
            b
        };
        let blob_hash = image::sha256(&blob)?;
        self.machine_secret_epoch.lock().admit_refkey_hash(&blob_hash)?;
        let shared = crate::Secret(self.with_identity_bag(|handle, _secret| {
            self.sks_refkey_key_exchange(handle, &blob, peer_point, None)
        })?);
        if shared.len() != 32 || shared.iter().all(|&b| b == 0) {
            return Err(EIO);
        }
        let mut out = [0u8; 32];
        out.copy_from_slice(&shared);
        Ok(out)
    }

    /// Hardware-bound P-256 ECDH (`op 0x22 "ock"`) using an explicit plain
    /// (`Policy::None`) identity-bag ref-key record. Foreign or tampered blobs
    /// are rejected by the enclave with `EKEYREJECTED`.
    pub(crate) fn refkey_derive_handle(
        &self,
        blob: &[u8],
        peer_point: &[u8; refkey_seal::POINT_LEN],
    ) -> Result<[u8; 32]> {
        refkey_seal::validate_p256_point(peer_point)?;
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        let shared = crate::Secret(self.with_identity_bag(|handle, _secret| {
            self.sks_refkey_key_exchange(handle, blob, peer_point, None)
        })?);
        if shared.len() != 32 || shared.iter().all(|&b| b == 0) {
            return Err(EIO);
        }
        let mut out = [0u8; 32];
        out.copy_from_slice(&shared);
        Ok(out)
    }

    fn sks_req_identity_change_secret(
        &self,
        special: crate::sks::SpecialHandle,
        old_secret: &[u8],
        new_secret: &[u8],
    ) -> Result<SksRequest> {
        let body = crate::userbag::encode_change_secret_for(
            self.profile.key_store,
            special.value(),
            old_secret,
            new_secret,
        )?;
        let img = image::build_request(self.sks_ipc_version(), self.sks_timestamp_us(), &body)?;
        let len = self.sks_image_len(&img)?;
        let msg = crate::sks::encode_sks_change_secret(self.sks_next_seq(), len);
        Ok(SksRequest {
            name: crate::sks::SKS_CHANGE_SECRET_NAME,
            msg,
            img,
        })
    }

    /// Rotates Linux's identity keybag secret (`OP_SKS_CHANGE_SECRET`, `0x07`)
    /// and/or mints a fresh machine ref-key (`aurora-sep-refkey.bin`), then
    /// bumps and persists [`MachineSecretEpoch`] so pre-clear blobs cannot be
    /// replayed. Never wipes the shared `xART` gigalocker or orphans keybags.
    pub(crate) fn refkey_clear_machine(
        &self,
        rotate_keybag: bool,
        rotate_refkey: bool,
    ) -> Result<u32> {
        if !rotate_keybag && !rotate_refkey {
            return Err(EINVAL);
        }
        if self.keystore_only.load(Relaxed) || !self.xart_writable() {
            return Err(EROFS);
        }
        self.wait_for_trusted_ready()?;

        let _bag = self.key_bag_lock.lock();
        let stored = self.read_identity_keybag()?;
        let (handle, _uuid) = self.sks_recover_result(&stored)?;

        let result: Result<Option<[u8; image::SHA256_LEN]>> = (|| {
            let user = crate::sks::DesignateUser::new(crate::SBIO_PROBE_USER_ID).ok_or(EINVAL)?;
            let special = user.special_handle();

            // Designate and unlock the identity bag so OP_SKS_CHANGE_SECRET
            // and sks_create_refkey_at run against an authenticated session.
            // Continue a pending first-activation setup window or open the
            // boot's policy window if clear is the first operation this boot.
            let prepared: Result<()> = {
                let _first_setup = crate::xart_guard::FirstActivationWindow::enter();
                if self.profile.key_store == profile::KeyStore::Variant5 {
                    crate::xart_guard::policy_window(|| {
                        if !self.keybag_designated.load(Relaxed) {
                            self.sks_designate_user_keybag_result(handle, stored.secret())?;
                        }
                        self.sks_unlock_variant5_result(handle, stored.secret(), c"sep-key clear")
                    })
                } else {
                    crate::xart_guard::policy_window(|| {
                        self.sks_prepare_identity_refkey(handle, stored.secret())
                    })
                }
            };
            prepared?;

            if rotate_keybag {
                let _clear_window = crate::xart_guard::KeybagClearWindow::open(10_000);
                let mut new_secret_bytes = KVec::new();
                new_secret_bytes.resize(crate::SKS_SECRET_LEN, 0u8, GFP_KERNEL)?;
                shim::random_bytes(&mut new_secret_bytes)?;
                let new_secret = crate::Secret(new_secret_bytes);

                let out = self
                    .sks_send(self.sks_req_identity_change_secret(
                        special,
                        stored.secret(),
                        &new_secret,
                    ))
                    .ok_or(EIO)?;
                if out.reply.status != 0 {
                    dev_warn_ratelimited!(
                        self.dev,
                        "sks: identity keybag CHANGE_SECRET refused (status {})\n",
                        out.reply.status
                    );
                    return Err(EACCES);
                }
                let body = self
                    .sks_report_response(crate::sks::SKS_CHANGE_SECRET_NAME, &out)
                    .ok_or(EIO)?;
                if !crate::userbag::decode_change_secret_reply_for(self.profile.key_store, body) {
                    dev_warn_ratelimited!(
                        self.dev,
                        "sks: identity keybag CHANGE_SECRET reply invalid\n"
                    );
                    return Err(EACCES);
                }

                // Export the rotated identity keybag from `special` (matching
                // `userbag_export`), preserving UUID and xART slot in place.
                let copy_out = self
                    .sks_send(self.sks_req_copy_keybag_special(special))
                    .or_else(|| self.sks_send(self.sks_req_copy_keybag(handle)))
                    .ok_or(EIO)?;
                let wrapped = self
                    .wrapped_from_copy_reply(&copy_out, c"rotated identity keybag")
                    .ok_or(EIO)?;
                keybag::replace_secret_and_wrapped(
                    keybag::Slot::Identity,
                    &wrapped,
                    stored.uuid(),
                    stored.uuid_provenance(),
                    &new_secret,
                )?;
                self.sks_remember_enrolment_material(special, &new_secret);
                *self.identity_keybag.lock() = None;
            }

            let mut new_refkey_hash = None;
            if rotate_refkey {
                let key_type = refkey_key_type(self.profile.key_store);
                crate::xart_guard::close_policy_window();
                let new_blob = self
                    .sks_create_refkey_at(handle.value(), 9, key_type, None)
                    .ok_or(EIO)?;
                Self::refkey_pub(&new_blob).ok_or(EIO)?;
                let hash = image::sha256(&new_blob)?;
                let path = Self::machine_refkey_path();
                let f = shim::StoreFile::open_trunc(path)?;
                f.write_all(0, &new_blob)?;
                f.sync()?;
                let _ = f.sync_parent();
                if !self.cache_machine_refkey(new_blob) {
                    return Err(EIO);
                }
                new_refkey_hash = Some(hash);
            }

            Ok(new_refkey_hash)
        })();

        let _ = self.sks_send(self.sks_req_unload_keybag(handle));
        let new_hash = result?;

        let mut epoch = self.machine_secret_epoch.lock();
        let gen = epoch.advance(new_hash);
        if let Some(hs) = (*self.host_store.lock()).as_mut() {
            if let Err(e) = epoch.save_to_store(hs) {
                dev_warn_ratelimited!(
                    self.dev,
                    "sks: could not persist machine-secret clear epoch {}: {:?}\n",
                    gen,
                    e
                );
            }
        }
        dev_info_ratelimited!(
            self.dev,
            "sks: machine-secret cleared (generation={}, rotate_keybag={}, rotate_refkey={})\n",
            gen,
            u8::from(rotate_keybag),
            u8::from(rotate_refkey)
        );
        Ok(gen)
    }

    /// Re-initializes the machine identity keybag and ref-key after stale or
    /// rejected on-disk state has been moved aside by userspace.
    ///
    /// Refuses with `EEXIST` if `aurora-sep-keybag.bin` is still present on
    /// disk so an active identity keybag is never overwritten or orphaned.
    pub(crate) fn refkey_reinit_machine(&self) -> Result<()> {
        if self.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        if self.keystore_only.load(Relaxed) || !self.xart_writable() {
            return Err(EROFS);
        }
        self.wait_for_trusted_ready()?;
        if self.sks_health_check(c"sep-key reinit").is_none() {
            return Err(EIO);
        }

        let _bag = self.key_bag_lock.lock();
        reinit_require_absent(keybag::read(keybag::Slot::Identity))?;

        // Reset all stale in-memory state before provisioning fresh material.
        *self.machine_refkey.lock() = None;
        *self.identity_keybag.lock() = None;
        self.keybag_designated.store(false, Relaxed);
        *self.enrol_material.lock() = None;
        *self.host_store.lock() = None;
        let new_host_store = crate::store::Store::open().ok();
        *self.host_store.lock() = new_host_store;
        *self.machine_secret_epoch.lock() = MachineSecretEpoch::new();
        *self.bio_index.lock() = crate::bio::IdentityIndex::new();
        *self.persistent_attempts.lock() = crate::userbag::PersistentAttempts::new();
        crate::diag::trusted(crate::diag::Trusted::Unknown);

        // Use a dedicated bounded KeybagReinitWindow so xart_guard=1 admits
        // the fresh identity keybag's kind-4 setup writes even if a prior
        // SEP_KEY_DERIVE probe already consumed WINDOW_STARTED.
        let mut reinit_window = crate::xart_guard::KeybagReinitWindow::open(20_000);
        if !self.sks_provision_identity_keybag_for_reinit(&mut reinit_window) {
            crate::diag::keybag(crate::diag::Keybag::Failed);
            dev_err_ratelimited!(
                self.dev,
                "sks: machine reinit failed to provision fresh identity keybag\n"
            );
            return Err(EIO);
        }
        crate::diag::keybag(crate::diag::Keybag::Present);

        let stored = self.read_identity_keybag()?;
        let (handle, _uuid) = self.sks_recover_result(&stored)?;
        let mint = self.sks_machine_refkey_inner(handle, stored.secret(), true);
        drop(reinit_window);
        let _ = self.sks_send(self.sks_req_unload_keybag(handle));
        mint?;

        dev_info_ratelimited!(
            self.dev,
            "sks: machine identity keybag and ref-key re-initialized\n"
        );
        Ok(())
    }

    /// `/dev/sep-key` unseal of `sealed` (from `refkey_seal::ecies_seal` to
    /// this key's public point), checked against the credential context `acm`
    /// when one is given, as `user_key_sign` is. The enclave refuses its own
    /// decrypt (`oecd`) for every key with an access-control list, so, as on
    /// macOS, it does only the key exchange (`ock`, which a biometric list
    /// constrains like the signature) and the AES-GCM decrypt runs here.
    /// `EKEYREJECTED` when the enclave refuses (a record from elsewhere, or a
    /// list `acm` does not satisfy), `EBADMSG` for a blob sealed to another
    /// key or modified.
    pub(crate) fn user_key_unseal(
        &self,
        blob: &[u8],
        sealed: &[u8],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        let eph = refkey_seal::sealed_ephemeral(sealed)?;
        let shared = crate::Secret(self.with_identity_bag(|handle, _secret| self.sks_refkey_key_exchange(handle, blob, eph, acm))?);
        refkey_seal::ecies_open_with_shared(&shared, sealed)
    }

    /// Self-test only: one ref-key operation `op` with data `d` (under the
    /// key `field`) on the key in `blob`, with an optional credential
    /// context. Returns the enclave's status and, when it is 0, the record the
    /// reply carries.
    pub(crate) fn user_key_raw_op(
        &self,
        blob: &[u8],
        op: &[u8],
        field: &[u8],
        d: &[u8],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<(i32, KVec<u8>)> {
        use crate::der::RefKeyValue as RV;
        Self::refkey_pub(blob).ok_or(EINVAL)?;
        self.with_identity_bag(|handle, _secret| {
            let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
            if let Some(acm) = acm {
                items.push((b"acmh", RV::Octets(acm)), GFP_KERNEL)?;
            }
            items.push((field, RV::Octets(d)), GFP_KERNEL)?;
            items.push((b"o", RV::Utf8(op)), GFP_KERNEL)?;
            items.push((b"rk", RV::Der(blob)), GFP_KERNEL)?;
            let der = crate::der::encode_refkey_set(&items)?;
            let out = self.sks_send(self.sks_req_refkey(handle.value(), &der)).ok_or(EIO)?;
            let status = i32::from(out.reply.status);
            let mut owned: KVec<u8> = KVec::new();
            if status == 0 {
                if let Some(body) = self.sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out) {
                    let mut f = proto::FieldCursor::new(body);
                    if let (Some(0), Some(rec)) = (f.i32(), f.blob()) {
                        owned.extend_from_slice(rec, GFP_KERNEL)?;
                    }
                }
            }
            Ok((status, owned))
        })
    }

    /// Op `ock` (`pub` = the peer point) with an optional credential context
    /// (`acmh`): the ECDH shared X of the peer and the key. The enclave's
    /// status is kept in `last_key_status` like a signature's.
    fn sks_refkey_key_exchange(
        &self,
        handle: crate::sks::KeyBagHandle,
        refkey_blob: &[u8],
        peer: &[u8],
        acm: Option<&[u8; crate::scrd::SCRD_ACM_HANDLE_LEN]>,
    ) -> Result<KVec<u8>> {
        use crate::der::RefKeyValue as RV;
        let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
        items.push((b"o", RV::Utf8(b"ock")), GFP_KERNEL)?;
        items.push((b"pub", RV::Octets(peer)), GFP_KERNEL)?;
        items.push((b"rk", RV::Der(refkey_blob)), GFP_KERNEL)?;
        if let Some(acm) = acm {
            items.push((b"acmh", RV::Octets(acm)), GFP_KERNEL)?;
        }
        let der = crate::der::encode_refkey_set(&items)?;
        let Some(out) = self.sks_send(self.sks_req_refkey(handle.value(), &der)) else {
            self.last_key_status.store(i32::MIN as u32, Relaxed);
            return Err(EIO);
        };
        self.last_key_status.store(i32::from(out.reply.status) as u32, Relaxed);
        if out.reply.status != 0 {
            dev_info_refusal!(
                self.dev,
                "sks: ref-key key exchange refused by the enclave (status {}{})\n",
                out.reply.status,
                (if acm.is_some() { ", with a credential context" } else { "" })
            );
            return Err(EKEYREJECTED);
        }
        let body = self
            .sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out)
            .ok_or(EIO)?;
        let mut f = proto::FieldCursor::new(body);
        let (Some(0), Some(rec)) = (f.i32(), f.blob()) else {
            return Err(EIO);
        };
        // The record is the shared X as a DER OCTET STRING.
        let x = crate::der::octet_string_body(rec).filter(|x| x.len() == 32).ok_or(EIO)?;
        let mut owned: KVec<u8> = KVec::new();
        owned.extend_from_slice(x, GFP_KERNEL)?;
        Ok(owned)
    }

    /// Enclave ECIES-decrypt (o = "oecd"); takes the ephemeral from the front of `d`.
    fn sks_refkey_unseal(
        &self,
        handle: crate::sks::KeyBagHandle,
        refkey_blob: &[u8],
        sealed: &[u8],
    ) -> Option<KVec<u8>> {
        use crate::der::RefKeyValue as RV;
        let mut items: KVec<(&[u8], RV<'_>)> = KVec::new();
        items.push((b"o", RV::Utf8(b"oecd")), GFP_KERNEL).ok()?;
        items.push((b"d", RV::Octets(sealed)), GFP_KERNEL).ok()?;
        items.push((b"rk", RV::Der(refkey_blob)), GFP_KERNEL).ok()?;
        let der = crate::der::encode_refkey_set(&items).ok()?;
        let out = self.sks_send(self.sks_req_refkey(handle.value(), &der))?;
        if out.reply.status != 0 {
            dev_info_refusal!(
                self.dev,
                "trusted-keys: ref-key unseal failed (status {})\n",
                out.reply.status
            );
            return None;
        }
        let body = self.sks_report_response(crate::sks::SKS_PERFORM_OP_NAME, &out)?;
        let mut f = proto::FieldCursor::new(body);
        match (f.i32(), f.blob()) {
            (Some(0), Some(rec)) => {
                let mut owned = KVec::new();
                owned.extend_from_slice(rec, GFP_KERNEL).ok()?;
                Some(owned)
            }
            _ => None,
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_refkey_target)]
mod target_tests {
    use super::*;

    #[test]
    fn user_designations_keep_their_bag_on_each_protocol() -> Result<()> {
        let old = profile::KeyStore::Sepos13 { cpx_encryption_mode: 2 };
        let identity = crate::sks::DesignateUser::new(crate::SBIO_PROBE_USER_ID)
            .ok_or(EINVAL)?.special_handle().value();
        for handle in [0, 7, -1, -(crate::sks::SKS_DESIGNATE_USER_MIN - 1)] {
            assert_eq!(refkey_target(old, handle)?, (identity, 3));
        }
        for handle in [-crate::sks::SKS_DESIGNATE_USER_MIN, -0x0100_03e8] {
            assert_eq!(refkey_target(old, handle)?, (handle, 3));
        }
        for handle in [0, 7, -1, -0x0100_03e8] {
            assert_eq!(refkey_target(profile::KeyStore::Variant5, handle)?,
                (handle, REFKEY_ENVELOPE_VERSION));
        }
        Ok(())
    }

    #[test]
    fn refkey_key_type_matches_key_store_generation() {
        let sepos13 = profile::KeyStore::Sepos13 { cpx_encryption_mode: 2 };
        assert_eq!(refkey_key_type(sepos13), 4);
        assert_eq!(refkey_key_type(profile::KeyStore::Variant5), 5);
    }

    #[test]
    fn fde_user_bag_target_uses_offset_designation_on_both_key_stores() -> Result<()> {
        let sepos13 = profile::KeyStore::Sepos13 { cpx_encryption_mode: 2 };
        let user = crate::userbag::bag_designation(1000)?;
        let handle = user.special_handle().value();
        assert_eq!(handle, -((crate::userbag::USER_BAG_BASE + 1000) as i32));
        assert_ne!(handle, -crate::SBIO_PROBE_USER_ID);
        assert_eq!(refkey_target(sepos13, handle)?, (handle, 3));
        assert_eq!(
            refkey_target(profile::KeyStore::Variant5, handle)?,
            (handle, REFKEY_ENVELOPE_VERSION)
        );
        Ok(())
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_refkey_trusted)]
mod tests {
    use super::*;
    use kernel::sync::atomic::Atomic;

    #[test]
    fn validated_unlock_clears_refusal_without_setting_ready() {
        let state = Atomic::new(0i32);
        crate::diag::set_trusted_for_test(&state, crate::diag::Trusted::Refused(-8));
        assert_eq!(state.load(Relaxed) & 0xff, 2);
        assert_eq!((state.load(Relaxed) >> 8) as i8, -8);

        assert!(!record_identity_unlock_with(&[0; 19], || {
            crate::diag::clear_trusted_refusal_for_test(&state)
        }));
        assert_eq!(state.load(Relaxed) & 0xff, 2);
        assert_eq!((state.load(Relaxed) >> 8) as i8, -8);

        let mut bad_status = [0u8; 20];
        bad_status[0] = 1;
        assert!(!record_identity_unlock_with(&bad_status, || {
            crate::diag::clear_trusted_refusal_for_test(&state)
        }));
        assert_eq!(state.load(Relaxed) & 0xff, 2);

        assert!(record_identity_unlock_with(&[0; 20], || {
            crate::diag::clear_trusted_refusal_for_test(&state)
        }));
        assert_eq!(state.load(Relaxed), 0);

        crate::diag::set_trusted_for_test(&state, crate::diag::Trusted::Ready);
        assert_eq!(state.load(Relaxed), 1);
    }

    #[test]
    fn validated_unlock_preserves_ready() {
        let state = Atomic::new(0i32);
        crate::diag::set_trusted_for_test(&state, crate::diag::Trusted::Ready);
        assert!(record_identity_unlock_with(&[0; 20], || {
            crate::diag::clear_trusted_refusal_for_test(&state)
        }));
        assert_eq!(state.load(Relaxed), 1);
    }

    #[test]
    fn attest_der_enforces_readonly_allowlist_and_canonical_order() {
        let rk = [0x31u8, 0x02, 0x05, 0x00];
        let salt = [0xaa; 32];
        let data = [0x55; 16];

        // Allowed: committed UIK (2, 2) and committed DAK (9, 2).
        let uik_der = build_refkey_attest_der(ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED, &rk, &salt, &[])
            .unwrap();
        assert_eq!(uik_der[0], 0x31);
        assert!(uik_der.windows(4).any(|w| w == b"oska"));
        assert!(!uik_der.windows(4).any(|w| w == b"osko"));
        assert!(uik_der.windows(4).any(|w| w == b"salt"));

        let dak_der = build_refkey_attest_der(ATTEST_KEY_DAK, ATTEST_GEN_COMMITTED, &rk, &salt, &data)
            .unwrap();
        // Canonical sort places "d" before "o", "rk", "salt", "skg", "skt".
        let pos_o = dak_der.windows(3).position(|w| w == b"\x0c\x01o").unwrap();
        let pos_d = dak_der.windows(3).position(|w| w == b"\x0c\x01d").unwrap();
        let pos_rk = dak_der.windows(4).position(|w| w == b"\x0c\x02rk").unwrap();
        let pos_salt = dak_der.windows(6).position(|w| w == b"\x0c\x04salt").unwrap();
        let pos_skg = dak_der.windows(5).position(|w| w == b"\x0c\x03skg").unwrap();
        let pos_skt = dak_der.windows(5).position(|w| w == b"\x0c\x03skt").unwrap();
        assert!(pos_d < pos_o && pos_o < pos_rk && pos_rk < pos_salt && pos_salt < pos_skg && pos_skg < pos_skt);

        // Disallowed system key types (SIK=1, OIK=6, SDAK=10, 0, arbitrary).
        for bad_skt in [0u32, 1, 3, 6, 10, 255] {
            assert_eq!(
                build_refkey_attest_der(bad_skt, ATTEST_GEN_COMMITTED, &rk, &[], &[]).err(),
                Some(EINVAL)
            );
        }
        // Disallowed generations (none=1, proposed=3, 0, arbitrary).
        for bad_skg in [0u32, 1, 3, 4, 255] {
            assert_eq!(
                build_refkey_attest_der(ATTEST_KEY_UIK, bad_skg, &rk, &[], &[]).err(),
                Some(EINVAL)
            );
        }
        // Empty refkey and oversized salt/data refused.
        assert_eq!(build_refkey_attest_der(ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED, &[], &[], &[]).err(), Some(EINVAL));
        assert_eq!(
            build_refkey_attest_der(ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED, &rk, &[0; crate::key::ATTEST_SALT_MAX + 1], &[]).err(),
            Some(EINVAL)
        );
        assert_eq!(
            build_refkey_attest_der(ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED, &rk, &[], &[0; crate::key::ATTEST_DATA_MAX + 1]).err(),
            Some(EINVAL)
        );
    }

    #[test]
    fn syskey_pub_and_cert_der_enforce_readonly_allowlist_and_canonical_order() {
        let salt = [0x42u8; 32];

        for &(skt, skg) in &[
            (SYSKEY_SIK, SYSKEY_GEN_FACTORY),
            (ATTEST_KEY_UIK, ATTEST_GEN_COMMITTED),
            (SYSKEY_OIK, ATTEST_GEN_COMMITTED),
            (ATTEST_KEY_DAK, ATTEST_GEN_COMMITTED),
            (SYSKEY_SDAK, ATTEST_GEN_COMMITTED),
        ] {
            let pub_der = build_syskey_pub_der(skt, skg).unwrap();
            assert_eq!(pub_der[0], 0x31);
            assert_eq!(pub_der.len(), 34);
            let pos_o = pub_der.windows(3).position(|w| w == b"\x0c\x01o").unwrap();
            let pos_skg = pub_der.windows(5).position(|w| w == b"\x0c\x03skg").unwrap();
            let pos_skt = pub_der.windows(5).position(|w| w == b"\x0c\x03skt").unwrap();
            assert!(pos_o < pos_skg && pos_skg < pos_skt);
            assert!(pub_der.windows(5).any(|w| w == b"oskgp"));
            assert!(!pub_der.windows(4).any(|w| w == b"osko"));

            let cert_nosalt = build_syskey_cert_der(skt, skg, &[]).unwrap();
            assert_eq!(cert_nosalt[0], 0x31);
            assert_eq!(cert_nosalt.len(), 34);
            assert!(cert_nosalt.windows(5).any(|w| w == b"oskc2"));

            let cert_salt = build_syskey_cert_der(skt, skg, &salt).unwrap();
            assert_eq!(cert_salt[0], 0x31);
            assert_eq!(cert_salt.len(), 76);
            let c_o = cert_salt.windows(3).position(|w| w == b"\x0c\x01o").unwrap();
            let c_salt = cert_salt.windows(6).position(|w| w == b"\x0c\x04salt").unwrap();
            let c_skg = cert_salt.windows(5).position(|w| w == b"\x0c\x03skg").unwrap();
            let c_skt = cert_salt.windows(5).position(|w| w == b"\x0c\x03skt").unwrap();
            assert!(c_o < c_salt && c_salt < c_skg && c_skg < c_skt);
        }

        // Mismatched generations and proposed generation (3) are always refused.
        for &(bad_skt, bad_skg) in &[
            (0u32, 2u32),
            (SYSKEY_SIK, ATTEST_GEN_COMMITTED),
            (SYSKEY_SIK, 3),
            (ATTEST_KEY_UIK, SYSKEY_GEN_FACTORY),
            (ATTEST_KEY_UIK, 3),
            (SYSKEY_OIK, 3),
            (ATTEST_KEY_DAK, SYSKEY_GEN_FACTORY),
            (ATTEST_KEY_DAK, 3),
            (SYSKEY_SDAK, 3),
            (11, 2),
        ] {
            assert_eq!(build_syskey_pub_der(bad_skt, bad_skg).err(), Some(EINVAL));
            assert_eq!(build_syskey_cert_der(bad_skt, bad_skg, &[]).err(), Some(EINVAL));
        }

        // Oversized salt refused.
        assert_eq!(
            build_syskey_cert_der(
                ATTEST_KEY_UIK,
                ATTEST_GEN_COMMITTED,
                &[0u8; crate::key::ATTEST_SALT_MAX + 1],
            )
            .err(),
            Some(EINVAL)
        );
    }

    #[test]
    fn machine_secret_epoch_pins_post_clear_refkey_and_rejects_replayed_or_corrupt_blobs() {
        let mut epoch = MachineSecretEpoch::new();
        let old_hash = [0x11u8; crate::image::SHA256_LEN];
        let new_hash = [0x22u8; crate::image::SHA256_LEN];

        // Fresh unpinned epoch admits any valid ref-key hash.
        assert_eq!(epoch.generation(), 0);
        assert_eq!(epoch.admit_refkey_hash(&old_hash), Ok(()));

        // After clear, generation advances and only the newly minted hash is admitted.
        assert_eq!(epoch.advance(Some(new_hash)), 1);
        assert_eq!(epoch.admit_refkey_hash(&new_hash), Ok(()));
        assert_eq!(epoch.admit_refkey_hash(&old_hash), Err(EKEYREJECTED));

        // Round-trip encode/decode preserves generation and pinned hash.
        let encoded = epoch.encode();
        let decoded = MachineSecretEpoch::decode(&encoded).expect("valid epoch record");
        assert_eq!(decoded, epoch);
        assert_eq!(decoded.admit_refkey_hash(&new_hash), Ok(()));
        assert_eq!(decoded.admit_refkey_hash(&old_hash), Err(EKEYREJECTED));

        // Tampered CRC, magic, version, or truncated bytes fail closed.
        let mut tampered = encoded;
        tampered[25] ^= 0x01;
        assert_eq!(MachineSecretEpoch::decode(&tampered), Err(EIO));

        let mut bad_magic = encoded;
        bad_magic[0] ^= 0xff;
        assert_eq!(MachineSecretEpoch::decode(&bad_magic), Err(EIO));

        assert_eq!(MachineSecretEpoch::decode(&encoded[..20]), Err(EIO));

        // Corrupt state fails closed on every ref-key check.
        let corrupt = MachineSecretEpoch {
            generation: 1,
            pinned_refkey_hash: Some(new_hash),
            corrupt: true,
        };
        assert_eq!(corrupt.admit_refkey_hash(&new_hash), Err(EKEYREJECTED));
    }

    #[test]
    fn reinit_requires_absent_keybag_and_corrupt_state_classification() {
        // Present keybag must be refused with EEXIST so it is never overwritten.
        assert_eq!(
            reinit_require_absent(Ok(keybag::State::Present(keybag::StoredKeyBag::for_test()))),
            Err(EEXIST)
        );
        // Corrupt or unfinished keybag still on disk must also be moved aside first (EEXIST).
        assert_eq!(reinit_require_absent(Err(EINVAL)), Err(EEXIST));
        assert_eq!(reinit_require_absent(Err(EEXIST)), Err(EEXIST));
        assert_eq!(reinit_require_absent(Err(ENOTSYNC)), Err(EEXIST));
        // Unrelated I/O errors propagate as-is.
        assert_eq!(reinit_require_absent(Err(EIO)), Err(EIO));
        // Absent keybag allows reinit to proceed.
        assert_eq!(
            reinit_require_absent(Ok(keybag::State::Absent(keybag::NoStoredKeyBag::for_test()))),
            Ok(())
        );

        // Corrupt on-disk state classifies as EKEYREJECTED when SKS is healthy, else EIO.
        assert_eq!(classify_corrupt_state(true), EKEYREJECTED);
        assert_eq!(classify_corrupt_state(false), EIO);
    }
}
