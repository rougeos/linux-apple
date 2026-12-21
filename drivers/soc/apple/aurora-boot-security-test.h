/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _AURORA_BOOT_SECURITY_TEST_H
#define _AURORA_BOOT_SECURITY_TEST_H

#include <linux/types.h>

struct device_node;
struct kobject;
struct kobj_attribute;

/* Test-only access to the record reader and its sysfs callbacks. */
struct aurora_boot_security_test {
	struct device_node **rec;
	struct device_node **chosen_np;
	struct device_node **manifest_np;
	struct kobject **aurora_kobj;
	struct kobject **bs_kobj;
	const char **chain_state;
	bool *stage1_enforced;
	const char **lockdown_reason;
	bool (*stage1_enforced_verified)(void);
	const char *(*effective_state)(void);
	ssize_t (*format_measurements)(char *buf, size_t size);
	void (*measure_record)(void);
	void (*set_pnon_digest)(const u8 *digest, size_t len);
	void (*clear_pnon_digest)(void);
	struct kobj_attribute *state;
	struct kobj_attribute *advisory;
	struct kobj_attribute *policy;
	struct kobj_attribute *stage1_flavour;
	struct kobj_attribute *uefi_secure_boot;
	struct kobj_attribute *lockdown;
	struct kobj_attribute *lp_coih;
	struct kobj_attribute *measurements;
	struct kobj_attribute *pnon_crosscheck;
	struct kobj_attribute *iboot_esec_ap;
	struct kobj_attribute *iboot_esec_sep;
	struct kobj_attribute *iboot_epro_ap;
	struct kobj_attribute *iboot_chip_epoch;
	struct kobj_attribute *iboot_mix_n_match;
	struct kobj_attribute *iboot_system_trusted;
	struct kobj_attribute *iboot_boot_manifest_hash;
	struct kobj_attribute *iboot_tbpm;
	struct kobj_attribute *iboot_bnch_crosscheck;
	struct kobj_attribute *manifest_chip;
	struct kobj_attribute *manifest_bord;
	struct kobj_attribute *manifest_ecid;
	struct kobj_attribute *manifest_cepo;
	struct kobj_attribute *manifest_sdom;
	struct kobj_attribute *manifest_cpro;
	struct kobj_attribute *manifest_csec;
	struct kobj_attribute *manifest_bnch;
	struct kobj_attribute *manifest_snon;
	struct kobj_attribute *manifest_eply;
};

extern const struct aurora_boot_security_test aurora_bs_test;

#endif
