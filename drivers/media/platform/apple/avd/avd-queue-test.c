// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/kthread.h>
#include <linux/pm_runtime.h>
#include <linux/unaligned.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "avd.h"
#include "avd-apple-protocol.h"
#include "avd-queue-internal.h"

static void avd_slots_and_tags(struct kunit *test)
{
	struct avd_frame *pool;
	struct avd_ctx *ctx = (void *)test;
	unsigned int i;

	pool = kunit_kcalloc(test, AVD_MAX_FRAMES, sizeof(*pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pool);
	for (i = 0; i < AVD_MAX_FRAMES; i++) {
		pool[i].idx = i;
		KUNIT_EXPECT_EQ(test, avd_slot_reserve(&pool[i], ctx, i + 1), 0);
		KUNIT_EXPECT_EQ(test, pool[i].tag, ((i + 1) << 4) | i);
		KUNIT_EXPECT_EQ(test, pool[i].state, AVD_FRAME_RESERVED);
		KUNIT_EXPECT_EQ(test, avd_slot_reserve(&pool[i], ctx, 100), -EBUSY);
		KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[i], pool[i].tag, 0));
		pool[i].state = AVD_FRAME_SUBMITTED;
		KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[i], pool[i].tag + 16, 0));
		KUNIT_EXPECT_TRUE(test, avd_slot_complete(&pool[i], pool[i].tag, 0));
		KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[i], pool[i].tag, -EIO));
	}
	pool[0].state = AVD_FRAME_FREE;
	KUNIT_EXPECT_EQ(test, avd_slot_reserve(&pool[0], ctx, 0), -EINVAL);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[0], ctx, 100), 0);
	pool[0].state = AVD_FRAME_SUBMITTED;
	KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[0], 16, 0));
}

/* The decoder keeps taking frames, in order, once the tag's counter wraps. */
static void avd_tag_wrap(struct kunit *test)
{
	struct avd_ctx *ctx = (void *)test;
	struct avd_frame *pool;
	u64 seq = (U32_MAX >> 4) - 1;

	pool = kunit_kcalloc(test, AVD_MAX_FRAMES, sizeof(*pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pool);
	pool[1].idx = 1;

	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[0], ctx, avd_seq_next(&seq)), 0);
	KUNIT_EXPECT_EQ(test, pool[0].tag, 0xfffffff0U);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[1], ctx, avd_seq_next(&seq)), 0);
	KUNIT_EXPECT_EQ(test, pool[1].tag, 0x11U);

	/* Order follows the full number, not the tag. */
	KUNIT_EXPECT_TRUE(test, avd_slot_first(pool, &pool[0]));
	KUNIT_EXPECT_FALSE(test, avd_slot_first(pool, &pool[1]));
	pool[0].state = AVD_FRAME_SUBMITTED;
	pool[1].state = AVD_FRAME_SUBMITTED;
	KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[1], 0xfffffff1U, 0));
	KUNIT_EXPECT_TRUE(test, avd_slot_complete(&pool[1], 0x11U, 0));
	KUNIT_EXPECT_TRUE(test, avd_slot_complete(&pool[0], 0xfffffff0U, 0));
}

static void avd_retirement_order(struct kunit *test)
{
	struct avd_frame *pool;
	struct avd_ctx *a = (void *)test;
	struct avd_ctx *b = (void *)&pool;

	pool = kunit_kcalloc(test, AVD_MAX_FRAMES, sizeof(*pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pool);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[0], a, 1), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[1], b, 2), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[2], a, 3), 0);
	pool[0].state = AVD_FRAME_SUBMITTED;
	pool[1].state = AVD_FRAME_SUBMITTED;
	pool[2].state = AVD_FRAME_SUBMITTED;
	KUNIT_ASSERT_TRUE(test, avd_slot_complete(&pool[2], pool[2].tag, 0));
	KUNIT_EXPECT_FALSE(test, avd_slot_first(pool, &pool[2]));
	KUNIT_EXPECT_TRUE(test, avd_slot_first(pool, &pool[1]));
	KUNIT_ASSERT_TRUE(test, avd_slot_complete(&pool[0], pool[0].tag, -ETIMEDOUT));
	KUNIT_EXPECT_TRUE(test, avd_slot_first(pool, &pool[0]));
	pool[0].state = AVD_FRAME_FREE;
	KUNIT_EXPECT_TRUE(test, avd_slot_first(pool, &pool[2]));
	KUNIT_EXPECT_EQ(test, pool[0].status, -ETIMEDOUT);
}

static void avd_watchdog_and_retry(struct kunit *test)
{
	struct avd_frame f = { .state = AVD_FRAME_SUBMITTED, .deadline = ULONG_MAX - 2 };
	unsigned int producer, consumer;
	u32 tag = 0x124;
	unsigned long deadline = f.deadline;

	f.tag = tag;
	avd_slot_submit_result(&f, -EBUSY);
	KUNIT_EXPECT_EQ(test, f.state, AVD_FRAME_RESERVED);
	KUNIT_EXPECT_EQ(test, f.tag, tag);
	KUNIT_EXPECT_EQ(test, f.deadline, deadline);
	f.state = AVD_FRAME_SUBMITTED;
	avd_slot_submit_result(&f, 0);
	KUNIT_EXPECT_EQ(test, f.state, AVD_FRAME_SUBMITTED);

	KUNIT_EXPECT_FALSE(test, avd_slot_expired(&f, ULONG_MAX - 3));
	KUNIT_EXPECT_TRUE(test, avd_slot_expired(&f, ULONG_MAX - 2));
	KUNIT_EXPECT_TRUE(test, avd_slot_expired(&f, 1));
	f.state = AVD_FRAME_DONE;
	KUNIT_EXPECT_FALSE(test, avd_slot_expired(&f, 1));
	f.state = AVD_FRAME_RESERVED;
	KUNIT_EXPECT_TRUE(test, avd_slot_expired(&f, 1));
	for (producer = 0; producer < 8; producer++) {
		for (consumer = 0; consumer < 8; consumer++)
			KUNIT_EXPECT_EQ(test, avd_inbox_full(producer, consumer),
					((producer + 1) & 7) == consumer);
		consumer = (producer + 1) & 7;
		KUNIT_EXPECT_TRUE(test, avd_inbox_full(producer, consumer));
		/* A consumer advance reopens the same pending inbox slot. */
		consumer = (consumer + 1) & 7;
		KUNIT_EXPECT_FALSE(test, avd_inbox_full(producer, consumer));
		KUNIT_EXPECT_EQ(test, avd_apple_notification(producer),
				0x01482cf8U + 0x60 * producer);
	}
}

static void avd_completion_parser(struct kunit *test)
{
	struct avd_apple_reply_layout layout = avd_t6040_apple_hw.reply;
	struct avd_apple_reply reply;
	u32 record[AVD_APPLE_RESULT_WORDS] = {
		AVD_APPLE_CMD_VP_DONE | (5U << 22),
		0x12340,
		0x9999, /* Cycle counter word must not be treated as error status */
	};

	KUNIT_EXPECT_TRUE(test, avd_t6040_apple_hw.reply.verified);
	KUNIT_EXPECT_TRUE(test, avd_borage_hw.reply.verified);
	KUNIT_EXPECT_FALSE(test, avd_t6040_apple_hw.verified);
	KUNIT_EXPECT_FALSE(test, avd_borage_hw.verified);

	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 19, &layout, &reply), -EMSGSIZE);
	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), -EINPROGRESS);
	record[0] = AVD_APPLE_CMD_FRAME_DONE | (5U << 22);
	KUNIT_ASSERT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), 0);
	KUNIT_EXPECT_EQ(test, reply.client, 5U);
	KUNIT_EXPECT_EQ(test, reply.frame, 0x12340U);
	KUNIT_EXPECT_EQ(test, reply.ack, 0U);
	KUNIT_EXPECT_EQ(test, reply.status, 0);
	record[0] = AVD_APPLE_CMD_FRAME_DONE | (2U << 5) | (5U << 22);
	KUNIT_ASSERT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), 0);
	KUNIT_EXPECT_EQ(test, reply.ack, 2U);
	KUNIT_EXPECT_EQ(test, reply.status, -EIO);
	record[0] = AVD_APPLE_CMD_START_SESSION | (5U << 22);
	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), -ENOMSG);
	KUNIT_EXPECT_TRUE(test, avd_apple_reply_is_cmd_ack(reply.type));
	record[0] = 3;
	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), -ENOMSG);
	KUNIT_EXPECT_FALSE(test, avd_apple_reply_is_cmd_ack(reply.type));
	layout.frame_word = 20;
	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), -EINVAL);
	layout.verified = false;
	KUNIT_EXPECT_EQ(test, avd_apple_parse_reply(record, 20, &layout, &reply), -EOPNOTSUPP);

	/* Direct DMEM offset validation for completion mailbox records. */
	KUNIT_EXPECT_TRUE(test, avd_apple_result_offset_valid(0x01094000, 0x01094000, 0x12000));
	KUNIT_EXPECT_TRUE(test, avd_apple_result_offset_valid(0x010a5fb0, 0x01094000, 0x12000));
	KUNIT_EXPECT_FALSE(test, avd_apple_result_offset_valid(0x010a5fb4, 0x01094000, 0x12000));
	KUNIT_EXPECT_FALSE(test, avd_apple_result_offset_valid(0x01094002, 0x01094000, 0x12000));
	KUNIT_EXPECT_FALSE(test, avd_apple_result_offset_valid(0x01093ffc, 0x01094000, 0x12000));
}

static void avd_command_builders(struct kunit *test)
{
	struct avd_frame f = { .idx = 15, .frame_num = 0x1234 };
	u32 cmd[24];
	const u64 config[] = {
		0, 0x01558000, 0x01558a00, 0x01558e00, 0,
		0x000000040004000aULL, 0, 0x01100008,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(config); i++)
		KUNIT_EXPECT_EQ(test, get_unaligned_le64(avd_borage_config + i * 8), config[i]);
	KUNIT_EXPECT_EQ(test, avd_t6040_apple_hw.inbox_base, 0x01096cf8U);
	KUNIT_EXPECT_EQ(test, avd_t6040_apple_hw.work_seq_mod, 6);
	KUNIT_EXPECT_EQ(test, avd_borage_hw.inbox_base, 0x01482cf8U);
	KUNIT_EXPECT_EQ(test, avd_borage_hw.work_seq_mod, 4);
	KUNIT_ASSERT_EQ(test, avd_apple_decode_prefix(&f, 1023, 15, 5), 0);
	KUNIT_EXPECT_EQ(test, f.cmd[0], 1U | (15U << 10) | (1023U << 22));
	KUNIT_EXPECT_EQ(test, f.cmd[1], 15U | (5U << 16));
	KUNIT_EXPECT_EQ(test, f.cmd[3], 0x1234U);
	KUNIT_EXPECT_EQ(test, f.cmd[23], 0U);
	KUNIT_EXPECT_EQ(test, avd_apple_decode_prefix(&f, 1024, 0, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, avd_apple_decode_prefix(&f, 0, 16, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, avd_apple_decode_prefix(&f, 0, 0, 6), -EINVAL);
	KUNIT_ASSERT_EQ(test, avd_apple_session_command(cmd, 2, 6, 17, 42), 0);
	KUNIT_EXPECT_EQ(test, cmd[0], 6U | (2U << 22));
	KUNIT_EXPECT_EQ(test, cmd[1], 17U);
	KUNIT_EXPECT_EQ(test, cmd[2], 42U);
	KUNIT_EXPECT_EQ(test, cmd[23], 0U);
	KUNIT_ASSERT_EQ(test, avd_apple_session_command(cmd, 9, 0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, cmd[0], 9U << 22);
	KUNIT_ASSERT_EQ(test, avd_apple_session_command(cmd, 9, 5, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, cmd[0], 5U | (9U << 22));
	KUNIT_EXPECT_EQ(test, avd_apple_session_command(cmd, 2, 3, 0, 0), -EINVAL);
}

static unsigned int avd_test_max_inflight(struct avd_dev *avd)
{
	return AVD_MAX_FRAMES;
}

static void avd_dispatch_reservation(struct kunit *test)
{
	static const struct avd_backend_ops backend = {
		.max_inflight = avd_test_max_inflight,
	};
	struct avd_dev *avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	struct avd_ctx *ctx = kunit_kcalloc(test, 2, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	spin_lock_init(&avd->queue_lock);
	avd->backend = &backend;
	ctx[0].dev = avd;
	ctx[1].dev = avd;
	/* Every context with work is ready; capacity is checked at dispatch. */
	KUNIT_EXPECT_EQ(test, avd_queue_ready(&ctx[0]), 1);
	KUNIT_EXPECT_EQ(test, avd_queue_ready(&ctx[1]), 1);
	avd->inflight = AVD_MAX_FRAMES;
	KUNIT_EXPECT_EQ(test, avd_queue_ready(&ctx[1]), 1);
	avd->inflight = 1;
	avd->frames[0].state = AVD_FRAME_SUBMITTED;
	avd->frames[0].ctx = &ctx[1];
	ctx[1].next_dep = AVD_DEP_PREV_DONE;
	KUNIT_EXPECT_EQ(test, avd_queue_ready(&ctx[1]), 0);
	avd->frames[0].state = AVD_FRAME_FREE;
	KUNIT_EXPECT_EQ(test, avd_queue_ready(&ctx[1]), 1);
}

static void avd_submit_order(struct kunit *test)
{
	struct avd_frame *pool;
	struct avd_ctx *a = (void *)test, *b = (void *)&pool;

	pool = kunit_kcalloc(test, AVD_MAX_FRAMES, sizeof(*pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pool);
	pool[1].idx = 1;
	pool[2].idx = 2;
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[0], a, 1), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[1], a, 2), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[2], b, 3), 0);
	KUNIT_EXPECT_TRUE(test, avd_slot_submit_first(pool, &pool[0]));
	KUNIT_EXPECT_FALSE(test, avd_slot_submit_first(pool, &pool[1]));
	KUNIT_EXPECT_TRUE(test, avd_slot_submit_first(pool, &pool[2]));
	pool[0].state = AVD_FRAME_SUBMITTED;
	KUNIT_EXPECT_TRUE(test, avd_slot_submit_first(pool, &pool[1]));
	avd_slot_submit_result(&pool[0], -EBUSY);
	KUNIT_EXPECT_FALSE(test, avd_slot_submit_first(pool, &pool[1]));
}

/*
 * The legacy transport programs the context FIFO, which only exists while
 * the OUTPUT queue streams. With no codec capability the submission stops
 * before it touches the hardware either way.
 */
static void avd_open_submit_needs_fifo(struct kunit *test)
{
	static const struct avd_coded_fmt_desc desc = {};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame *f;
	struct avd_buf *prog;
	u32 *words;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	prog = kunit_kzalloc(test, sizeof(*prog), GFP_KERNEL);
	words = kunit_kcalloc(test, 4, sizeof(*words), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_NOT_NULL(test, prog);
	KUNIT_ASSERT_NOT_NULL(test, words);

	ctx->dev = avd;
	ctx->coded_fmt_desc = &desc;
	prog->cpu = words;
	prog->size = 4 * sizeof(*words);
	f->ctx = ctx;
	f->prog = prog;
	f->prog_words = 1;
	f->cmd[0] = AVD_CODEC_H264;

	KUNIT_EXPECT_EQ(test, avd_open_backend.submit(avd, f), -EINVAL);
	KUNIT_EXPECT_NULL(test, avd->compat_active);

	ctx->inst.cpu = words;
	KUNIT_EXPECT_EQ(test, avd_open_backend.submit(avd, f), -EOPNOTSUPP);
	KUNIT_EXPECT_NULL(test, avd->compat_active);
}

static unsigned int avd_test_compat_submits;

static void avd_test_compat_submit(struct avd_ctx *ctx)
{
	avd_test_compat_submits++;
}

static void avd_open_drain_clears_compat_ctx(struct kunit *test)
{
	static const struct avd_backend_ops backend = { .name = "test" };
	static const struct avd_coded_fmt_ops codec_ops = {
		.submit = avd_test_compat_submit,
	};
	static const struct avd_coded_fmt_desc desc = {
		.ops = &codec_ops,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx_a, *ctx_b;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx_a = kunit_kzalloc(test, sizeof(*ctx_a), GFP_KERNEL);
	ctx_b = kunit_kzalloc(test, sizeof(*ctx_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx_a);
	KUNIT_ASSERT_NOT_NULL(test, ctx_b);

	avd->dev = kunit_device_register(test, "avd-drain-compat");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	avd_pm_init(avd, &backend, NULL);
	KUNIT_ASSERT_EQ(test, avd_queue_init(avd), 0);

	ctx_a->dev = avd;
	ctx_a->coded_fmt_desc = &desc;
	ctx_b->dev = avd;
	ctx_b->coded_fmt_desc = &desc;
	avd->compat_ctx = ctx_a;
	avd_test_compat_submits = 0;

	/* Draining an unrelated context leaves the active compat_ctx intact. */
	avd_queue_drain(ctx_b);
	KUNIT_EXPECT_PTR_EQ(test, avd->compat_ctx, ctx_a);

	/* Draining ctx_a (as in STREAMOFF) must clear compat_ctx before priv/inst free. */
	avd_queue_drain(ctx_a);
	KUNIT_EXPECT_NULL(test, avd->compat_ctx);

	/* A late VP DONE IRQ after drain must not invoke ops->submit on ctx_a. */
	KUNIT_EXPECT_EQ(test, avd_open_complete(avd, 0x100), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, avd_test_compat_submits, 0U);

	avd_queue_cleanup(avd);
}

static void avd_open_reset_clears_compat_ctx(struct kunit *test)
{
	static const struct avd_backend_ops backend = { .name = "test" };
	static const struct avd_coded_fmt_ops codec_ops = {
		.submit = avd_test_compat_submit,
	};
	static const struct avd_coded_fmt_desc desc = {
		.ops = &codec_ops,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	avd->dev = kunit_device_register(test, "avd-reset-compat");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	avd_pm_init(avd, &backend, NULL);
	KUNIT_ASSERT_EQ(test, avd_queue_init(avd), 0);

	ctx->dev = avd;
	ctx->coded_fmt_desc = &desc;
	avd->compat_active = &avd->frames[0];
	avd->compat_pp_kicked = true;
	avd->compat_ctx = ctx;
	avd->faulted = true;
	avd->inflight = 1;
	avd_test_compat_submits = 0;

	/* Cleanup with inflight work exercises avd_reset_queue() without HW I/O. */
	avd_queue_cleanup(avd);
	KUNIT_EXPECT_NULL(test, avd->compat_active);
	KUNIT_EXPECT_FALSE(test, avd->compat_pp_kicked);
	KUNIT_EXPECT_NULL(test, avd->compat_ctx);

	KUNIT_EXPECT_EQ(test, avd_open_complete(avd, 0x100), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, avd_test_compat_submits, 0U);
}

static struct sg_table *avd_test_dmabuf_map(struct dma_buf_attachment *attach,
					    enum dma_data_direction dir)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static void avd_test_dmabuf_unmap(struct dma_buf_attachment *attach,
				  struct sg_table *sgt,
				  enum dma_data_direction dir)
{
}

static void avd_test_dmabuf_release(struct dma_buf *dmabuf)
{
}

static const struct dma_buf_ops avd_test_dmabuf_ops = {
	.map_dma_buf = avd_test_dmabuf_map,
	.unmap_dma_buf = avd_test_dmabuf_unmap,
	.release = avd_test_dmabuf_release,
};

static struct dma_buf *avd_test_export_dmabuf(struct kunit *test,
					      struct dma_resv *resv)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);

	exp_info.ops = &avd_test_dmabuf_ops;
	exp_info.size = PAGE_SIZE;
	exp_info.flags = O_CLOEXEC;
	exp_info.resv = resv;
	exp_info.priv = test;
	return dma_buf_export(&exp_info);
}

static void avd_preparing_state_invariants(struct kunit *test)
{
	struct avd_frame *pool;
	struct avd_ctx *a = (void *)test;
	struct avd_ctx *b = (void *)&pool;

	pool = kunit_kcalloc(test, AVD_MAX_FRAMES, sizeof(*pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pool);
	pool[1].idx = 1;
	pool[2].idx = 2;

	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[0], a, 1), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[1], a, 2), 0);
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&pool[2], b, 3), 0);

	pool[0].state = AVD_FRAME_PREPARING;
	pool[0].deadline = 0;

	/* PREPARING blocks same-ctx submit/retire order and runtime suspend. */
	KUNIT_EXPECT_FALSE(test, avd_slot_submit_first(pool, &pool[1]));
	KUNIT_EXPECT_TRUE(test, avd_slot_submit_first(pool, &pool[2]));
	KUNIT_EXPECT_FALSE(test, avd_slot_first(pool, &pool[1]));
	KUNIT_EXPECT_TRUE(test, avd_slot_first(pool, &pool[2]));
	KUNIT_EXPECT_FALSE(test, avd_slot_expired(&pool[0], 10));
	KUNIT_EXPECT_FALSE(test, avd_slot_complete(&pool[0], pool[0].tag, 0));
	KUNIT_EXPECT_FALSE(test, avd_pm_can_suspend(pool, 0));

	pool[1].state = AVD_FRAME_FREE;
	pool[2].state = AVD_FRAME_FREE;
	KUNIT_EXPECT_FALSE(test, avd_pm_can_suspend(pool, 0));
	pool[0].state = AVD_FRAME_FREE;
	KUNIT_EXPECT_TRUE(test, avd_pm_can_suspend(pool, 0));
}

static void avd_dst_fence_multiplane_and_dedup(struct kunit *test)
{
	struct device *dev;
	struct dma_resv shared_resv;
	struct dma_buf *dbuf0, *dbuf1, *shared0, *shared1;
	struct dma_buf *collected[VIDEO_MAX_PLANES];
	struct vb2_v4l2_buffer *dst;
	struct avd_frame f = {};
	struct dma_fence *fence;
	u64 fence_ctx = dma_fence_context_alloc(1);
	unsigned int n, i;

	dev = kunit_device_register(test, "avd-dst-fence");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	dma_resv_init(&shared_resv);
	dbuf0 = avd_test_export_dmabuf(test, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dbuf0);
	dbuf1 = avd_test_export_dmabuf(test, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dbuf1);
	shared0 = avd_test_export_dmabuf(test, &shared_resv);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, shared0);
	shared1 = avd_test_export_dmabuf(test, &shared_resv);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, shared1);

	/* Distinct dmabufs sharing one dma_resv must deduplicate by resv. */
	f.dst = dst;
	dst->vb2_buf.num_planes = 2;
	dst->vb2_buf.planes[0].dbuf = shared0;
	dst->vb2_buf.planes[1].dbuf = shared1;
	n = avd_frame_collect_dst_dbufs(&f, collected);
	KUNIT_ASSERT_EQ(test, n, 1U);
	KUNIT_EXPECT_PTR_EQ(test, collected[0], shared0);

	fence = avd_create_dst_fence(dev, collected, n, fence_ctx, 1);
	for (i = 0; i < n; i++)
		dma_buf_put(collected[i]);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	f.dst_fence = fence;

	KUNIT_EXPECT_FALSE(test, dma_resv_test_signaled(&shared_resv,
							DMA_RESV_USAGE_WRITE));
	avd_frame_signal_dst_fence(&f, -ETIMEDOUT);
	KUNIT_EXPECT_NULL(test, f.dst_fence);
	KUNIT_EXPECT_TRUE(test, dma_fence_is_signaled(fence));
	KUNIT_EXPECT_EQ(test, fence->error, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dma_resv_test_signaled(&shared_resv,
						       DMA_RESV_USAGE_WRITE));
	dma_fence_put(fence);

	/* Two independent planes receive the same write fence atomically. */
	dst->vb2_buf.planes[0].dbuf = dbuf0;
	dst->vb2_buf.planes[1].dbuf = dbuf1;
	n = avd_frame_collect_dst_dbufs(&f, collected);
	KUNIT_ASSERT_EQ(test, n, 2U);

	fence = avd_create_dst_fence(dev, collected, n, fence_ctx, 2);
	for (i = 0; i < n; i++)
		dma_buf_put(collected[i]);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	f.dst_fence = fence;

	KUNIT_EXPECT_FALSE(test, dma_resv_test_signaled(dbuf0->resv,
							DMA_RESV_USAGE_WRITE));
	KUNIT_EXPECT_FALSE(test, dma_resv_test_signaled(dbuf1->resv,
							DMA_RESV_USAGE_WRITE));
	avd_frame_signal_dst_fence(&f, 0);
	KUNIT_EXPECT_NULL(test, f.dst_fence);
	KUNIT_EXPECT_TRUE(test, dma_resv_test_signaled(dbuf0->resv,
						       DMA_RESV_USAGE_WRITE));
	KUNIT_EXPECT_TRUE(test, dma_resv_test_signaled(dbuf1->resv,
						       DMA_RESV_USAGE_WRITE));

	dma_buf_put(shared1);
	dma_buf_put(shared0);
	dma_buf_put(dbuf1);
	dma_buf_put(dbuf0);
	dma_resv_fini(&shared_resv);
}

struct avd_test_ww_worker {
	struct device *dev;
	struct dma_buf *dbufs[2];
	u64 fence_ctx;
	struct completion start;
	struct completion done;
	bool failed;
};

static int avd_test_ww_thread(void *data)
{
	struct avd_test_ww_worker *w = data;
	unsigned int i;

	wait_for_completion(&w->start);
	for (i = 0; i < 32; i++) {
		struct avd_frame f = {};

		f.dst_fence = avd_create_dst_fence(w->dev, w->dbufs, 2,
						   w->fence_ctx, i + 1);
		if (!f.dst_fence) {
			w->failed = true;
			break;
		}
		avd_frame_signal_dst_fence(&f, 0);
	}
	complete(&w->done);
	return 0;
}

struct avd_test_importer_worker {
	struct dma_buf *dbuf;
	struct dma_fence *fence;
	struct completion locked;
	struct completion done;
	long wait_ret;
};

static int avd_test_importer_thread(void *data)
{
	struct avd_test_importer_worker *w = data;

	dma_resv_lock(w->dbuf->resv, NULL);
	complete(&w->locked);
	w->wait_ret = dma_fence_wait_timeout(w->fence, false,
					     msecs_to_jiffies(2000));
	dma_resv_unlock(w->dbuf->resv);
	complete(&w->done);
	return 0;
}

static void avd_dst_fence_ww_contention_and_lock_order(struct kunit *test)
{
	struct device *dev;
	struct dma_buf *dbuf0, *dbuf1;
	struct avd_test_ww_worker ww;
	struct avd_test_importer_worker imp;
	struct mutex queue_mutex; /* models avd->queue_mutex */
	struct task_struct *t;
	struct avd_frame f = {};
	struct dma_buf *order[2];
	u64 ctx_a = dma_fence_context_alloc(1);
	u64 ctx_b = dma_fence_context_alloc(1);
	unsigned int i;

	dev = kunit_device_register(test, "avd-dst-fence-ww");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dbuf0 = avd_test_export_dmabuf(test, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dbuf0);
	dbuf1 = avd_test_export_dmabuf(test, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dbuf1);

	/* Opposite-order multi-plane locking must resolve -EDEADLK cleanly. */
	ww.dev = dev;
	ww.dbufs[0] = dbuf1;
	ww.dbufs[1] = dbuf0;
	ww.fence_ctx = ctx_b;
	ww.failed = false;
	init_completion(&ww.start);
	init_completion(&ww.done);

	t = kthread_run(avd_test_ww_thread, &ww, "avd-ww-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));

	order[0] = dbuf0;
	order[1] = dbuf1;
	complete(&ww.start);
	for (i = 0; i < 32; i++) {
		struct avd_frame local = {};

		local.dst_fence = avd_create_dst_fence(dev, order, 2,
						       ctx_a, i + 1);
		KUNIT_ASSERT_NOT_NULL(test, local.dst_fence);
		avd_frame_signal_dst_fence(&local, 0);
	}
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ww.done,
							  msecs_to_jiffies(5000)),
			0UL);
	KUNIT_EXPECT_FALSE(test, ww.failed);

	/*
	 * Verify lock order under PROVE_LOCKING: an importer may wait on
	 * dst_fence under dma_resv_lock while avd_retire() signals dst_fence
	 * under queue_mutex, and the next frame attaches outside queue_mutex.
	 */
	mutex_init(&queue_mutex);
	f.dst_fence = avd_create_dst_fence(dev, &dbuf0, 1, ctx_a, 100);
	KUNIT_ASSERT_NOT_NULL(test, f.dst_fence);

	imp.dbuf = dbuf0;
	imp.fence = dma_fence_get(f.dst_fence);
	imp.wait_ret = 0;
	init_completion(&imp.locked);
	init_completion(&imp.done);

	t = kthread_run(avd_test_importer_thread, &imp, "avd-imp-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));

	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&imp.locked,
							  msecs_to_jiffies(2000)),
			0UL);

	mutex_lock(&queue_mutex);
	avd_frame_signal_dst_fence(&f, 0);
	mutex_unlock(&queue_mutex);

	/* Attaching the next frame outside queue_mutex cannot invert locks. */
	f.dst_fence = avd_create_dst_fence(dev, &dbuf0, 1, ctx_a, 101);
	KUNIT_ASSERT_NOT_NULL(test, f.dst_fence);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&imp.done,
							  msecs_to_jiffies(2000)),
			0UL);
	KUNIT_EXPECT_GT(test, imp.wait_ret, 0L);

	mutex_lock(&queue_mutex);
	avd_frame_signal_dst_fence(&f, 0);
	mutex_unlock(&queue_mutex);
	dma_fence_put(imp.fence);
	mutex_destroy(&queue_mutex);

	dma_buf_put(dbuf1);
	dma_buf_put(dbuf0);
}

struct avd_test_retire_worker {
	struct avd_dev *avd;
	struct completion done;
	void *prog_cpu_during_retire;
	bool timed_out;
};

static int avd_test_retire_thread(void *data)
{
	struct avd_test_retire_worker *w = data;
	struct avd_dev *avd = w->avd;
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);
	unsigned long flags;

	while (!READ_ONCE(avd->stopping)) {
		if (time_after(jiffies, deadline)) {
			w->timed_out = true;
			complete(&w->done);
			return 0;
		}
		usleep_range(2000, 5000);
	}

	/*
	 * Model avd_queue_submit_work() returning from avd_create_dst_fence():
	 * acquire queue_mutex, transition PREPARING -> DONE, then run
	 * avd_retire() while holding queue_mutex before marking the slot FREE.
	 */
	mutex_lock(&avd->queue_mutex);
	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->frames[0].state = AVD_FRAME_DONE;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	avd_pm_queue_changed(avd);

	msleep(50);
	w->prog_cpu_during_retire = READ_ONCE(avd->frames[0].prog->cpu);

	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->frames[0].state = AVD_FRAME_FREE;
	avd->inflight = 0;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	avd_pm_queue_changed(avd);
	mutex_unlock(&avd->queue_mutex);
	complete(&w->done);
	return 0;
}

static void avd_cleanup_serializes_retiring_frame(struct kunit *test)
{
	static const struct avd_backend_ops backend = { .name = "test" };
	struct avd_dev *avd;
	struct avd_test_retire_worker w;
	struct task_struct *t;
	bool returned_early;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);

	avd->dev = kunit_device_register(test, "avd-cleanup-retire");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	avd_pm_init(avd, &backend, NULL);
	KUNIT_ASSERT_EQ(test, avd_queue_init(avd), 0);

	avd->faulted = true;
	avd->inflight = 1;
	avd->frames[0].state = AVD_FRAME_PREPARING;
	avd->frames[0].prog->cpu = (void *)0x1234;

	w.avd = avd;
	w.prog_cpu_during_retire = NULL;
	w.timed_out = false;
	init_completion(&w.done);

	t = kthread_run(avd_test_retire_thread, &w, "avd-retire-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(t));

	avd_queue_cleanup(avd);
	returned_early = !completion_done(&w.done);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&w.done,
							  msecs_to_jiffies(3000)),
			0UL);
	KUNIT_EXPECT_FALSE(test, w.timed_out);
	KUNIT_EXPECT_FALSE(test, returned_early);
	KUNIT_EXPECT_PTR_EQ(test, w.prog_cpu_during_retire, (void *)0x1234);
	KUNIT_EXPECT_NULL(test, avd->frames[0].prog->cpu);
}

static unsigned int avd_test_apple_pack_calls;

static int avd_test_apple_pack_cmd(struct avd_ctx *ctx, struct avd_frame *f)
{
	avd_test_apple_pack_calls++;
	return -EAGAIN;
}

static void avd_apple_submit_validates_fp(struct kunit *test)
{
	static const struct avd_codec_frame_ops frame_ops = {
		.pack_cmd = avd_test_apple_pack_cmd,
	};
	static const struct avd_coded_fmt_desc desc = {
		.frame_ops = &frame_ops,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame *f;
	struct avd_buf *fp;
	u32 *words;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	fp = kunit_kzalloc(test, sizeof(*fp), GFP_KERNEL);
	words = kunit_kcalloc(test, 2, sizeof(*words), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_NOT_NULL(test, fp);
	KUNIT_ASSERT_NOT_NULL(test, words);

	ctx->dev = avd;
	ctx->coded_fmt_desc = &desc;
	f->ctx = ctx;
	fp->cpu = words;
	fp->size = 4;
	f->fp = fp;
	avd_test_apple_pack_calls = 0;

	/* Undersized fp buffer must be rejected before reading selector at +4. */
	KUNIT_ASSERT_EQ(test, avd_apple_backend.submit(avd, f), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, avd_test_apple_pack_calls, 0U);

	/* NULL fp pointer must be rejected without dereferencing f->fp->cpu. */
	f->fp = NULL;
	KUNIT_EXPECT_EQ(test, avd_apple_backend.submit(avd, f), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, avd_test_apple_pack_calls, 0U);
}

static void avd_apple_complete_reply_skips_null_ctx(struct kunit *test)
{
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_apple_reply reply = {
		.client = 5,
		.frame = 0x42,
		.status = -EIO,
	};

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	spin_lock_init(&avd->queue_lock);
	ctx->client_id = 5;

	/* Slot 0 models a torn/retired slot with NULL ctx; slot 1 matches reply. */
	avd->frames[0].idx = 0;
	avd->frames[0].state = AVD_FRAME_SUBMITTED;
	avd->frames[0].frame_num = 0x42;
	avd->frames[0].ctx = NULL;

	avd->frames[1].idx = 1;
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(&avd->frames[1], ctx, 1), 0);
	avd->frames[1].state = AVD_FRAME_SUBMITTED;
	avd->frames[1].frame_num = 0x42;

	KUNIT_EXPECT_TRUE(test, avd_apple_complete_reply(avd, &reply));
	KUNIT_EXPECT_EQ(test, avd->frames[0].state, AVD_FRAME_SUBMITTED);
	KUNIT_EXPECT_EQ(test, avd->frames[1].state, AVD_FRAME_DONE);
	KUNIT_EXPECT_EQ(test, avd->frames[1].status, -EIO);

	/* Duplicate or unmatched replies must not report completion. */
	KUNIT_EXPECT_FALSE(test, avd_apple_complete_reply(avd, &reply));
}

static void avd_test_qfw_configure_stream(struct avd_dev *avd, dma_addr_t addr,
					  u8 fifo_idx, u32 vp_slot)
{
}

static unsigned int avd_test_qfw_vp_done_calls;

static void avd_test_qfw_vp_done_cb(struct avd_ctx *ctx,
				    struct vb2_v4l2_buffer *dst)
{
	avd_test_qfw_vp_done_calls++;
}

static void avd_qfw_vp_done_flag_test(struct kunit *test)
{
	static const struct avd_coded_fmt_ops ops = {
		.vp_done = avd_test_qfw_vp_done_cb,
	};
	static const struct avd_codec_frame_ops frame_ops = {};
	static const struct avd_coded_fmt_desc desc = {
		.ops = &ops,
	};
	static const struct avd_coded_fmt_desc frame_ops_desc = {
		.frame_ops = &frame_ops,
	};
	static const struct avd_coded_fmt_desc dual_ops_desc = {
		.ops = &ops,
		.frame_ops = &frame_ops,
	};
	static const struct avd_variant variant = {
		.revision = 4,
		.fifo_slots = 15,
		.vp_slots = { 4, 4, 1, 3 },
		.configure_stream = avd_test_qfw_configure_stream,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame *f;
	struct avd_buf *prog;
	unsigned long lock_flags;
	u32 *words;
	u32 flags = 0;
	unsigned int hold = 0;
	unsigned int i;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	prog = kunit_kzalloc(test, sizeof(*prog), GFP_KERNEL);
	words = kunit_kcalloc(test, 4, sizeof(*words), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, prog);
	KUNIT_ASSERT_NOT_NULL(test, words);

	spin_lock_init(&avd->queue_lock);
	avd->variant = &variant;
	avd->capabilities = BIT(AVD_CODEC_VP9) | BIT(AVD_CODEC_AV1);
	ctx->dev = avd;
	ctx->coded_fmt_desc = &desc;
	prog->cpu = words;
	prog->size = 4 * sizeof(*words);
	f = &avd->frames[0];
	f->idx = 0;
	KUNIT_ASSERT_EQ(test, avd_slot_reserve(f, ctx, 1), 0);
	f->prog = prog;
	f->prog_words = 1;
	f->fifo_iova = 0x200000000ULL;
	f->cmd[0] = AVD_CODEC_VP9;

	/* Single-frame solo submit omits AVDQ_FLAG_VP_DONE (BIT(1)). */
	f->skip_vp_done = avd_slot_should_skip_vp_done(true, 1, 1, &hold);
	KUNIT_EXPECT_TRUE(test, f->skip_vp_done);
	KUNIT_EXPECT_EQ(test, hold, 0U);
	KUNIT_ASSERT_EQ(test, avd_qfw_kunit_submit_flags(avd, f, true, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, (u32)BIT(0));

	/*
	 * Single-frame PP completion without AVDQ_VP_NOTIFY still runs ops->vp_done()
	 * once before retirement, skips duplicate calls, and skips error completions.
	 */
	avd_test_qfw_vp_done_calls = 0;
	f->state = AVD_FRAME_DONE;
	f->vp_done = false;
	f->vp_retired = false;
	f->status = 0;
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 1U);
	KUNIT_EXPECT_TRUE(test, f->vp_retired);
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 1U);

	f->state = AVD_FRAME_SUBMITTED;
	f->vp_done = false;
	f->vp_retired = false;
	f->status = 0;
	spin_lock_irqsave(&avd->queue_lock, lock_flags);
	KUNIT_EXPECT_TRUE(test, avd_slot_complete(f, f->tag, -EIO));
	spin_unlock_irqrestore(&avd->queue_lock, lock_flags);
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 1U);
	KUNIT_EXPECT_TRUE(test, f->vp_retired);

	/* frame_ops-only codecs have no legacy ops->vp_done and must not dereference ops. */
	ctx->coded_fmt_desc = &frame_ops_desc;
	f->state = AVD_FRAME_DONE;
	f->vp_done = false;
	f->vp_retired = false;
	f->status = 0;
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 1U);
	KUNIT_EXPECT_TRUE(test, f->vp_retired);

	/*
	 * Codecs exposing both legacy ops and frame_ops still run ops->vp_done()
	 * on non-Apple backends, and skip it only on the Apple native backend.
	 */
	ctx->coded_fmt_desc = &dual_ops_desc;
	f->state = AVD_FRAME_DONE;
	f->vp_done = false;
	f->vp_retired = false;
	f->status = 0;
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 2U);
	KUNIT_EXPECT_TRUE(test, f->vp_retired);

	avd->backend = &avd_apple_backend;
	f->state = AVD_FRAME_DONE;
	f->vp_done = false;
	f->vp_retired = false;
	f->status = 0;
	avd_queue_kunit_retire_vp(avd);
	KUNIT_EXPECT_EQ(test, avd_test_qfw_vp_done_calls, 2U);
	KUNIT_EXPECT_TRUE(test, f->vp_retired);
	avd->backend = NULL;
	ctx->coded_fmt_desc = &desc;

	/* Pipelined 2-frame queued submit keeps AVDQ_FLAG_VP_DONE and arms hold. */
	f->skip_vp_done = avd_slot_should_skip_vp_done(true, 1, 2, &hold);
	KUNIT_EXPECT_FALSE(test, f->skip_vp_done);
	KUNIT_EXPECT_EQ(test, hold, AVD_VP_OVERLAP_HOLD);
	KUNIT_ASSERT_EQ(test, avd_qfw_kunit_submit_flags(avd, f, true, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, (u32)(BIT(0) | BIT(1)));

	/* Hold drains cleanly over AVD_VP_OVERLAP_HOLD solo frames before skipping again. */
	for (i = 0; i < AVD_VP_OVERLAP_HOLD; i++)
		KUNIT_EXPECT_FALSE(test, avd_slot_should_skip_vp_done(true, 1, 1, &hold));
	KUNIT_EXPECT_EQ(test, hold, 0U);
	KUNIT_EXPECT_TRUE(test, avd_slot_should_skip_vp_done(true, 1, 1, &hold));

	/*
	 * Contrasting 2-frame async pipeline: frame 2 arrives while frame 1 is in
	 * flight; retire sees ready_src_bufs > 0 and arms hold so frame 2 enables
	 * AVDQ_FLAG_VP_DONE and restores VP/PP overlap immediately.
	 */
	avd_slot_note_retire_queue(1, &hold);
	KUNIT_EXPECT_EQ(test, hold, AVD_VP_OVERLAP_HOLD);
	f->skip_vp_done = avd_slot_should_skip_vp_done(true, 1, 1, &hold);
	KUNIT_EXPECT_FALSE(test, f->skip_vp_done);
	KUNIT_ASSERT_EQ(test, avd_qfw_kunit_submit_flags(avd, f, true, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, (u32)(BIT(0) | BIT(1)));

	/* Multi-stream (inflight > 1) also keeps AVDQ_FLAG_VP_DONE armed. */
	hold = 0;
	f->skip_vp_done = avd_slot_should_skip_vp_done(true, 2, 1, &hold);
	KUNIT_EXPECT_FALSE(test, f->skip_vp_done);
	KUNIT_EXPECT_EQ(test, hold, AVD_VP_OVERLAP_HOLD);
}

struct avd_iso_ctx_state {
	bool auto_complete;
	bool return_ebusy;
	unsigned int submits;
	unsigned int done_ok;
	unsigned int done_err;
};

struct avd_iso_fixture {
	struct avd_dev avd;
	unsigned int boots;
	unsigned int shutdowns;
	unsigned int submits;
	bool rearm_reset_on_shutdown;
	struct avd_ctx *rearm_culprit;
};

static struct avd_iso_fixture *avd_iso_from_dev(struct avd_dev *avd)
{
	return container_of(avd, struct avd_iso_fixture, avd);
}

static int avd_iso_boot(struct avd_dev *avd)
{
	avd_iso_from_dev(avd)->boots++;
	return 0;
}

static void avd_iso_shutdown(struct avd_dev *avd)
{
	struct avd_iso_fixture *fix = avd_iso_from_dev(avd);

	fix->shutdowns++;
	if (fix->rearm_reset_on_shutdown) {
		unsigned long flags;

		fix->rearm_reset_on_shutdown = false;
		spin_lock_irqsave(&avd->queue_lock, flags);
		avd->reset_pending = true;
		avd->reset_culprit = fix->rearm_culprit;
		spin_unlock_irqrestore(&avd->queue_lock, flags);
	}
}

static unsigned int avd_iso_max_inflight(struct avd_dev *avd)
{
	return 4;
}

static int avd_iso_submit(struct avd_dev *avd, struct avd_frame *f)
{
	struct avd_iso_ctx_state *st = f->ctx->priv;

	if (st->return_ebusy)
		return -EBUSY;
	avd_iso_from_dev(avd)->submits++;
	st->submits++;
	if (st->auto_complete)
		avd_frame_complete(avd, f->tag, 0);
	return 0;
}

static const struct avd_backend_ops avd_iso_backend = {
	.name = "test-iso",
	.boot = avd_iso_boot,
	.shutdown = avd_iso_shutdown,
	.max_inflight = avd_iso_max_inflight,
	.submit = avd_iso_submit,
};

static int avd_iso_codec_run(struct avd_ctx *ctx)
{
	return 0;
}

static void avd_iso_codec_done(struct avd_ctx *ctx,
			       struct vb2_v4l2_buffer *src,
			       struct vb2_v4l2_buffer *dst,
			       enum vb2_buffer_state result)
{
	struct avd_iso_ctx_state *st = ctx->priv;

	if (result == VB2_BUF_STATE_DONE)
		st->done_ok++;
	else
		st->done_err++;
}

static const struct avd_coded_fmt_ops avd_iso_codec_ops = {
	.run = avd_iso_codec_run,
	.done = avd_iso_codec_done,
};

static const struct avd_coded_fmt_desc avd_iso_fmt_desc = {
	.fourcc = V4L2_PIX_FMT_H264_SLICE,
	.ops = &avd_iso_codec_ops,
};

static int avd_iso_vb2_queue_setup(struct vb2_queue *q,
				   unsigned int *num_buffers,
				   unsigned int *num_planes,
				   unsigned int sizes[],
				   struct device *alloc_devs[])
{
	return 0;
}

static void avd_iso_vb2_buf_queue(struct vb2_buffer *vb)
{
}

static const struct vb2_ops avd_iso_vb2_ops = {
	.queue_setup = avd_iso_vb2_queue_setup,
	.buf_queue = avd_iso_vb2_buf_queue,
};

static int avd_iso_m2m_queue_init(void *priv, struct vb2_queue *src_vq,
				  struct vb2_queue *dst_vq)
{
	struct avd_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes = VB2_MMAP;
	src_vq->drv_priv = ctx;
	src_vq->ops = &avd_iso_vb2_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->dev->vdev_lock;
	src_vq->dev = ctx->dev->dev;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst_vq->io_modes = VB2_MMAP;
	dst_vq->drv_priv = ctx;
	dst_vq->ops = &avd_iso_vb2_ops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->buf_struct_size = sizeof(struct avd_decoded_buffer);
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->dev->vdev_lock;
	dst_vq->dev = ctx->dev->dev;
	return vb2_queue_init(dst_vq);
}

static const struct v4l2_m2m_ops avd_iso_m2m_ops = {
	.device_run = avd_queue_run,
	.job_ready = avd_queue_ready,
	.job_abort = avd_queue_abort,
};

static struct avd_iso_fixture *avd_iso_init(struct kunit *test, const char *name)
{
	struct avd_iso_fixture *fix;
	struct avd_dev *avd;

	fix = kunit_kzalloc(test, sizeof(*fix), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix);
	avd = &fix->avd;
	avd->dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(avd->dev), 0);
	pm_runtime_enable(avd->dev);
	pm_runtime_forbid(avd->dev);
	mutex_init(&avd->vdev_lock);

	avd_pm_init(avd, &avd_iso_backend, &avd_pm_queue_ops);
	avd->pm.dart_active = true;
	KUNIT_ASSERT_EQ(test, avd_queue_init(avd), 0);

	avd->m2m_dev = v4l2_m2m_init(&avd_iso_m2m_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(avd->m2m_dev));
	return fix;
}

static struct avd_ctx *avd_iso_add_ctx(struct kunit *test, struct avd_dev *avd,
				       kuid_t uid, bool auto_complete)
{
	struct avd_iso_ctx_state *st;
	struct avd_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, st);

	st->auto_complete = auto_complete;
	ctx->dev = avd;
	ctx->uid = uid;
	ctx->priv = st;
	ctx->coded_fmt_desc = &avd_iso_fmt_desc;
	ctx->next_dep = AVD_DEP_NONE;
	spin_lock_init(&ctx->ref_lock);
	init_waitqueue_head(&ctx->ref_wait);
	INIT_LIST_HEAD(&ctx->refs);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(avd->m2m_dev, ctx,
					    avd_iso_m2m_queue_init);
	KUNIT_ASSERT_FALSE(test, IS_ERR(ctx->fh.m2m_ctx));
	ctx->fh.m2m_ctx->out_q_ctx.q.streaming = 1;
	ctx->fh.m2m_ctx->cap_q_ctx.q.streaming = 1;
	avd_queue_add_ctx(ctx);
	return ctx;
}

static void avd_iso_del_ctx(struct avd_ctx *ctx)
{
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;

	avd_queue_del_ctx(ctx);
	cancel_work_sync(&ctx->submit_work);
	m2m->out_q_ctx.q.streaming = 0;
	m2m->cap_q_ctx.q.streaming = 0;
	INIT_LIST_HEAD(&m2m->out_q_ctx.q.done_list);
	INIT_LIST_HEAD(&m2m->cap_q_ctx.q.done_list);
	v4l2_m2m_ctx_release(m2m);
}

static void avd_iso_queue_frame(struct avd_ctx *ctx,
				struct v4l2_m2m_buffer *src,
				struct avd_decoded_buffer *dst)
{
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;

	memset(src, 0, sizeof(*src));
	memset(dst, 0, sizeof(*dst));
	src->vb.vb2_buf.vb2_queue = &m2m->out_q_ctx.q;
	src->vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb.vb2_buf.state = VB2_BUF_STATE_ACTIVE;
	atomic_inc(&m2m->out_q_ctx.q.owned_by_drv_count);

	dst->base.vb.vb2_buf.vb2_queue = &m2m->cap_q_ctx.q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.state = VB2_BUF_STATE_ACTIVE;
	atomic_inc(&m2m->cap_q_ctx.q.owned_by_drv_count);

	v4l2_m2m_buf_queue(m2m, &src->vb);
	v4l2_m2m_buf_queue(m2m, &dst->base.vb);
	v4l2_m2m_try_schedule(m2m);
	flush_work(&ctx->submit_work);
}

static void avd_iso_expire_ctx(struct avd_dev *avd, struct avd_ctx *ctx)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&avd->queue_lock, flags);
	for (i = 0; i < AVD_MAX_FRAMES; i++) {
		if (avd->frames[i].state == AVD_FRAME_SUBMITTED &&
		    avd->frames[i].ctx == ctx)
			avd->frames[i].deadline = jiffies - 1;
	}
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);
}

/*
 * A timeout in context A marks A broken while an innocent concurrent context B
 * has its in-flight frame aborted cleanly, stays healthy, and decodes its next
 * frame after the reset.
 */
static void avd_reset_isolates_unaffected_context(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-iso-reset");
	struct avd_dev *avd = &fix->avd;
	struct avd_ctx *ctx_a, *ctx_b;
	struct avd_iso_ctx_state *st_a, *st_b;
	struct v4l2_m2m_buffer *src_a1, *src_a2, *src_b1, *src_b2;
	struct avd_decoded_buffer *dst_a1, *dst_a2, *dst_b1, *dst_b2;

	ctx_a = avd_iso_add_ctx(test, avd, KUIDT_INIT(1000), false);
	ctx_b = avd_iso_add_ctx(test, avd, KUIDT_INIT(1001), false);
	st_a = ctx_a->priv;
	st_b = ctx_b->priv;

	src_a1 = kunit_kzalloc(test, sizeof(*src_a1), GFP_KERNEL);
	src_a2 = kunit_kzalloc(test, sizeof(*src_a2), GFP_KERNEL);
	src_b1 = kunit_kzalloc(test, sizeof(*src_b1), GFP_KERNEL);
	src_b2 = kunit_kzalloc(test, sizeof(*src_b2), GFP_KERNEL);
	dst_a1 = kunit_kzalloc(test, sizeof(*dst_a1), GFP_KERNEL);
	dst_a2 = kunit_kzalloc(test, sizeof(*dst_a2), GFP_KERNEL);
	dst_b1 = kunit_kzalloc(test, sizeof(*dst_b1), GFP_KERNEL);
	dst_b2 = kunit_kzalloc(test, sizeof(*dst_b2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src_a1);
	KUNIT_ASSERT_NOT_NULL(test, src_a2);
	KUNIT_ASSERT_NOT_NULL(test, src_b1);
	KUNIT_ASSERT_NOT_NULL(test, src_b2);
	KUNIT_ASSERT_NOT_NULL(test, dst_a1);
	KUNIT_ASSERT_NOT_NULL(test, dst_a2);
	KUNIT_ASSERT_NOT_NULL(test, dst_b1);
	KUNIT_ASSERT_NOT_NULL(test, dst_b2);

	/* Both contexts have one frame in flight concurrently. */
	avd_iso_queue_frame(ctx_a, src_a1, dst_a1);
	avd_iso_queue_frame(ctx_b, src_b1, dst_b1);
	KUNIT_ASSERT_EQ(test, avd->inflight, 2U);

	/* Only ctx_a's frame expires; the reset must blame ctx_a alone. */
	avd_iso_expire_ctx(avd, ctx_a);

	KUNIT_EXPECT_EQ(test, avd->inflight, 0U);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 1U);
	KUNIT_EXPECT_FALSE(test, avd->faulted);
	KUNIT_EXPECT_EQ(test, avd->rest_until, 0UL);

	KUNIT_EXPECT_TRUE(test, ctx_a->broken);
	KUNIT_EXPECT_EQ(test, ctx_a->hw_errors, 1U);
	KUNIT_EXPECT_EQ(test, dst_a1->base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);

	KUNIT_EXPECT_FALSE(test, ctx_b->broken);
	KUNIT_EXPECT_EQ(test, ctx_b->hw_errors, 0U);
	KUNIT_EXPECT_EQ(test, dst_b1->base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);

	/* Context B decodes its next frame cleanly after recovery. */
	st_b->auto_complete = true;
	avd_iso_queue_frame(ctx_b, src_b2, dst_b2);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, dst_b2->base.vb.vb2_buf.state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, st_b->done_ok, 1U);
	KUNIT_EXPECT_FALSE(test, ctx_b->broken);
	KUNIT_EXPECT_EQ(test, ctx_b->hw_errors, 0U);

	/* Context A rejects further submissions before touching hardware. */
	avd_iso_queue_frame(ctx_a, src_a2, dst_a2);
	KUNIT_EXPECT_EQ(test, dst_a2->base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, st_a->submits, 1U);

	avd_iso_del_ctx(ctx_b);
	avd_iso_del_ctx(ctx_a);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

/*
 * Repeated timeouts from UID 1 throttle UID 1 across new contexts before the
 * global storm park can trip, while UID 2 continues decoding unaffected.
 */
static void avd_uid_timeout_throttle_isolates_other_uids(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-uid-throttle");
	struct avd_dev *avd = &fix->avd;
	kuid_t uid1 = KUIDT_INIT(1000), uid2 = KUIDT_INIT(2000);
	struct avd_ctx *ctx_a1, *ctx_a2, *ctx_a3, *ctx_b;
	struct avd_iso_ctx_state *st_a3, *st_b;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;

	src = kunit_kcalloc(test, 5, sizeof(*src), GFP_KERNEL);
	dst = kunit_kcalloc(test, 5, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	ctx_a1 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_a2 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_a3 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_b = avd_iso_add_ctx(test, avd, uid2, true);
	st_a3 = ctx_a3->priv;
	st_b = ctx_b->priv;

	/* First timeout from UID 1 on ctx_a1. */
	avd_iso_queue_frame(ctx_a1, &src[0], &dst[0]);
	avd_iso_expire_ctx(avd, ctx_a1);
	KUNIT_EXPECT_TRUE(test, ctx_a1->broken);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 1U);
	mutex_lock(&avd->queue_mutex);
	KUNIT_EXPECT_FALSE(test, avd_uid_is_throttled(avd, uid1, jiffies));
	mutex_unlock(&avd->queue_mutex);

	/* Second timeout from UID 1 on a fresh context ctx_a2 hits UID cap. */
	avd_iso_queue_frame(ctx_a2, &src[1], &dst[1]);
	avd_iso_expire_ctx(avd, ctx_a2);
	KUNIT_EXPECT_TRUE(test, ctx_a2->broken);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 2U);
	KUNIT_EXPECT_EQ(test, avd->rest_until, 0UL);
	mutex_lock(&avd->queue_mutex);
	KUNIT_EXPECT_TRUE(test, avd_uid_is_throttled(avd, uid1, jiffies));
	KUNIT_EXPECT_FALSE(test, avd_uid_is_throttled(avd, uid2, jiffies));
	mutex_unlock(&avd->queue_mutex);

	/* Third context of UID 1 is rejected without submitting or storm-parking. */
	avd_iso_queue_frame(ctx_a3, &src[2], &dst[2]);
	KUNIT_EXPECT_EQ(test, dst[2].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, st_a3->submits, 0U);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 2U);
	KUNIT_EXPECT_EQ(test, avd->rest_until, 0UL);

	/* UID 2 continues decoding cleanly. */
	avd_iso_queue_frame(ctx_b, &src[3], &dst[3]);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, dst[3].base.vb.vb2_buf.state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, st_b->done_ok, 1U);
	KUNIT_EXPECT_FALSE(test, ctx_b->broken);

	/* Once the storm window expires, UID 1 is no longer throttled. */
	mutex_lock(&avd->queue_mutex);
	KUNIT_EXPECT_FALSE(test,
			   avd_uid_is_throttled(avd, uid1,
						jiffies + msecs_to_jiffies(60001)));
	mutex_unlock(&avd->queue_mutex);

	avd_iso_del_ctx(ctx_b);
	avd_iso_del_ctx(ctx_a3);
	avd_iso_del_ctx(ctx_a2);
	avd_iso_del_ctx(ctx_a1);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

static void avd_uid_tracker_table_bounds(struct kunit *test)
{
	struct avd_dev *avd;
	unsigned long base = 1000;
	unsigned int i;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	avd->dev = kunit_device_register(test, "avd-uid-table");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	mutex_init(&avd->queue_mutex);

	mutex_lock(&avd->queue_mutex);
	/* Throttle UID 100, then fill the remaining slots with other UIDs. */
	avd_uid_record_timeout(avd, KUIDT_INIT(100), base);
	avd_uid_record_timeout(avd, KUIDT_INIT(100), base + 1);
	KUNIT_EXPECT_TRUE(test,
			  avd_uid_is_throttled(avd, KUIDT_INIT(100), base + 2));

	for (i = 0; i < AVD_UID_TRACK_SLOTS + 4; i++)
		avd_uid_record_timeout(avd, KUIDT_INIT(200 + i), base + 10 + i);

	/* Single-timeout UIDs evict each other before evicting a throttled UID. */
	KUNIT_EXPECT_TRUE(test,
			  avd_uid_is_throttled(avd, KUIDT_INIT(100),
					       base + 10 + AVD_UID_TRACK_SLOTS + 5));
	KUNIT_EXPECT_FALSE(test,
			   avd_uid_is_throttled(avd, KUIDT_INIT(200),
						base + 10 + AVD_UID_TRACK_SLOTS + 5));
	mutex_unlock(&avd->queue_mutex);
}

/*
 * Deleting a context clears any stale reset_culprit pointing to it under
 * queue_lock, and a reset_pending re-armed before shutdown completes is
 * cleared before IRQs reopen so it cannot trigger a spurious second reset.
 */
static void avd_reset_clears_pending_and_del_ctx_clears_culprit(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-reset-pending");
	struct avd_dev *avd = &fix->avd;
	struct avd_ctx *ctx_a, *ctx_b;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;
	unsigned long flags;

	ctx_a = avd_iso_add_ctx(test, avd, KUIDT_INIT(1000), false);
	ctx_b = avd_iso_add_ctx(test, avd, KUIDT_INIT(1001), false);
	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	/* avd_queue_del_ctx() clears reset_culprit only for the deleted ctx. */
	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->reset_culprit = ctx_b;
	spin_unlock_irqrestore(&avd->queue_lock, flags);

	avd_iso_del_ctx(ctx_a);
	KUNIT_EXPECT_PTR_EQ(test, avd->reset_culprit, ctx_b);

	avd_iso_del_ctx(ctx_b);
	KUNIT_EXPECT_NULL(test, avd->reset_culprit);

	/*
	 * Re-arm reset_pending during shutdown (modeling a late IRQ before
	 * disable_irq); avd_reset_queue() must clear it before IRQs reopen so
	 * a subsequent worker run does not fire a second reset.
	 */
	ctx_a = avd_iso_add_ctx(test, avd, KUIDT_INIT(1002), false);
	avd_iso_queue_frame(ctx_a, src, dst);
	KUNIT_ASSERT_EQ(test, avd->inflight, 1U);

	fix->rearm_reset_on_shutdown = true;
	fix->rearm_culprit = ctx_a;
	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->reset_pending = true;
	avd->reset_culprit = ctx_a;
	spin_unlock_irqrestore(&avd->queue_lock, flags);

	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);

	KUNIT_EXPECT_FALSE(test, avd->reset_pending);
	KUNIT_EXPECT_NULL(test, avd->reset_culprit);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->boots, 1U);
	KUNIT_EXPECT_TRUE(test, ctx_a->broken);

	/* A second worker run must not trigger a spurious second reset. */
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, avd->storm_count, 1U);
	KUNIT_EXPECT_EQ(test, fix->boots, 1U);

	avd_iso_del_ctx(ctx_a);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

/*
 * An unaffected context's frame already in AVD_FRAME_DONE with its own error
 * status must not be overwritten with reset_aborted during another context's
 * reset, so its own error accounting still runs on retirement.
 */
static void avd_reset_preserves_done_error_accounting(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-done-err");
	struct avd_dev *avd = &fix->avd;
	struct avd_ctx *ctx_a, *ctx_b;
	struct avd_iso_ctx_state *st_b;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;
	struct avd_frame *f_b2 = NULL;
	unsigned long flags;
	unsigned int i;

	src = kunit_kcalloc(test, 3, sizeof(*src), GFP_KERNEL);
	dst = kunit_kcalloc(test, 3, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	ctx_a = avd_iso_add_ctx(test, avd, KUIDT_INIT(1000), false);
	ctx_b = avd_iso_add_ctx(test, avd, KUIDT_INIT(1001), false);
	ctx_b->max_frames = 2;
	st_b = ctx_b->priv;

	/* Submit A1, B1, and B2 concurrently. */
	avd_iso_queue_frame(ctx_a, &src[0], &dst[0]);
	avd_iso_queue_frame(ctx_b, &src[1], &dst[1]);
	avd_iso_queue_frame(ctx_b, &src[2], &dst[2]);
	KUNIT_ASSERT_EQ(test, avd->inflight, 3U);

	/* Complete B2 with its own -EIO while B1 stays SUBMITTED (holds retire). */
	spin_lock_irqsave(&avd->queue_lock, flags);
	for (i = 0; i < AVD_MAX_FRAMES; i++) {
		if (avd->frames[i].state == AVD_FRAME_SUBMITTED &&
		    avd->frames[i].ctx == ctx_b &&
		    (!f_b2 || avd->frames[i].seq > f_b2->seq))
			f_b2 = &avd->frames[i];
	}
	KUNIT_ASSERT_NOT_NULL(test, f_b2);
	KUNIT_ASSERT_TRUE(test, avd_slot_complete(f_b2, f_b2->tag, -EIO));
	spin_unlock_irqrestore(&avd->queue_lock, flags);

	/* Expire only ctx_a's frame; reset must preserve B2's -EIO accounting. */
	avd_iso_expire_ctx(avd, ctx_a);

	KUNIT_EXPECT_EQ(test, avd->inflight, 0U);
	KUNIT_EXPECT_TRUE(test, ctx_a->broken);
	KUNIT_EXPECT_EQ(test, ctx_a->hw_errors, 1U);
	KUNIT_EXPECT_TRUE(test, ctx_b->broken);
	KUNIT_EXPECT_EQ(test, ctx_b->hw_errors, 1U);
	KUNIT_EXPECT_EQ(test, st_b->done_err, 2U);
	KUNIT_EXPECT_EQ(test, dst[1].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, dst[2].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);

	avd_iso_del_ctx(ctx_b);
	avd_iso_del_ctx(ctx_a);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

static void avd_iso_expire_uid_window(struct avd_dev *avd, kuid_t uid)
{
	unsigned int i;

	mutex_lock(&avd->queue_mutex);
	for (i = 0; i < AVD_UID_TRACK_SLOTS; i++) {
		if (avd->uid_timeouts[i].valid &&
		    uid_eq(avd->uid_timeouts[i].uid, uid))
			avd->uid_timeouts[i].window_start =
				jiffies - msecs_to_jiffies(60001);
	}
	mutex_unlock(&avd->queue_mutex);
}

/*
 * Throttling a UID fails frames on healthy peer contexts of the same UID
 * (both on new submission and on already-RESERVED slots in avd_queue_worker)
 * without setting ctx->broken, so the healthy stream resumes decoding once
 * the throttle window expires without needing STREAMON.
 */
static void avd_uid_throttle_preserves_healthy_same_uid_stream(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-uid-peer");
	struct avd_dev *avd = &fix->avd;
	kuid_t uid1 = KUIDT_INIT(1000);
	struct avd_ctx *ctx_bad1, *ctx_bad2, *ctx_good;
	struct avd_iso_ctx_state *st_good;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;

	src = kunit_kcalloc(test, 5, sizeof(*src), GFP_KERNEL);
	dst = kunit_kcalloc(test, 5, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	ctx_bad1 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_bad2 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_good = avd_iso_add_ctx(test, avd, uid1, true);
	st_good = ctx_good->priv;

	/* Two timeouts from peer contexts throttle uid1. */
	avd_iso_queue_frame(ctx_bad1, &src[0], &dst[0]);
	avd_iso_expire_ctx(avd, ctx_bad1);
	avd_iso_queue_frame(ctx_bad2, &src[1], &dst[1]);
	avd_iso_expire_ctx(avd, ctx_bad2);

	KUNIT_EXPECT_TRUE(test, ctx_bad1->broken);
	KUNIT_EXPECT_TRUE(test, ctx_bad2->broken);
	KUNIT_EXPECT_FALSE(test, ctx_good->broken);
	KUNIT_EXPECT_EQ(test, ctx_good->hw_errors, 0U);

	/* New submission on ctx_good fails during throttle without breaking it. */
	avd_iso_queue_frame(ctx_good, &src[2], &dst[2]);
	KUNIT_EXPECT_EQ(test, dst[2].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, st_good->submits, 0U);
	KUNIT_EXPECT_FALSE(test, ctx_good->broken);
	KUNIT_EXPECT_EQ(test, ctx_good->hw_errors, 0U);

	/*
	 * Also verify the avd_queue_worker() RESERVED-slot throttle path:
	 * park a frame in RESERVED via -EBUSY, trip the UID throttle, and
	 * flush queue_work; ctx_good must stay unbroken.
	 */
	avd_iso_expire_uid_window(avd, uid1);
	st_good->return_ebusy = true;
	avd_iso_queue_frame(ctx_good, &src[3], &dst[3]);
	KUNIT_ASSERT_EQ(test, avd->inflight, 1U);

	mutex_lock(&avd->queue_mutex);
	avd_uid_record_timeout(avd, uid1, jiffies);
	avd_uid_record_timeout(avd, uid1, jiffies);
	mutex_unlock(&avd->queue_mutex);

	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, avd->inflight, 0U);
	KUNIT_EXPECT_EQ(test, dst[3].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, st_good->submits, 0U);
	KUNIT_EXPECT_FALSE(test, ctx_good->broken);
	KUNIT_EXPECT_EQ(test, ctx_good->hw_errors, 0U);

	/* After the window expires, ctx_good decodes again without STREAMON. */
	avd_iso_expire_uid_window(avd, uid1);
	st_good->return_ebusy = false;
	avd_iso_queue_frame(ctx_good, &src[4], &dst[4]);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, dst[4].base.vb.vb2_buf.state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, st_good->done_ok, 1U);
	KUNIT_EXPECT_FALSE(test, ctx_good->broken);
	KUNIT_EXPECT_EQ(test, ctx_good->hw_errors, 0U);

	avd_iso_del_ctx(ctx_good);
	avd_iso_del_ctx(ctx_bad2);
	avd_iso_del_ctx(ctx_bad1);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

/*
 * A fatal firmware error with indeterminate culprit (reset_culprit == NULL)
 * while multiple contexts of the same UID are in flight still counts that UID
 * against its timeout limit, preventing a single user from bypassing the
 * per-UID throttle by running two streams. When multiple distinct UIDs are in
 * flight, neither UID is falsely counted.
 */
static void avd_fatal_reset_multi_ctx_same_uid_counts_uid(struct kunit *test)
{
	struct avd_iso_fixture *fix = avd_iso_init(test, "avd-fatal-same-uid");
	struct avd_dev *avd = &fix->avd;
	kuid_t uid1 = KUIDT_INIT(1000), uid2 = KUIDT_INIT(2000);
	kuid_t uid3 = KUIDT_INIT(3000);
	struct avd_ctx *ctx_a1, *ctx_a2, *ctx_b, *ctx_c;
	struct avd_iso_ctx_state *st_a1, *st_b;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;
	unsigned long flags;
	unsigned int submits_before;

	src = kunit_kcalloc(test, 8, sizeof(*src), GFP_KERNEL);
	dst = kunit_kcalloc(test, 8, sizeof(*dst), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);

	ctx_a1 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_a2 = avd_iso_add_ctx(test, avd, uid1, false);
	ctx_b = avd_iso_add_ctx(test, avd, uid2, true);
	ctx_c = avd_iso_add_ctx(test, avd, uid3, false);
	st_a1 = ctx_a1->priv;
	st_b = ctx_b->priv;

	/* Round 1: two contexts of uid1 in flight when fatal reset fires. */
	avd_iso_queue_frame(ctx_a1, &src[0], &dst[0]);
	avd_iso_queue_frame(ctx_a2, &src[1], &dst[1]);
	KUNIT_ASSERT_EQ(test, avd->inflight, 2U);

	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->reset_pending = true;
	avd->reset_culprit = NULL;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);

	KUNIT_EXPECT_EQ(test, avd->inflight, 0U);
	KUNIT_EXPECT_FALSE(test, ctx_a1->broken);
	KUNIT_EXPECT_FALSE(test, ctx_a2->broken);
	mutex_lock(&avd->queue_mutex);
	KUNIT_EXPECT_FALSE(test, avd_uid_is_throttled(avd, uid1, jiffies));
	mutex_unlock(&avd->queue_mutex);

	/* Round 2: second multi-ctx fatal reset from uid1 trips uid1 throttle. */
	avd_iso_queue_frame(ctx_a1, &src[2], &dst[2]);
	avd_iso_queue_frame(ctx_a2, &src[3], &dst[3]);
	KUNIT_ASSERT_EQ(test, avd->inflight, 2U);

	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->reset_pending = true;
	avd->reset_culprit = NULL;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);

	KUNIT_EXPECT_EQ(test, avd->inflight, 0U);
	KUNIT_EXPECT_EQ(test, avd->rest_until, 0UL);
	mutex_lock(&avd->queue_mutex);
	KUNIT_EXPECT_TRUE(test, avd_uid_is_throttled(avd, uid1, jiffies));
	KUNIT_EXPECT_FALSE(test, avd_uid_is_throttled(avd, uid2, jiffies));
	mutex_unlock(&avd->queue_mutex);

	/* Further submissions from uid1 are blocked; uid2 decodes cleanly. */
	submits_before = st_a1->submits;
	avd_iso_queue_frame(ctx_a1, &src[4], &dst[4]);
	KUNIT_EXPECT_EQ(test, dst[4].base.vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, st_a1->submits, submits_before);
	KUNIT_EXPECT_EQ(test, avd->rest_until, 0UL);

	avd_iso_queue_frame(ctx_b, &src[5], &dst[5]);
	flush_delayed_work(&avd->queue_work);
	KUNIT_EXPECT_EQ(test, dst[5].base.vb.vb2_buf.state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, st_b->done_ok, 1U);

	/*
	 * Control: indeterminate fatal reset with two distinct UIDs (uid2 and
	 * uid3) in flight must not charge either UID.
	 */
	avd->storm_count = 0;
	st_b->auto_complete = false;
	avd_iso_queue_frame(ctx_b, &src[6], &dst[6]);
	avd_iso_queue_frame(ctx_c, &src[7], &dst[7]);
	KUNIT_ASSERT_EQ(test, avd->inflight, 2U);

	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->reset_pending = true;
	avd->reset_culprit = NULL;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	flush_delayed_work(&avd->queue_work);

	mutex_lock(&avd->queue_mutex);
	for (unsigned int i = 0; i < AVD_UID_TRACK_SLOTS; i++) {
		if (!avd->uid_timeouts[i].valid)
			continue;
		KUNIT_EXPECT_FALSE(test, uid_eq(avd->uid_timeouts[i].uid, uid2));
		KUNIT_EXPECT_FALSE(test, uid_eq(avd->uid_timeouts[i].uid, uid3));
	}
	mutex_unlock(&avd->queue_mutex);

	avd_iso_del_ctx(ctx_c);
	avd_iso_del_ctx(ctx_b);
	avd_iso_del_ctx(ctx_a2);
	avd_iso_del_ctx(ctx_a1);
	avd_queue_cleanup(avd);
	v4l2_m2m_release(avd->m2m_dev);
	pm_runtime_allow(avd->dev);
	pm_runtime_disable(avd->dev);
}

static struct kunit_case avd_queue_cases[] = {
	KUNIT_CASE(avd_slots_and_tags),
	KUNIT_CASE(avd_tag_wrap),
	KUNIT_CASE(avd_retirement_order),
	KUNIT_CASE(avd_watchdog_and_retry),
	KUNIT_CASE(avd_completion_parser),
	KUNIT_CASE(avd_command_builders),
	KUNIT_CASE(avd_dispatch_reservation),
	KUNIT_CASE(avd_submit_order),
	KUNIT_CASE(avd_open_submit_needs_fifo),
	KUNIT_CASE(avd_open_drain_clears_compat_ctx),
	KUNIT_CASE(avd_open_reset_clears_compat_ctx),
	KUNIT_CASE(avd_preparing_state_invariants),
	KUNIT_CASE(avd_dst_fence_multiplane_and_dedup),
	KUNIT_CASE(avd_dst_fence_ww_contention_and_lock_order),
	KUNIT_CASE(avd_cleanup_serializes_retiring_frame),
	KUNIT_CASE(avd_apple_submit_validates_fp),
	KUNIT_CASE(avd_apple_complete_reply_skips_null_ctx),
	KUNIT_CASE(avd_qfw_vp_done_flag_test),
	KUNIT_CASE(avd_reset_isolates_unaffected_context),
	KUNIT_CASE(avd_uid_timeout_throttle_isolates_other_uids),
	KUNIT_CASE(avd_uid_tracker_table_bounds),
	KUNIT_CASE(avd_reset_clears_pending_and_del_ctx_clears_culprit),
	KUNIT_CASE(avd_reset_preserves_done_error_accounting),
	KUNIT_CASE(avd_uid_throttle_preserves_healthy_same_uid_stream),
	KUNIT_CASE(avd_fatal_reset_multi_ctx_same_uid_counts_uid),
	{}
};

static struct kunit_suite avd_queue_suite = {
	.name = "apple-avd-queue",
	.test_cases = avd_queue_cases,
};

kunit_test_suite(avd_queue_suite);
