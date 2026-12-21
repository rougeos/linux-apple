// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
/*
 * Behavioral KUnit tests for the M4/M5 (t8132/t8142) ATC PHY and eUSB2 PHY
 * Hardware S2R Save/Restore FSM.
 * Included from atc.c so static FSM helpers and register sequences are tested
 * directly against fake MMIO backing arrays with full chronological write tracing.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/vmalloc.h>

#define ATCPHY_S2R_TEST_CORE_SIZE 0x58000
#define ATCPHY_S2R_TEST_USB2_SIZE 0x4000
#define ATCPHY_S2R_TEST_TRACE_MAX 512

enum atcphy_s2r_trace_region {
	S2R_TRACE_CORE = 0,
	S2R_TRACE_USB2 = 1,
};

struct atcphy_s2r_trace_entry {
	u8 region;
	bool is_write;
	u32 offset;
	u32 old_val;
	u32 new_val;
};

struct atcphy_s2r_mock_hw {
	u32 *core_mmio;
	u32 *usb2_mmio;
	struct atcphy_s2r_trace_entry *trace;
	unsigned int trace_count;

	/* Simulated hardware status behavior */
	unsigned int busy_polls_first;
	unsigned int busy_polls_second;
	unsigned int busy_phase;
	bool busy_stuck_first;
	bool busy_stuck_second;

	/* Cold-init fallback tracking */
	unsigned int cold_init_calls;
	enum atcphy_mode cold_init_mode;
};

static struct atcphy_s2r_mock_hw *atcphy_s2r_active_mock;

static void atcphy_s2r_restore_param(void *data)
{
	bool *saved = data;

	WRITE_ONCE(s2r_hw_fsm, *saved);
}

static void atcphy_s2r_free_vmem(void *ptr)
{
	vfree(ptr);
}

static void atcphy_s2r_clear_active_mock(void *unused)
{
	atcphy_s2r_active_mock = NULL;
}

static void atcphy_s2r_trace_record(struct atcphy_s2r_mock_hw *m, u8 region,
				    bool is_write, u32 offset, u32 old_val, u32 new_val)
{
	if (!m || m->trace_count >= ATCPHY_S2R_TEST_TRACE_MAX)
		return;
	m->trace[m->trace_count++] = (struct atcphy_s2r_trace_entry){
		.region = region,
		.is_write = is_write,
		.offset = offset,
		.old_val = old_val,
		.new_val = new_val,
	};
}

static u32 atcphy_s2r_mock_core_read32(struct apple_atcphy *atcphy, u32 reg)
{
	struct atcphy_s2r_mock_hw *m = atcphy_s2r_active_mock;
	u32 val = m->core_mmio[reg >> 2];

	if (reg == ATCPHY_SPARE_REG1) {
		if (m->busy_phase == 0) {
			if (m->busy_stuck_first) {
				val |= ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
			} else if (m->busy_polls_first > 0) {
				m->busy_polls_first--;
				val |= ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
			} else {
				val &= ~ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
				m->busy_phase = 1;
			}
		} else {
			if (m->busy_stuck_second) {
				val |= ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
			} else if (m->busy_polls_second > 0) {
				m->busy_polls_second--;
				val |= ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
			} else {
				val &= ~ATCPHY_SPARE_REG1_S2R_FSM_BUSY;
			}
		}
		m->core_mmio[reg >> 2] = val;
		atcphy_s2r_trace_record(m, S2R_TRACE_CORE, false, reg, val, val);
	}
	return val;
}

static void atcphy_s2r_mock_core_write32(struct apple_atcphy *atcphy, u32 reg, u32 val)
{
	struct atcphy_s2r_mock_hw *m = atcphy_s2r_active_mock;
	u32 old = m->core_mmio[reg >> 2];

	m->core_mmio[reg >> 2] = val;
	atcphy_s2r_trace_record(m, S2R_TRACE_CORE, true, reg, old, val);

	/* Hardware ack modeling for power switches and common RCAL. */
	if (reg == ATCPHY_POWER_CTRL) {
		u32 stat = m->core_mmio[ATCPHY_POWER_STAT >> 2];

		stat &= ~(ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG);
		stat |= val & (ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG);
		m->core_mmio[ATCPHY_POWER_STAT >> 2] = stat;
	} else if (reg == AUS_COMMON_SHIM_BLK_BIAS_REG &&
		   (val & AUS_COMMON_SHIM_BLK_BIAS_REG_BGBIAS_OV)) {
		m->core_mmio[AUS_COMMON_DIG_RCAL1 >> 2] |= AUS_COMMON_DIG_RCAL1_ALL_CODES_DONE;
	}
}

static u32 atcphy_s2r_mock_usb2_read32(struct apple_atcphy *atcphy, u32 reg)
{
	struct atcphy_s2r_mock_hw *m = atcphy_s2r_active_mock;

	return m->usb2_mmio[reg >> 2];
}

static void atcphy_s2r_mock_usb2_write32(struct apple_atcphy *atcphy, u32 reg, u32 val)
{
	struct atcphy_s2r_mock_hw *m = atcphy_s2r_active_mock;
	u32 old = m->usb2_mmio[reg >> 2];

	m->usb2_mmio[reg >> 2] = val;
	atcphy_s2r_trace_record(m, S2R_TRACE_USB2, true, reg, old, val);
}

static int atcphy_s2r_mock_configure(struct apple_atcphy *atcphy, enum atcphy_mode mode)
{
	struct atcphy_s2r_mock_hw *m = atcphy_s2r_active_mock;

	m->cold_init_calls++;
	m->cold_init_mode = mode;
	atcphy->mode = mode;
	return 0;
}

static struct apple_atcphy *atcphy_s2r_test_setup(struct kunit *test,
						  const struct atcphy_hw *hw,
						  struct atcphy_s2r_mock_hw **out_mock)
{
	struct apple_atcphy *atcphy;
	struct atcphy_s2r_mock_hw *mock;
	bool *saved_param;

	saved_param = kunit_kzalloc(test, sizeof(*saved_param), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved_param);
	*saved_param = READ_ONCE(s2r_hw_fsm);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, atcphy_s2r_restore_param,
							saved_param), 0);

	atcphy = kunit_kzalloc(test, sizeof(*atcphy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, atcphy);
	atcphy->dev = kunit_device_register(test, "apple-atc-s2r-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, atcphy->dev);
	mutex_init(&atcphy->lock);
	atcphy->hw = hw;

	mock = kunit_kzalloc(test, sizeof(*mock), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mock);
	mock->core_mmio = vzalloc(ATCPHY_S2R_TEST_CORE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, mock->core_mmio);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, atcphy_s2r_free_vmem,
							mock->core_mmio), 0);

	mock->usb2_mmio = vzalloc(ATCPHY_S2R_TEST_USB2_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, mock->usb2_mmio);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, atcphy_s2r_free_vmem,
							mock->usb2_mmio), 0);

	mock->trace = vzalloc(sizeof(*mock->trace) * ATCPHY_S2R_TEST_TRACE_MAX);
	KUNIT_ASSERT_NOT_NULL(test, mock->trace);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, atcphy_s2r_free_vmem,
							mock->trace), 0);

	atcphy->regs.core = (void __iomem *)mock->core_mmio;
	atcphy->regs.usb2phy = (void __iomem *)mock->usb2_mmio;

	atcphy_s2r_active_mock = mock;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, atcphy_s2r_clear_active_mock,
							NULL), 0);

	kunit_activate_static_stub(test, atcphy_s2r_core_read32, atcphy_s2r_mock_core_read32);
	kunit_activate_static_stub(test, atcphy_s2r_core_write32, atcphy_s2r_mock_core_write32);
	kunit_activate_static_stub(test, atcphy_s2r_usb2_read32, atcphy_s2r_mock_usb2_read32);
	kunit_activate_static_stub(test, atcphy_s2r_usb2_write32, atcphy_s2r_mock_usb2_write32);

	*out_mock = mock;
	return atcphy;
}

static int atcphy_s2r_find_bit_transition(const struct atcphy_s2r_mock_hw *m,
					  u8 region, u32 offset, u32 bit, bool set,
					  unsigned int start_idx)
{
	for (unsigned int i = start_idx; i < m->trace_count; i++) {
		const struct atcphy_s2r_trace_entry *e = &m->trace[i];

		if (e->region != region || !e->is_write || e->offset != offset)
			continue;
		if (set && !(e->old_val & bit) && (e->new_val & bit))
			return i;
		if (!set && (e->old_val & bit) && !(e->new_val & bit))
			return i;
	}
	return -1;
}

static int atcphy_s2r_find_write_val(const struct atcphy_s2r_mock_hw *m,
				     u8 region, u32 offset, u32 mask, u32 expected,
				     unsigned int start_idx)
{
	for (unsigned int i = start_idx; i < m->trace_count; i++) {
		const struct atcphy_s2r_trace_entry *e = &m->trace[i];

		if (e->region != region || !e->is_write || e->offset != offset)
			continue;
		if ((e->new_val & mask) == expected)
			return i;
	}
	return -1;
}

static int atcphy_s2r_find_read(const struct atcphy_s2r_mock_hw *m,
				u8 region, u32 offset, unsigned int start_idx)
{
	for (unsigned int i = start_idx; i < m->trace_count; i++) {
		const struct atcphy_s2r_trace_entry *e = &m->trace[i];

		if (e->region == region && !e->is_write && e->offset == offset)
			return i;
	}
	return -1;
}

static void atc_s2r_module_param_and_hw_gate_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);

	/* Default opt-in gate must be 0 (false) so existing behavior is preserved. */
	KUNIT_EXPECT_FALSE(test, READ_ONCE(s2r_hw_fsm));
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));

	mutex_lock(&atcphy->lock);
	KUNIT_EXPECT_EQ(test, atcphy_s2r_cio_entry(atcphy), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, atcphy_s2r_usb3_entry(atcphy, BIT(0)), -EOPNOTSUPP);
	mutex_unlock(&atcphy->lock);

	WRITE_ONCE(s2r_hw_fsm, true);
	KUNIT_EXPECT_TRUE(test, atcphy_s2r_hw_fsm_enabled(atcphy));

	atcphy->hw = &atcphy_hw_t8132;
	KUNIT_EXPECT_TRUE(test, atcphy_s2r_hw_fsm_enabled(atcphy));

	/* Non-M4/M5 generations must never enable M4/M5 S2R FSM. */
	atcphy->hw = &atcphy_hw_t8103;
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));
	atcphy->hw = &atcphy_hw_t8122;
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));
	atcphy->hw = &atcphy_hw_t6030;
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));
	atcphy->hw = &atcphy_hw_t8140;
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));
	atcphy->hw = &atcphy_hw_t8152;
	KUNIT_EXPECT_FALSE(test, atcphy_s2r_hw_fsm_enabled(atcphy));
}

static void atc_s2r_cio_entry_exit_order_and_fallback_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);
	int idx_rst_clr, idx_clamp_set, idx_apb_clr, idx_big_clr, idx_sml_clr;
	int idx_aon_set, idx_sml_set, idx_big_set, idx_clamp_clr, idx_apb_set;
	int idx_mode_wr, idx_xbar_wr, idx_rst_set;

	WRITE_ONCE(s2r_hw_fsm, true);
	atcphy->mode = APPLE_ATCPHY_MODE_USB4;
	atcphy->swap_lanes = true;

	/* Seed active CIO hardware state in reg[2]. */
	mock->core_mmio[ATCPHY_POWER_CTRL >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG |
		ATCPHY_POWER_APB_RESET_N | ATCPHY_POWER_PHY_RESET_N;
	mock->core_mmio[ATCPHY_POWER_STAT >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG;
	mock->core_mmio[ATCPHY_MISC >> 2] = ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP;
	mock->core_mmio[ACIOPHY_LANE_MODE_T8122 >> 2] = 0x12340567;
	mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2] = 0x00020001;

	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_cio_entry(atcphy), 0);
	mutex_unlock(&atcphy->lock);

	/* CIO S2R must never assert CFG_S2R_FSM_EN. */
	KUNIT_EXPECT_EQ(test,
			mock->core_mmio[ATCPHY_MISC >> 2] & ATCPHY_MISC_S2R_FSM_EN, 0U);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.cio_valid);
	KUNIT_EXPECT_EQ(test, atcphy->s2r.cio_spare0,
			(u32)(ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP));
	KUNIT_EXPECT_EQ(test, atcphy->s2r.cio_mode_reg, 0x12340567U);
	KUNIT_EXPECT_EQ(test, atcphy->s2r.cio_xbar, 0x00020001U);

	/* Verify exact CIO S2R entry sequence order. */
	idx_rst_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_PHY_RESET_N, false, 0);
	idx_clamp_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						       ATCPHY_POWER_CLAMP_EN, true, 0);
	idx_apb_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_APB_RESET_N, false, 0);
	idx_big_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_SLEEP_BIG, false, 0);
	idx_sml_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_SLEEP_SMALL, false, 0);
	KUNIT_EXPECT_GE(test, idx_rst_clr, 0);
	KUNIT_EXPECT_LT(test, idx_rst_clr, idx_clamp_set);
	KUNIT_EXPECT_LT(test, idx_clamp_set, idx_apb_clr);
	KUNIT_EXPECT_LT(test, idx_apb_clr, idx_big_clr);
	KUNIT_EXPECT_LT(test, idx_big_clr, idx_sml_clr);

	/* Simulate power-gated register loss before CIO S2R exit. */
	mock->core_mmio[ATCPHY_MISC >> 2] = 0;
	mock->core_mmio[ACIOPHY_LANE_MODE_T8122 >> 2] = 0;
	mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2] = 0;
	mock->trace_count = 0;

	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_cio_exit(atcphy, APPLE_ATCPHY_MODE_USB4), 0);
	mutex_unlock(&atcphy->lock);

	KUNIT_EXPECT_FALSE(test, atcphy->s2r.cio_valid);
	idx_aon_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_MISC,
						     ATCPHY_MISC_RESET_N, true, 0);
	idx_sml_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_SLEEP_SMALL, true, 0);
	idx_big_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_SLEEP_BIG, true, 0);
	idx_clamp_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						       ATCPHY_POWER_CLAMP_EN, false, 0);
	idx_apb_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_APB_RESET_N, true, 0);
	idx_mode_wr = atcphy_s2r_find_write_val(mock, S2R_TRACE_CORE, ACIOPHY_LANE_MODE_T8122,
						~0U, 0x12340567U, 0);
	idx_xbar_wr = atcphy_s2r_find_write_val(mock, S2R_TRACE_CORE, ACIOPHY_CROSSBAR_T8122,
						~0U, 0x00020001U, 0);
	idx_rst_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_PHY_RESET_N, true, 0);

	/* Check that clamp release precedes APB reset deassertion. */
	KUNIT_EXPECT_GE(test, idx_aon_set, 0);
	KUNIT_EXPECT_LT(test, idx_aon_set, idx_sml_set);
	KUNIT_EXPECT_LT(test, idx_sml_set, idx_big_set);
	KUNIT_EXPECT_LT(test, idx_big_set, idx_clamp_clr);
	KUNIT_EXPECT_LT(test, idx_clamp_clr, idx_apb_set);
	KUNIT_EXPECT_LT(test, idx_apb_set, idx_mode_wr);
	KUNIT_EXPECT_LT(test, idx_mode_wr, idx_xbar_wr);
	KUNIT_EXPECT_LT(test, idx_xbar_wr, idx_rst_set);

	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_MISC >> 2],
			(u32)(ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP));
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ACIOPHY_LANE_MODE_T8122 >> 2], 0x12340567U);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2], 0x00020001U);

	/* Missing saved S2R state must abort S2R exit and fall back cleanly to cold init. */
	kunit_activate_static_stub(test, atcphy_configure, atcphy_s2r_mock_configure);
	mock->trace_count = 0;
	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_cio_exit(atcphy, APPLE_ATCPHY_MODE_USB4), 0);
	mutex_unlock(&atcphy->lock);
	KUNIT_EXPECT_EQ(test, mock->cold_init_calls, 1U);
	KUNIT_EXPECT_EQ(test, mock->cold_init_mode, APPLE_ATCPHY_MODE_USB4);
	KUNIT_EXPECT_EQ(test, mock->trace_count, 0U);
}

static void atc_s2r_usb3_entry_exit_gray32_and_overrides_test(struct kunit *test)
{
	static const u32 seed_s[ATCPHY_S2R_USB3_LANE_REGS] = {
		0x80000000U,
		0xffffffffU,
		0xa5a5a5a5U,
		0x81234567U,
		0x00000000U,
		0x7fffffffU,
		0x12345678U,
		0x55aa33ccU,
		0x000029a5U,
		0x00b6d493U,
		0x000000a8U,
		0x00002aa5U,
		0x3a900000U,
		0x00006c00U,
		0x0000ab34U,
		0x0000005cU,
		0x06522e4bU,
		0x6b5aa547U,
		0xf58005adU,
		0x00000005U,
	};
	static const u32 expected_gray[8] = {
		0x40000000U,
		0x00000000U,
		0x77777777U,
		0x41b2e7d4U,
		0x00000000U,
		0x40000000U,
		0x1b2e7d44U,
		0x7f7f2a2aU,
	};
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);
	u32 rx_top0 = ATCPHY_S2R_RX_TOP(0);
	u32 rx_shm0 = ATCPHY_S2R_RX_SHM(0);
	u32 rx_shm1 = ATCPHY_S2R_RX_SHM(1);
	int idx_fsm_en, idx_slp_0, idx_slp_6, idx_pwr_rst_clr;
	int idx_poll1, idx_apb_set, idx_clamp_clr, idx_aeq_restore, idx_fsm_clr;
	int idx_rst_set, idx_poll2, idx_lane0_clr, idx_lane1_clr, idx_auscmn_up;
	unsigned int total_ov_bits = 0;

	WRITE_ONCE(s2r_hw_fsm, true);
	atcphy->mode = APPLE_ATCPHY_MODE_USB3;
	atcphy->swap_lanes = true;

	/* Seed active USB3 PHY state and Lane 0 saved calibration registers. */
	mock->core_mmio[ATCPHY_POWER_CTRL >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG |
		ATCPHY_POWER_APB_RESET_N | ATCPHY_POWER_PHY_RESET_N;
	mock->core_mmio[ATCPHY_POWER_STAT >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG;
	mock->core_mmio[ATCPHY_MISC >> 2] = ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP;
	mock->core_mmio[AUS_COMMON_SHIM_BLK_BIAS_REG >> 2] = AUS_COMMON_SHIM_BLK_BIAS_REG_BGBIAS_OV;
	mock->core_mmio[ACIOPHY_CFG0 >> 2] = ACIOPHY_CFG0_COMMON_BIG | ACIOPHY_CFG0_COMMON_SMALL;

	for (unsigned int i = 0; i < 16; i++)
		mock->core_mmio[(rx_top0 + atcphy_s2r_usb3_rx_top_save_offs[i]) >> 2] = seed_s[i];
	for (unsigned int i = 0; i < 4; i++)
		mock->core_mmio[ATCPHY_S2R_TOP_LATCH(0, i) >> 2] = seed_s[16 + i];

	/* Enter USB3 S2R with Lane 0 active to verify post-reset override clear hits both lanes. */
	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_usb3_entry(atcphy, BIT(0)), 0);
	mutex_unlock(&atcphy->lock);

	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb3_valid);
	KUNIT_EXPECT_EQ(test, atcphy->s2r.usb3_lane_mask, (u8)BIT(0));
	for (unsigned int i = 0; i < ATCPHY_S2R_USB3_LANE_REGS; i++)
		KUNIT_EXPECT_EQ(test, atcphy->s2r.usb3_lanes[0][i], seed_s[i]);

	/* Verify CFG_S2R_FSM_EN -> AUSCMN down -> 7-step CFG_SLP_CTRL -> POWER_DOWN order. */
	idx_fsm_en = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_MISC,
						    ATCPHY_MISC_S2R_FSM_EN, true, 0);
	idx_slp_0 = atcphy_s2r_find_write_val(mock, S2R_TRACE_CORE, ACIOPHY_T8132_COMMON_CTRL,
					      0x0fff, 0x0300, 0);
	idx_slp_6 = atcphy_s2r_find_write_val(mock, S2R_TRACE_CORE, ACIOPHY_T8132_COMMON_CTRL,
					      0x0fff, 0x0fcc, 0);
	idx_pwr_rst_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
							 ATCPHY_POWER_PHY_RESET_N, false, 0);
	KUNIT_EXPECT_GE(test, idx_fsm_en, 0);
	KUNIT_EXPECT_LT(test, idx_fsm_en, idx_slp_0);
	KUNIT_EXPECT_LT(test, idx_slp_0, idx_slp_6);
	KUNIT_EXPECT_LT(test, idx_slp_6, idx_pwr_rst_clr);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ACIOPHY_T8132_COMMON_CTRL >> 2] & 0x0fffU, 0x0fccU);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_POWER_CTRL >> 2],
			(u32)ATCPHY_POWER_CLAMP_EN);

	/*
	 * Simulate power-gate state loss on Lane 0 and pre-set override bits on
	 * both lanes to verify temporary overrides clear while retained ones stay.
	 */
	mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_PMAFSM_REG2) >> 2] = 0x000000ffU;
	mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_SOFFSET_REG2) >> 2] = 0x007f4000U;
	for (unsigned int i = 0; i < ARRAY_SIZE(atcphy_s2r_usb3_override_clears); i++) {
		u32 off = atcphy_s2r_usb3_override_clears[i].offset;
		u32 mask = atcphy_s2r_usb3_override_clears[i].mask;

		total_ov_bits += hweight32(mask);
		mock->core_mmio[(rx_shm0 + off) >> 2] = mask;
		mock->core_mmio[(rx_shm1 + off) >> 2] = mask;
	}
	KUNIT_EXPECT_EQ(test, total_ov_bits, 33U);

	/* Pre-set retained overrides on Lane 1 to verify they remain intact. */
	mock->core_mmio[(rx_shm1 + ATCPHY_S2R_RX_SHM_SAVOS_CTRL161) >> 2] |= BIT(12);
	mock->core_mmio[(rx_shm1 + ATCPHY_S2R_RX_SHM_VREF_CTRL221) >> 2] |= BIT(12);
	mock->core_mmio[(rx_shm1 + ATCPHY_S2R_RX_SHM_EI_CTRL121) >> 2] |= BIT(21) | BIT(13);

	/* Require 2 busy polls on both first and second CFG_S2R_FSM_BUSY waits. */
	mock->busy_phase = 0;
	mock->busy_polls_first = 2;
	mock->busy_polls_second = 2;
	mock->core_mmio[AUS_COMMON_DIG_RCAL1 >> 2] = 0;
	mock->trace_count = 0;

	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_usb3_exit(atcphy, APPLE_ATCPHY_MODE_USB3), 0);
	mutex_unlock(&atcphy->lock);

	KUNIT_EXPECT_FALSE(test, atcphy->s2r.usb3_valid);

	/* Check the USB3 resume register transition sequence. */
	idx_poll1 = atcphy_s2r_find_read(mock, S2R_TRACE_CORE, ATCPHY_SPARE_REG1, 0);
	idx_apb_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_APB_RESET_N, true, 0);
	idx_clamp_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						       ATCPHY_POWER_CLAMP_EN, false, 0);
	idx_aeq_restore = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE,
							 rx_top0 + ATCPHY_S2R_RX_TOP_AEQ_CTRL_CFG0,
							 ATCPHY_S2R_AEQ_EQ_RESTORE, true, 0);
	idx_fsm_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_MISC,
						     ATCPHY_MISC_S2R_FSM_EN, false, 0);
	idx_rst_set = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE, ATCPHY_POWER_CTRL,
						     ATCPHY_POWER_PHY_RESET_N, true, 0);
	idx_poll2 = atcphy_s2r_find_read(mock, S2R_TRACE_CORE, ATCPHY_SPARE_REG1,
					 idx_rst_set + 1);
	idx_lane0_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE,
						      rx_shm0 + ATCPHY_S2R_RX_SHM_ACCAP_CTRL1,
						      0x00000080U, false, idx_poll2 + 1);
	idx_lane1_clr = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE,
						      rx_shm1 + ATCPHY_S2R_RX_SHM_ACCAP_CTRL1,
						      0x00000080U, false, idx_poll2 + 1);
	idx_auscmn_up = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_CORE,
						       AUS_COMMON_SHIM_BLK_BIAS_REG,
						       AUS_COMMON_SHIM_BLK_BIAS_REG_BGBIAS_OV,
						       true, idx_lane1_clr + 1);

	KUNIT_EXPECT_GE(test, idx_poll1, 0);
	KUNIT_EXPECT_LT(test, idx_poll1, idx_apb_set);
	/* Check that APB reset deassertion precedes clamp release in USB3 exit. */
	KUNIT_EXPECT_LT(test, idx_apb_set, idx_clamp_clr);
	KUNIT_EXPECT_LT(test, idx_clamp_clr, idx_aeq_restore);
	KUNIT_EXPECT_LT(test, idx_aeq_restore, idx_fsm_clr);
	KUNIT_EXPECT_LT(test, idx_fsm_clr, idx_rst_set);
	KUNIT_EXPECT_LT(test, idx_rst_set, idx_poll2);
	KUNIT_EXPECT_LT(test, idx_poll2, idx_lane0_clr);
	KUNIT_EXPECT_LT(test, idx_lane0_clr, idx_lane1_clr);
	KUNIT_EXPECT_LT(test, idx_lane1_clr, idx_auscmn_up);

	/* Verify 32-bit arithmetic Gray transform on trained AEQ coefficients. */
	for (unsigned int i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test,
				mock->core_mmio[(rx_top0 + atcphy_s2r_usb3_aeq_restore_offs[i]) >> 2],
				expected_gray[i]);

	/* Verify calibration masking and APB override selection. */
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_CAL_CFG_REG1) >> 2],
			0x000f03ffU);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_PMAFSM_REG2) >> 2],
			0x000000f0U);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_SOFFSET_REG2) >> 2],
			0x01801000U);

	/* Verify restored analog/calibration bitfields and AEQ restore enable. */
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_AEQ_CTRL_CFG0) >> 2] &
			ATCPHY_S2R_AEQ_EQ_RESTORE, (u32)ATCPHY_S2R_AEQ_EQ_RESTORE);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_PCTRL_CFG1) >> 2],
			(u32)(FIELD_PREP(GENMASK(4, 0), 0x09) | FIELD_PREP(GENMASK(9, 5), 0x1d)));
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_PCTRL_CFG5) >> 2],
			0x1bU);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_CAL_CFG_REG11) >> 2],
			0xab34U);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_top0 + ATCPHY_S2R_RX_TOP_CAL_CFG_REG12) >> 2],
			0x3U);
	/* Final EIDAC values must reflect the latched status word. */
	KUNIT_EXPECT_EQ(test,
			(u32)FIELD_GET(GENMASK(20, 14),
				       mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_EI_CTRL121) >> 2]),
			0x4bU);
	KUNIT_EXPECT_EQ(test,
			(u32)FIELD_GET(GENMASK(12, 6),
				       mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_EI_CTRL121) >> 2]),
			0x5cU);
	KUNIT_EXPECT_EQ(test,
			(u32)FIELD_GET(GENMASK(11, 7),
				       mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_VREF_CTRL221) >> 2]),
			0x17U);
	KUNIT_EXPECT_EQ(test,
			(u32)FIELD_GET(GENMASK(8, 3),
				       mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_ACCAP_CTRL241) >> 2]),
			0x25U);

	/* Verify all temporary override bits are cleared on both lanes. */
	for (unsigned int lane = 0; lane < 2; lane++) {
		u32 rx_shm = ATCPHY_S2R_RX_SHM(lane);

		for (unsigned int i = 0; i < ARRAY_SIZE(atcphy_s2r_usb3_override_clears); i++) {
			u32 off = atcphy_s2r_usb3_override_clears[i].offset;
			u32 mask = atcphy_s2r_usb3_override_clears[i].mask;

			KUNIT_EXPECT_EQ(test, mock->core_mmio[(rx_shm + off) >> 2] & mask, 0U);
		}
		/* Check that retained override bits remain set. */
		KUNIT_EXPECT_EQ(test,
				mock->core_mmio[(rx_shm + ATCPHY_S2R_RX_SHM_SAVOS_CTRL161) >> 2] & BIT(12),
				(u32)BIT(12));
		KUNIT_EXPECT_EQ(test,
				mock->core_mmio[(rx_shm + ATCPHY_S2R_RX_SHM_VREF_CTRL221) >> 2] & BIT(12),
				(u32)BIT(12));
		KUNIT_EXPECT_EQ(test,
				mock->core_mmio[(rx_shm + ATCPHY_S2R_RX_SHM_EI_CTRL121) >> 2] &
				(BIT(21) | BIT(13)),
				(u32)(BIT(21) | BIT(13)));
	}

	/* CFG_S2R_USB_LN_SWAP preserved, CFG_S2R_FSM_EN cleared, AUSCMN back up. */
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_MISC >> 2],
			(u32)(ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP));
	KUNIT_EXPECT_EQ(test,
			mock->core_mmio[AUS_COMMON_DIG_RCAL1 >> 2] & AUS_COMMON_DIG_RCAL1_ALL_CODES_DONE,
			(u32)AUS_COMMON_DIG_RCAL1_ALL_CODES_DONE);
}

static void atc_s2r_usb3_fsm_busy_timeout_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8132, &mock);
	u32 rx_shm0 = ATCPHY_S2R_RX_SHM(0);

	WRITE_ONCE(s2r_hw_fsm, true);
	atcphy->mode = APPLE_ATCPHY_MODE_USB3;

	/* Missing USB3 saved state falls back to cold init cleanly. */
	kunit_activate_static_stub(test, atcphy_configure, atcphy_s2r_mock_configure);
	mutex_lock(&atcphy->lock);
	KUNIT_ASSERT_EQ(test, atcphy_s2r_usb3_exit(atcphy, APPLE_ATCPHY_MODE_USB3), 0);
	mutex_unlock(&atcphy->lock);
	KUNIT_EXPECT_EQ(test, mock->cold_init_calls, 1U);
	KUNIT_EXPECT_EQ(test, mock->cold_init_mode, APPLE_ATCPHY_MODE_USB3);

	/* Seed saved state and test FIRST CFG_S2R_FSM_BUSY timeout (-ETIMEDOUT). */
	atcphy->s2r.usb3_valid = true;
	atcphy->s2r.usb3_lane_mask = BIT(0);
	atcphy->s2r.usb3_mode = APPLE_ATCPHY_MODE_USB3;
	mock->core_mmio[ATCPHY_POWER_CTRL >> 2] = ATCPHY_POWER_CLAMP_EN;
	mock->busy_phase = 0;
	mock->busy_stuck_first = true;
	mock->trace_count = 0;

	mutex_lock(&atcphy->lock);
	KUNIT_EXPECT_EQ(test, atcphy_s2r_usb3_exit(atcphy, APPLE_ATCPHY_MODE_USB3), -ETIMEDOUT);
	mutex_unlock(&atcphy->lock);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb3_valid);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_POWER_CTRL >> 2],
			(u32)ATCPHY_POWER_CLAMP_EN);

	/* Test second CFG_S2R_FSM_BUSY timeout: post-reset override clear must not run. */
	mock->busy_phase = 0;
	mock->busy_stuck_first = false;
	mock->busy_polls_first = 0;
	mock->busy_stuck_second = true;
	mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_ACCAP_CTRL1) >> 2] = 0x00000080U;
	mock->trace_count = 0;

	mutex_lock(&atcphy->lock);
	KUNIT_EXPECT_EQ(test, atcphy_s2r_usb3_exit(atcphy, APPLE_ATCPHY_MODE_USB3), -ETIMEDOUT);
	mutex_unlock(&atcphy->lock);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb3_valid);
	/* Temporary override remained set because the second busy poll timed out. */
	KUNIT_EXPECT_EQ(test,
			mock->core_mmio[(rx_shm0 + ATCPHY_S2R_RX_SHM_ACCAP_CTRL1) >> 2] & 0x80U,
			0x80U);
}

static void atc_s2r_eusb2_enter_exit_and_power_off_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);
	int idx_refclk_gate, idx_apb_assert;
	int idx_apb_deassert, idx_refclk_ungate;
	int idx_port_rst, idx_usb_mode4, idx_siddq, idx_reset, idx_apbclk_gate, idx_refclk_off;

	WRITE_ONCE(s2r_hw_fsm, true);

	/* Start with eUSB2 ON: RUN mode, APB_RESET_N=1, clocks ungated. */
	mock->usb2_mmio[USB2PHY_USBCTL >> 2] = USB2PHY_USBCTL_RUN;
	mock->usb2_mmio[USB2PHY_CTL >> 2] = USB2PHY_CTL_APB_RESET_N;
	mock->usb2_mmio[USB2PHY_MISCTUNE >> 2] = 0;

	/* Check eUSB2 S2R entry refclk gating before APB reset assertion. */
	atcphy_eusb2_s2r_enter(atcphy);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb2_in_s2r);
	idx_refclk_gate = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_MISCTUNE,
							 USB2PHY_MISCTUNE_REFCLK_GATE_OFF, true, 0);
	idx_apb_assert = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
							USB2PHY_CTL_APB_RESET_N, false, 0);
	KUNIT_EXPECT_GE(test, idx_refclk_gate, 0);
	KUNIT_EXPECT_LT(test, idx_refclk_gate, idx_apb_assert);

	/* Check eUSB2 S2R exit APB reset deassertion before refclk ungating. */
	mock->trace_count = 0;
	atcphy_eusb2_s2r_exit(atcphy);
	KUNIT_EXPECT_FALSE(test, atcphy->s2r.usb2_in_s2r);
	idx_apb_deassert = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
							  USB2PHY_CTL_APB_RESET_N, true, 0);
	idx_refclk_ungate = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_MISCTUNE,
							   USB2PHY_MISCTUNE_REFCLK_GATE_OFF, false, 0);
	KUNIT_EXPECT_GE(test, idx_apb_deassert, 0);
	KUNIT_EXPECT_LT(test, idx_apb_deassert, idx_refclk_ungate);

	/* Check that atcphy_usb2_power_off() exits S2R before asserting power-off bits. */
	atcphy_eusb2_s2r_enter(atcphy);
	KUNIT_ASSERT_TRUE(test, atcphy->s2r.usb2_in_s2r);
	mock->trace_count = 0;

	atcphy_usb2_power_off(atcphy);

	KUNIT_EXPECT_FALSE(test, atcphy->s2r.usb2_in_s2r);
	idx_apb_deassert = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
							  USB2PHY_CTL_APB_RESET_N, true, 0);
	idx_refclk_ungate = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_MISCTUNE,
							   USB2PHY_MISCTUNE_REFCLK_GATE_OFF, false, 0);
	idx_port_rst = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
						      USB2PHY_CTL_PORT_RESET, true, 0);
	idx_usb_mode4 = atcphy_s2r_find_write_val(mock, S2R_TRACE_USB2, USB2PHY_USBCTL,
						  USB2PHY_USBCTL_USB_MODE,
						  USB2PHY_USBCTL_ISOLATION, 0);
	idx_siddq = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
						   USB2PHY_CTL_SIDDQ, true, 0);
	idx_reset = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_CTL,
						   USB2PHY_CTL_RESET, true, 0);
	idx_apbclk_gate = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_MISCTUNE,
							 USB2PHY_MISCTUNE_APBCLK_GATE_OFF, true, 0);
	idx_refclk_off = atcphy_s2r_find_bit_transition(mock, S2R_TRACE_USB2, USB2PHY_MISCTUNE,
							USB2PHY_MISCTUNE_REFCLK_GATE_OFF, true,
							idx_refclk_ungate + 1);

	KUNIT_EXPECT_GE(test, idx_apb_deassert, 0);
	KUNIT_EXPECT_LT(test, idx_apb_deassert, idx_refclk_ungate);
	KUNIT_EXPECT_LT(test, idx_refclk_ungate, idx_port_rst);
	KUNIT_EXPECT_LT(test, idx_port_rst, idx_usb_mode4);
	KUNIT_EXPECT_LT(test, idx_usb_mode4, idx_siddq);
	KUNIT_EXPECT_LT(test, idx_siddq, idx_reset);
	KUNIT_EXPECT_LT(test, idx_reset, idx_apbclk_gate);
	KUNIT_EXPECT_LT(test, idx_apbclk_gate, idx_refclk_off);

	KUNIT_EXPECT_EQ(test, mock->usb2_mmio[USB2PHY_USBCTL >> 2] & USB2PHY_USBCTL_USB_MODE,
			(u32)USB2PHY_USBCTL_ISOLATION);
	KUNIT_EXPECT_EQ(test, mock->usb2_mmio[USB2PHY_CTL >> 2],
			(u32)(USB2PHY_CTL_RESET | USB2PHY_CTL_PORT_RESET |
			      USB2PHY_CTL_APB_RESET_N | USB2PHY_CTL_SIDDQ));
	KUNIT_EXPECT_EQ(test, mock->usb2_mmio[USB2PHY_MISCTUNE >> 2],
			(u32)(USB2PHY_MISCTUNE_APBCLK_GATE_OFF |
			      USB2PHY_MISCTUNE_REFCLK_GATE_OFF));
}

static void atc_s2r_suspend_resume_integration_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);
	suspend_state_t saved_target = pm_suspend_target_state;

	WRITE_ONCE(s2r_hw_fsm, true);
	dev_set_drvdata(atcphy->dev, atcphy);
	atcphy->mode = APPLE_ATCPHY_MODE_USB3;
	atcphy->swap_lanes = false;

	mock->core_mmio[ATCPHY_POWER_CTRL >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG |
		ATCPHY_POWER_APB_RESET_N | ATCPHY_POWER_PHY_RESET_N;
	mock->core_mmio[ATCPHY_POWER_STAT >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG;
	mock->core_mmio[ATCPHY_MISC >> 2] = ATCPHY_MISC_RESET_N;
	mock->usb2_mmio[USB2PHY_USBCTL >> 2] = USB2PHY_USBCTL_RUN;
	mock->usb2_mmio[USB2PHY_CTL >> 2] = USB2PHY_CTL_APB_RESET_N;

	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	KUNIT_ASSERT_EQ(test, atcphy_suspend(atcphy->dev), 0);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb3_valid);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.usb2_in_s2r);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_MISC >> 2] & ATCPHY_MISC_S2R_FSM_EN,
			(u32)ATCPHY_MISC_S2R_FSM_EN);

	KUNIT_ASSERT_EQ(test, atcphy_resume(atcphy->dev), 0);
	KUNIT_EXPECT_FALSE(test, atcphy->s2r.usb3_valid);
	KUNIT_EXPECT_FALSE(test, atcphy->s2r.usb2_in_s2r);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ATCPHY_MISC >> 2] & ATCPHY_MISC_S2R_FSM_EN, 0U);
	KUNIT_EXPECT_EQ(test, mock->usb2_mmio[USB2PHY_CTL >> 2] & USB2PHY_CTL_APB_RESET_N,
			(u32)USB2PHY_CTL_APB_RESET_N);
	KUNIT_EXPECT_EQ(test,
			mock->usb2_mmio[USB2PHY_MISCTUNE >> 2] & USB2PHY_MISCTUNE_REFCLK_GATE_OFF,
			0U);

	pm_suspend_target_state = saved_target;
}

static void atc_s2r_cio_phy_api_t8142_test(struct kunit *test)
{
	struct atcphy_s2r_mock_hw *mock;
	struct apple_atcphy *atcphy = atcphy_s2r_test_setup(test, &atcphy_hw_t8142, &mock);
	struct phy *phy = kunit_kzalloc(test, sizeof(*phy), GFP_KERNEL);
	suspend_state_t saved_target = pm_suspend_target_state;

	KUNIT_ASSERT_NOT_NULL(test, phy);
	WRITE_ONCE(s2r_hw_fsm, true);
	phy->ops = &apple_atc_usb3_phy_ops;
	phy_set_drvdata(phy, atcphy);

	atcphy->mode = APPLE_ATCPHY_MODE_USB4;
	atcphy->swap_lanes = true;
	atcphy->pipe_state = ATCPHY_PIPEHANDLER_STATE_DUMMY;

	mock->core_mmio[ATCPHY_POWER_CTRL >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG |
		ATCPHY_POWER_APB_RESET_N | ATCPHY_POWER_PHY_RESET_N;
	mock->core_mmio[ATCPHY_POWER_STAT >> 2] =
		ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG;
	mock->core_mmio[ATCPHY_MISC >> 2] = ATCPHY_MISC_RESET_N | ATCPHY_MISC_LANE_SWAP;
	mock->core_mmio[ACIOPHY_LANE_MODE_T8122 >> 2] = 0x00000000U;
	mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2] = 0x00000001U;

	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	apple_atcphy_cio_sleep_plan(phy, true);
	KUNIT_ASSERT_EQ(test, apple_atcphy_cio_prepare(phy), 0);
	KUNIT_ASSERT_EQ(test, apple_atcphy_cio_off(phy), 0);
	KUNIT_EXPECT_TRUE(test, atcphy->s2r.cio_valid);
	KUNIT_EXPECT_TRUE(test, atcphy->cio_sleep.off);

	/* Clobber regs across sleep and restore via apple_atcphy_cio_on(). */
	mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2] = 0xdeadbeefU;
	KUNIT_ASSERT_EQ(test, apple_atcphy_cio_on(phy), 0);
	KUNIT_EXPECT_FALSE(test, atcphy->s2r.cio_valid);
	KUNIT_EXPECT_TRUE(test, atcphy->cio_sleep.restored);
	KUNIT_EXPECT_EQ(test, mock->core_mmio[ACIOPHY_CROSSBAR_T8122 >> 2], 0x00000001U);
	KUNIT_ASSERT_EQ(test, apple_atcphy_cio_finish(phy), 0);
	apple_atcphy_cio_sleep_plan(phy, false);

	pm_suspend_target_state = saved_target;
}

static struct kunit_case atc_s2r_cases[] = {
	KUNIT_CASE(atc_s2r_module_param_and_hw_gate_test),
	KUNIT_CASE(atc_s2r_cio_entry_exit_order_and_fallback_test),
	KUNIT_CASE(atc_s2r_usb3_entry_exit_gray32_and_overrides_test),
	KUNIT_CASE(atc_s2r_usb3_fsm_busy_timeout_test),
	KUNIT_CASE(atc_s2r_eusb2_enter_exit_and_power_off_test),
	KUNIT_CASE(atc_s2r_suspend_resume_integration_test),
	KUNIT_CASE(atc_s2r_cio_phy_api_t8142_test),
	{},
};

static struct kunit_suite atc_s2r_suite = {
	.name = "apple-atc-s2r",
	.test_cases = atc_s2r_cases,
};

kunit_test_suite(atc_s2r_suite);
