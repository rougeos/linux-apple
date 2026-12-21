/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Apple Magic Keyboard with Touch ID (stac) USB/Bluetooth HID <-> SEP bridge.
 *
 * Transport interface connecting Apple Magic Keyboard with Touch ID
 * vendor HID interfaces (UsagePage 0xFF00, Usage 77, 'TACP' framing) to the
 * SEP trusted-accessory endpoint (`stac`) and `/dev/sep-bio`.
 *
 * Built in when CONFIG_APPLE_SEP_STAC_INTERFACE is enabled, so hid-apple and
 * apple-sep can link independently regardless of built-in vs module config.
 */
#ifndef _LINUX_APPLE_SEP_STAC_H
#define _LINUX_APPLE_SEP_STAC_H

#include <linux/errno.h>
#include <linux/input.h>
#include <linux/types.h>

/* Vendor & Product IDs for Apple Magic Keyboard with Touch ID (USB & BT). */
#define APPLE_STAC_HID_VENDOR_USB		0x05acU
#define APPLE_STAC_HID_VENDOR_BT		0x004cU

#define APPLE_STAC_HID_PID_MK_2021		0x029aU /* 666 */
#define APPLE_STAC_HID_PID_MK_NUMPAD_2021	0x029fU /* 671 */
#define APPLE_STAC_HID_PID_MK_2024		0x0321U /* 801 */
#define APPLE_STAC_HID_PID_MK_NUMPAD_2024	0x0322U /* 802 */

/* Vendor HID Touch ID collection UsagePage 0xFF00 (65280), Usage 77 (0x4D). */
#define APPLE_STAC_HID_USAGE_PAGE		0xff00U
#define APPLE_STAC_HID_USAGE			77U
#define APPLE_STAC_HID_USAGE_FULL		((APPLE_STAC_HID_USAGE_PAGE << 16) | APPLE_STAC_HID_USAGE)

/* 'TACP' framing constants and strict payload size bounds. */
#define APPLE_STAC_TACP_MAGIC			0x50434154U /* 'TACP' little-endian */
#define APPLE_STAC_PROTOCOL_VERSION_MIN		1U
#define APPLE_STAC_PUBKEY_LEN			65U /* Uncompressed P-256: 0x04 || X || Y */
#define APPLE_STAC_BOOT_NONCE_LEN		8U
#define APPLE_STAC_MAX_ATTESTATION_LEN		1536U
#define APPLE_STAC_MAX_CERT_LEN			2048U
#define APPLE_STAC_MAX_MANIFEST_LEN		2560U
#define APPLE_STAC_TACP_HDR_LEN			24U
#define APPLE_STAC_MAX_FRAME_LEN		(APPLE_STAC_TACP_HDR_LEN + APPLE_STAC_MAX_MANIFEST_LEN)

#define APPLE_STAC_KEY_ROLL_INTERVAL_MS		300000U
#define APPLE_STAC_TRANSFER_TIMEOUT_MS		10000U

enum apple_stac_tacp_msg {
	APPLE_STAC_MSG_ESTABLISH_PROTO		= 0x0001,
	APPLE_STAC_MSG_GET_PUBKEY		= 0x0002,
	APPLE_STAC_MSG_QUERY_PAIRING		= 0x0003,
	APPLE_STAC_MSG_QUERY_AUTH		= 0x0004,
	APPLE_STAC_MSG_GENERATE_KEYPAIR		= 0x0005,
	APPLE_STAC_MSG_PAIR			= 0x0006,
	APPLE_STAC_MSG_ATTESTATION		= 0x0007,
	APPLE_STAC_MSG_CERTIFICATE		= 0x0008,
	APPLE_STAC_MSG_MANIFEST			= 0x0009,
	APPLE_STAC_MSG_COMPUTE_SESSION_KEY	= 0x000a,
	APPLE_STAC_MSG_KEY_ROLL			= 0x000b,
	APPLE_STAC_MSG_BIO_TUNNEL		= 0x000c,
	APPLE_STAC_MSG_HIBERNATE_WAKE		= 0x000d,
};

enum apple_stac_session_state {
	APPLE_STAC_STATE_DETACHED		= 0,
	APPLE_STAC_STATE_ATTACHED		= 1,
	APPLE_STAC_STATE_PROTO_READY		= 2,
	APPLE_STAC_STATE_PUBKEY_READY		= 3,
	APPLE_STAC_STATE_PAIRED			= 4,
	APPLE_STAC_STATE_SESSION_ACTIVE		= 5,
	APPLE_STAC_STATE_SESSION_LOST		= 6,
};

enum apple_stac_event {
	APPLE_STAC_EVENT_ATTACH			= 1,
	APPLE_STAC_EVENT_DETACH			= 2,
	APPLE_STAC_EVENT_SESSION_ACTIVE		= 3,
	APPLE_STAC_EVENT_SESSION_LOST		= 4,
	APPLE_STAC_EVENT_WAKE_HIBERNATION	= 5,
};

struct apple_stac_tacp_header {
	u32 magic;
	u16 protocol_version;
	u16 msg_type;
	u32 seq;
	u64 boot_nonce;
	u16 payload_len;
	u16 flags;
};

struct apple_stac_hid_ops {
	int (*send_feature)(void *transport_ctx, u8 report_id,
			    const u8 *buf, size_t len);
	int (*get_feature)(void *transport_ctx, u8 report_id,
			   u8 *buf, size_t cap, size_t *out_len);
};

struct apple_stac_accessory;

static inline bool apple_stac_is_touchid_keyboard_id(u16 bus, u32 vendor,
						     u32 product)
{
	switch (bus) {
	case BUS_USB:
		if (vendor != APPLE_STAC_HID_VENDOR_USB)
			return false;
		break;
	case BUS_BLUETOOTH:
		if (vendor != APPLE_STAC_HID_VENDOR_BT &&
		    vendor != APPLE_STAC_HID_VENDOR_USB)
			return false;
		break;
	default:
		return false;
	}

	switch (product) {
	case APPLE_STAC_HID_PID_MK_2021:
	case APPLE_STAC_HID_PID_MK_NUMPAD_2021:
	case APPLE_STAC_HID_PID_MK_2024:
	case APPLE_STAC_HID_PID_MK_NUMPAD_2024:
		return true;
	default:
		return false;
	}
}

#if IS_ENABLED(CONFIG_APPLE_SEP_STAC_INTERFACE)
int apple_stac_validate_p256_pubkey(const u8 *key, size_t len);
size_t apple_stac_max_payload_for_msg(u16 msg_type);
int apple_stac_frame_encode(const struct apple_stac_tacp_header *hdr,
			    const u8 *payload, u8 *out, size_t out_cap,
			    size_t *out_len);
int apple_stac_frame_decode(const u8 *raw, size_t raw_len,
			    struct apple_stac_tacp_header *hdr,
			    const u8 **payload_out);

struct apple_stac_accessory *
apple_sep_stac_attach(u16 bus, u32 vendor, u32 product, u8 feature_report_id,
		      void *transport_ctx,
		      const struct apple_stac_hid_ops *ops);
void apple_sep_stac_detach(struct apple_stac_accessory *acc);
int apple_sep_stac_rx_input_report(struct apple_stac_accessory *acc,
				   u8 report_id, const u8 *raw,
				   size_t raw_len);
int apple_sep_stac_transact(struct apple_stac_accessory *acc, u16 msg_type,
			    u16 flags, const u8 *payload, size_t payload_len,
			    u8 *resp_buf, size_t resp_cap, size_t *resp_len);
int apple_sep_stac_trigger_key_roll(struct apple_stac_accessory *acc);
int apple_sep_stac_handle_wake(struct apple_stac_accessory *acc,
			       bool from_hibernation);
enum apple_stac_session_state
apple_sep_stac_session_state(struct apple_stac_accessory *acc);
u32 apple_sep_stac_key_roll_count(struct apple_stac_accessory *acc);
bool apple_sep_stac_accessory_attached(void);
bool apple_sep_stac_sep_available(void);
#else
static inline int apple_stac_validate_p256_pubkey(const u8 *key, size_t len)
{
	return -EOPNOTSUPP;
}

static inline size_t apple_stac_max_payload_for_msg(u16 msg_type)
{
	return 0;
}

static inline int apple_stac_frame_encode(const struct apple_stac_tacp_header *hdr,
					  const u8 *payload, u8 *out,
					  size_t out_cap, size_t *out_len)
{
	return -EOPNOTSUPP;
}

static inline int apple_stac_frame_decode(const u8 *raw, size_t raw_len,
					  struct apple_stac_tacp_header *hdr,
					  const u8 **payload_out)
{
	return -EOPNOTSUPP;
}

static inline struct apple_stac_accessory *
apple_sep_stac_attach(u16 bus, u32 vendor, u32 product, u8 feature_report_id,
		      void *transport_ctx,
		      const struct apple_stac_hid_ops *ops)
{
	return ERR_PTR(-ENODEV);
}

static inline void apple_sep_stac_detach(struct apple_stac_accessory *acc)
{
}

static inline int apple_sep_stac_rx_input_report(struct apple_stac_accessory *acc,
						 u8 report_id, const u8 *raw,
						 size_t raw_len)
{
	return -ENODEV;
}

static inline int apple_sep_stac_transact(struct apple_stac_accessory *acc,
					  u16 msg_type, u16 flags,
					  const u8 *payload, size_t payload_len,
					  u8 *resp_buf, size_t resp_cap,
					  size_t *resp_len)
{
	return -ENODEV;
}

static inline int apple_sep_stac_trigger_key_roll(struct apple_stac_accessory *acc)
{
	return -ENODEV;
}

static inline int apple_sep_stac_handle_wake(struct apple_stac_accessory *acc,
					     bool from_hibernation)
{
	return -ENODEV;
}

static inline enum apple_stac_session_state
apple_sep_stac_session_state(struct apple_stac_accessory *acc)
{
	return APPLE_STAC_STATE_DETACHED;
}

static inline u32 apple_sep_stac_key_roll_count(struct apple_stac_accessory *acc)
{
	return 0;
}

static inline bool apple_sep_stac_accessory_attached(void)
{
	return false;
}

static inline bool apple_sep_stac_sep_available(void)
{
	return false;
}
#endif

#endif /* _LINUX_APPLE_SEP_STAC_H */
