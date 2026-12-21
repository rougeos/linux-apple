/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __LINUX_SOC_APPLE_PMGR_PWRSTATE_H
#define __LINUX_SOC_APPLE_PMGR_PWRSTATE_H

#include <linux/errno.h>
#include <linux/types.h>

struct apple_smc;
struct device;
struct device_node;
struct regmap;

/*
 * T8142 (M5) AON PMGR PS bank (reg[1] @ 0x0388280000) ATC{0..3}_USB_AON
 * precondition offsets and SMC 'pmVC' rail voter values for VDD_CIO PG.
 */
#define APPLE_PMGR_T8142_AON_PS_BASE		0x388280000ULL
#define APPLE_PMGR_T8142_ATC0_USB_AON		0x00c8
#define APPLE_PMGR_T8142_ATC1_USB_AON		0x00d8
#define APPLE_PMGR_T8142_ATC2_USB_AON		0x00e8
#define APPLE_PMGR_T8142_ATC3_USB_AON		0x00f8
#define APPLE_PMGR_T8142_VDD_CIO_ON		0x00000101U
#define APPLE_PMGR_T8142_VDD_CIO_OFF		0x00000100U


#if IS_ENABLED(CONFIG_APPLE_PMGR_PWRSTATE)
int apple_pmgr_ps_handoff(struct device_node *np, u32 live, u32 *saved);
void apple_pmgr_ps_invalidate_handoff(struct device_node *np);
int apple_pmgr_ps_verify_off(struct device *consumer);
int apple_pmgr_ps_cycle(struct device_node *np);
int apple_pmgr_ps_verify_state(struct device *domain_dev, bool on);
int apple_pmgr_ps_set_auto_pm(struct device *consumer, bool enable);
/*
 * Power off (child first) or on (parent first) the chain of
 * apple,consumer-switched power states that starts at @consumer's power
 * domain. The consumer has stopped its coprocessor before power-off and
 * starts it again after power-on. The check says, changing nothing, whether
 * the power-off can run now.
 */
int apple_pmgr_ps_consumer_check(struct device *consumer);
int apple_pmgr_ps_consumer_off(struct device *consumer);
int apple_pmgr_ps_consumer_on(struct device *consumer);
bool apple_pmgr_ps_consumer_is_off(struct device *consumer);
int apple_pmgr_t8142_vdd_cio_sync(struct regmap *aon_ps_regmap,
				  struct apple_smc *smc,
				  bool always_on, bool noirq,
				  u32 *vote_out);
#else
static inline int apple_pmgr_ps_handoff(struct device_node *np, u32 live, u32 *saved)
{
	return -EOPNOTSUPP;
}
static inline void apple_pmgr_ps_invalidate_handoff(struct device_node *np) {}
static inline int apple_pmgr_ps_verify_off(struct device *consumer) { return -EOPNOTSUPP; }
static inline int apple_pmgr_ps_verify_state(struct device *domain_dev, bool on)
{
	return -EOPNOTSUPP;
}

static inline int apple_pmgr_ps_set_auto_pm(struct device *consumer, bool enable)
{
	return -EOPNOTSUPP;
}
static inline int apple_pmgr_ps_cycle(struct device_node *np) { return -EOPNOTSUPP; }
static inline int apple_pmgr_ps_consumer_check(struct device *consumer) { return -EOPNOTSUPP; }
static inline int apple_pmgr_ps_consumer_off(struct device *consumer) { return -EOPNOTSUPP; }
static inline int apple_pmgr_ps_consumer_on(struct device *consumer) { return -EOPNOTSUPP; }
static inline bool apple_pmgr_ps_consumer_is_off(struct device *consumer) { return false; }
static inline int apple_pmgr_t8142_vdd_cio_sync(struct regmap *aon_ps_regmap,
						struct apple_smc *smc,
						bool always_on, bool noirq,
						u32 *vote_out)
{
	return -EOPNOTSUPP;
}
#endif

#endif
