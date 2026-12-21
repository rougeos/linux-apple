// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for Apple PCIe host bridge sleep-recovery teardown and
 * quiesce ordering. Included by pcie-apple-core.c when CONFIG_PCIE_APPLE_KUNIT_TEST
 * is enabled.
 */

#include <kunit/platform_device.h>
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

/*
 * The disk check is registered on the hosts that set their links up again after a deep
 * sleep, and not on a tunnelled host, whose PCIe-C sleep has its own disk handling.
 */
static void apple_pcie_disk_veto_hosts_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t8103_pciec = NULL, *t8132 = NULL, *t6050 = NULL;
	struct apple_pcie *pcie;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie"))
			t8103 = id->data;
		else if (!strcmp(id->compatible, "apple,t8103-pciec"))
			t8103_pciec = id->data;
		else if (!strcmp(id->compatible, "apple,t8132-pcie"))
			t8132 = id->data;
		else if (!strcmp(id->compatible, "apple,t6050-pcie"))
			t6050 = id->data;
	}
	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, t8103_pciec);
	KUNIT_ASSERT_NOT_NULL(test, t8132);
	KUNIT_ASSERT_NOT_NULL(test, t6050);

	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	/* A conventional host: set up again at the wake. */
	pcie->hw = t8103;
	KUNIT_EXPECT_TRUE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_TRUE(test, apple_pcie_deep_cuts_links(pcie));
	/* A tunnelled host: its PCIe-C sleep handles its disks. */
	pcie->hw = t8103_pciec;
	KUNIT_EXPECT_FALSE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_cuts_links(pcie));
	/* A host with managed SIDs (the radio's two): its other ports are trained again. */
	pcie->hw = t8132;
	pcie->managed_sids = BIT(1) | BIT(2);
	KUNIT_EXPECT_FALSE(test, apple_pcie_s2r_reinit(pcie));
	KUNIT_EXPECT_TRUE(test, apple_pcie_deep_cuts_links(pcie));
	/* An adopted host: its own sleep parks its ports. */
	pcie->hw = t6050;
	pcie->managed_sids = 0;
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_cuts_links(pcie));
}

#ifdef CONFIG_BLOCK
static void apple_pcie_host_disk_test_submit_bio(struct bio *bio)
{
	bio_io_error(bio);
}

static const struct block_device_operations apple_pcie_host_disk_test_fops = {
	.owner = THIS_MODULE,
	.submit_bio = apple_pcie_host_disk_test_submit_bio,
};

static void apple_pcie_host_disk_test_remove(void *data)
{
	struct gendisk *disk = data;

	del_gendisk(disk);
	put_disk(disk);
}

/*
 * A disk below a function counts as in use only while something has it open, and a disk
 * two levels down (a function below a port) counts once.
 */
static void apple_pcie_disk_in_use_test(struct kunit *test)
{
	struct apple_pcie_tunnel_use use = {};
	struct platform_device *fn, *host, *port;
	struct gendisk *disk;
	struct file *file;

	/* No host bridge behind the device: nothing to check */
	host = kunit_platform_device_alloc(test, "apple-pcie-disk-host", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, host);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, host), 0);
	KUNIT_EXPECT_FALSE(test, apple_pcie_deep_loses_disk(&host->dev));

	port = kunit_platform_device_alloc(test, "apple-pcie-disk-port", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, port), 0);
	fn = kunit_platform_device_alloc(test, "apple-pcie-disk-test", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fn);
	fn->dev.parent = &port->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, fn), 0);

	disk = blk_alloc_disk(NULL, NUMA_NO_NODE);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(disk));
	disk->fops = &apple_pcie_host_disk_test_fops;
	strscpy(disk->disk_name, "applepcietest", DISK_NAME_LEN);
	if (device_add_disk(&fn->dev, disk, NULL)) {
		put_disk(disk);
		KUNIT_FAIL_AND_ABORT(test, "no test disk");
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_remove, disk),
			0);
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.disks, 1);
	KUNIT_EXPECT_EQ(test, use.open, 0);

	file = bdev_file_open_by_dev(disk_devt(disk), BLK_OPEN_READ, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	use = (struct apple_pcie_tunnel_use){};
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.disks, 1);
	KUNIT_EXPECT_EQ(test, use.open, 1);

	bdev_fput(file);
	/* A kernel thread's last fput is deferred. */
	flush_delayed_fput();
	use = (struct apple_pcie_tunnel_use){};
	apple_pcie_disks_below(&port->dev, &use);
	KUNIT_EXPECT_EQ(test, use.open, 0);
}

static void apple_pcie_host_disk_test_bridge_release(struct device *dev)
{
}

static void apple_pcie_host_disk_test_bridge_del(void *data)
{
	struct device *dev = data;

	device_del(dev);
	put_device(dev);
}

static void apple_pcie_host_disk_test_flags(void *data)
{
	pm_suspend_global_flags = (unsigned long)data;
}

/*
 * The recheck as the sleep is prepared: a disk opened after the veto refuses the deep sleep
 * and asks for the suspend-to-idle retry; with nothing open it lets the sleep go on.
 */
static void apple_pcie_disk_recheck_test(struct kunit *test)
{
	struct platform_device *fn, *host, *port;
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct gendisk *disk;
	struct file *file;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_flags,
				(void *)(unsigned long)pm_suspend_global_flags), 0);
	pm_suspend_global_flags = 0;

	bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	device_initialize(&bridge->dev);
	bridge->dev.release = apple_pcie_host_disk_test_bridge_release;
	KUNIT_ASSERT_EQ(test, dev_set_name(&bridge->dev, "apple-pcie-disk-bridge"), 0);
	KUNIT_ASSERT_EQ(test, device_add(&bridge->dev), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_bridge_del,
							&bridge->dev), 0);

	host = kunit_platform_device_alloc(test, "apple-pcie-recheck-host", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, host);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, host), 0);
	platform_set_drvdata(host, bridge);
	pcie = kunit_kzalloc(test, sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcie);
	pcie->dev = &host->dev;

	port = kunit_platform_device_alloc(test, "apple-pcie-recheck-port", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, port);
	port->dev.parent = &bridge->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, port), 0);
	fn = kunit_platform_device_alloc(test, "apple-pcie-recheck-fn", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fn);
	fn->dev.parent = &port->dev;
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, fn), 0);

	disk = blk_alloc_disk(NULL, NUMA_NO_NODE);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(disk));
	disk->fops = &apple_pcie_host_disk_test_fops;
	strscpy(disk->disk_name, "applepcierecheck", DISK_NAME_LEN);
	if (device_add_disk(&fn->dev, disk, NULL)) {
		put_disk(disk);
		KUNIT_FAIL_AND_ABORT(test, "no test disk");
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_pcie_host_disk_test_remove, disk),
			0);

	/* Attached but not open: the deep sleep goes on. */
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), 0);
	KUNIT_EXPECT_FALSE(test, pm_suspend_fallback_s2idle());

	/* Opened after the veto: refused, with the suspend-to-idle retry asked for. */
	file = bdev_file_open_by_dev(disk_devt(disk), BLK_OPEN_READ, NULL, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(file));
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, pm_suspend_fallback_s2idle());

	/* Only PM_SUSPEND_PREPARE is answered. */
	pm_suspend_global_flags = 0;
	pcie->disk_check_nb.notifier_call = apple_pcie_disk_check_notify;
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_check_notify(&pcie->disk_check_nb,
							    PM_POST_SUSPEND, NULL), NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, pm_suspend_fallback_s2idle());

	bdev_fput(file);
	flush_delayed_fput();
	KUNIT_EXPECT_EQ(test, apple_pcie_disk_recheck(pcie->dev), 0);
}
#endif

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

static void apple_pcie_radio_sleep_managed_test(struct kunit *test)
{
	struct device *non_pci, *host;
	struct pci_host_bridge *bridge;
	struct pci_bus *root_bus, *child_bus;
	struct pci_dev *pdev;
	struct device_node *host_np;
	struct property *managed_prop;

	non_pci = kunit_kzalloc(test, sizeof(*non_pci), GFP_KERNEL);
	host = kunit_kzalloc(test, sizeof(*host), GFP_KERNEL);
	bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);
	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	child_bus = kunit_kzalloc(test, sizeof(*child_bus), GFP_KERNEL);
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	host_np = kunit_kzalloc(test, sizeof(*host_np), GFP_KERNEL);
	managed_prop = kunit_kzalloc(test, sizeof(*managed_prop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, non_pci);
	KUNIT_ASSERT_NOT_NULL(test, host);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, child_bus);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, host_np);
	KUNIT_ASSERT_NOT_NULL(test, managed_prop);
	managed_prop->name = "apple,managed-sids";

	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(NULL));
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(non_pci));

	pdev->dev.bus = &pci_bus_type;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	pdev->bus = child_bus;
	child_bus->parent = root_bus;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	root_bus->bridge = &bridge->dev;
	bridge->dev.parent = host;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	host->of_node = host_np;
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_managed(&pdev->dev));

	host_np->properties = managed_prop;
	KUNIT_EXPECT_TRUE(test, apple_radio_sleep_managed(&pdev->dev));
	/* Outside an active sleep transaction, owned stays false while managed is true. */
	KUNIT_EXPECT_FALSE(test, apple_radio_sleep_owned(&pdev->dev));
}

static void apple_pcie_adopted_link_up_test(struct kunit *test)
{
	/* CLKREQ#-capable port: L0 and ASPM L1/L1.2 (BUSY set) are live; L2 or UP=0 are not. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP));
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP |
								 PORT_LINKSTS_BUSY));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_UP |
								  PORT_LINKSTS_L2));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, 0));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(true, PORT_LINKSTS_BUSY));

	/* Non-CLKREQ# port preserves the stricter UP-without-BUSY check. */
	KUNIT_EXPECT_TRUE(test, apple_pcie_adopted_link_up(false, PORT_LINKSTS_UP));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(false, PORT_LINKSTS_UP |
								   PORT_LINKSTS_BUSY));
	KUNIT_EXPECT_FALSE(test, apple_pcie_adopted_link_up(false, 0));
}

static void apple_pcie_is_t6050_n1_control_test(struct kunit *test)
{
	struct pci_dev *dev;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	dev->vendor = PCI_VENDOR_ID_APPLE;
	dev->device = 0x1900;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->device = 0x1901;
	KUNIT_EXPECT_TRUE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->device = 0x1902;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->vendor = 0x17a0;
	dev->device = 0x9755;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));

	dev->vendor = 0x1234;
	dev->device = 0x1900;
	KUNIT_EXPECT_FALSE(test, apple_pcie_is_t6050_n1_control(dev));
}

static void apple_pcie_pme_turn_off_offset_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *fallback = NULL, *t8152 = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie"))
			t8103 = id->data;
		else if (!strcmp(id->compatible, "apple,pcie"))
			fallback = id->data;
		else if (!strcmp(id->compatible, "apple,t8152-pcie"))
			t8152 = id->data;
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_ASSERT_NOT_NULL(test, t8152);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, PORT_T8103_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, fallback->port_pme_turn_off, PORT_T8103_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, 0x0008cU);
	KUNIT_EXPECT_EQ(test, t8152->port_pme_turn_off, PORT_PME_TURN_OFF);
	KUNIT_EXPECT_EQ(test, t8152->port_pme_turn_off, 0x00088U);
}

/* On every other tunnel an endpoint's BARs fault unless mapped non-posted. */
static void apple_pcie_pciec_posted_bars_test(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		const struct hw_info *hw = id->data;

		KUNIT_EXPECT_EQ_MSG(test, hw->posted_endpoint_bars,
				    !strcmp(id->compatible, "apple,t8103-pciec"),
				    "%s", id->compatible);
	}
}

static void apple_pcie_t8103_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t6000 = NULL, *fallback = NULL;
	int t8103_idx = -1, t6000_idx = -1, fallback_idx = -1, i = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie")) {
			t8103 = id->data;
			t8103_idx = i;
		} else if (!strcmp(id->compatible, "apple,t6000-pcie")) {
			t6000 = id->data;
			t6000_idx = i;
		} else if (!strcmp(id->compatible, "apple,pcie")) {
			fallback = id->data;
			fallback_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_ASSERT_NOT_NULL(test, t6000);
	KUNIT_EXPECT_LT(test, t8103_idx, fallback_idx);
	KUNIT_EXPECT_LT(test, t6000_idx, fallback_idx);
	KUNIT_EXPECT_PTR_EQ(test, t6000, t8103);
	KUNIT_EXPECT_TRUE(test, t8103->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_EQ(test, t8103->phy_lane_ctl, fallback->phy_lane_ctl);
	KUNIT_EXPECT_EQ(test, t8103->port_msiaddr, fallback->port_msiaddr);
	KUNIT_EXPECT_EQ(test, t8103->port_refclk, fallback->port_refclk);
	KUNIT_EXPECT_EQ(test, t8103->port_perst, fallback->port_perst);
	KUNIT_EXPECT_EQ(test, t8103->port_pme_turn_off, fallback->port_pme_turn_off);
	KUNIT_EXPECT_EQ(test, t8103->port_rid2sid, fallback->port_rid2sid);
	KUNIT_EXPECT_EQ(test, t8103->max_rid2sid, fallback->max_rid2sid);
}

static void apple_pcie_t8112_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103 = NULL, *t8112 = NULL, *fallback = NULL;
	int t8112_idx = -1, fallback_idx = -1, i = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8103-pcie")) {
			t8103 = id->data;
		} else if (!strcmp(id->compatible, "apple,t8112-pcie")) {
			t8112 = id->data;
			t8112_idx = i;
		} else if (!strcmp(id->compatible, "apple,pcie")) {
			fallback = id->data;
			fallback_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103);
	KUNIT_ASSERT_NOT_NULL(test, t8112);
	KUNIT_ASSERT_NOT_NULL(test, fallback);
	KUNIT_EXPECT_LT(test, t8112_idx, fallback_idx);
	KUNIT_EXPECT_PTR_EQ(test, t8112, t8103);
	KUNIT_EXPECT_TRUE(test, t8112->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, fallback->s2r_noirq);
	KUNIT_EXPECT_EQ(test, t8112->phy_lane_ctl, fallback->phy_lane_ctl);
	KUNIT_EXPECT_EQ(test, t8112->port_msiaddr, fallback->port_msiaddr);
	KUNIT_EXPECT_EQ(test, t8112->port_refclk, fallback->port_refclk);
	KUNIT_EXPECT_EQ(test, t8112->port_perst, fallback->port_perst);
	KUNIT_EXPECT_EQ(test, t8112->port_pme_turn_off, fallback->port_pme_turn_off);
	KUNIT_EXPECT_EQ(test, t8112->port_rid2sid, fallback->port_rid2sid);
	KUNIT_EXPECT_EQ(test, t8112->max_rid2sid, fallback->max_rid2sid);
}

static void apple_pcie_t6020_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t6020 = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t6020-pcie")) {
			t6020 = id->data;
			break;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t6020);
	KUNIT_EXPECT_TRUE(test, t6020->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t6020->host_resumes_dart);
	KUNIT_EXPECT_EQ(test, t6020->port_perst, PORT_T602X_PERST);
}

static void apple_pcie_t8122_s2r_noirq_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8122 = NULL, *t602x = NULL;
	int t8122_idx = -1, t602x_idx = -1, t8122_count = 0, i = 0;
	struct hw_info expected;

	for (id = apple_pcie_of_match; id->compatible[0]; id++, i++) {
		if (!strcmp(id->compatible, "apple,t8122-pcie")) {
			t8122 = id->data;
			t8122_idx = i;
			t8122_count++;
		} else if (!strcmp(id->compatible, "apple,t6020-pcie")) {
			t602x = id->data;
			t602x_idx = i;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8122);
	KUNIT_ASSERT_NOT_NULL(test, t602x);
	KUNIT_EXPECT_EQ(test, t8122_count, 1);
	KUNIT_EXPECT_LT(test, t8122_idx, t602x_idx);
	KUNIT_EXPECT_PTR_NE(test, t8122, t602x);
	KUNIT_EXPECT_TRUE(test, t8122->s2r_noirq);
	KUNIT_EXPECT_FALSE(test, t8122->host_resumes_dart);

	/* Nothing else may differ from the fallback the T8122 used before. */
	memcpy(&expected, t602x, sizeof(expected));
	expected.s2r_noirq = true;
	KUNIT_EXPECT_MEMEQ(test, t8122, &expected, sizeof(expected));
}

static void apple_pcie_t8103_pciec_s2idle_hold_test(struct kunit *test)
{
	const struct of_device_id *id;
	const struct hw_info *t8103_pciec = NULL;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		if (!strcmp(id->compatible, "apple,t8103-pciec")) {
			t8103_pciec = id->data;
			break;
		}
	}

	KUNIT_ASSERT_NOT_NULL(test, t8103_pciec);
	KUNIT_EXPECT_TRUE(test, t8103_pciec->tunneled);
	KUNIT_EXPECT_FALSE(test, t8103_pciec->tunnel_intr2axi);
	KUNIT_EXPECT_TRUE(test, t8103_pciec->s2idle_hold_domain);
}

static void apple_pcie_hib_l1ss_locking_test(struct kunit *test)
{
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus;
	struct pci_dev *parent, *child;
	struct apple_pcie_hib_l1ss *saved, *link_saved;
	struct apple_pcie_l1ss_restore_ctx ctx = {};
	struct hw_info hw = { .host_resumes_dart = true };

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);
	INIT_LIST_HEAD(&pcie->ports);
	INIT_LIST_HEAD(&pcie->hib_l1ss);
	INIT_LIST_HEAD(&pcie->hib_l1ss_pending);
	INIT_LIST_HEAD(&pcie->hib_l1ss_rpm);
	mutex_init(&pcie->hib_l1ss_lock);
	INIT_WORK(&pcie->hib_l1ss_work, apple_pcie_test_noop_work);
	pcie->hw = &hw;

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	parent = kunit_kzalloc(test, sizeof(*parent), GFP_KERNEL);
	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, parent);
	KUNIT_ASSERT_NOT_NULL(test, child);
	device_initialize(&parent->dev);
	device_initialize(&child->dev);
	parent->bus = root_bus;
	parent->devfn = PCI_DEVFN(2, 0);
	parent->current_state = PCI_D3cold;
	child->current_state = PCI_D3cold;

	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, port);
	port->idx = 2;
	port->hib_retrained = true;
	list_add_tail(&port->entry, &pcie->ports);

	/*
	 * apple_pcie_hib_links_no_l1_2() clears L1.2 bits on retrained root
	 * port snapshots while holding hib_l1ss_lock.
	 */
	link_saved = kzalloc_obj(*link_saved);
	KUNIT_ASSERT_NOT_NULL(test, link_saved);
	link_saved->pcie = pcie;
	link_saved->parent = pci_dev_get(parent);
	link_saved->child = pci_dev_get(child);
	link_saved->pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	link_saved->cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	list_add_tail(&link_saved->entry, &pcie->hib_l1ss);

	apple_pcie_hib_links_no_l1_2(pcie);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&pcie->hib_l1ss_lock));
	KUNIT_EXPECT_EQ(test, link_saved->pl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, link_saved->cl_ctl1 & PCI_L1SS_CTL1_L1_2_MASK, 0U);
	KUNIT_EXPECT_EQ(test, link_saved->pl_ctl1,
			(u32)(PCI_L1SS_CTL1_PCIPM_L1_1 | PCI_L1SS_CTL1_ASPM_L1_1));
	KUNIT_EXPECT_EQ(test, link_saved->cl_ctl1,
			(u32)(PCI_L1SS_CTL1_PCIPM_L1_1 | PCI_L1SS_CTL1_ASPM_L1_1));
	KUNIT_EXPECT_TRUE(test, port->l1_2_off);
	KUNIT_EXPECT_FALSE(test, port->hib_retrained);

	/*
	 * apple_pcie_hib_retain_failed() publishes @saved onto hib_l1ss_pending
	 * and never dereferences @saved after releasing hib_l1ss_lock.
	 */
	saved = kzalloc_obj(*saved);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->pcie = pcie;
	saved->parent = pci_dev_get(parent);
	saved->child = pci_dev_get(child);
	ctx.saved = saved;
	ctx.rollback = true;

	apple_pcie_hib_retain_failed(pcie, saved, &ctx, -EAGAIN);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&pcie->hib_l1ss_lock));
	KUNIT_EXPECT_TRUE(test, ctx.keep_pending);
	KUNIT_EXPECT_TRUE(test, saved->timing_pending);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, atomic_read(&pcie->hib_l1ss_pending_cnt), 1);

	/* Clean up both records via BUS_NOTIFY_DEL_DEVICE; refs drop back to 1. */
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &child->dev);
	KUNIT_EXPECT_TRUE(test, list_empty(&pcie->hib_l1ss));
	KUNIT_EXPECT_TRUE(test, list_empty(&pcie->hib_l1ss_pending));
	KUNIT_EXPECT_EQ(test, atomic_read(&pcie->hib_l1ss_pending_cnt), 0);
}

#define TEST_L1SS_CAP	0x200
#define TEST_PCIE_CAP	0x80

struct apple_pcie_test_cfg {
	u32 ctl1;
	u16 lnkctl;
	unsigned int writes;
};

/* A two-function endpoint after its warm reset: only function 0 answers. */
static int apple_pcie_test_cfg_read(struct pci_bus *bus, unsigned int devfn,
				    int where, int size, u32 *val)
{
	struct apple_pcie_test_cfg *cfg = bus->sysdata;

	if (PCI_FUNC(devfn))
		*val = size == 2 ? U16_MAX : U32_MAX;
	else if (where == TEST_L1SS_CAP + PCI_L1SS_CTL1)
		*val = cfg->ctl1;
	else if (where == TEST_PCIE_CAP + PCI_EXP_LNKCTL)
		*val = cfg->lnkctl;
	else
		*val = 0;
	return PCIBIOS_SUCCESSFUL;
}

static int apple_pcie_test_cfg_write(struct pci_bus *bus, unsigned int devfn,
				     int where, int size, u32 val)
{
	struct apple_pcie_test_cfg *cfg = bus->sysdata;

	cfg->writes++;
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops apple_pcie_test_cfg_ops = {
	.read = apple_pcie_test_cfg_read,
	.write = apple_pcie_test_cfg_write,
};

static struct pci_dev *apple_pcie_test_fn(struct kunit *test, struct pci_bus *bus,
					  unsigned int devfn, int type)
{
	struct pci_dev *pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->bus = bus;
	pdev->devfn = devfn;
	pdev->l1ss = TEST_L1SS_CAP;
	pdev->pcie_cap = TEST_PCIE_CAP;
	pdev->pcie_flags_reg = FIELD_PREP(PCI_EXP_FLAGS_TYPE, type) | 2;
	pdev->error_state = pci_channel_io_normal;
	list_add_tail(&pdev->bus_list, &bus->devices);
	return pdev;
}

/* A root port and its two-function endpoint, both backed by @cfg. */
static struct apple_pcie_l1ss_disable_hw_ctx *
apple_pcie_test_l1ss_link(struct kunit *test, struct apple_pcie_test_cfg *cfg)
{
	struct apple_pcie_l1ss_disable_hw_ctx *dhw;
	struct apple_pcie_hib_l1ss *saved;
	struct pci_bus *root_bus, *bus;

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	dhw = kunit_kzalloc(test, sizeof(*dhw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	KUNIT_ASSERT_NOT_NULL(test, dhw);
	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus->devices);
	root_bus->ops = &apple_pcie_test_cfg_ops;
	bus->ops = &apple_pcie_test_cfg_ops;
	root_bus->sysdata = cfg;
	bus->sysdata = cfg;

	saved->parent = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
					   PCI_EXP_TYPE_ROOT_PORT);
	saved->parent->subordinate = bus;
	saved->child = apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 0),
					  PCI_EXP_TYPE_ENDPOINT);
	apple_pcie_test_fn(test, bus, PCI_DEVFN(0, 1), PCI_EXP_TYPE_ENDPOINT);
	dhw->saved = saved;
	return dhw;
}

/*
 * A dark wake suspends again with the first sleep's L1SS restore still pending
 * and the endpoint's other functions not answering. L1SS is already off then,
 * so the second teardown takes the record over without reading them.
 */
static void apple_pcie_l1ss_dark_resuspend_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = { .lnkctl = PCI_EXP_LNKCTL_ASPM_L1 };
	struct apple_pcie_l1ss_disable_hw_ctx *dhw = apple_pcie_test_l1ss_link(test, &cfg);
	struct apple_pcie_hib_l1ss *saved = dhw->saved;

	/* L1SS on: a teardown needs Link Control of every function. */
	cfg.ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), -EIO);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);

	/* Off already, with the first sleep's record pending. */
	cfg.ctl1 = 0;
	dhw->pend_has_timing = true;
	dhw->pend.pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.pl_ctl2 = 0x28;
	dhw->pend.cl_ctl2 = 0x29;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
	KUNIT_EXPECT_TRUE(test, saved->active);
	KUNIT_EXPECT_TRUE(test, saved->hw_cleared);
	KUNIT_EXPECT_EQ(test, saved->pl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);
	KUNIT_EXPECT_EQ(test, saved->cl_ctl1, (u32)PCI_L1SS_CTL1_L1SS_MASK);
	KUNIT_EXPECT_EQ(test, saved->pl_ctl2, 0x28U);
	KUNIT_EXPECT_EQ(test, saved->cl_ctl2, 0x29U);
}

static void apple_pcie_s2r_rc_setup_match_test(struct kunit *test)
{
	const struct of_device_id *id;
	unsigned int found = 0;

	for (id = apple_pcie_of_match; id->compatible[0]; id++) {
		const struct hw_info *hw = id->data;

		if (hw == &t6041_hw) {
			KUNIT_EXPECT_TRUE(test, hw->s2r_rc_setup);
			found++;
		} else {
			KUNIT_EXPECT_FALSE_MSG(test, hw->s2r_rc_setup, "%s", id->compatible);
		}
	}
	KUNIT_EXPECT_GT(test, found, 0U);
}

/*
 * The same, after another port refused a sleep and the rollback could not
 * restore this link either: its record also asks for an ASPM rollback.
 */
static void apple_pcie_l1ss_rollback_resuspend_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = {};
	struct apple_pcie_l1ss_disable_hw_ctx *dhw = apple_pcie_test_l1ss_link(test, &cfg);
	struct apple_pcie_hib_l1ss *saved = dhw->saved;

	/* A record taken over by a dark wake carries no Link Control. */
	dhw->pend_has_timing = true;
	dhw->pend_rollback = true;
	dhw->pend.pl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	dhw->pend.cl_ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_TRUE(test, saved->active);
	KUNIT_EXPECT_TRUE(test, saved->hw_cleared);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, saved->nfn, 0U);

	/* One that does keeps the ASPM bits of every function. */
	memset_startat(saved, 0, pl_ctl2);
	dhw->pend.pl_lnkctl = PCI_EXP_LNKCTL_ASPM_L1;
	dhw->pend.fn_lnkctl[0] = PCI_EXP_LNKCTL_ASPM_L1;
	dhw->pend.fn_lnkctl[1] = PCI_EXP_LNKCTL_ASPMC;
	dhw->pend.fn_devfn[1] = PCI_DEVFN(0, 1);
	dhw->pend.nfn = 2;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), 0);
	KUNIT_EXPECT_TRUE(test, saved->rollback_pending);
	KUNIT_EXPECT_EQ(test, saved->pl_lnkctl, PCI_EXP_LNKCTL_ASPM_L1);
	KUNIT_EXPECT_EQ(test, saved->nfn, 2U);
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_orig_fn_lnkctl(saved, PCI_DEVFN(0, 0), 0),
			PCI_EXP_LNKCTL_ASPM_L1);
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_orig_fn_lnkctl(saved, PCI_DEVFN(0, 1), 0),
			PCI_EXP_LNKCTL_ASPMC);

	/* L1SS on is still a teardown, and still needs every function. */
	cfg.ctl1 = PCI_L1SS_CTL1_L1SS_MASK;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_disable_l1ss_hw(dhw), -EIO);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
}

/*
 * After a T6050 deep sleep whose wake warm-reset the radio, only function 0
 * answers in ROM until the endpoint driver removes the stale functions and
 * rescans after thaw. L1SS restore skips that link cleanly (-ENODEV) instead
 * of failing with -EIO on the retired secondary functions, while sibling ports
 * and non-warm-reset wakes keep normal L1SS restoration.
 */
static void apple_pcie_l1ss_t6050_warm_reset_test(struct kunit *test)
{
	struct apple_pcie_test_cfg cfg = {
		.ctl1 = PCI_L1SS_CTL1_L1SS_MASK,
		.lnkctl = PCI_EXP_LNKCTL_ASPM_L1,
	};
	struct pci_host_bridge *bridge;
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct pci_bus *root_bus, *bus0, *bus1;
	struct pci_dev *rp0, *fn0, *fn1, *rp1, *ep1;
	struct apple_pcie_hib_l1ss *saved;
	struct apple_pcie_l1ss_restore_ctx ctx = {};

	bridge = kunit_kzalloc(test, sizeof(*bridge) + sizeof(*pcie), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	pcie = pci_host_bridge_priv(bridge);
	INIT_LIST_HEAD(&pcie->ports);
	INIT_LIST_HEAD(&pcie->hib_l1ss);
	INIT_LIST_HEAD(&pcie->hib_l1ss_pending);
	INIT_LIST_HEAD(&pcie->hib_l1ss_rpm);
	mutex_init(&pcie->hib_l1ss_lock);
	INIT_WORK(&pcie->hib_l1ss_work, apple_pcie_test_noop_work);

	root_bus = kunit_kzalloc(test, sizeof(*root_bus), GFP_KERNEL);
	bus0 = kunit_kzalloc(test, sizeof(*bus0), GFP_KERNEL);
	bus1 = kunit_kzalloc(test, sizeof(*bus1), GFP_KERNEL);
	port = kunit_kzalloc(test, sizeof(*port), GFP_KERNEL);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, root_bus);
	KUNIT_ASSERT_NOT_NULL(test, bus0);
	KUNIT_ASSERT_NOT_NULL(test, bus1);
	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, saved);

	INIT_LIST_HEAD(&root_bus->devices);
	INIT_LIST_HEAD(&bus0->devices);
	INIT_LIST_HEAD(&bus1->devices);
	root_bus->ops = &apple_pcie_test_cfg_ops;
	bus0->ops = &apple_pcie_test_cfg_ops;
	bus1->ops = &apple_pcie_test_cfg_ops;
	root_bus->sysdata = &cfg;
	bus0->sysdata = &cfg;
	bus1->sysdata = &cfg;
	bridge->bus = root_bus;

	rp0 = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ROOT_PORT);
	rp0->subordinate = bus0;
	bus0->self = rp0;
	fn0 = apple_pcie_test_fn(test, bus0, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ENDPOINT);
	fn1 = apple_pcie_test_fn(test, bus0, PCI_DEVFN(0, 1),
				 PCI_EXP_TYPE_ENDPOINT);

	rp1 = apple_pcie_test_fn(test, root_bus, PCI_DEVFN(1, 0),
				 PCI_EXP_TYPE_ROOT_PORT);
	rp1->subordinate = bus1;
	bus1->self = rp1;
	ep1 = apple_pcie_test_fn(test, bus1, PCI_DEVFN(0, 0),
				 PCI_EXP_TYPE_ENDPOINT);

	port->idx = 0;
	list_add_tail(&port->entry, &pcie->ports);
	pcie->t6050_port = port;
	pcie->t6050_woke = true;
	pcie->t6050_warm_done = true;
	pcie->t6050_reset_slot = 0;
	WRITE_ONCE(pcie->t6050_retired_fns, BIT(1) | BIT(2));

	saved->pcie = pcie;
	saved->parent = rp0;
	saved->child = fn0;
	saved->hw_cleared = true;
	ctx.saved = saved;

	/* Warm-reset radio link returns -ENODEV without touching hardware. */
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);

	/* Even with hw_cleared == false (dark-wake re-suspend), skip core ASPM recheck. */
	saved->hw_cleared = false;
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, cfg.writes, 0U);
	saved->hw_cleared = true;

	/* Sibling port is unaffected by the radio port's warm reset. */
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp1, ep1));

	/* Keep-alive sleep does not skip restore; a silent function still reports -EIO. */
	pcie->t6050_keep_alive = true;
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
	KUNIT_EXPECT_EQ(test, apple_pcie_hib_restore_l1ss_link(&ctx, true), -EIO);
	pcie->t6050_keep_alive = false;

	/* Removing retired functions and function 0 clears t6050_retired_fns. */
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &fn1->dev);
	KUNIT_EXPECT_EQ(test, READ_ONCE(pcie->t6050_retired_fns), (u8)BIT(2));
	KUNIT_EXPECT_TRUE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
	apple_pcie_hib_l1ss_pci_notify(&pcie->hib_l1ss_pci_nb,
				       BUS_NOTIFY_DEL_DEVICE, &fn0->dev);
	KUNIT_EXPECT_EQ(test, READ_ONCE(pcie->t6050_retired_fns), (u8)0);
	KUNIT_EXPECT_FALSE(test, apple_pcie_t6050_link_warm_reset(pcie, rp0, fn0));
}

static void apple_pcie_t6050_cold_timings_test(struct kunit *test)
{
	u32 off_ms, on_ms;

	/* Absent DT properties preserve the warm-N1 defaults (250 ms / 150 ms). */
	apple_pcie_t6050_resolve_timings(false, 0, false, 0, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 250U);
	KUNIT_EXPECT_EQ(test, on_ms, 150U);

	/* Explicit zero off-time and standard PCIe CEM Tpvperl (100 ms) on-time. */
	apple_pcie_t6050_resolve_timings(true, 0, true, 100, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 0U);
	KUNIT_EXPECT_EQ(test, on_ms, (u32)PCIE_T_PVPERL_MS);

	/* Power-on timing below PCIe CEM Tpvperl is clamped to 100 ms. */
	apple_pcie_t6050_resolve_timings(true, 10, true, 25, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 10U);
	KUNIT_EXPECT_EQ(test, on_ms, (u32)PCIE_T_PVPERL_MS);

	/* Longer explicit timings are honored verbatim. */
	apple_pcie_t6050_resolve_timings(true, 300, true, 200, &off_ms, &on_ms);
	KUNIT_EXPECT_EQ(test, off_ms, 300U);
	KUNIT_EXPECT_EQ(test, on_ms, 200U);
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
	KUNIT_CASE(apple_pcie_disk_veto_hosts_test),
#ifdef CONFIG_BLOCK
	KUNIT_CASE(apple_pcie_disk_in_use_test),
	KUNIT_CASE(apple_pcie_disk_recheck_test),
#endif
	KUNIT_CASE(apple_pcie_remove_quiesces_neo_sleep_test),
	KUNIT_CASE(apple_pcie_remove_quiesces_t6050_sleep_test),
	KUNIT_CASE(apple_pcie_shutdown_quiesces_sleep_works_test),
	KUNIT_CASE(apple_pcie_radio_sleep_managed_test),
	KUNIT_CASE(apple_pcie_adopted_link_up_test),
	KUNIT_CASE(apple_pcie_is_t6050_n1_control_test),
	KUNIT_CASE(apple_pcie_pme_turn_off_offset_test),
	KUNIT_CASE(apple_pcie_pciec_posted_bars_test),
	KUNIT_CASE(apple_pcie_t8103_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8112_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t6020_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8122_s2r_noirq_match_test),
	KUNIT_CASE(apple_pcie_t8103_pciec_s2idle_hold_test),
	KUNIT_CASE(apple_pcie_hib_l1ss_locking_test),
	KUNIT_CASE(apple_pcie_l1ss_dark_resuspend_test),
	KUNIT_CASE(apple_pcie_s2r_rc_setup_match_test),
	KUNIT_CASE(apple_pcie_l1ss_rollback_resuspend_test),
	KUNIT_CASE(apple_pcie_l1ss_t6050_warm_reset_test),
	KUNIT_CASE(apple_pcie_t6050_cold_timings_test),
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
