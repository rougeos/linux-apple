// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple Magic Keyboard Touch ID (`stac`) HID <-> SEP
 * bridge (`stac_shim.c`). Included directly from `stac_shim.c`.
 *
 * Exercises:
 *  - VID/PID matching (all 4 Touch ID PIDs USB+BT, negative non-Touch-ID PIDs)
 *  - 'TACP' packet framing/deframing + strict size bounds (65 B P-256,
 *    1536 B attestation, 2048 B cert, 2560 B manifest)
 *  - Attach/detach lifecycle + probe-order-independent SEP registration
 *  - Full session lifecycle + SEP forwarding + periodic key roll
 *  - Boot-nonce change session-loss detection
 *  - Hibernation wake recovery -> SEP notification
 *  - Concurrent detach during an in-flight blocking transfer (lockdep + UAF)
 *  - Malformed input reports rejected safely in atomic (IRQ-disabled) context
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>

struct stac_mock_sep {
	bool available;
	int ret;
	int transact_calls;
	u16 last_opcode;
	size_t last_in_len;
	int event_calls;
	u32 last_event;
	bool last_present;
};

struct stac_mock_hid {
	struct apple_stac_accessory *acc;
	u64 boot_nonce;
	bool block_for_detach;
	bool inject_reply;
	bool send_called_after_detach;
	bool detached;
	struct completion tx_started;
	int send_calls;
	u8 reply_report_id;
};

static struct stac_mock_sep mock_sep;

static bool mock_sep_available(void *ctx)
{
	struct stac_mock_sep *s = ctx;

	return s->available;
}

static int mock_sep_transact(void *ctx, u16 opcode, const u8 *in, size_t in_len,
			     u8 *out, size_t out_cap, size_t *out_len)
{
	struct stac_mock_sep *s = ctx;

	s->transact_calls++;
	s->last_opcode = opcode;
	s->last_in_len = in_len;
	if (out_len)
		*out_len = 0;
	return s->ret;
}

static void mock_sep_notify(void *ctx, u32 event, bool present)
{
	struct stac_mock_sep *s = ctx;

	s->event_calls++;
	s->last_event = event;
	s->last_present = present;
}

static const struct sep_stac_ops mock_sep_ops = {
	.available = mock_sep_available,
	.transact = mock_sep_transact,
	.notify_event = mock_sep_notify,
};

static void fill_valid_p256_pubkey(u8 key[APPLE_STAC_PUBKEY_LEN], u8 seed)
{
	unsigned int i;

	key[0] = 0x04;
	for (i = 1; i < APPLE_STAC_PUBKEY_LEN; i++)
		key[i] = (u8)(seed + i);
}

static int mock_hid_send_feature(void *ctx, u8 report_id, const u8 *buf,
				 size_t len)
{
	struct stac_mock_hid *h = ctx;
	struct apple_stac_tacp_header req_hdr;
	struct apple_stac_tacp_header rsp_hdr;
	u8 *rsp_frame;
	u8 *rsp_payload = NULL;
	size_t rsp_len = 0;
	int ret;

	if (h->detached) {
		h->send_called_after_detach = true;
		return -ENODEV;
	}
	h->send_calls++;

	if (h->block_for_detach) {
		complete(&h->tx_started);
		return 0;
	}

	if (!h->inject_reply || !h->acc)
		return 0;

	ret = apple_stac_frame_decode(buf, len, &req_hdr, NULL);
	if (ret)
		return ret;

	rsp_frame = kmalloc(APPLE_STAC_MAX_FRAME_LEN + 1, GFP_KERNEL);
	if (!rsp_frame)
		return -ENOMEM;

	rsp_hdr = req_hdr;
	rsp_hdr.boot_nonce = h->boot_nonce;

	if (req_hdr.msg_type == APPLE_STAC_MSG_GET_PUBKEY) {
		rsp_payload = kmalloc(APPLE_STAC_PUBKEY_LEN, GFP_KERNEL);
		if (!rsp_payload) {
			kfree(rsp_frame);
			return -ENOMEM;
		}
		fill_valid_p256_pubkey(rsp_payload, 0x20);
		rsp_hdr.payload_len = APPLE_STAC_PUBKEY_LEN;
	} else {
		rsp_hdr.payload_len = 0;
	}

	rsp_frame[0] = h->reply_report_id;
	ret = apple_stac_frame_encode(&rsp_hdr, rsp_payload, rsp_frame + 1,
				      APPLE_STAC_MAX_FRAME_LEN, &rsp_len);
	if (!ret)
		ret = apple_sep_stac_rx_input_report(h->acc, h->reply_report_id,
						     rsp_frame, rsp_len + 1);

	kfree_sensitive(rsp_payload);
	kfree_sensitive(rsp_frame);
	return ret;
}

static const struct apple_stac_hid_ops mock_hid_ops = {
	.send_feature = mock_hid_send_feature,
};

static int stac_shim_test_init(struct kunit *test)
{
	memset(&mock_sep, 0, sizeof(mock_sep));
	mock_sep.available = true;
	if (sep_stac_register(&mock_sep, &mock_sep_ops))
		kunit_skip(test, "a real SEP stac backend is registered");
	return 0;
}

static void stac_shim_test_exit(struct kunit *test)
{
	struct apple_stac_accessory *dangling;

	mutex_lock(&stac_acc_list_lock);
	dangling = stac_active_acc;
	mutex_unlock(&stac_acc_list_lock);
	if (dangling)
		apple_sep_stac_detach(dangling);
	sep_stac_unregister(&mock_sep);
}

static void stac_hid_device_id_matching(struct kunit *test)
{
	static const u32 touchid_pids[] = {
		APPLE_STAC_HID_PID_MK_2021,        /* 666 = 0x029a */
		APPLE_STAC_HID_PID_MK_NUMPAD_2021, /* 671 = 0x029f */
		APPLE_STAC_HID_PID_MK_2024,        /* 801 = 0x0321 */
		APPLE_STAC_HID_PID_MK_NUMPAD_2024, /* 802 = 0x0322 */
	};
	unsigned int i;

	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_VENDOR_USB, 0x05acU);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_USAGE_PAGE, 0xff00U);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_USAGE, 77U);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_USAGE_FULL, 0xff00004dU);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_PID_MK_2021, 666U);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_PID_MK_NUMPAD_2021, 671U);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_PID_MK_2024, 801U);
	KUNIT_EXPECT_EQ(test, APPLE_STAC_HID_PID_MK_NUMPAD_2024, 802U);

	for (i = 0; i < ARRAY_SIZE(touchid_pids); i++) {
		KUNIT_EXPECT_TRUE(test,
			apple_stac_is_touchid_keyboard_id(BUS_USB,
							  APPLE_STAC_HID_VENDOR_USB,
							  touchid_pids[i]));
		KUNIT_EXPECT_TRUE(test,
			apple_stac_is_touchid_keyboard_id(BUS_BLUETOOTH,
							  APPLE_STAC_HID_VENDOR_BT,
							  touchid_pids[i]));
		KUNIT_EXPECT_TRUE(test,
			apple_stac_is_touchid_keyboard_id(BUS_BLUETOOTH,
							  APPLE_STAC_HID_VENDOR_USB,
							  touchid_pids[i]));
		/* Wrong bus or vendor must never match. */
		KUNIT_EXPECT_FALSE(test,
			apple_stac_is_touchid_keyboard_id(BUS_SPI,
							  APPLE_STAC_HID_VENDOR_USB,
							  touchid_pids[i]));
		KUNIT_EXPECT_FALSE(test,
			apple_stac_is_touchid_keyboard_id(BUS_USB, 0x1234,
							  touchid_pids[i]));
	}

	/* Non-Touch-ID Magic Keyboards (0x029c, 0x0320, 0x0267, 0x026c) must not match. */
	KUNIT_EXPECT_FALSE(test, apple_stac_is_touchid_keyboard_id(BUS_USB, 0x05ac, 0x029c));
	KUNIT_EXPECT_FALSE(test, apple_stac_is_touchid_keyboard_id(BUS_USB, 0x05ac, 0x0320));
	KUNIT_EXPECT_FALSE(test, apple_stac_is_touchid_keyboard_id(BUS_USB, 0x05ac, 0x0267));
	KUNIT_EXPECT_FALSE(test, apple_stac_is_touchid_keyboard_id(BUS_USB, 0x05ac, 0x026c));
}

static void stac_tacp_framing_and_bounds(struct kunit *test)
{
	struct apple_stac_tacp_header hdr = {
		.magic = APPLE_STAC_TACP_MAGIC,
		.protocol_version = 1,
		.msg_type = APPLE_STAC_MSG_MANIFEST,
		.seq = 42,
		.boot_nonce = 0x0102030405060708ULL,
		.payload_len = APPLE_STAC_MAX_MANIFEST_LEN,
		.flags = 0x0003,
	};
	struct apple_stac_tacp_header dec;
	const u8 *dec_payload = NULL;
	u8 pubkey[APPLE_STAC_PUBKEY_LEN];
	u8 *payload;
	u8 *frame;
	size_t encoded_len = 0;

	payload = kunit_kzalloc(test, APPLE_STAC_MAX_MANIFEST_LEN + 16, GFP_KERNEL);
	frame = kunit_kzalloc(test, APPLE_STAC_MAX_FRAME_LEN + 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	memset(payload, 0x5a, APPLE_STAC_MAX_MANIFEST_LEN + 16);

	/* Exact max manifest (2560 B) encodes and decodes cleanly. */
	KUNIT_ASSERT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		0);
	KUNIT_EXPECT_EQ(test, encoded_len, (size_t)APPLE_STAC_MAX_FRAME_LEN);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(frame), APPLE_STAC_TACP_MAGIC);
	KUNIT_ASSERT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len, &dec, &dec_payload),
		0);
	KUNIT_EXPECT_EQ(test, dec.magic, APPLE_STAC_TACP_MAGIC);
	KUNIT_EXPECT_EQ(test, dec.protocol_version, (u16)1);
	KUNIT_EXPECT_EQ(test, dec.msg_type, (u16)APPLE_STAC_MSG_MANIFEST);
	KUNIT_EXPECT_EQ(test, dec.seq, 42U);
	KUNIT_EXPECT_EQ(test, dec.boot_nonce, 0x0102030405060708ULL);
	KUNIT_EXPECT_EQ(test, dec.payload_len, (u16)APPLE_STAC_MAX_MANIFEST_LEN);
	KUNIT_EXPECT_PTR_NE(test, dec_payload, NULL);

	/* Oversized manifest (2561 B), cert (2049 B), attestation (1537 B) rejected. */
	hdr.payload_len = APPLE_STAC_MAX_MANIFEST_LEN + 1;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN + 16, &encoded_len),
		-EMSGSIZE);

	hdr.msg_type = APPLE_STAC_MSG_CERTIFICATE;
	hdr.payload_len = APPLE_STAC_MAX_CERT_LEN;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		0);
	hdr.payload_len = APPLE_STAC_MAX_CERT_LEN + 1;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		-EMSGSIZE);

	hdr.msg_type = APPLE_STAC_MSG_ATTESTATION;
	hdr.payload_len = APPLE_STAC_MAX_ATTESTATION_LEN;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		0);
	hdr.payload_len = APPLE_STAC_MAX_ATTESTATION_LEN + 1;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		-EMSGSIZE);

	/* Bad magic, version 0, truncated, trailing bytes, unknown msg_type rejected. */
	hdr.msg_type = APPLE_STAC_MSG_ESTABLISH_PROTO;
	hdr.payload_len = 4;
	KUNIT_ASSERT_EQ(test,
		apple_stac_frame_encode(&hdr, payload, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		0);
	/* Truncated header */
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, APPLE_STAC_TACP_HDR_LEN - 1,
					&dec, NULL),
		-EPROTO);
	/* Truncated payload */
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len - 1, &dec, NULL),
		-EPROTO);
	/* Trailing garbage */
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len + 1, &dec, NULL),
		-EPROTO);
	/* Corrupt magic */
	frame[0] ^= 0xff;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len, &dec, NULL),
		-EPROTO);
	frame[0] ^= 0xff;
	/* Version 0 */
	put_unaligned_le16(0, frame + 4);
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len, &dec, NULL),
		-EPROTO);
	put_unaligned_le16(1, frame + 4);
	/* Unknown message type */
	put_unaligned_le16(0x00ff, frame + 6);
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_decode(frame, encoded_len, &dec, NULL),
		-EPROTO);

	/* Strict 65-byte uncompressed P-256 public key validation. */
	fill_valid_p256_pubkey(pubkey, 0x10);
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(pubkey, 65), 0);
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(pubkey, 64), -EINVAL);
	pubkey[0] = 0x02; /* compressed point rejected */
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(pubkey, 65), -EPROTO);
	pubkey[0] = 0x04;
	memset(pubkey + 1, 0, 32); /* zero X coordinate rejected */
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(pubkey, 65), -EPROTO);
	fill_valid_p256_pubkey(pubkey, 0x10);
	memset(pubkey + 33, 0, 32); /* zero Y coordinate rejected */
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(pubkey, 65), -EPROTO);

	/* Short non-empty PAIR payload (< 65 B) rejected; valid 65 B accepted. */
	fill_valid_p256_pubkey(pubkey, 0x10);
	hdr.msg_type = APPLE_STAC_MSG_PAIR;
	hdr.payload_len = 32;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, pubkey, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		-EPROTO);
	hdr.payload_len = APPLE_STAC_PUBKEY_LEN;
	KUNIT_EXPECT_EQ(test,
		apple_stac_frame_encode(&hdr, pubkey, frame,
					APPLE_STAC_MAX_FRAME_LEN, &encoded_len),
		0);
}

static void stac_attach_detach_and_sep_registration(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.boot_nonce = 0x1111222233334444ULL,
	};
	struct apple_stac_accessory *acc;
	struct apple_stac_accessory *dup;
	struct sep_stac_ops bad_ops = mock_sep_ops;
	static int other_ctx;

	/* Duplicate or malformed SEP registrations are rejected. */
	KUNIT_EXPECT_EQ(test, sep_stac_register(&other_ctx, &mock_sep_ops), -EBUSY);
	KUNIT_EXPECT_EQ(test, sep_stac_register(NULL, &mock_sep_ops), -EINVAL);
	bad_ops.transact = NULL;
	KUNIT_EXPECT_EQ(test, sep_stac_register(&other_ctx, &bad_ops), -EINVAL);
	/* Wrong context unregister leaves active SEP backend intact. */
	sep_stac_unregister(&other_ctx);
	KUNIT_EXPECT_TRUE(test, apple_sep_stac_sep_available());

	/* Invalid VID/PID rejected at attach time. */
	KUNIT_EXPECT_TRUE(test,
		IS_ERR(apple_sep_stac_attach(BUS_USB, 0x05ac, 0x029c, 0x77,
					     &hid, &mock_hid_ops)));

	/* Valid attach notifies SEP and blocks a second concurrent accessory. */
	acc = apple_sep_stac_attach(BUS_USB, APPLE_STAC_HID_VENDOR_USB,
				    APPLE_STAC_HID_PID_MK_2021, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));
	KUNIT_EXPECT_TRUE(test, apple_sep_stac_accessory_attached());
	KUNIT_EXPECT_EQ(test, mock_sep.last_event, (u32)APPLE_STAC_EVENT_ATTACH);
	KUNIT_EXPECT_TRUE(test, mock_sep.last_present);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_ATTACHED);

	dup = apple_sep_stac_attach(BUS_BLUETOOTH, APPLE_STAC_HID_VENDOR_BT,
				    APPLE_STAC_HID_PID_MK_2024, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(dup));
	KUNIT_EXPECT_EQ(test, PTR_ERR(dup), -EBUSY);

	/* Reverse probe order: detach SEP, re-register SEP, must receive ATTACH. */
	sep_stac_unregister(&mock_sep);
	KUNIT_EXPECT_FALSE(test, apple_sep_stac_sep_available());
	mock_sep.event_calls = 0;
	mock_sep.last_event = 0;
	KUNIT_ASSERT_EQ(test, sep_stac_register(&mock_sep, &mock_sep_ops), 0);
	KUNIT_EXPECT_EQ(test, mock_sep.event_calls, 1);
	KUNIT_EXPECT_EQ(test, mock_sep.last_event, (u32)APPLE_STAC_EVENT_ATTACH);

	apple_sep_stac_detach(acc);
	KUNIT_EXPECT_FALSE(test, apple_sep_stac_accessory_attached());
	KUNIT_EXPECT_EQ(test, mock_sep.last_event, (u32)APPLE_STAC_EVENT_DETACH);
	KUNIT_EXPECT_FALSE(test, mock_sep.last_present);
}

static void stac_normal_tacp_exchange_and_session_lifecycle(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.boot_nonce = 0xaa55aa5501020304ULL,
		.inject_reply = true,
		.reply_report_id = 0x77,
	};
	struct apple_stac_accessory *acc;
	u8 pubkey[APPLE_STAC_PUBKEY_LEN];
	u8 resp[APPLE_STAC_PUBKEY_LEN];
	u8 *blob;
	size_t resp_len = 0;
	u8 ver_payload[4] = { 1, 0, 0, 0 };

	blob = kunit_kzalloc(test, APPLE_STAC_MAX_MANIFEST_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, blob);
	memset(blob, 0x33, APPLE_STAC_MAX_MANIFEST_LEN);

	acc = apple_sep_stac_attach(BUS_USB, APPLE_STAC_HID_VENDOR_USB,
				    APPLE_STAC_HID_PID_MK_NUMPAD_2024, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));
	hid.acc = acc;

	/* 1. Negotiate protocol version */
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_ESTABLISH_PROTO, 0,
					ver_payload, sizeof(ver_payload),
					NULL, 0, &resp_len),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_PROTO_READY);

	/* 2. Fetch 65-byte uncompressed P-256 accessory public key */
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_GET_PUBKEY, 0,
					NULL, 0, resp, sizeof(resp), &resp_len),
		0);
	KUNIT_EXPECT_EQ(test, resp_len, (size_t)APPLE_STAC_PUBKEY_LEN);
	KUNIT_EXPECT_EQ(test, apple_stac_validate_p256_pubkey(resp, resp_len), 0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_PUBKEY_READY);

	/* 3. Pair with ephemeral key and exchange attestation, cert, and manifest */
	fill_valid_p256_pubkey(pubkey, 0x40);
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_PAIR, 0,
					pubkey, sizeof(pubkey), NULL, 0, NULL),
		0);
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_ATTESTATION, 0,
					blob, APPLE_STAC_MAX_ATTESTATION_LEN,
					NULL, 0, NULL),
		0);
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_CERTIFICATE, 0,
					blob, APPLE_STAC_MAX_CERT_LEN,
					NULL, 0, NULL),
		0);
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_MANIFEST, 0,
					blob, APPLE_STAC_MAX_MANIFEST_LEN,
					NULL, 0, NULL),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_PAIRED);

	/* 4. Derive session key, enter SESSION_ACTIVE, and test periodic key roll */
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_COMPUTE_SESSION_KEY, 0,
					ver_payload, sizeof(ver_payload),
					NULL, 0, NULL),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_SESSION_ACTIVE);
	KUNIT_EXPECT_EQ(test, mock_sep.last_event,
			(u32)APPLE_STAC_EVENT_SESSION_ACTIVE);
	KUNIT_EXPECT_EQ(test, mock_sep.last_opcode, (u16)SEP_STAC_OP_TACP_FORWARD);
	KUNIT_EXPECT_GE(test, mock_sep.transact_calls, 7);

	KUNIT_EXPECT_EQ(test, apple_sep_stac_key_roll_count(acc), 0U);
	KUNIT_ASSERT_EQ(test, apple_sep_stac_trigger_key_roll(acc), 0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_key_roll_count(acc), 1U);

	apple_sep_stac_detach(acc);
}

static void stac_boot_nonce_mismatch_detects_session_loss(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.boot_nonce = 0x1122334455667788ULL,
		.inject_reply = true,
		.reply_report_id = 0x77,
	};
	struct apple_stac_accessory *acc;
	u8 dummy[4] = { 1, 2, 3, 4 };

	acc = apple_sep_stac_attach(BUS_BLUETOOTH, APPLE_STAC_HID_VENDOR_BT,
				    APPLE_STAC_HID_PID_MK_2024, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));
	hid.acc = acc;

	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_COMPUTE_SESSION_KEY, 0,
					dummy, sizeof(dummy), NULL, 0, NULL),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_SESSION_ACTIVE);

	/* Accessory reboots and returns a different boot nonce -> session lost! */
	hid.boot_nonce = 0x99aabbccddeeff00ULL;
	KUNIT_EXPECT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_BIO_TUNNEL, 0,
					dummy, sizeof(dummy), NULL, 0, NULL),
		-ECONNRESET);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_SESSION_LOST);

	/* Re-establishing session with the new boot nonce succeeds cleanly. */
	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_ESTABLISH_PROTO, 0,
					dummy, sizeof(dummy), NULL, 0, NULL),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_PROTO_READY);

	apple_sep_stac_detach(acc);
}

static void stac_hibernation_wake_recovery(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.boot_nonce = 0xdeadbeefcafebabeULL,
		.inject_reply = true,
		.reply_report_id = 0x77,
	};
	struct apple_stac_accessory *acc;
	u8 dummy[4] = { 1, 0, 0, 0 };

	acc = apple_sep_stac_attach(BUS_USB, APPLE_STAC_HID_VENDOR_USB,
				    APPLE_STAC_HID_PID_MK_NUMPAD_2021, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));
	hid.acc = acc;

	KUNIT_ASSERT_EQ(test,
		apple_sep_stac_transact(acc, APPLE_STAC_MSG_COMPUTE_SESSION_KEY, 0,
					dummy, sizeof(dummy), NULL, 0, NULL),
		0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_SESSION_ACTIVE);

	/* Wake from hibernation resets session and notifies SEP for sbio 0x7B. */
	KUNIT_ASSERT_EQ(test, apple_sep_stac_handle_wake(acc, true), 0);
	KUNIT_EXPECT_EQ(test, apple_sep_stac_session_state(acc),
			APPLE_STAC_STATE_ATTACHED);
	KUNIT_EXPECT_EQ(test, mock_sep.last_event,
			(u32)APPLE_STAC_EVENT_WAKE_HIBERNATION);
	KUNIT_EXPECT_TRUE(test, mock_sep.last_present);

	apple_sep_stac_detach(acc);
}

struct stac_inflight_ctx {
	struct apple_stac_accessory *acc;
	struct completion done;
	int ret;
};

static int stac_inflight_worker(void *data)
{
	struct stac_inflight_ctx *ctx = data;
	u8 req[4] = { 1, 0, 0, 0 };

	ctx->ret = apple_sep_stac_transact(ctx->acc, APPLE_STAC_MSG_BIO_TUNNEL,
					   0, req, sizeof(req), NULL, 0, NULL);
	complete(&ctx->done);
	return 0;
}

static void stac_concurrent_detach_during_inflight_transfer(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.block_for_detach = true,
	};
	struct stac_inflight_ctx worker_ctx;
	struct apple_stac_accessory *acc;
	struct task_struct *th;
	unsigned long rem;

	init_completion(&hid.tx_started);
	init_completion(&worker_ctx.done);
	worker_ctx.ret = 0;

	acc = apple_sep_stac_attach(BUS_USB, APPLE_STAC_HID_VENDOR_USB,
				    APPLE_STAC_HID_PID_MK_2021, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));
	hid.acc = acc;
	worker_ctx.acc = acc;

	th = kthread_run(stac_inflight_worker, &worker_ctx,
			 "kunit-stac-inflight");
	KUNIT_ASSERT_FALSE(test, IS_ERR(th));

	/* Wait until the worker is actively inside transact holding acc->life. */
	rem = wait_for_completion_timeout(&hid.tx_started, msecs_to_jiffies(2000));
	KUNIT_ASSERT_GT(test, rem, 0UL);
	msleep(20);

	/* Detach while transfer is in flight: must wake worker and drain safely. */
	apple_sep_stac_detach(acc);
	hid.detached = true;

	rem = wait_for_completion_timeout(&worker_ctx.done, msecs_to_jiffies(2000));
	KUNIT_ASSERT_GT(test, rem, 0UL);
	KUNIT_EXPECT_EQ(test, worker_ctx.ret, -ENODEV);
	KUNIT_EXPECT_FALSE(test, hid.send_called_after_detach);
}

static void stac_malformed_hid_input_reports_rejected_safely(struct kunit *test)
{
	struct stac_mock_hid hid = {
		.boot_nonce = 0x5566778811223344ULL,
	};
	struct apple_stac_accessory *acc;
	struct apple_stac_tacp_header hdr = {
		.magic = APPLE_STAC_TACP_MAGIC,
		.protocol_version = 1,
		.msg_type = APPLE_STAC_MSG_ESTABLISH_PROTO,
		.seq = 1,
		.boot_nonce = hid.boot_nonce,
		.payload_len = 4,
		.flags = 0,
	};
	u8 valid[APPLE_STAC_TACP_HDR_LEN + 4];
	u8 bad_magic[APPLE_STAC_TACP_HDR_LEN];
	u8 *oversized;
	size_t valid_len = 0;
	unsigned long flags;
	int ret_trunc, ret_magic, ret_over, ret_valid;

	oversized = kunit_kzalloc(test, APPLE_STAC_MAX_FRAME_LEN + 8, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, oversized);
	KUNIT_ASSERT_EQ(test,
		apple_stac_frame_encode(&hdr, (const u8 *)"test", valid,
					sizeof(valid), &valid_len),
		0);
	memset(bad_magic, 0xee, sizeof(bad_magic));

	acc = apple_sep_stac_attach(BUS_USB, APPLE_STAC_HID_VENDOR_USB,
				    APPLE_STAC_HID_PID_MK_2024, 0x77,
				    &hid, &mock_hid_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(acc));

	/* Exercise raw_event path under IRQ-disabled atomic context (lockdep/atomic-sleep). */
	local_irq_save(flags);
	ret_trunc = apple_sep_stac_rx_input_report(acc, 0x77, valid, 8);
	ret_magic = apple_sep_stac_rx_input_report(acc, 0x77, bad_magic,
						   sizeof(bad_magic));
	ret_over = apple_sep_stac_rx_input_report(acc, 0x77, oversized,
						  APPLE_STAC_MAX_FRAME_LEN + 4);
	ret_valid = apple_sep_stac_rx_input_report(acc, 0x77, valid, valid_len);
	local_irq_restore(flags);

	KUNIT_EXPECT_EQ(test, ret_trunc, -EPROTO);
	KUNIT_EXPECT_EQ(test, ret_magic, -EPROTO);
	KUNIT_EXPECT_EQ(test, ret_over, -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, ret_valid, 0);

	apple_sep_stac_detach(acc);
}

static struct kunit_case stac_shim_test_cases[] = {
	KUNIT_CASE(stac_hid_device_id_matching),
	KUNIT_CASE(stac_tacp_framing_and_bounds),
	KUNIT_CASE(stac_attach_detach_and_sep_registration),
	KUNIT_CASE(stac_normal_tacp_exchange_and_session_lifecycle),
	KUNIT_CASE(stac_boot_nonce_mismatch_detects_session_loss),
	KUNIT_CASE(stac_hibernation_wake_recovery),
	KUNIT_CASE(stac_concurrent_detach_during_inflight_transfer),
	KUNIT_CASE(stac_malformed_hid_input_reports_rejected_safely),
	{}
};

static struct kunit_suite stac_shim_test_suite = {
	.name = "apple_sep_stac_hid_bridge",
	.init = stac_shim_test_init,
	.exit = stac_shim_test_exit,
	.test_cases = stac_shim_test_cases,
};

kunit_test_suite(stac_shim_test_suite);
