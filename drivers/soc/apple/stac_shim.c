// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Built-in bridge between Apple Magic Keyboard with Touch ID HID interfaces
 * (UsagePage 0xFF00, Usage 77, 'TACP' framing) and the Apple SEP `stac`
 * endpoint driver (`drivers/soc/apple/stac.rs`).
 *
 * Lock ordering (strictly acyclic under CONFIG_PROVE_LOCKING):
 *   1. acc->life (rw_semaphore: read across transfers/key-roll/wake,
 *                 write only in apple_sep_stac_detach)
 *   2. acc->tx_lock (mutex: serializes sequential HID + SEP exchanges)
 *   3. stac_sep_reg_lock (rw_semaphore: protects SEP backend ops/ctx)
 *   4. stac_acc_list_lock (mutex: leaf, guards global active accessory slot)
 *   5. acc->rx_lock (spinlock, IRQ-safe leaf: guards pre-allocated RX ring
 *                    and session fields touched from HID raw_event context)
 *
 * All frame buffers are heap-allocated so kernel stack frames stay tiny.
 */
#include <linux/apple-sep-stac.h>
#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "shim.h"

#define STAC_RX_RING_SLOTS	4U
#define STAC_RX_WAIT_MS		2000U

struct stac_rx_slot {
	u8 *data;
	size_t len;
	u8 report_id;
	bool valid;
};

struct apple_stac_accessory {
	refcount_t refs;
	struct rw_semaphore life;
	struct mutex tx_lock;
	spinlock_t rx_lock;
	wait_queue_head_t rx_wq;
	atomic_t detaching;

	u16 bus;
	u32 vendor;
	u32 product;
	u8 feature_report_id;

	void *transport_ctx;
	struct apple_stac_hid_ops ops;

	enum apple_stac_session_state state;
	u32 tx_seq;
	u32 key_roll_gen;
	u64 boot_nonce;
	bool boot_nonce_valid;
	bool session_lost_pending;
	u8 peer_pubkey[APPLE_STAC_PUBKEY_LEN];
	bool peer_pubkey_valid;

	struct stac_rx_slot rx_slots[STAC_RX_RING_SLOTS];
	unsigned int rx_head;
	unsigned int rx_tail;
	unsigned int rx_count;

	struct delayed_work key_roll_work;
	struct work_struct event_work;
	u32 pending_event;
};

static DECLARE_RWSEM(stac_sep_reg_lock);
static struct sep_stac_ops stac_sep_ops;
static void *stac_sep_ctx;

static DEFINE_MUTEX(stac_acc_list_lock);
static struct apple_stac_accessory *stac_active_acc;

static void stac_notify_sep(enum apple_stac_event event, bool present)
{
	down_read(&stac_sep_reg_lock);
	if (stac_sep_ctx && stac_sep_ops.notify_event)
		stac_sep_ops.notify_event(stac_sep_ctx, (u32)event, present);
	up_read(&stac_sep_reg_lock);
}

static int stac_forward_to_sep(u16 opcode, const u8 *in, size_t in_len,
			       u8 *out, size_t out_cap, size_t *out_len)
{
	int ret = 0;

	if (out_len)
		*out_len = 0;

	down_read(&stac_sep_reg_lock);
	if (stac_sep_ctx && stac_sep_ops.available(stac_sep_ctx))
		ret = stac_sep_ops.transact(stac_sep_ctx, opcode, in, in_len,
					    out, out_cap, out_len);
	up_read(&stac_sep_reg_lock);
	return ret;
}

int sep_stac_register(void *context, const struct sep_stac_ops *ops)
{
	bool present;
	int ret = 0;

	if (!context || !ops || !ops->available || !ops->transact ||
	    !ops->notify_event)
		return -EINVAL;

	down_write(&stac_sep_reg_lock);
	if (stac_sep_ctx) {
		ret = -EBUSY;
	} else {
		stac_sep_ops = *ops;
		stac_sep_ctx = context;
	}
	up_write(&stac_sep_reg_lock);

	if (ret)
		return ret;

	/* Notify SEP if a Magic Keyboard Touch ID interface attached first. */
	mutex_lock(&stac_acc_list_lock);
	present = stac_active_acc != NULL;
	mutex_unlock(&stac_acc_list_lock);
	if (present)
		stac_notify_sep(APPLE_STAC_EVENT_ATTACH, true);

	return 0;
}
EXPORT_SYMBOL_GPL(sep_stac_register);

void sep_stac_unregister(void *context)
{
	down_write(&stac_sep_reg_lock);
	if (stac_sep_ctx == context) {
		stac_sep_ctx = NULL;
		memzero_explicit(&stac_sep_ops, sizeof(stac_sep_ops));
	}
	up_write(&stac_sep_reg_lock);
}
EXPORT_SYMBOL_GPL(sep_stac_unregister);

bool apple_sep_stac_sep_available(void)
{
	bool avail = false;

	down_read(&stac_sep_reg_lock);
	if (stac_sep_ctx && stac_sep_ops.available)
		avail = stac_sep_ops.available(stac_sep_ctx);
	up_read(&stac_sep_reg_lock);
	return avail;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_sep_available);

bool apple_sep_stac_accessory_attached(void)
{
	bool attached;

	mutex_lock(&stac_acc_list_lock);
	attached = stac_active_acc != NULL;
	mutex_unlock(&stac_acc_list_lock);
	return attached;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_accessory_attached);

int apple_stac_validate_p256_pubkey(const u8 *key, size_t len)
{
	if (!key || len != APPLE_STAC_PUBKEY_LEN)
		return -EINVAL;
	if (key[0] != 0x04)
		return -EPROTO;
	/* Reject point-at-infinity / degenerate all-zero X or Y coordinates. */
	if (!memchr_inv(key + 1, 0, 32) || !memchr_inv(key + 33, 0, 32))
		return -EPROTO;
	return 0;
}
EXPORT_SYMBOL_GPL(apple_stac_validate_p256_pubkey);

size_t apple_stac_max_payload_for_msg(u16 msg_type)
{
	switch (msg_type) {
	case APPLE_STAC_MSG_ESTABLISH_PROTO:
		return 16;
	case APPLE_STAC_MSG_GET_PUBKEY:
	case APPLE_STAC_MSG_QUERY_PAIRING:
	case APPLE_STAC_MSG_GENERATE_KEYPAIR:
		return APPLE_STAC_PUBKEY_LEN;
	case APPLE_STAC_MSG_QUERY_AUTH:
	case APPLE_STAC_MSG_HIBERNATE_WAKE:
		return 64;
	case APPLE_STAC_MSG_COMPUTE_SESSION_KEY:
	case APPLE_STAC_MSG_KEY_ROLL:
		return 128;
	case APPLE_STAC_MSG_PAIR:
	case APPLE_STAC_MSG_ATTESTATION:
		return APPLE_STAC_MAX_ATTESTATION_LEN;
	case APPLE_STAC_MSG_CERTIFICATE:
		return APPLE_STAC_MAX_CERT_LEN;
	case APPLE_STAC_MSG_MANIFEST:
	case APPLE_STAC_MSG_BIO_TUNNEL:
		return APPLE_STAC_MAX_MANIFEST_LEN;
	default:
		return 0;
	}
}
EXPORT_SYMBOL_GPL(apple_stac_max_payload_for_msg);

static int stac_validate_msg_payload(u16 msg_type, const u8 *payload,
				     size_t payload_len)
{
	size_t max_len = apple_stac_max_payload_for_msg(msg_type);

	if (!max_len)
		return -EPROTO;
	if (payload_len > max_len)
		return -EMSGSIZE;
	if (payload_len && !payload)
		return -EINVAL;

	switch (msg_type) {
	case APPLE_STAC_MSG_GET_PUBKEY:
	case APPLE_STAC_MSG_GENERATE_KEYPAIR:
		/* Request may be empty; response carries an uncompressed P-256 key. */
		if (payload_len)
			return apple_stac_validate_p256_pubkey(payload, payload_len);
		break;
	case APPLE_STAC_MSG_PAIR:
		/* Request carries >= 65-byte ephemeral P-256 pubkey; empty ACK allowed. */
		if (payload_len) {
			if (payload_len < APPLE_STAC_PUBKEY_LEN)
				return -EPROTO;
			return apple_stac_validate_p256_pubkey(payload,
							       APPLE_STAC_PUBKEY_LEN);
		}
		break;
	default:
		break;
	}
	return 0;
}

int apple_stac_frame_encode(const struct apple_stac_tacp_header *hdr,
			    const u8 *payload, u8 *out, size_t out_cap,
			    size_t *out_len)
{
	size_t total;
	int ret;

	if (!hdr || !out || !out_len)
		return -EINVAL;
	if (hdr->magic != APPLE_STAC_TACP_MAGIC)
		return -EPROTO;
	if (hdr->protocol_version < APPLE_STAC_PROTOCOL_VERSION_MIN)
		return -EPROTO;

	ret = stac_validate_msg_payload(hdr->msg_type, payload,
					hdr->payload_len);
	if (ret)
		return ret;

	total = APPLE_STAC_TACP_HDR_LEN + (size_t)hdr->payload_len;
	if (total > APPLE_STAC_MAX_FRAME_LEN || total > out_cap)
		return -EMSGSIZE;

	put_unaligned_le32(hdr->magic, out + 0);
	put_unaligned_le16(hdr->protocol_version, out + 4);
	put_unaligned_le16(hdr->msg_type, out + 6);
	put_unaligned_le32(hdr->seq, out + 8);
	put_unaligned_le64(hdr->boot_nonce, out + 12);
	put_unaligned_le16(hdr->payload_len, out + 20);
	put_unaligned_le16(hdr->flags, out + 22);

	if (hdr->payload_len)
		memcpy(out + APPLE_STAC_TACP_HDR_LEN, payload, hdr->payload_len);

	*out_len = total;
	return 0;
}
EXPORT_SYMBOL_GPL(apple_stac_frame_encode);

int apple_stac_frame_decode(const u8 *raw, size_t raw_len,
			    struct apple_stac_tacp_header *hdr,
			    const u8 **payload_out)
{
	struct apple_stac_tacp_header h;
	const u8 *payload;
	int ret;

	if (!raw || !hdr)
		return -EINVAL;
	if (raw_len < APPLE_STAC_TACP_HDR_LEN)
		return -EPROTO;
	if (raw_len > APPLE_STAC_MAX_FRAME_LEN)
		return -EMSGSIZE;

	h.magic = get_unaligned_le32(raw + 0);
	h.protocol_version = get_unaligned_le16(raw + 4);
	h.msg_type = get_unaligned_le16(raw + 6);
	h.seq = get_unaligned_le32(raw + 8);
	h.boot_nonce = get_unaligned_le64(raw + 12);
	h.payload_len = get_unaligned_le16(raw + 20);
	h.flags = get_unaligned_le16(raw + 22);

	if (h.magic != APPLE_STAC_TACP_MAGIC)
		return -EPROTO;
	if (h.protocol_version < APPLE_STAC_PROTOCOL_VERSION_MIN)
		return -EPROTO;
	if (APPLE_STAC_TACP_HDR_LEN + (size_t)h.payload_len != raw_len)
		return -EPROTO;

	payload = h.payload_len ? (raw + APPLE_STAC_TACP_HDR_LEN) : NULL;
	ret = stac_validate_msg_payload(h.msg_type, payload, h.payload_len);
	if (ret)
		return ret;

	*hdr = h;
	if (payload_out)
		*payload_out = payload;
	return 0;
}
EXPORT_SYMBOL_GPL(apple_stac_frame_decode);

static void apple_stac_acc_put(struct apple_stac_accessory *acc)
{
	unsigned int i;

	if (!refcount_dec_and_test(&acc->refs))
		return;

	for (i = 0; i < STAC_RX_RING_SLOTS; i++) {
		kfree_sensitive(acc->rx_slots[i].data);
		acc->rx_slots[i].data = NULL;
	}
	memzero_explicit(acc->peer_pubkey, sizeof(acc->peer_pubkey));
	mutex_destroy(&acc->tx_lock);
	kfree_sensitive(acc);
}

static void stac_event_work_fn(struct work_struct *work)
{
	struct apple_stac_accessory *acc =
		container_of(work, struct apple_stac_accessory, event_work);
	unsigned long flags;
	u32 ev;

	if (atomic_read(&acc->detaching))
		return;

	spin_lock_irqsave(&acc->rx_lock, flags);
	ev = acc->pending_event;
	acc->pending_event = 0;
	spin_unlock_irqrestore(&acc->rx_lock, flags);

	if (ev)
		stac_notify_sep((enum apple_stac_event)ev,
				ev != APPLE_STAC_EVENT_DETACH);
}

static void stac_key_roll_work_fn(struct work_struct *work)
{
	struct apple_stac_accessory *acc =
		container_of(to_delayed_work(work), struct apple_stac_accessory,
			     key_roll_work);

	if (atomic_read(&acc->detaching))
		return;

	apple_sep_stac_trigger_key_roll(acc);
}

struct apple_stac_accessory *
apple_sep_stac_attach(u16 bus, u32 vendor, u32 product, u8 feature_report_id,
		      void *transport_ctx,
		      const struct apple_stac_hid_ops *ops)
{
	struct apple_stac_accessory *acc;
	unsigned int i;

	if (!apple_stac_is_touchid_keyboard_id(bus, vendor, product))
		return ERR_PTR(-ENODEV);
	if (!transport_ctx || !ops || !ops->send_feature)
		return ERR_PTR(-EINVAL);

	acc = kzalloc(sizeof(*acc), GFP_KERNEL);
	if (!acc)
		return ERR_PTR(-ENOMEM);

	refcount_set(&acc->refs, 1);
	init_rwsem(&acc->life);
	mutex_init(&acc->tx_lock);
	spin_lock_init(&acc->rx_lock);
	init_waitqueue_head(&acc->rx_wq);
	atomic_set(&acc->detaching, 0);

	acc->bus = bus;
	acc->vendor = vendor;
	acc->product = product;
	acc->feature_report_id = feature_report_id;
	acc->transport_ctx = transport_ctx;
	acc->ops = *ops;
	acc->state = APPLE_STAC_STATE_ATTACHED;
	INIT_DELAYED_WORK(&acc->key_roll_work, stac_key_roll_work_fn);
	INIT_WORK(&acc->event_work, stac_event_work_fn);

	for (i = 0; i < STAC_RX_RING_SLOTS; i++) {
		acc->rx_slots[i].data = kzalloc(APPLE_STAC_MAX_FRAME_LEN,
						GFP_KERNEL);
		if (!acc->rx_slots[i].data) {
			apple_stac_acc_put(acc);
			return ERR_PTR(-ENOMEM);
		}
	}

	mutex_lock(&stac_acc_list_lock);
	if (stac_active_acc) {
		mutex_unlock(&stac_acc_list_lock);
		apple_stac_acc_put(acc);
		return ERR_PTR(-EBUSY);
	}
	stac_active_acc = acc;
	mutex_unlock(&stac_acc_list_lock);

	stac_notify_sep(APPLE_STAC_EVENT_ATTACH, true);
	return acc;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_attach);

void apple_sep_stac_detach(struct apple_stac_accessory *acc)
{
	unsigned long flags;
	unsigned int i;

	if (!acc)
		return;

	/* Wake any sleeping transfer waiter immediately before write-locking. */
	atomic_set(&acc->detaching, 1);
	wake_up_all(&acc->rx_wq);

	mutex_lock(&stac_acc_list_lock);
	if (stac_active_acc == acc)
		stac_active_acc = NULL;
	mutex_unlock(&stac_acc_list_lock);

	/* Drain every in-flight HID/SEP transaction on this accessory. */
	down_write(&acc->life);
	acc->transport_ctx = NULL;
	memzero_explicit(&acc->ops, sizeof(acc->ops));
	spin_lock_irqsave(&acc->rx_lock, flags);
	acc->state = APPLE_STAC_STATE_DETACHED;
	acc->boot_nonce = 0;
	acc->boot_nonce_valid = false;
	acc->session_lost_pending = false;
	acc->peer_pubkey_valid = false;
	memzero_explicit(acc->peer_pubkey, sizeof(acc->peer_pubkey));
	acc->rx_head = 0;
	acc->rx_tail = 0;
	acc->rx_count = 0;
	for (i = 0; i < STAC_RX_RING_SLOTS; i++) {
		acc->rx_slots[i].valid = false;
		acc->rx_slots[i].len = 0;
	}
	spin_unlock_irqrestore(&acc->rx_lock, flags);
	up_write(&acc->life);

	/* Safe after up_write(&acc->life): workers observe detaching and exit. */
	cancel_delayed_work_sync(&acc->key_roll_work);
	cancel_work_sync(&acc->event_work);

	stac_notify_sep(APPLE_STAC_EVENT_DETACH, false);
	apple_stac_acc_put(acc);
}
EXPORT_SYMBOL_GPL(apple_sep_stac_detach);

/*
 * Process an incoming HID input report from the Touch ID vendor interface.
 * May be called from atomic/interrupt context (USB HID raw_event): never
 * sleeps and never allocates memory.
 */
int apple_sep_stac_rx_input_report(struct apple_stac_accessory *acc,
				   u8 report_id, const u8 *raw,
				   size_t raw_len)
{
	struct apple_stac_tacp_header hdr;
	const u8 *frame = raw;
	size_t frame_len = raw_len;
	unsigned long flags;
	bool session_lost = false;
	struct stac_rx_slot *slot;
	int ret;

	if (!acc || !raw || !raw_len)
		return -EINVAL;
	if (atomic_read(&acc->detaching))
		return -ENODEV;

	/* Strip optional leading Linux HID report ID byte if present. */
	if (frame_len > APPLE_STAC_TACP_HDR_LEN && frame[0] == report_id &&
	    get_unaligned_le32(frame + 1) == APPLE_STAC_TACP_MAGIC) {
		frame++;
		frame_len--;
	}

	ret = apple_stac_frame_decode(frame, frame_len, &hdr, NULL);
	if (ret)
		return ret;

	spin_lock_irqsave(&acc->rx_lock, flags);
	if (atomic_read(&acc->detaching)) {
		spin_unlock_irqrestore(&acc->rx_lock, flags);
		return -ENODEV;
	}

	/* Detect lost secure session if the accessory boot nonce changed. */
	if (hdr.boot_nonce && acc->boot_nonce_valid &&
	    hdr.boot_nonce != acc->boot_nonce) {
		acc->state = APPLE_STAC_STATE_SESSION_LOST;
		acc->session_lost_pending = true;
		acc->boot_nonce = hdr.boot_nonce;
		acc->peer_pubkey_valid = false;
		memzero_explicit(acc->peer_pubkey, sizeof(acc->peer_pubkey));
		acc->pending_event = APPLE_STAC_EVENT_SESSION_LOST;
		session_lost = true;
	} else {
		if (acc->rx_count >= STAC_RX_RING_SLOTS) {
			spin_unlock_irqrestore(&acc->rx_lock, flags);
			return -ENOSPC;
		}
		slot = &acc->rx_slots[acc->rx_tail];
		memcpy(slot->data, frame, frame_len);
		slot->len = frame_len;
		slot->report_id = report_id;
		slot->valid = true;
		acc->rx_tail = (acc->rx_tail + 1) % STAC_RX_RING_SLOTS;
		acc->rx_count++;
	}
	spin_unlock_irqrestore(&acc->rx_lock, flags);

	wake_up_all(&acc->rx_wq);
	if (session_lost) {
		schedule_work(&acc->event_work);
		return -ECONNRESET;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_rx_input_report);

static bool stac_rx_has_event_or_detaching(struct apple_stac_accessory *acc)
{
	unsigned long flags;
	bool ready;

	if (atomic_read(&acc->detaching))
		return true;

	spin_lock_irqsave(&acc->rx_lock, flags);
	ready = acc->rx_count > 0 || acc->session_lost_pending;
	spin_unlock_irqrestore(&acc->rx_lock, flags);
	return ready;
}

static int stac_dequeue_rx(struct apple_stac_accessory *acc, u8 *buf,
			   size_t cap, size_t *out_len)
{
	unsigned long flags;
	struct stac_rx_slot *slot;
	size_t len;

	spin_lock_irqsave(&acc->rx_lock, flags);
	if (atomic_read(&acc->detaching)) {
		spin_unlock_irqrestore(&acc->rx_lock, flags);
		return -ENODEV;
	}
	if (acc->session_lost_pending) {
		acc->session_lost_pending = false;
		spin_unlock_irqrestore(&acc->rx_lock, flags);
		return -ECONNRESET;
	}
	if (!acc->rx_count) {
		spin_unlock_irqrestore(&acc->rx_lock, flags);
		return -EAGAIN;
	}
	slot = &acc->rx_slots[acc->rx_head];
	len = slot->len;
	if (len > cap) {
		spin_unlock_irqrestore(&acc->rx_lock, flags);
		return -EMSGSIZE;
	}
	memcpy(buf, slot->data, len);
	memzero_explicit(slot->data, len);
	slot->valid = false;
	slot->len = 0;
	acc->rx_head = (acc->rx_head + 1) % STAC_RX_RING_SLOTS;
	acc->rx_count--;
	spin_unlock_irqrestore(&acc->rx_lock, flags);

	*out_len = len;
	return 0;
}

static void stac_advance_session_locked(struct apple_stac_accessory *acc,
					const struct apple_stac_tacp_header *resp_hdr,
					const u8 *resp_payload,
					bool *arm_key_roll,
					enum apple_stac_event *sep_event)
{
	unsigned long flags;

	*arm_key_roll = false;
	*sep_event = 0;

	spin_lock_irqsave(&acc->rx_lock, flags);
	if (resp_hdr->boot_nonce && !acc->boot_nonce_valid) {
		acc->boot_nonce = resp_hdr->boot_nonce;
		acc->boot_nonce_valid = true;
	}

	switch (resp_hdr->msg_type) {
	case APPLE_STAC_MSG_ESTABLISH_PROTO:
		acc->state = APPLE_STAC_STATE_PROTO_READY;
		break;
	case APPLE_STAC_MSG_GET_PUBKEY:
		if (resp_hdr->payload_len == APPLE_STAC_PUBKEY_LEN && resp_payload) {
			memcpy(acc->peer_pubkey, resp_payload,
			       APPLE_STAC_PUBKEY_LEN);
			acc->peer_pubkey_valid = true;
		}
		acc->state = APPLE_STAC_STATE_PUBKEY_READY;
		break;
	case APPLE_STAC_MSG_PAIR:
	case APPLE_STAC_MSG_MANIFEST:
		acc->state = APPLE_STAC_STATE_PAIRED;
		break;
	case APPLE_STAC_MSG_COMPUTE_SESSION_KEY:
		acc->state = APPLE_STAC_STATE_SESSION_ACTIVE;
		*arm_key_roll = true;
		*sep_event = APPLE_STAC_EVENT_SESSION_ACTIVE;
		break;
	case APPLE_STAC_MSG_KEY_ROLL:
		acc->key_roll_gen++;
		if (acc->state == APPLE_STAC_STATE_SESSION_ACTIVE)
			*arm_key_roll = true;
		break;
	case APPLE_STAC_MSG_HIBERNATE_WAKE:
		acc->state = APPLE_STAC_STATE_PROTO_READY;
		*sep_event = APPLE_STAC_EVENT_WAKE_HIBERNATION;
		break;
	default:
		break;
	}
	spin_unlock_irqrestore(&acc->rx_lock, flags);
}

int apple_sep_stac_transact(struct apple_stac_accessory *acc, u16 msg_type,
			    u16 flags, const u8 *payload, size_t payload_len,
			    u8 *resp_buf, size_t resp_cap, size_t *resp_len)
{
	struct apple_stac_tacp_header tx_hdr;
	struct apple_stac_tacp_header rx_hdr;
	const u8 *rx_payload = NULL;
	u8 *tx_frame = NULL;
	u8 *rx_frame = NULL;
	u8 *sep_reply = NULL;
	size_t tx_len = 0;
	size_t rx_len = 0;
	size_t sep_reply_len = 0;
	bool arm_key_roll = false;
	enum apple_stac_event sep_event = 0;
	unsigned long rx_flags;
	long waited;
	int ret;

	if (!acc)
		return -EINVAL;
	if (payload_len > U16_MAX)
		return -EMSGSIZE;

	down_read(&acc->life);
	if (atomic_read(&acc->detaching) || !acc->transport_ctx ||
	    !acc->ops.send_feature) {
		ret = -ENODEV;
		goto out_life;
	}

	mutex_lock(&acc->tx_lock);
	if (atomic_read(&acc->detaching) || !acc->transport_ctx) {
		ret = -ENODEV;
		goto out_tx_lock;
	}

	tx_frame = kmalloc(APPLE_STAC_MAX_FRAME_LEN, GFP_KERNEL);
	rx_frame = kmalloc(APPLE_STAC_MAX_FRAME_LEN, GFP_KERNEL);
	if (!tx_frame || !rx_frame) {
		ret = -ENOMEM;
		goto out_free;
	}

	spin_lock_irqsave(&acc->rx_lock, rx_flags);
	if (msg_type == APPLE_STAC_MSG_ESTABLISH_PROTO)
		acc->session_lost_pending = false;
	tx_hdr.magic = APPLE_STAC_TACP_MAGIC;
	tx_hdr.protocol_version = APPLE_STAC_PROTOCOL_VERSION_MIN;
	tx_hdr.msg_type = msg_type;
	tx_hdr.seq = ++acc->tx_seq;
	tx_hdr.boot_nonce = acc->boot_nonce_valid ? acc->boot_nonce : 0;
	tx_hdr.payload_len = (u16)payload_len;
	tx_hdr.flags = flags;
	spin_unlock_irqrestore(&acc->rx_lock, rx_flags);

	ret = apple_stac_frame_encode(&tx_hdr, payload, tx_frame,
				      APPLE_STAC_MAX_FRAME_LEN, &tx_len);
	if (ret)
		goto out_free;

	/* Send feature report to the Magic Keyboard Touch ID HID interface. */
	ret = acc->ops.send_feature(acc->transport_ctx, acc->feature_report_id,
				    tx_frame, tx_len);
	if (ret < 0) {
		if (ret == -ECONNRESET) {
			spin_lock_irqsave(&acc->rx_lock, rx_flags);
			acc->session_lost_pending = false;
			spin_unlock_irqrestore(&acc->rx_lock, rx_flags);
		}
		goto out_free;
	}

	/* Wait for matching HID input report (or synchronous get_feature fallback). */
	ret = stac_dequeue_rx(acc, rx_frame, APPLE_STAC_MAX_FRAME_LEN, &rx_len);
	if (ret == -EAGAIN && acc->ops.get_feature) {
		size_t got = 0;

		ret = acc->ops.get_feature(acc->transport_ctx,
					   acc->feature_report_id, rx_frame,
					   APPLE_STAC_MAX_FRAME_LEN, &got);
		if (ret == 0 && got > 0) {
			rx_len = got;
		} else if (ret == 0) {
			ret = -EAGAIN;
		}
	}
	if (ret == -EAGAIN) {
		waited = wait_event_timeout(acc->rx_wq,
					    stac_rx_has_event_or_detaching(acc),
					    msecs_to_jiffies(STAC_RX_WAIT_MS));
		if (atomic_read(&acc->detaching)) {
			ret = -ENODEV;
			goto out_free;
		}
		if (!waited) {
			ret = -ETIMEDOUT;
			goto out_free;
		}
		ret = stac_dequeue_rx(acc, rx_frame, APPLE_STAC_MAX_FRAME_LEN,
				      &rx_len);
	}
	if (ret)
		goto out_free;

	ret = apple_stac_frame_decode(rx_frame, rx_len, &rx_hdr, &rx_payload);
	if (ret)
		goto out_free;

	/* Check boot-nonce session loss on synchronous get_feature path too. */
	spin_lock_irqsave(&acc->rx_lock, rx_flags);
	if (rx_hdr.boot_nonce && acc->boot_nonce_valid &&
	    rx_hdr.boot_nonce != acc->boot_nonce) {
		acc->state = APPLE_STAC_STATE_SESSION_LOST;
		acc->boot_nonce = rx_hdr.boot_nonce;
		acc->peer_pubkey_valid = false;
		memzero_explicit(acc->peer_pubkey, sizeof(acc->peer_pubkey));
		spin_unlock_irqrestore(&acc->rx_lock, rx_flags);
		stac_notify_sep(APPLE_STAC_EVENT_SESSION_LOST, true);
		ret = -ECONNRESET;
		goto out_free;
	}
	spin_unlock_irqrestore(&acc->rx_lock, rx_flags);

	/* Forward validated accessory 'TACP' frame to SEP `stac` if available. */
	sep_reply = kmalloc(APPLE_STAC_MAX_FRAME_LEN, GFP_KERNEL);
	if (!sep_reply) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = stac_forward_to_sep(SEP_STAC_OP_TACP_FORWARD, rx_frame, rx_len,
				  sep_reply, APPLE_STAC_MAX_FRAME_LEN,
				  &sep_reply_len);
	if (ret)
		goto out_free;

	stac_advance_session_locked(acc, &rx_hdr, rx_payload, &arm_key_roll,
				    &sep_event);

	if (resp_buf && resp_len) {
		if (rx_hdr.payload_len > resp_cap) {
			ret = -EMSGSIZE;
			goto out_free;
		}
		if (rx_hdr.payload_len && rx_payload)
			memcpy(resp_buf, rx_payload, rx_hdr.payload_len);
		*resp_len = rx_hdr.payload_len;
	} else if (resp_len) {
		*resp_len = rx_hdr.payload_len;
	}

	ret = 0;

out_free:
	kfree_sensitive(sep_reply);
	kfree_sensitive(rx_frame);
	kfree_sensitive(tx_frame);
out_tx_lock:
	mutex_unlock(&acc->tx_lock);
	if (!ret) {
		if (arm_key_roll && !atomic_read(&acc->detaching))
			mod_delayed_work(system_wq, &acc->key_roll_work,
					 msecs_to_jiffies(APPLE_STAC_KEY_ROLL_INTERVAL_MS));
		if (sep_event)
			stac_notify_sep(sep_event, true);
	}
out_life:
	up_read(&acc->life);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_transact);

int apple_sep_stac_trigger_key_roll(struct apple_stac_accessory *acc)
{
	u8 roll_req[4] = { 0x01, 0x00, 0x00, 0x00 };

	if (!acc)
		return -EINVAL;
	return apple_sep_stac_transact(acc, APPLE_STAC_MSG_KEY_ROLL, 0,
				       roll_req, sizeof(roll_req),
				       NULL, 0, NULL);
}
EXPORT_SYMBOL_GPL(apple_sep_stac_trigger_key_roll);

int apple_sep_stac_handle_wake(struct apple_stac_accessory *acc,
			       bool from_hibernation)
{
	unsigned long flags;
	int ret = 0;

	if (!acc)
		return -EINVAL;

	down_read(&acc->life);
	if (atomic_read(&acc->detaching) || !acc->transport_ctx) {
		ret = -ENODEV;
		goto out;
	}

	if (from_hibernation) {
		spin_lock_irqsave(&acc->rx_lock, flags);
		acc->state = APPLE_STAC_STATE_ATTACHED;
		acc->boot_nonce_valid = false;
		acc->boot_nonce = 0;
		acc->session_lost_pending = false;
		acc->peer_pubkey_valid = false;
		memzero_explicit(acc->peer_pubkey, sizeof(acc->peer_pubkey));
		spin_unlock_irqrestore(&acc->rx_lock, flags);

		stac_notify_sep(APPLE_STAC_EVENT_WAKE_HIBERNATION, true);
	}
out:
	up_read(&acc->life);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_handle_wake);

enum apple_stac_session_state
apple_sep_stac_session_state(struct apple_stac_accessory *acc)
{
	enum apple_stac_session_state st;
	unsigned long flags;

	if (!acc)
		return APPLE_STAC_STATE_DETACHED;

	spin_lock_irqsave(&acc->rx_lock, flags);
	st = acc->state;
	spin_unlock_irqrestore(&acc->rx_lock, flags);
	return st;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_session_state);

u32 apple_sep_stac_key_roll_count(struct apple_stac_accessory *acc)
{
	u32 count;
	unsigned long flags;

	if (!acc)
		return 0;

	spin_lock_irqsave(&acc->rx_lock, flags);
	count = acc->key_roll_gen;
	spin_unlock_irqrestore(&acc->rx_lock, flags);
	return count;
}
EXPORT_SYMBOL_GPL(apple_sep_stac_key_roll_count);

#if IS_BUILTIN(CONFIG_KUNIT) && IS_ENABLED(CONFIG_APPLE_SEP_KUNIT_TEST)
#include "stac_shim_test.c"
#endif
