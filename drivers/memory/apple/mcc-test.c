// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by mcc.c to exercise allocation failure and cache handoff. */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/sizes.h>
#include <linux/vmalloc.h>

struct apple_mcc_test {
	struct apple_mcc mcc;
	unsigned int reject_plane;
	unsigned long attempted;
	unsigned long disabled;
	unsigned long flushed;
	u32 dcs_ctl_val[MCC_MAX_DCS_CH];
	unsigned int dcs_ctl_reads[MCC_MAX_DCS_CH];
	unsigned int dcs_ctl_writes[MCC_MAX_DCS_CH];
	unsigned int t8132_disable_calls;
	unsigned int t8132_enable_calls;
	int t8132_disable_ret;
	int restored_cold;
	bool via_fw;
	unsigned int t8142_dcs_reads[T8142_DCS_NCHAN];
	unsigned int t8142_dcs_writes[T8142_DCS_NCHAN];
	unsigned int t8142_amcc_reads[4];
	unsigned int t8142_bcast_writes;
};

static int apple_mcc_test_disable_t8132(struct apple_mcc *mcc)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8132_disable_calls++;
	return ctx->t8132_disable_ret;
}

static int apple_mcc_test_enable_t8132(struct apple_mcc *mcc)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8132_enable_calls++;
	return 0;
}

#ifdef CONFIG_HIBERNATION
static int apple_mcc_test_restored_cold(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	return ctx->restored_cold;
}

static bool apple_mcc_test_suspend_via_firmware(void)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	return ctx->via_fw;
}

static u32 apple_mcc_test_t8142_dcs_read(struct apple_mcc *mcc, unsigned int ch)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8142_dcs_reads[ch]++;
	return readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
}

static void apple_mcc_test_t8142_dcs_write(struct apple_mcc *mcc,
					   unsigned int ch, u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8142_dcs_writes[ch]++;
	writel(val, mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
}

static u32 apple_mcc_test_t8142_amcc_read(struct apple_mcc *mcc,
					  unsigned int plane)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	if (plane < ARRAY_SIZE(ctx->t8142_amcc_reads))
		ctx->t8142_amcc_reads[plane]++;
	return readl(mcc->planes[plane] + T8142_AMCC_PG_OFF);
}

static void apple_mcc_test_t8142_bcast_write(struct apple_mcc *mcc, u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->t8142_bcast_writes++;
	writel(val, mcc->t8142_bcast + T8142_AMCC_PG_OFF);
}

static void apple_mcc_test_t8142_plane_write(struct apple_mcc *mcc,
					     unsigned int plane,
					     u32 val, u32 offset)
{
	if (offset == MCC_CACHE_FLUSH)
		val = 0;
	writel(val, mcc->planes[plane] + offset);
	if (offset == MCC_CACHE_WAYS) {
		u32 pwr = FIELD_PREP(MCC_CACHE_WAYS_POWERED, val) |
			  FIELD_PREP(MCC_CACHE_TAGS_POWERED, val);
		writel(pwr, mcc->planes[plane] + MCC_CACHE_POWER);
	}
}

#endif

static u32 apple_mcc_test_dcs_ctl_read(struct apple_mcc *mcc, unsigned int ch)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_ctl_reads[ch]++;
	return ctx->dcs_ctl_val[ch];
}

static void apple_mcc_test_dcs_ctl_write(struct apple_mcc *mcc, unsigned int ch,
					 u32 val)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	ctx->dcs_ctl_writes[ch]++;
	ctx->dcs_ctl_val[ch] = val;
}

static void apple_mcc_test_write(struct apple_mcc *mcc, unsigned int plane,
				 u32 val, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_mcc_test *ctx = test->priv;

	if (offset == MCC_ALLOC_DISABLE) {
		if (val) {
			ctx->disabled |= BIT(plane);
		} else {
			ctx->attempted |= BIT(plane);
			if (plane == ctx->reject_plane)
				return;
		}
	}
	if (offset == MCC_CACHE_FLUSH) {
		ctx->flushed |= BIT(plane);
		/* Model a cache whose flush completes immediately. */
		val = 0;
	}
	writel(val, mcc->planes[plane] + offset);
}

static struct apple_mcc_test *apple_mcc_test_alloc(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->nr_planes = 3;
	ctx->reject_plane = MCC_MAX_PLANES;
	for (i = 0; i < mcc->nr_planes; i++) {
		void *plane;

		plane = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, plane);
		mcc->planes[i] = (__force void __iomem *)plane;
		writel(1, mcc->planes[i] + MCC_ALLOC_DISABLE);
		writel(1, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 1), mcc->planes[i] + MCC_CACHE_POWER);
	}
	test->priv = ctx;
	kunit_activate_static_stub(test, apple_mcc_writel, apple_mcc_test_write);
	return ctx;
}

static void apple_mcc_test_partial_enable(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	unsigned int i;

	ctx->reject_plane = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_enable(mcc), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->attempted, BIT(0) | BIT(1));
	/* The failed plane's state is uncertain, so include it in cleanup. */
	KUNIT_EXPECT_EQ(test, ctx->disabled, BIT(0) | BIT(1));
	KUNIT_EXPECT_EQ(test, ctx->flushed, BIT(0) | BIT(1));
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 1U);
}

static void apple_mcc_test_quiesce(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;

	KUNIT_ASSERT_EQ(test, apple_mcc_enable(mcc), 0);
	mcc->enabled = true;
	apple_mcc_quiesce(mcc);
	KUNIT_EXPECT_EQ(test, ctx->attempted, 7UL);
	KUNIT_EXPECT_EQ(test, ctx->disabled, 7UL);
	KUNIT_EXPECT_EQ(test, ctx->flushed, 7UL);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
}

static void apple_mcc_test_not_ready(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;

	writel(0, mcc->planes[1] + MCC_CACHE_WAYS);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable(mcc), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->attempted, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->disabled, 0UL);
	KUNIT_EXPECT_EQ(test, ctx->flushed, 0UL);
}

static void apple_mcc_test_t8103_dcs_lp(struct kunit *test)
{
	struct apple_mcc *mcc;
	u32 *bcast, *dcs;
	unsigned int ch;

	mcc = kunit_kzalloc(test, sizeof(*mcc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mcc);
	bcast = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	dcs = kunit_kzalloc(test, T8103_DCS_NCHAN * 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bcast);
	KUNIT_ASSERT_NOT_NULL(test, dcs);

	mcc->bcast = (__force void __iomem *)bcast;
	mcc->dcs = (__force void __iomem *)dcs;
	mcc->dcs_stride = 0x100;
	mcc->dcs_lp = true;

	writel(0x00c8000a, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0100 + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, true);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | T8103_MCC_BCAST_LP_EN);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0100U + ch) | T8103_DCS_CTL_LP);

	/* Simulate a firmware-driven sleep clearing the gating bits; resume re-applies them. */
	writel(0x00c8000a, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0000 + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, false);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | T8103_MCC_BCAST_LP_EN);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0000U + ch) | T8103_DCS_CTL_LP);

	/* Teardown restores the pre-probe register values saved at probe. */
	apple_mcc_t8103_restore_lp(mcc);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP), 0x00c8000aU);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				0x070a0100U + ch);
}

static void apple_mcc_test_t8132_dcs_pg(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	test->priv = ctx;
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);

	/* Absent DCS child node (older DTB or T8122): zero MMIO. */
	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < MCC_MAX_DCS_CH; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[ch], 0U);
	}

	/* Four populated T8132 channels; ch 2 already has BIT(12) set at boot. */
	mcc->nr_dcs_ctl = 4;
	ctx->dcs_ctl_val[0] = 0x07070100U;
	ctx->dcs_ctl_val[1] = 0x07070100U;
	ctx->dcs_ctl_val[2] = 0x07071100U;
	ctx->dcs_ctl_val[3] = 0x07070100U;

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[ch], 1U);
	}
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[1], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[3], 1U);

	/* Restore clears only BIT(12) on channels where boot had it clear. */
	ctx->dcs_ctl_val[0] |= BIT(4);
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070110U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 0U);

	/* Redundant restore while inactive does zero MMIO. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_reads[0], 2U);

	/* Deep-sleep resume reapplies BIT(12) while keeping saved boot bits. */
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	apple_mcc_dcs_pg_enable(mcc, false);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);
}

static void apple_mcc_test_t8132_s2idle_slc(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	suspend_state_t saved_target = pm_suspend_target_state;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-s2idle-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8132_hw.s2idle_slc_off;
	mcc->enabled = true;
	mcc->nr_planes = 2;
	mcc->nr_dcs_ctl = 4;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	test->priv = ctx;

	KUNIT_EXPECT_TRUE(test, apple_mcc_t8132_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8122_hw.s2idle_slc_off);

	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);
	kunit_activate_static_stub(test, apple_mcc_disable_t8132,
				   apple_mcc_test_disable_t8132);
	kunit_activate_static_stub(test, apple_mcc_enable_t8132,
				   apple_mcc_test_enable_t8132);

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07071100U);

	/* T8132 s2idle powers off SLC while keeping DCS dynamic power gating active. */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_sleep_restored);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);

	/* Channel 2 drops BIT(12) across s2idle; resume re-enables SLC and re-syncs DCS. */
	ctx->dcs_ctl_val[2] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_writes[2], 2U);

	/* Later teardown still restores original boot DCS_CTL words. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07070100U);

	/* Write-back timeout refuses s2idle without clearing enabled. */
	ctx->t8132_disable_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);

	/* T8122 is retained for deep sleep but must not power off SLC in s2idle. */
	ctx->t8132_disable_ret = 0;
	mcc->retained = apple_mcc_t8122_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8122_hw.s2idle_slc_off;
	KUNIT_EXPECT_TRUE(test, mcc->retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 2U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);

	pm_suspend_target_state = saved_target;
#endif
}

/*
 * T6030: two multicast apertures of three planes each, 0x40000 apart. The real retained enable
 * reads every plane's control (+0x1c00) and status (+0x1c04): all on is confirmed without a write,
 * and one plane off behind the second aperture makes the cache neither on nor off.
 */
static void apple_mcc_test_t6030_planes(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int a, p;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6030_hw.retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6030_hw.amcc_planes, 3U);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6030_hw.slc_status_on, 0x2100U);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6030_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6030_hw.dcs_pg);
	mcc->retained = apple_mcc_t6030_hw.retained;
	mcc->amcc_planes = apple_mcc_t6030_hw.amcc_planes;
	mcc->slc_status_on = apple_mcc_t6030_hw.slc_status_on;
	mcc->nr_planes = 2;
	for (a = 0; a < mcc->nr_planes; a++) {
		void *aperture = kunit_kzalloc(test, 2 * 0x40000 + SZ_16K, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, aperture);
		mcc->planes[a] = (__force void __iomem *)aperture;
		for (p = 0; p < mcc->amcc_planes; p++) {
			writel(1, mcc->planes[a] + p * 0x40000 + 0x1c00);
			writel(0x2100, mcc->planes[a] + p * 0x40000 + 0x1c04);
		}
	}
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), 0);
	writel(0, mcc->planes[1] + 2 * 0x40000 + 0x1c00);
	writel(0, mcc->planes[1] + 2 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
}

static void apple_mcc_test_vfree(void *ptr)
{
	vfree(ptr);
}

/*
 * T6031: eight multicast apertures of four 12-way planes each (0x18c0), 0x40000
 * apart. Confirm all 32 planes are checked, and that a mismatched way count or
 * a powered-off plane behind the last aperture fails closed with -EBUSY.
 */
static void apple_mcc_test_t6031_planes(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int a, p;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t6031_hw.retained);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6031_hw.amcc_planes, 4U);
	KUNIT_EXPECT_EQ(test, apple_mcc_t6031_hw.slc_status_on, 0x18c0U);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6031_hw.s2idle_slc_off);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6031_hw.dcs_pg);
	mcc->retained = apple_mcc_t6031_hw.retained;
	mcc->amcc_planes = apple_mcc_t6031_hw.amcc_planes;
	mcc->slc_status_on = apple_mcc_t6031_hw.slc_status_on;
	mcc->nr_planes = 8;
	for (a = 0; a < mcc->nr_planes; a++) {
		void *aperture = vzalloc(3 * 0x40000 + SZ_16K);

		KUNIT_ASSERT_NOT_NULL(test, aperture);
		KUNIT_ASSERT_EQ(test, 0,
				kunit_add_action_or_reset(test, apple_mcc_test_vfree,
							  aperture));
		mcc->planes[a] = (__force void __iomem *)aperture;
		for (p = 0; p < mcc->amcc_planes; p++) {
			writel(1, mcc->planes[a] + p * 0x40000 + 0x1c00);
			writel(0x18c0, mcc->planes[a] + p * 0x40000 + 0x1c04);
		}
	}
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), 0);
	/* Wrong way count (16-way 0x2100 instead of 12-way 0x18c0) must reject. */
	writel(0x2100, mcc->planes[7] + 3 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
	/* One plane powered off behind the eighth aperture must also reject. */
	writel(0, mcc->planes[7] + 3 * 0x40000 + 0x1c00);
	writel(0, mcc->planes[7] + 3 * 0x40000 + 0x1c04);
	KUNIT_EXPECT_EQ(test, apple_mcc_enable_t8132(mcc), -EBUSY);
}

static void apple_mcc_test_t8132_hibernation_restore(struct kunit *test)
{
#ifdef CONFIG_HIBERNATION
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	unsigned int ch;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-hib-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->enabled = true;
	mcc->nr_planes = 2;
	mcc->nr_dcs_ctl = 4;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	/* Channel 2 already had BIT(12) set at boot. */
	ctx->dcs_ctl_val[2] = 0x07071100U;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_readl,
				   apple_mcc_test_dcs_ctl_read);
	kunit_activate_static_stub(test, apple_mcc_dcs_ctl_writel,
				   apple_mcc_test_dcs_ctl_write);
	kunit_activate_static_stub(test, apple_mcc_enable_t8132,
				   apple_mcc_test_enable_t8132);

	apple_mcc_dcs_pg_enable(mcc, true);
	KUNIT_ASSERT_TRUE(test, mcc->dcs_pg_active);

	/* Warm (non-cold) restore leaves hardware untouched. */
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	ctx->restored_cold = 0;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);

	/* Cold restore re-enables SLC and re-applies DCS dynamic power gating. */
	ctx->restored_cold = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	/* Cold restore still re-applies DCS power gating even if SLC stayed off. */
	mcc->enabled = false;
	for (ch = 0; ch < 4; ch++)
		ctx->dcs_ctl_val[ch] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->t8132_enable_calls, 1U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->dcs_pg_active);
	for (ch = 0; ch < 4; ch++)
		KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[ch], 0x07071100U);

	/* Original boot DCS_CTL bits were not overwritten across restore. */
	apple_mcc_dcs_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[1], 0x07070100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[2], 0x07071100U);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[3], 0x07070100U);

	/* Cold restore does not re-enable DCS power gating when inactive. */
	ctx->dcs_ctl_val[0] = 0x07070100U;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->dcs_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->dcs_ctl_val[0], 0x07070100U);
#endif
}

static void apple_mcc_test_t8103_rmw_restore(struct kunit *test)
{
	struct apple_mcc *mcc;
	void *bcast, *dcs;
	unsigned int ch;

	mcc = kunit_kzalloc(test, sizeof(*mcc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mcc);
	bcast = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	dcs = kunit_kzalloc(test, T8103_DCS_NCHAN * 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bcast);
	KUNIT_ASSERT_NOT_NULL(test, dcs);

	mcc->bcast = (__force void __iomem *)bcast;
	mcc->dcs = (__force void __iomem *)dcs;
	mcc->dcs_stride = 0x100;
	mcc->dcs_lp = true;

	writel(0x00c8000aU, mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		writel(0x070a0100U + ch, mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL);

	apple_mcc_t8103_enable_lp(mcc, true);

	/* Unrelated bits modified after probe must survive restore. */
	writel(readl(mcc->bcast + T8103_MCC_BCAST_LP) | BIT(4),
	       mcc->bcast + T8103_MCC_BCAST_LP);
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++) {
		void __iomem *reg = mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL;

		writel(readl(reg) | BIT(16), reg);
	}

	apple_mcc_t8103_restore_lp(mcc);
	KUNIT_EXPECT_EQ(test, readl(mcc->bcast + T8103_MCC_BCAST_LP),
			0x00c8000aU | BIT(4));
	for (ch = 0; ch < T8103_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->dcs + ch * mcc->dcs_stride + T8103_DCS_CTL),
				(0x070a0100U + ch) | BIT(16));
}

static void apple_mcc_test_turn_off_and_boot_dma_lost(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-turnoff-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	mcc->retained = apple_mcc_t8132_hw.retained;
	mcc->s2idle_slc_off = apple_mcc_t8132_hw.s2idle_slc_off;
	test->priv = ctx;

	kunit_activate_static_stub(test, apple_mcc_disable_t8132,
				   apple_mcc_test_disable_t8132);

	/*
	 * Unbind after an -EBUSY probe has enabled == false but may still have
	 * retained SLC planes allocating; turn_off() must still disable once.
	 */
	mcc->enabled = false;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 1U);

	/* A write-back timeout does not mark turned_off, allowing a later retry. */
	mcc->turned_off = false;
	ctx->t8132_disable_ret = -ETIMEDOUT;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 2U);
	KUNIT_EXPECT_FALSE(test, mcc->turned_off);
	ctx->t8132_disable_ret = 0;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 3U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);

	/* Enabled retained controller disables once, then ignores a repeat call. */
	mcc->turned_off = false;
	mcc->enabled = true;
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);

	/* Detach in s2idle clears sleep/s2idle state without redundant disable. */
	mcc->turned_off = false;
	mcc->enabled = false;
	mcc->sleep_disabled = true;
	mcc->s2idle_disabled = true;
	apple_mcc_boot_dma_lost(&mcc->boot_dma);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_FALSE(test, mcc->s2idle_disabled);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);

	/* Detach in deep sleep skips disable and suppresses repeat unbind MMIO. */
	mcc->turned_off = false;
	mcc->enabled = false;
	mcc->sleep_disabled = true;
	mcc->s2idle_disabled = false;
	apple_mcc_boot_dma_lost(&mcc->boot_dma);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
	KUNIT_EXPECT_TRUE(test, mcc->turned_off);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	apple_mcc_turn_off(mcc);
	KUNIT_EXPECT_EQ(test, ctx->t8132_disable_calls, 4U);
}

static struct apple_mcc_test *apple_mcc_test_t8142_alloc(struct kunit *test)
{
	struct apple_mcc_test *ctx;
	struct apple_mcc *mcc;
	void *bcast;
	unsigned int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	mcc = &ctx->mcc;
	mcc->dev = kunit_device_register(test, "apple-mcc-t8142-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mcc->dev);
	dev_set_drvdata(mcc->dev, mcc);

	mcc->t8142_dynamic_pg = apple_mcc_t8142_hw.t8142_dynamic_pg;
	mcc->ways_off = apple_mcc_t8142_hw.ways_off;
	mcc->nr_planes = 4;
	mcc->t8142_amcc_mask = GENMASK(3, 0);
	mcc->t8142_dcs_mask = T8142_DCS_CHAN_MASK_DEFAULT;

	for (i = 0; i < mcc->nr_planes; i++) {
		void *plane = kunit_kzalloc(test, SZ_16K, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, plane);
		mcc->planes[i] = (__force void __iomem *)plane;
		writel(0, mcc->planes[i] + MCC_ALLOC_DISABLE);
		writel(16, mcc->planes[i] + MCC_CACHE_WAYS);
		writel(FIELD_PREP(MCC_CACHE_WAYS_POWERED, 16) |
		       FIELD_PREP(MCC_CACHE_TAGS_POWERED, 16),
		       mcc->planes[i] + MCC_CACHE_POWER);
	}

	bcast = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bcast);
	mcc->t8142_bcast = (__force void __iomem *)bcast;

	for (i = 0; i < T8142_DCS_NCHAN; i++) {
		void *dcs = kunit_kzalloc(test, 0x100, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, dcs);
		mcc->t8142_dcs[i] = (__force void __iomem *)dcs;
	}

	test->priv = ctx;
	kunit_activate_static_stub(test, apple_mcc_t8142_dcs_readl,
				   apple_mcc_test_t8142_dcs_read);
	kunit_activate_static_stub(test, apple_mcc_t8142_dcs_writel,
				   apple_mcc_test_t8142_dcs_write);
	kunit_activate_static_stub(test, apple_mcc_t8142_amcc_readl,
				   apple_mcc_test_t8142_amcc_read);
	kunit_activate_static_stub(test, apple_mcc_t8142_bcast_writel,
				   apple_mcc_test_t8142_bcast_write);
	return ctx;
}

static void apple_mcc_test_t8142_dynamic_pg_init_and_mask(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_t8142_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	bool saved_param = t8142_dynamic_pg;
	unsigned int ch;

	/* Seed distinct non-mask sentinel bits across all 8 DCS channels and AMCC planes. */
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0x0a500000U | (ch << 16) | ((ch & 1) ? T8142_DCS_PG_CG_BIT : 0U) | 0x5aU,
		       mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0x05a5c3c3U, mcc->planes[0] + T8142_AMCC_PG_OFF);
	writel(0x00000000U, mcc->t8142_bcast + T8142_AMCC_PG_OFF);

	/* Opt-in gate off by default: zero MMIO reads/writes. */
	t8142_dynamic_pg = false;
	apple_mcc_t8142_dynamic_pg_enable(mcc, true);
	KUNIT_EXPECT_FALSE(test, mcc->t8142_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->t8142_bcast_writes, 0U);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 0U);
	}

	/* Opt-in enabled: sets 0x1100 on all 8 DCS channels + 0x30000000 on AMCC broadcast. */
	t8142_dynamic_pg = true;
	apple_mcc_t8142_dynamic_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->t8142_pg_active);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		u32 expected = (0x0a500000U | (ch << 16) | 0x5aU) | T8142_DCS_PG_MASK;

		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF), expected);
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_reads[ch], 1U);
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 1U);
	}
	KUNIT_EXPECT_EQ(test, ctx->t8142_amcc_reads[0], 1U);
	KUNIT_EXPECT_EQ(test, ctx->t8142_bcast_writes, 1U);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x05a5c3c3U | T8142_AMCC_PG_MASK);

	/* Disabling dynamic PG clears the PG bit while preserving CG and unrelated bits. */
	writel(0x05a5c3c3U | T8142_AMCC_PG_MASK, mcc->planes[0] + T8142_AMCC_PG_OFF);
	KUNIT_EXPECT_TRUE(test, apple_mcc_t8142_set_dcs_pg(mcc, false, false));
	KUNIT_EXPECT_TRUE(test, apple_mcc_t8142_set_amcc_pg(mcc, false, false));
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		u32 expected = (0x0a500000U | (ch << 16) | 0x5aU) | T8142_DCS_PG_CG_BIT;

		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF), expected);
	}
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x05a5c3c3U | T8142_AMCC_PG_CG_BIT);

	/* Teardown restores boot mask bits while keeping post-boot unrelated bits intact. */
	writel(readl(mcc->t8142_dcs[0] + T8142_DCS_PG_OFF) | BIT(2),
	       mcc->t8142_dcs[0] + T8142_DCS_PG_OFF);
	writel(0x05a5c3c7U | T8142_AMCC_PG_MASK, mcc->planes[0] + T8142_AMCC_PG_OFF);
	apple_mcc_t8142_dynamic_pg_restore(mcc);
	KUNIT_EXPECT_FALSE(test, mcc->t8142_pg_active);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[0] + T8142_DCS_PG_OFF),
			0x0a50005aU | BIT(2));
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[1] + T8142_DCS_PG_OFF),
			0x0a51015aU);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x05a5c3c7U);

	/* Partial channel mask (0x5A) and non-zero first AMCC plane (mask 0x0C -> plane 2). */
	memset(ctx->t8142_dcs_reads, 0, sizeof(ctx->t8142_dcs_reads));
	memset(ctx->t8142_dcs_writes, 0, sizeof(ctx->t8142_dcs_writes));
	memset(ctx->t8142_amcc_reads, 0, sizeof(ctx->t8142_amcc_reads));
	ctx->t8142_bcast_writes = 0;

	mcc->t8142_dcs_mask = 0x5AU; /* channels 1, 3, 4, 6 */
	mcc->t8142_amcc_mask = 0x0CU; /* planes 2, 3 -> first enabled plane is 2 */
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0x12340000U + ch, mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0x01111111U, mcc->planes[0] + T8142_AMCC_PG_OFF);
	writel(0x02222222U, mcc->planes[2] + T8142_AMCC_PG_OFF);
	writel(0U, mcc->t8142_bcast + T8142_AMCC_PG_OFF);

	apple_mcc_t8142_dynamic_pg_enable(mcc, true);
	KUNIT_EXPECT_TRUE(test, mcc->t8142_pg_active);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		if (mcc->t8142_dcs_mask & BIT(ch)) {
			KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_reads[ch], 1U);
			KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 1U);
			KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF),
					(0x12340000U + ch) | T8142_DCS_PG_MASK);
		} else {
			KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_reads[ch], 0U);
			KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 0U);
			KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF),
					0x12340000U + ch);
		}
	}
	KUNIT_EXPECT_EQ(test, ctx->t8142_amcc_reads[0], 0U);
	KUNIT_EXPECT_EQ(test, ctx->t8142_amcc_reads[2], 1U);
	KUNIT_EXPECT_EQ(test, ctx->t8142_bcast_writes, 1U);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x02222222U | T8142_AMCC_PG_MASK);

	t8142_dynamic_pg = saved_param;
}

static void apple_mcc_test_t8142_s2r_resume_reapply(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_t8142_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	bool saved_param = t8142_dynamic_pg;
	unsigned int ch, i;

	kunit_activate_static_stub(test, apple_mcc_writel,
				   apple_mcc_test_t8142_plane_write);
	kunit_activate_static_stub(test, apple_mcc_suspend_via_firmware,
				   apple_mcc_test_suspend_via_firmware);
#ifdef CONFIG_HIBERNATION
	kunit_activate_static_stub(test, apple_mcc_restored_cold,
				   apple_mcc_test_restored_cold);
#endif

	t8142_dynamic_pg = true;
	mcc->enabled = true;
	mcc->ways = 16;
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0x0b000000U | (ch << 4), mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0x04040404U, mcc->planes[0] + T8142_AMCC_PG_OFF);

	apple_mcc_t8142_dynamic_pg_enable(mcc, true);
	KUNIT_ASSERT_TRUE(test, mcc->t8142_pg_active);

	/* Firmware-driven S2R suspend quiesces planes and clears cache ways. */
	ctx->via_fw = true;
	KUNIT_EXPECT_EQ(test, apple_mcc_suspend_noirq(mcc->dev), 0);
	KUNIT_EXPECT_FALSE(test, mcc->enabled);
	KUNIT_EXPECT_TRUE(test, mcc->sleep_disabled);
	KUNIT_EXPECT_TRUE(test, mcc->t8142_pg_active);
	for (i = 0; i < mcc->nr_planes; i++)
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 0U);

	/* Model S2R hardware power loss wiping DCS+0x24 and AMCC+0x00 PG/CG bits. */
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0x0c000000U | (ch << 4), mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0x07070707U, mcc->planes[0] + T8142_AMCC_PG_OFF);
	writel(0U, mcc->t8142_bcast + T8142_AMCC_PG_OFF);

	/* S2R resume restores cache ways, enables allocation, and re-applies DCS + AMCC PG/CG. */
	KUNIT_EXPECT_EQ(test, apple_mcc_resume_noirq(mcc->dev), 0);
	KUNIT_EXPECT_TRUE(test, mcc->enabled);
	KUNIT_EXPECT_FALSE(test, mcc->sleep_disabled);
	for (i = 0; i < mcc->nr_planes; i++) {
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_CACHE_WAYS), 16U);
		KUNIT_EXPECT_EQ(test, readl(mcc->planes[i] + MCC_ALLOC_DISABLE), 0U);
	}
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF),
				(0x0c000000U | (ch << 4)) | T8142_DCS_PG_MASK);
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 2U);
	}
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x07070707U | T8142_AMCC_PG_MASK);
	KUNIT_EXPECT_EQ(test, ctx->t8142_bcast_writes, 2U);

#ifdef CONFIG_HIBERNATION
	/* Cold hibernation restore also re-applies DCS + AMCC PG/CG without clobbering boot save. */
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0x0d000000U | (ch << 4), mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0x08080808U, mcc->planes[0] + T8142_AMCC_PG_OFF);
	writel(0U, mcc->t8142_bcast + T8142_AMCC_PG_OFF);
	ctx->restored_cold = 1;
	KUNIT_EXPECT_EQ(test, apple_mcc_restore_noirq(mcc->dev), 0);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF),
				(0x0d000000U | (ch << 4)) | T8142_DCS_PG_MASK);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF),
			0x08080808U | T8142_AMCC_PG_MASK);
#endif

	/* Original pre-init boot bits were preserved across S2R/hibernation re-applies. */
	writel(0x08080808U | T8142_AMCC_PG_MASK, mcc->planes[0] + T8142_AMCC_PG_OFF);
	apple_mcc_t8142_dynamic_pg_restore(mcc);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF) &
				T8142_DCS_PG_MASK, 0U);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF) &
			T8142_AMCC_PG_MASK, 0U);

	t8142_dynamic_pg = saved_param;
}

static void apple_mcc_test_t8142_soc_isolation(struct kunit *test)
{
	struct apple_mcc_test *ctx = apple_mcc_test_t8142_alloc(test);
	struct apple_mcc *mcc = &ctx->mcc;
	bool saved_param = t8142_dynamic_pg;
	unsigned int ch;

	/* Strictly bound to T8142: no other SoC hw table enables t8142_dynamic_pg. */
	KUNIT_EXPECT_TRUE(test, apple_mcc_t8142_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8103_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8122_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6030_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t6031_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8132_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_t8140_hw.t8142_dynamic_pg);
	KUNIT_EXPECT_FALSE(test, apple_mcc_ways_off_hw.t8142_dynamic_pg);

	/* Even with module param enabled, non-T8142 instances perform zero T8142 PG writes. */
	t8142_dynamic_pg = true;
	mcc->t8142_dynamic_pg = apple_mcc_t8103_hw.t8142_dynamic_pg;
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++)
		writel(0xdead0000U + ch, mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF);
	writel(0xbeef0000U, mcc->planes[0] + T8142_AMCC_PG_OFF);
	writel(0U, mcc->t8142_bcast + T8142_AMCC_PG_OFF);

	apple_mcc_t8142_dynamic_pg_enable(mcc, true);
	KUNIT_EXPECT_FALSE(test, mcc->t8142_pg_active);
	KUNIT_EXPECT_EQ(test, ctx->t8142_bcast_writes, 0U);
	KUNIT_EXPECT_EQ(test, ctx->t8142_amcc_reads[0], 0U);
	KUNIT_EXPECT_EQ(test, readl(mcc->t8142_bcast + T8142_AMCC_PG_OFF), 0U);
	for (ch = 0; ch < T8142_DCS_NCHAN; ch++) {
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_reads[ch], 0U);
		KUNIT_EXPECT_EQ(test, ctx->t8142_dcs_writes[ch], 0U);
		KUNIT_EXPECT_EQ(test, readl(mcc->t8142_dcs[ch] + T8142_DCS_PG_OFF),
				0xdead0000U + ch);
	}

	t8142_dynamic_pg = saved_param;
}


static struct kunit_case apple_mcc_test_cases[] = {
	KUNIT_CASE(apple_mcc_test_partial_enable),
	KUNIT_CASE(apple_mcc_test_quiesce),
	KUNIT_CASE(apple_mcc_test_not_ready),
	KUNIT_CASE(apple_mcc_test_t8103_dcs_lp),
	KUNIT_CASE(apple_mcc_test_t8132_dcs_pg),
	KUNIT_CASE(apple_mcc_test_t8132_s2idle_slc),
	KUNIT_CASE(apple_mcc_test_t8132_hibernation_restore),
	KUNIT_CASE(apple_mcc_test_t6030_planes),
	KUNIT_CASE(apple_mcc_test_t6031_planes),
	KUNIT_CASE(apple_mcc_test_t8103_rmw_restore),
	KUNIT_CASE(apple_mcc_test_turn_off_and_boot_dma_lost),
	KUNIT_CASE(apple_mcc_test_t8142_dynamic_pg_init_and_mask),
	KUNIT_CASE(apple_mcc_test_t8142_s2r_resume_reapply),
	KUNIT_CASE(apple_mcc_test_t8142_soc_isolation),
	{}
};

static struct kunit_suite apple_mcc_test_suite = {
	.name = "apple-mcc",
	.test_cases = apple_mcc_test_cases,
};

kunit_test_suite(apple_mcc_test_suite);
