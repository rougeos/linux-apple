// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for Apple Silicon CPU idle (Generation A M1-M3 CYC_OVRD/SIQ_CFG
 * and Generation B M4/M5 SIQ_CFG + idle-ctl + spurious IPI_SR WFI recovery).
 *
 * Included by cpuidle-apple.c when CONFIG_ARM_APPLE_CPUIDLE_KUNIT_TEST=y.
 * Exercises pure register-op state machines without executing unemulated Apple
 * system registers in QEMU.
 */

#include <kunit/test.h>

enum apple_cpuidle_trace_op {
	OP_READ_CYC_OVRD = 1,
	OP_WRITE_CYC_OVRD,
	OP_READ_SIQ_CFG,
	OP_WRITE_SIQ_CFG,
	OP_READ_GENB_IDLE_CTL,
	OP_WRITE_GENB_IDLE_CTL,
	OP_READ_ISR,
	OP_WRITE_IPI_SR,
	OP_ISB,
	OP_DSB_SY,
	OP_WFI,
};

struct apple_cpuidle_trace_event {
	enum apple_cpuidle_trace_op op;
	u64 val;
};

#define APPLE_CPUIDLE_TRACE_MAX	64

struct apple_cpuidle_fake_ctx {
	u64 cyc_ovrd;
	u64 siq_cfg;
	u64 genb_idle_ctl;
	u64 ipi_sr;
	u64 isr_seq[16];
	unsigned int isr_len;
	unsigned int isr_idx;
	unsigned int wfi_count;
	unsigned int ipi_sr_clears;
	bool cyc_ovrd_touched;
	bool siq_cfg_touched;
	bool genb_idle_ctl_touched;
	bool saw_cyc_bit0_at_wfi;
	u64 cyc_at_wfi;
	u64 siq_at_wfi;
	u64 idle_ctl_at_wfi;
	unsigned int trace_len;
	struct apple_cpuidle_trace_event trace[APPLE_CPUIDLE_TRACE_MAX];
};

static void apple_fake_record(struct apple_cpuidle_fake_ctx *f,
			      enum apple_cpuidle_trace_op op, u64 val)
{
	if (f->trace_len < APPLE_CPUIDLE_TRACE_MAX) {
		f->trace[f->trace_len].op = op;
		f->trace[f->trace_len].val = val;
		f->trace_len++;
	}
}

static u64 apple_fake_read_cyc_ovrd(void *ctx)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->cyc_ovrd_touched = true;
	apple_fake_record(f, OP_READ_CYC_OVRD, f->cyc_ovrd);
	return f->cyc_ovrd;
}

static void apple_fake_write_cyc_ovrd(void *ctx, u64 val)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->cyc_ovrd_touched = true;
	f->cyc_ovrd = val;
	apple_fake_record(f, OP_WRITE_CYC_OVRD, val);
}

static u64 apple_fake_read_siq_cfg(void *ctx)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->siq_cfg_touched = true;
	apple_fake_record(f, OP_READ_SIQ_CFG, f->siq_cfg);
	return f->siq_cfg;
}

static void apple_fake_write_siq_cfg(void *ctx, u64 val)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->siq_cfg_touched = true;
	f->siq_cfg = val;
	apple_fake_record(f, OP_WRITE_SIQ_CFG, val);
}

static u64 apple_fake_read_genb_idle_ctl(void *ctx)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->genb_idle_ctl_touched = true;
	apple_fake_record(f, OP_READ_GENB_IDLE_CTL, f->genb_idle_ctl);
	return f->genb_idle_ctl;
}

static void apple_fake_write_genb_idle_ctl(void *ctx, u64 val)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->genb_idle_ctl_touched = true;
	f->genb_idle_ctl = val;
	apple_fake_record(f, OP_WRITE_GENB_IDLE_CTL, val);
}

static u64 apple_fake_read_isr(void *ctx)
{
	struct apple_cpuidle_fake_ctx *f = ctx;
	u64 val = 0;

	if (f->isr_idx < f->isr_len)
		val = f->isr_seq[f->isr_idx++];
	apple_fake_record(f, OP_READ_ISR, val);
	return val;
}

static void apple_fake_write_ipi_sr(void *ctx, u64 val)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->ipi_sr &= ~val;
	f->ipi_sr_clears++;
	apple_fake_record(f, OP_WRITE_IPI_SR, val);
}

static void apple_fake_isb(void *ctx)
{
	apple_fake_record(ctx, OP_ISB, 0);
}

static void apple_fake_dsb_sy(void *ctx)
{
	apple_fake_record(ctx, OP_DSB_SY, 0);
}

static void apple_fake_wfi(void *ctx)
{
	struct apple_cpuidle_fake_ctx *f = ctx;

	f->wfi_count++;
	f->cyc_at_wfi = f->cyc_ovrd;
	f->siq_at_wfi = f->siq_cfg;
	f->idle_ctl_at_wfi = f->genb_idle_ctl;
	if (f->cyc_ovrd & APPLE_CYC_OVRD_DISABLE_WFI_RET)
		f->saw_cyc_bit0_at_wfi = true;
	apple_fake_record(f, OP_WFI, f->wfi_count);
}

static const struct apple_cpuidle_sysreg_ops apple_fake_ops = {
	.read_cyc_ovrd		= apple_fake_read_cyc_ovrd,
	.write_cyc_ovrd		= apple_fake_write_cyc_ovrd,
	.read_siq_cfg		= apple_fake_read_siq_cfg,
	.write_siq_cfg		= apple_fake_write_siq_cfg,
	.read_genb_idle_ctl	= apple_fake_read_genb_idle_ctl,
	.write_genb_idle_ctl	= apple_fake_write_genb_idle_ctl,
	.read_isr		= apple_fake_read_isr,
	.write_ipi_sr		= apple_fake_write_ipi_sr,
	.isb_barrier		= apple_fake_isb,
	.dsb_sy_barrier		= apple_fake_dsb_sy,
	.wfi_exec		= apple_fake_wfi,
};

static bool apple_fake_every_write_has_isb(const struct apple_cpuidle_fake_ctx *f)
{
	unsigned int i;

	for (i = 0; i < f->trace_len; i++) {
		enum apple_cpuidle_trace_op op = f->trace[i].op;

		if (op == OP_WRITE_CYC_OVRD || op == OP_WRITE_SIQ_CFG ||
		    op == OP_WRITE_GENB_IDLE_CTL || op == OP_WRITE_IPI_SR) {
			if (i + 1 >= f->trace_len || f->trace[i + 1].op != OP_ISB)
				return false;
		}
		if (op == OP_WFI) {
			if (i < 2 || f->trace[i - 1].op != OP_ISB ||
			    f->trace[i - 2].op != OP_DSB_SY)
				return false;
		}
	}
	return true;
}

static void apple_cpuidle_mode_selection_test(struct kunit *test)
{
	/* T8103 (M1): always Gen A; strictly rejects T6000 SIQ_CFG and Gen B. */
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(true, false, false, false, false),
			APPLE_CPUIDLE_MODE_GEN_A);
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(true, false, false, true, true),
			APPLE_CPUIDLE_MODE_GEN_A);

	/* T6000+ (M1 Pro/Max - M3): Gen A by default, Gen A + SIQ opt-in. */
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(true, true, false, false, true),
			APPLE_CPUIDLE_MODE_GEN_A);
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(true, true, false, true, false),
			APPLE_CPUIDLE_MODE_GEN_A_SIQ);

	/* M4/M5 (T8132/T8142): WFI+park default (negative control), Gen B opt-in. */
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(false, false, true, true, false),
			APPLE_CPUIDLE_MODE_WFI_PARK);
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(false, false, true, false, true),
			APPLE_CPUIDLE_MODE_GEN_B_PWRDOWN);

	/* Unknown SoC never enables Gen A or Gen B sysreg writes. */
	KUNIT_EXPECT_EQ(test,
			apple_cpuidle_select_mode(false, false, false, true, true),
			APPLE_CPUIDLE_MODE_WFI_PARK);
}

static void apple_cpuidle_configure_driver_test(struct kunit *test)
{
	struct cpuidle_driver *drv;

	drv = kunit_kzalloc(test, sizeof(*drv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drv);
	*drv = apple_idle_driver;

	apple_cpuidle_configure_driver(drv, APPLE_CPUIDLE_MODE_WFI_PARK);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter,
			    &apple_enter_wfi_park);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter_s2idle,
			    &apple_enter_wfi_rcu);
	KUNIT_EXPECT_EQ(test, drv->states[STATE_PWRDOWN].flags,
			CPUIDLE_FLAG_RCU_IDLE);

	apple_cpuidle_configure_driver(drv, APPLE_CPUIDLE_MODE_GEN_B_PWRDOWN);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter,
			    &apple_enter_gen_b_idle);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter_s2idle,
			    &apple_enter_gen_b_s2idle);
	KUNIT_EXPECT_EQ(test, drv->states[STATE_PWRDOWN].exit_latency, 30U);
	KUNIT_EXPECT_EQ(test, drv->states[STATE_PWRDOWN].target_residency, 100U);
	KUNIT_EXPECT_EQ(test, drv->states[STATE_PWRDOWN].flags,
			CPUIDLE_FLAG_RCU_IDLE);

	apple_cpuidle_configure_driver(drv, APPLE_CPUIDLE_MODE_GEN_A);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter,
			    &apple_enter_idle);
	KUNIT_EXPECT_PTR_EQ(test, drv->states[STATE_PWRDOWN].enter_s2idle,
			    &apple_enter_idle);
}

static void apple_cpuidle_gen_a_t8103_retentive_wfi_test(struct kunit *test)
{
	struct apple_cpuidle_fake_ctx *f;
	unsigned int spurious;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	/* Seed dirty CYC_OVRD[0]=1 to verify retentive awake-idle clears bit 0. */
	f->cyc_ovrd = 0x00A00000ULL | APPLE_CYC_OVRD_WFI_MODE_STAY_UP |
		      APPLE_CYC_OVRD_DISABLE_WFI_RET;
	f->isr_seq[0] = BIT_ULL(7);
	f->isr_len = 1;

	spurious = apple_cpuidle_gen_a_wfi_seq(&apple_fake_ops, f, false,
					       APPLE_GENB_MAX_SPURIOUS_WFI);

	KUNIT_EXPECT_EQ(test, spurious, 0U);
	KUNIT_EXPECT_EQ(test, f->wfi_count, 1U);
	KUNIT_EXPECT_FALSE(test, f->siq_cfg_touched);
	KUNIT_EXPECT_FALSE(test, f->saw_cyc_bit0_at_wfi);
	KUNIT_EXPECT_EQ(test, f->cyc_at_wfi & APPLE_CYC_OVRD_DISABLE_WFI_RET, 0ULL);
	KUNIT_EXPECT_EQ(test, f->cyc_at_wfi & APPLE_CYC_OVRD_WFI_MODE_MASK,
			APPLE_CYC_OVRD_WFI_MODE_PWRDOWN);
	KUNIT_EXPECT_EQ(test, f->cyc_ovrd & APPLE_CYC_OVRD_DISABLE_WFI_RET, 0ULL);
	KUNIT_EXPECT_EQ(test, f->cyc_ovrd & APPLE_CYC_OVRD_WFI_MODE_MASK,
			APPLE_CYC_OVRD_WFI_MODE_STAY_UP);
	KUNIT_EXPECT_EQ(test, f->cyc_ovrd & GENMASK_ULL(23, 20), 0x00A00000ULL);
	KUNIT_EXPECT_TRUE(test, apple_fake_every_write_has_isb(f));
}

static void apple_cpuidle_gen_a_t6000_siq_cfg_test(struct kunit *test)
{
	struct apple_cpuidle_fake_ctx *f;
	unsigned int spurious;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->cyc_ovrd = APPLE_CYC_OVRD_WFI_MODE_STAY_UP;
	f->siq_cfg = 0x100ULL | APPLE_SIQ_CFG_MODE_WFE_REC;
	f->isr_seq[0] = BIT_ULL(7);
	f->isr_len = 1;

	spurious = apple_cpuidle_gen_a_wfi_seq(&apple_fake_ops, f, true,
					       APPLE_GENB_MAX_SPURIOUS_WFI);

	KUNIT_EXPECT_EQ(test, spurious, 0U);
	KUNIT_EXPECT_TRUE(test, f->siq_cfg_touched);
	KUNIT_EXPECT_EQ(test, f->siq_at_wfi, 0x100ULL | APPLE_SIQ_CFG_MODE_PWRDOWN);
	KUNIT_EXPECT_EQ(test, f->siq_cfg, 0x100ULL | APPLE_SIQ_CFG_MODE_WFE_REC);
	KUNIT_EXPECT_EQ(test, f->cyc_at_wfi & APPLE_CYC_OVRD_DISABLE_WFI_RET, 0ULL);
	KUNIT_EXPECT_TRUE(test, apple_fake_every_write_has_isb(f));
	/* Verify SIQ_CFG written before CYC_OVRD on entry and restored after on exit. */
	KUNIT_ASSERT_GE(test, f->trace_len, 12U);
	KUNIT_EXPECT_EQ(test, f->trace[1].op, OP_WRITE_SIQ_CFG);
	KUNIT_EXPECT_EQ(test, f->trace[4].op, OP_WRITE_CYC_OVRD);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 2].op, OP_WRITE_SIQ_CFG);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 1].op, OP_ISB);
}

static void apple_cpuidle_gen_b_pwrdown_clean_wake_test(struct kunit *test)
{
	struct apple_cpuidle_fake_ctx *f;
	unsigned int spurious;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->siq_cfg = 0xAA00ULL | APPLE_SIQ_CFG_MODE_WFE_REC;
	f->genb_idle_ctl = 0x5500ULL | APPLE_GENB_IDLE_CTL_STAY_UP;
	f->isr_seq[0] = BIT_ULL(6); /* FIQ pending */
	f->isr_len = 1;

	spurious = apple_cpuidle_gen_b_wfi_seq(&apple_fake_ops, f,
					       APPLE_GENB_MAX_SPURIOUS_WFI);

	KUNIT_EXPECT_EQ(test, spurious, 0U);
	KUNIT_EXPECT_EQ(test, f->wfi_count, 1U);
	KUNIT_EXPECT_EQ(test, f->ipi_sr_clears, 0U);
	KUNIT_EXPECT_FALSE(test, f->cyc_ovrd_touched);
	KUNIT_EXPECT_EQ(test, f->siq_at_wfi, 0xAA00ULL | APPLE_SIQ_CFG_MODE_PWRDOWN);
	KUNIT_EXPECT_EQ(test, f->idle_ctl_at_wfi, 0x5500ULL);
	KUNIT_EXPECT_EQ(test, f->genb_idle_ctl, 0x5500ULL | APPLE_GENB_IDLE_CTL_STAY_UP);
	KUNIT_EXPECT_EQ(test, f->siq_cfg, 0xAA00ULL | APPLE_SIQ_CFG_MODE_WFE_REC);
	KUNIT_EXPECT_TRUE(test, apple_fake_every_write_has_isb(f));
	/* Reverse restore order: idle_ctl restored before siq_cfg. */
	KUNIT_ASSERT_GE(test, f->trace_len, 14U);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 4].op, OP_WRITE_GENB_IDLE_CTL);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 3].op, OP_ISB);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 2].op, OP_WRITE_SIQ_CFG);
	KUNIT_EXPECT_EQ(test, f->trace[f->trace_len - 1].op, OP_ISB);
}

static void apple_cpuidle_gen_b_spurious_wfi_ipi_sr_clear_test(struct kunit *test)
{
	struct apple_cpuidle_fake_ctx *f;
	unsigned int spurious;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->siq_cfg = APPLE_SIQ_CFG_MODE_WFE_REC;
	f->genb_idle_ctl = APPLE_GENB_IDLE_CTL_STAY_UP;
	f->ipi_sr = APPLE_IPI_SR_LOCAL_PENDING;
	f->isr_seq[0] = 0;
	f->isr_seq[1] = 0;
	f->isr_seq[2] = BIT_ULL(7);
	f->isr_len = 3;

	spurious = apple_cpuidle_gen_b_wfi_seq(&apple_fake_ops, f,
					       APPLE_GENB_MAX_SPURIOUS_WFI);

	KUNIT_EXPECT_EQ(test, spurious, 2U);
	KUNIT_EXPECT_EQ(test, f->wfi_count, 3U);
	KUNIT_EXPECT_EQ(test, f->ipi_sr_clears, 2U);
	KUNIT_EXPECT_EQ(test, f->ipi_sr, 0ULL);
	KUNIT_EXPECT_EQ(test, f->genb_idle_ctl, APPLE_GENB_IDLE_CTL_STAY_UP);
	KUNIT_EXPECT_EQ(test, f->siq_cfg, APPLE_SIQ_CFG_MODE_WFE_REC);
	KUNIT_EXPECT_TRUE(test, apple_fake_every_write_has_isb(f));
}

static void apple_cpuidle_gen_b_spurious_bound_test(struct kunit *test)
{
	struct apple_cpuidle_fake_ctx *f;
	unsigned int spurious;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->siq_cfg = 0x20ULL | APPLE_SIQ_CFG_MODE_WFE_REC;
	f->genb_idle_ctl = 0x10ULL | APPLE_GENB_IDLE_CTL_STAY_UP;
	f->isr_len = 0; /* ISR_EL1 stays 0 on every WFI */

	spurious = apple_cpuidle_gen_b_wfi_seq(&apple_fake_ops, f, 3U);

	KUNIT_EXPECT_EQ(test, spurious, 3U);
	KUNIT_EXPECT_EQ(test, f->wfi_count, 4U);
	KUNIT_EXPECT_EQ(test, f->ipi_sr_clears, 4U);
	KUNIT_EXPECT_EQ(test, f->genb_idle_ctl, 0x10ULL | APPLE_GENB_IDLE_CTL_STAY_UP);
	KUNIT_EXPECT_EQ(test, f->siq_cfg, 0x20ULL | APPLE_SIQ_CFG_MODE_WFE_REC);
	KUNIT_EXPECT_TRUE(test, apple_fake_every_write_has_isb(f));
}

static struct kunit_case apple_cpuidle_test_cases[] = {
	KUNIT_CASE(apple_cpuidle_mode_selection_test),
	KUNIT_CASE(apple_cpuidle_configure_driver_test),
	KUNIT_CASE(apple_cpuidle_gen_a_t8103_retentive_wfi_test),
	KUNIT_CASE(apple_cpuidle_gen_a_t6000_siq_cfg_test),
	KUNIT_CASE(apple_cpuidle_gen_b_pwrdown_clean_wake_test),
	KUNIT_CASE(apple_cpuidle_gen_b_spurious_wfi_ipi_sr_clear_test),
	KUNIT_CASE(apple_cpuidle_gen_b_spurious_bound_test),
	{}
};

static struct kunit_suite apple_cpuidle_test_suite = {
	.name = "apple-cpuidle",
	.test_cases = apple_cpuidle_test_cases,
};
kunit_test_suite(apple_cpuidle_test_suite);
