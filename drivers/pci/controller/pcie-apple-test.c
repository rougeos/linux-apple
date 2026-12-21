// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for Apple PCIe host bridge sleep-recovery teardown and
 * quiesce ordering. Included by pcie-apple.c when CONFIG_PCIE_APPLE_KUNIT_TEST
 * is enabled.
 */

#include <kunit/test.h>

static void apple_pcie_test_noop_work(struct work_struct *work)
{
}

static int apple_pcie_test_pm_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	return NOTIFY_DONE;
}

static void apple_pcie_test_unregister_pm(void *data)
{
	struct notifier_block *nb = data;

	unregister_pm_notifier(nb);
}

static void apple_pcie_remove_quiesces_neo_sleep_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_neo_cold *cold;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	cold = kunit_kzalloc(test, sizeof(*cold), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cold);

	pcie->neo_cold = cold;
	INIT_WORK(&pcie->neo_radio_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->neo_recover_work, apple_pcie_test_noop_work);
	pcie->neo_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->neo_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->neo_pm_nb), 0);

	pcie->neo_fn_state[0] = kzalloc(16, GFP_KERNEL);
	pcie->neo_fn_state[1] = kzalloc(16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie->neo_fn_state[0]);
	KUNIT_ASSERT_NOT_NULL(test, pcie->neo_fn_state[1]);

	apple_pcie_quiesce_sleep(pcie, true);

	KUNIT_EXPECT_NULL(test, pcie->neo_cold);
	KUNIT_EXPECT_NULL(test, pcie->neo_pm_nb.notifier_call);
	if (IS_ENABLED(CONFIG_PM_SLEEP))
		KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&pcie->neo_pm_nb), -ENOENT);
	KUNIT_EXPECT_NULL(test, pcie->neo_fn_state[0]);
	KUNIT_EXPECT_NULL(test, pcie->neo_fn_state[1]);
	KUNIT_EXPECT_FALSE(test, queue_work(system_highpri_wq, &pcie->neo_radio_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_dfl_wq, &pcie->neo_recover_work));
}

static void apple_pcie_remove_quiesces_t6050_sleep_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);

	pcie->t6050_port = port;
	INIT_WORK(&pcie->t6050_unpark_work, apple_pcie_test_noop_work);
	pcie->t6050_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->t6050_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->t6050_pm_nb), 0);

	apple_pcie_quiesce_sleep(pcie, true);

	KUNIT_EXPECT_NULL(test, pcie->t6050_pm_nb.notifier_call);
	if (IS_ENABLED(CONFIG_PM_SLEEP))
		KUNIT_EXPECT_EQ(test, unregister_pm_notifier(&pcie->t6050_pm_nb), -ENOENT);
	KUNIT_EXPECT_FALSE(test, queue_work(system_freezable_wq, &pcie->t6050_unpark_work));
}

static void apple_pcie_shutdown_quiesces_sleep_works_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_neo_cold *cold;
	struct apple_pcie_port *port;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	cold = kunit_kzalloc(test, sizeof(*cold), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cold);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);

	pcie->neo_cold = cold;
	pcie->t6050_port = port;
	INIT_WORK(&pcie->neo_radio_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->neo_recover_work, apple_pcie_test_noop_work);
	INIT_WORK(&pcie->t6050_unpark_work, apple_pcie_test_noop_work);

	pcie->neo_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->neo_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->neo_pm_nb), 0);

	pcie->t6050_pm_nb.notifier_call = apple_pcie_test_pm_notify;
	KUNIT_ASSERT_EQ(test, register_pm_notifier(&pcie->t6050_pm_nb), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_test_unregister_pm,
							&pcie->t6050_pm_nb), 0);

	apple_pcie_quiesce_sleep(pcie, false);

	KUNIT_EXPECT_FALSE(test, queue_work(system_highpri_wq, &pcie->neo_radio_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_dfl_wq, &pcie->neo_recover_work));
	KUNIT_EXPECT_FALSE(test, queue_work(system_freezable_wq, &pcie->t6050_unpark_work));
	/* Shutdown keeps PM notifier state intact until device remove. */
	KUNIT_EXPECT_PTR_EQ(test, pcie->neo_pm_nb.notifier_call, &apple_pcie_test_pm_notify);
	KUNIT_EXPECT_PTR_EQ(test, pcie->t6050_pm_nb.notifier_call, &apple_pcie_test_pm_notify);
}

struct apple_pcie_test_pme_ack {
	struct work_struct work;
	u32 *mmio;
	u32 pme_reg;
	bool saw_send;
	bool saw_cgdis;
};

static void apple_pcie_test_pme_ack_work(struct work_struct *work)
{
	struct apple_pcie_test_pme_ack *ack =
		container_of(work, struct apple_pcie_test_pme_ack, work);
	int i;

	for (i = 0; i < 200; i++) {
		u32 val = READ_ONCE(ack->mmio[ack->pme_reg / 4]);

		if (val & PORT_PME_TURN_OFF_SEND) {
			ack->saw_send = true;
			ack->saw_cgdis = !!(READ_ONCE(ack->mmio[PORT_APPCLK / 4]) &
					    PORT_APPCLK_CGDIS);
			/* Simulate PME_TO_Ack clearing SEND and link reaching L2. */
			WRITE_ONCE(ack->mmio[ack->pme_reg / 4],
				   val & ~PORT_PME_TURN_OFF_SEND);
			WRITE_ONCE(ack->mmio[PORT_LINKSTS / 4], PORT_LINKSTS_L2);
			return;
		}
		usleep_range(50, 100);
	}
}

static void apple_pcie_t8142_s2idle_and_pme_hw_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, t8142_pciec_hw.s2idle_hold_domain);
	KUNIT_EXPECT_EQ(test, t8142_pciec_hw.port_pme_turn_off,
			(u32)PORT_T6050_PCIEC_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t6050_pciec_hw.port_pme_turn_off,
			(u32)PORT_T6050_PCIEC_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t8152_pciec_hw.port_pme_turn_off,
			(u32)PORT_T6050_PCIEC_PME_TURN_OFF);
}

static void apple_pcie_cio_pme_turn_off_and_drain_test(struct kunit *test)
{
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct apple_pcie_test_pme_ack ack = {};
	u32 *mmio;
	u32 preqs_hdr_off;
	int l2 = -1;

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	mmio = kunit_kzalloc(test, 0x2000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mmio);

	pcie->hw = &t8142_pciec_hw;
	port->pcie = pcie;
	port->base = (void __iomem *)mmio;

	/* PME_Turn_Off -> PME_TO_Ack -> L2 happy path on T8142 PCIe-C (+0x8c). */
	ack.mmio = mmio;
	ack.pme_reg = PORT_T6050_PCIEC_PME_TURN_OFF;
	INIT_WORK(&ack.work, apple_pcie_test_pme_ack_work);
	schedule_work(&ack.work);

	KUNIT_EXPECT_EQ(test, apple_pcie_cio_pme_turn_off(port, 50000, &l2), 0);
	flush_work(&ack.work);
	KUNIT_EXPECT_TRUE(test, ack.saw_send);
	KUNIT_EXPECT_TRUE(test, ack.saw_cgdis);
	KUNIT_EXPECT_EQ(test, l2, 0);

	/* Stuck PME_TURN_OFF_SEND without PME_TO_Ack must time out and fail sleep. */
	WRITE_ONCE(mmio[PORT_LINKSTS / 4], 0);
	l2 = 0;
	KUNIT_EXPECT_EQ(test, apple_pcie_cio_pme_turn_off(port, 500, &l2), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, l2, -ENODATA);

	/* Upstream/DART transaction idle checks must reject in-flight traffic. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_tunnel_transactions_idle(port));

	WRITE_ONCE(mmio[PORT_OUTS_NPREQS / 4], PORT_OUTS_NPREQS_REQ);
	KUNIT_EXPECT_FALSE(test, apple_pcie_tunnel_transactions_idle(port));
	WRITE_ONCE(mmio[PORT_OUTS_NPREQS / 4], 0);

	preqs_hdr_off = apple_pcie_port_tunctrl(port) - PORT_TUNCTRL + PORT_OUTS_PREQS_HDR;
	WRITE_ONCE(mmio[preqs_hdr_off / 4], 1);
	KUNIT_EXPECT_FALSE(test, apple_pcie_tunnel_transactions_idle(port));
	WRITE_ONCE(mmio[preqs_hdr_off / 4], 0);

	WRITE_ONCE(mmio[PORT_OUTS_CPLS / 4], PORT_OUTS_CPLS_WAIT);
	KUNIT_EXPECT_FALSE(test, apple_pcie_tunnel_transactions_idle(port));
	WRITE_ONCE(mmio[PORT_OUTS_CPLS / 4], 0);

	KUNIT_EXPECT_TRUE(test, apple_pcie_tunnel_transactions_idle(port));
}

static struct kunit_case apple_pcie_sleep_test_cases[] = {
	KUNIT_CASE(apple_pcie_remove_quiesces_neo_sleep_test),
	KUNIT_CASE(apple_pcie_remove_quiesces_t6050_sleep_test),
	KUNIT_CASE(apple_pcie_shutdown_quiesces_sleep_works_test),
	KUNIT_CASE(apple_pcie_t8142_s2idle_and_pme_hw_test),
	KUNIT_CASE(apple_pcie_cio_pme_turn_off_and_drain_test),
	{}
};

static struct kunit_suite apple_pcie_sleep_test_suite = {
	.name = "apple-pcie-sleep",
	.test_cases = apple_pcie_sleep_test_cases,
};
kunit_test_suite(apple_pcie_sleep_test_suite);

/* --- ASPM L1SS, LTR, Hardware REFCLK Gating & Gen4+ CG Tunables tests --- */

enum apple_pcie_l1ss_op_kind {
	L1SS_OP_WR_PARENT = 1,
	L1SS_OP_WR_CHILD,
};

struct apple_pcie_l1ss_write_rec {
	enum apple_pcie_l1ss_op_kind kind;
	int reg;
	u32 val;
};

struct apple_pcie_fake_l1ss {
	u32 pcap;
	u32 ccap;
	u32 pctl1;
	u32 cctl1;
	unsigned int nwrites;
	struct apple_pcie_l1ss_write_rec writes[16];
};

static int apple_fake_l1ss_rd_parent(void *ctx, int reg, u32 *val)
{
	struct apple_pcie_fake_l1ss *f = ctx;

	*val = (reg == PCI_L1SS_CAP) ? f->pcap : f->pctl1;
	return 0;
}

static int apple_fake_l1ss_wr_parent(void *ctx, int reg, u32 val)
{
	struct apple_pcie_fake_l1ss *f = ctx;

	if (reg == PCI_L1SS_CTL1)
		f->pctl1 = val;
	if (f->nwrites < ARRAY_SIZE(f->writes))
		f->writes[f->nwrites++] = (struct apple_pcie_l1ss_write_rec){
			.kind = L1SS_OP_WR_PARENT, .reg = reg, .val = val
		};
	return 0;
}

static int apple_fake_l1ss_rd_child(void *ctx, int reg, u32 *val)
{
	struct apple_pcie_fake_l1ss *f = ctx;

	*val = (reg == PCI_L1SS_CAP) ? f->ccap : f->cctl1;
	return 0;
}

static int apple_fake_l1ss_wr_child(void *ctx, int reg, u32 val)
{
	struct apple_pcie_fake_l1ss *f = ctx;

	if (reg == PCI_L1SS_CTL1)
		f->cctl1 = val;
	if (f->nwrites < ARRAY_SIZE(f->writes))
		f->writes[f->nwrites++] = (struct apple_pcie_l1ss_write_rec){
			.kind = L1SS_OP_WR_CHILD, .reg = reg, .val = val
		};
	return 0;
}

static const struct apple_pcie_l1ss_ctl_ops apple_fake_l1ss_ops = {
	.read_parent	= apple_fake_l1ss_rd_parent,
	.write_parent	= apple_fake_l1ss_wr_parent,
	.read_child	= apple_fake_l1ss_rd_child,
	.write_child	= apple_fake_l1ss_wr_child,
};

struct apple_pcie_fake_cg {
	u32 port_refclk_val;
	u32 port_appclk_val;
	u32 phy_lane_cfg_val;
	u32 tun_140;
	u32 tun_8a8;
	u32 tun_8ac;
	unsigned int port_writes;
	unsigned int phy_writes;
};

static void apple_fake_cg_rmw_port(void *ctx, u32 offset, u32 clear, u32 set)
{
	struct apple_pcie_fake_cg *f = ctx;
	u32 *slot = NULL;

	if (offset == PORT_REFCLK)
		slot = &f->port_refclk_val;
	else if (offset == PORT_APPCLK)
		slot = &f->port_appclk_val;
	else if (offset == PORT_GEN4_CG_TUNABLE_0)
		slot = &f->tun_140;
	else if (offset == PORT_GEN4_CG_TUNABLE_1)
		slot = &f->tun_8a8;
	else if (offset == PORT_GEN4_CG_TUNABLE_2)
		slot = &f->tun_8ac;

	if (slot)
		*slot = (*slot & ~clear) | set;
	f->port_writes++;
}

static void apple_fake_cg_rmw_phy(void *ctx, u32 offset, u32 clear, u32 set)
{
	struct apple_pcie_fake_cg *f = ctx;

	if (offset == PHY_LANE_CFG)
		f->phy_lane_cfg_val = (f->phy_lane_cfg_val & ~clear) | set;
	f->phy_writes++;
}

static const struct apple_pcie_cg_ops apple_fake_cg_ops = {
	.rmw_port	= apple_fake_cg_rmw_port,
	.rmw_phy	= apple_fake_cg_rmw_phy,
};

static void apple_pcie_default_ltr_compute_test(struct kunit *test)
{
	u32 out = 0;

	/* Negative control: non-zero firmware LTR must be preserved. */
	KUNIT_EXPECT_FALSE(test, apple_pcie_compute_default_ltr(0x10031003U, 0, &out));
	KUNIT_EXPECT_FALSE(test, apple_pcie_compute_default_ltr(0x00000001U, 0x10081008U, &out));

	/* Positive proof: zero LTR uses APPLE_PCIE_DEFAULT_LTR_REG. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_compute_default_ltr(0, 0, &out));
	KUNIT_EXPECT_EQ(test, out, 0x10081008U);

	/* DT override takes precedence when current LTR is 0. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_compute_default_ltr(0, 0x10041004U, &out));
	KUNIT_EXPECT_EQ(test, out, 0x10041004U);
}

static void apple_pcie_l1ss_ctl1_clkreq_and_ltr_gate_test(struct kunit *test)
{
	struct apple_pcie_fake_l1ss *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->pcap = PCI_L1SS_CAP_L1_PM_SS | PCI_L1SS_CTL1_L1SS_MASK;
	f->ccap = PCI_L1SS_CAP_L1_PM_SS | PCI_L1SS_CTL1_L1SS_MASK;

	/* Negative control: no supports-clkreq => -EOPNOTSUPP, zero writes. */
	ret = apple_pcie_l1ss_apply_ctl1(&apple_fake_l1ss_ops, f,
					 APPLE_PCIE_L1SS_DEFAULT_CTL1,
					 false, true);
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->nwrites, 0U);

	/* Negative control: child lacks L1_PM_SS capability => -EOPNOTSUPP. */
	f->ccap = 0;
	ret = apple_pcie_l1ss_apply_ctl1(&apple_fake_l1ss_ops, f,
					 APPLE_PCIE_L1SS_DEFAULT_CTL1,
					 true, true);
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->nwrites, 0U);

	/* Without LTR path, ASPM L1.2 MUST be masked off (PCIe Spec 5.5.4). */
	f->ccap = PCI_L1SS_CAP_L1_PM_SS | PCI_L1SS_CTL1_L1SS_MASK;
	ret = apple_pcie_l1ss_apply_ctl1(&apple_fake_l1ss_ops, f,
					 APPLE_PCIE_L1SS_DEFAULT_CTL1,
					 true, false);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, f->pctl1 & PCI_L1SS_CTL1_ASPM_L1_2, 0U);
	KUNIT_EXPECT_EQ(test, f->cctl1 & PCI_L1SS_CTL1_ASPM_L1_2, 0U);
	KUNIT_EXPECT_EQ(test, f->pctl1 & PCI_L1SS_CTL1_ASPM_L1_1,
			PCI_L1SS_CTL1_ASPM_L1_1);
	KUNIT_EXPECT_EQ(test, f->cctl1 & PCI_L1SS_CTL1_ASPM_L1_1,
			PCI_L1SS_CTL1_ASPM_L1_1);
}

static void apple_pcie_l1ss_ctl1_87us_threshold_order_test(struct kunit *test)
{
	struct apple_pcie_fake_l1ss *f;
	int ret;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	f->pcap = PCI_L1SS_CAP_L1_PM_SS | PCI_L1SS_CTL1_L1SS_MASK;
	f->ccap = PCI_L1SS_CAP_L1_PM_SS | PCI_L1SS_CTL1_L1SS_MASK;
	/* Start with L1.2 already enabled and parent CM_RESTORE_TIME = 0x28. */
	f->pctl1 = FIELD_PREP(PCI_L1SS_CTL1_CM_RESTORE_TIME, 0x28) |
		   PCI_L1SS_CTL1_ASPM_L1_2 | PCI_L1SS_CTL1_PCIPM_L1_2;
	f->cctl1 = PCI_L1SS_CTL1_ASPM_L1_2 | PCI_L1SS_CTL1_PCIPM_L1_2;

	ret = apple_pcie_l1ss_apply_ctl1(&apple_fake_l1ss_ops, f,
					 APPLE_PCIE_L1SS_DEFAULT_CTL1,
					 true, true);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* 6 writes: clr child L1.2 -> clr parent L1.2 -> wr parent th -> wr child th -> en parent -> en child */
	KUNIT_ASSERT_EQ(test, f->nwrites, 6U);
	KUNIT_EXPECT_EQ(test, f->writes[0].kind, L1SS_OP_WR_CHILD);
	KUNIT_EXPECT_EQ(test, f->writes[0].val & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, f->writes[1].kind, L1SS_OP_WR_PARENT);
	KUNIT_EXPECT_EQ(test, f->writes[1].val & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, f->writes[2].kind, L1SS_OP_WR_PARENT);
	KUNIT_EXPECT_EQ(test, f->writes[2].val, 0x40552800U);
	KUNIT_EXPECT_EQ(test, f->writes[3].kind, L1SS_OP_WR_CHILD);
	KUNIT_EXPECT_EQ(test, f->writes[3].val, 0x40550000U);
	KUNIT_EXPECT_EQ(test, f->writes[4].kind, L1SS_OP_WR_PARENT);
	KUNIT_EXPECT_EQ(test, f->writes[4].val, 0x4055280FU);
	KUNIT_EXPECT_EQ(test, f->writes[5].kind, L1SS_OP_WR_CHILD);
	KUNIT_EXPECT_EQ(test, f->writes[5].val, 0x4055000FU);
	KUNIT_EXPECT_EQ(test, f->pctl1, 0x4055280FU);
	KUNIT_EXPECT_EQ(test, f->cctl1, 0x4055000FU);
}

static void apple_pcie_refclk_cg_gen3_and_gen4_test(struct kunit *test)
{
	struct apple_pcie_fake_cg *f;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	/* Gen3 (T8103 M1): clears PORT_REFCLK_CGDIS & PORT_APPCLK_CGDIS. */
	f->port_refclk_val = PORT_REFCLK_EN | PORT_REFCLK_CGDIS;
	f->port_appclk_val = PORT_APPCLK_EN | PORT_APPCLK_CGDIS;
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, false, false,
					PORT_REFCLK, true, false);
	KUNIT_EXPECT_EQ(test, f->port_refclk_val, PORT_REFCLK_EN);
	KUNIT_EXPECT_EQ(test, f->port_appclk_val, PORT_APPCLK_EN);
	KUNIT_EXPECT_EQ(test, f->phy_writes, 0U);

	/* Gen3 with apple,no-refclk-gating: sets PORT_REFCLK_CGDIS. */
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, false, true,
					PORT_REFCLK, true, false);
	KUNIT_EXPECT_EQ(test, f->port_refclk_val, PORT_REFCLK_EN | PORT_REFCLK_CGDIS);

	/* Gen4+ (T602x-T8152): enables PHY_LANE_CFG[31:30] (bit 31 REFCLK gate). */
	f->phy_lane_cfg_val = PHY_LANE_CFG_REFCLKEN;
	f->port_appclk_val = PORT_APPCLK_EN | PORT_APPCLK_CGDIS;
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, false, false,
					0, true, false);
	KUNIT_EXPECT_EQ(test, f->phy_lane_cfg_val,
			PHY_LANE_CFG_REFCLKEN | PHY_LANE_CFG_REFCLKCGEN);
	KUNIT_EXPECT_EQ(test, f->port_appclk_val, PORT_APPCLK_EN);

	/* Gen4+ with apple,no-refclk-gating: clears PHY_LANE_CFG_REFCLKCGEN. */
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, false, true,
					0, true, false);
	KUNIT_EXPECT_EQ(test, f->phy_lane_cfg_val, PHY_LANE_CFG_REFCLKEN);

	/* retain_clocks (T8140/T6050): zero writes. */
	f->port_writes = 0;
	f->phy_writes = 0;
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, true, false,
					0, true, false);
	KUNIT_EXPECT_EQ(test, f->port_writes, 0U);
	KUNIT_EXPECT_EQ(test, f->phy_writes, 0U);

	/* Tunneled (PCIe-C): leaves PORT_APPCLK untouched. */
	f->port_appclk_val = PORT_APPCLK_EN | PORT_APPCLK_CGDIS;
	apple_pcie_port_apply_refclk_cg(&apple_fake_cg_ops, f, false, false,
					0, false, true);
	KUNIT_EXPECT_EQ(test, f->port_appclk_val, PORT_APPCLK_EN | PORT_APPCLK_CGDIS);
}

static void apple_pcie_gen4_cg_tunables_guard_test(struct kunit *test)
{
	struct apple_pcie_fake_cg *f;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);

	/* Negative controls: T8103 (0x8A8/0x8AC collide with RID2SID!), tunneled, retain_clocks. */
	KUNIT_EXPECT_FALSE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t8103_hw));
	KUNIT_EXPECT_FALSE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t8103_pciec_hw));
	KUNIT_EXPECT_FALSE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t8142_pciec_hw));
	KUNIT_EXPECT_FALSE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t8140_hw));
	KUNIT_EXPECT_FALSE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t6050_hw));
	KUNIT_EXPECT_EQ(test, f->port_writes, 0U);

	/* Positive proof: Gen4+ conventional controllers set bit 0 on 0x140/0x8A8/0x8AC. */
	f->tun_140 = 0xABCD0000U;
	f->tun_8a8 = 0x12340000U;
	f->tun_8ac = 0x56780000U;
	KUNIT_EXPECT_TRUE(test, apple_pcie_port_apply_gen4_cg_tunables(&apple_fake_cg_ops, f, &t8132_hw));
	KUNIT_EXPECT_EQ(test, f->tun_140, 0xABCD0001U);
	KUNIT_EXPECT_EQ(test, f->tun_8a8, 0x12340001U);
	KUNIT_EXPECT_EQ(test, f->tun_8ac, 0x56780001U);
	KUNIT_EXPECT_TRUE(test, apple_pcie_port_can_apply_gen4_cg_tunables(&t602x_hw));
	KUNIT_EXPECT_TRUE(test, apple_pcie_port_can_apply_gen4_cg_tunables(&t6030_hw));
	KUNIT_EXPECT_TRUE(test, apple_pcie_port_can_apply_gen4_cg_tunables(&t6041_hw));
	KUNIT_EXPECT_TRUE(test, apple_pcie_port_can_apply_gen4_cg_tunables(&t8152_hw));
}

static struct kunit_case apple_pcie_aspm_refclk_test_cases[] = {
	KUNIT_CASE(apple_pcie_default_ltr_compute_test),
	KUNIT_CASE(apple_pcie_l1ss_ctl1_clkreq_and_ltr_gate_test),
	KUNIT_CASE(apple_pcie_l1ss_ctl1_87us_threshold_order_test),
	KUNIT_CASE(apple_pcie_refclk_cg_gen3_and_gen4_test),
	KUNIT_CASE(apple_pcie_gen4_cg_tunables_guard_test),
	{}
};

static struct kunit_suite apple_pcie_aspm_refclk_test_suite = {
	.name = "apple-pcie-aspm-refclk",
	.test_cases = apple_pcie_aspm_refclk_test_cases,
};
kunit_test_suite(apple_pcie_aspm_refclk_test_suite);
