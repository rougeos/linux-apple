// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Report how this machine booted: the record the boot chain leaves in
 * /chosen/aurora,boot-security (aura Stage 1 and Stage 2, U-Boot).
 *
 * Each stage adds measurement@N { stage, policy, component, verdict, sha256,
 * key-id, security-version } and keeps "state" up to date: "verified" when
 * every stage enforced a signature on the next one, "partial" when a later
 * stage did but an earlier link was not checked, "unverified" otherwise.
 * A stage's policy is "enforce" (refuses what does not verify), "audit"
 * (checks and records, boots anyway) or "off" (measures only). The record
 * also carries what iBoot reports about the LocalPolicy that admitted
 * Stage 1 (apple,lp-coih and friends), the Stage 1 build flavour
 * (stage1-flavour: "dev" or "secure") and U-Boot's Secure Boot mode
 * (uefi-secure-boot: "enforcing", "audit" or "off").
 *
 * There is no TPM: this is the firmware's account, not a proof. A stage that
 * no earlier stage verified can write anything here, so the state is only
 * called verified when an enforcing Stage 1 verified the next stage, and the
 * record is "advisory" otherwise.
 *
 * With APPLE_AURORA_BOOT_SECURITY_LOCKDOWN the kernel is locked down
 * (integrity) when the boot is on the secure path: UEFI Secure Boot
 * enforcing, or a verified chain. A forged record can only add lockdown.
 *
 * Exposes /sys/firmware/aurora/boot_security/{state,advisory,policy,
 * stage1_flavour,uefi_secure_boot,lockdown,lp_coih,measurements}, logs one
 * line at boot and measures the record into IMA (critical data
 * "aurora-boot-security").
 */

#include <linux/efi.h>
#include <linux/ima.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "boot_security_pnon.h"

static struct device_node *rec;
static struct device_node *chosen_np;
static struct device_node *manifest_np;
static struct kobject *aurora_kobj, *bs_kobj;
static const char *chain_state = "none";
static bool stage1_enforced;
static const char *lockdown_reason = "no";

static DEFINE_SPINLOCK(pnon_digest_lock);
static u8 pnon_digest[AURORA_BOOT_SEC_PNON_DIGEST_LEN];
static bool pnon_digest_valid;

void aurora_boot_security_set_pnon_digest(const u8 *digest, size_t len)
{
	unsigned long flags;

	if (!digest || len != AURORA_BOOT_SEC_PNON_DIGEST_LEN)
		return;
	spin_lock_irqsave(&pnon_digest_lock, flags);
	memcpy(pnon_digest, digest, AURORA_BOOT_SEC_PNON_DIGEST_LEN);
	pnon_digest_valid = true;
	spin_unlock_irqrestore(&pnon_digest_lock, flags);
}
EXPORT_SYMBOL_GPL(aurora_boot_security_set_pnon_digest);

static bool copy_pnon_digest(u8 out[AURORA_BOOT_SEC_PNON_DIGEST_LEN])
{
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&pnon_digest_lock, flags);
	valid = pnon_digest_valid;
	if (valid)
		memcpy(out, pnon_digest, AURORA_BOOT_SEC_PNON_DIGEST_LEN);
	spin_unlock_irqrestore(&pnon_digest_lock, flags);
	return valid;
}

static const char * const iboot_chosen_props[] = {
	"effective-security-mode-ap",
	"effective-security-mode-sep",
	"effective-production-status-ap",
	"chip-epoch",
	"mix-n-match-prevention-status",
	"system-trusted",
	"boot-manifest-hash",
	"trusted-boot-policy-measurement",
};

static const char * const manifest_props[] = {
	"CHIP",
	"BORD",
	"ECID",
	"CEPO",
	"SDOM",
	"CPRO",
	"CSEC",
	"BNCH",
	"snon",
	"eply",
};

static bool node_has_any_prop(struct device_node *np,
			      const char * const *names, size_t n)
{
	size_t i;

	if (!np)
		return false;
	for (i = 0; i < n; i++) {
		if (of_find_property(np, names[i], NULL))
			return true;
	}
	return false;
}

static bool has_iboot_chosen_props(void)
{
	return node_has_any_prop(chosen_np, iboot_chosen_props,
				 ARRAY_SIZE(iboot_chosen_props));
}

static bool has_manifest_props(void)
{
	return node_has_any_prop(manifest_np, manifest_props,
				 ARRAY_SIZE(manifest_props));
}

static int read_dt_u64_or_u32(struct device_node *np, const char *name,
			      u64 *out)
{
	u32 v32;
	int ret;

	if (!np)
		return -EINVAL;
	ret = of_property_read_u64(np, name, out);
	if (!ret)
		return 0;
	if (ret == -EOVERFLOW) {
		ret = of_property_read_u32(np, name, &v32);
		if (!ret)
			*out = v32;
	}
	return ret;
}

static ssize_t emit_dt_u32(struct device_node *np, const char *name, char *buf)
{
	u32 val;

	if (!np || of_property_read_u32(np, name, &val))
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t emit_dt_hex(struct device_node *np, const char *name, char *buf)
{
	int len;
	const u8 *v;

	if (!np)
		return sysfs_emit(buf, "unknown\n");
	v = of_get_property(np, name, &len);
	if (!v || len <= 0)
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%*phN\n", min(len, 64), v);
}

static ssize_t emit_dt_u64_hex(struct device_node *np, const char *name,
			       bool pad16, char *buf)
{
	u64 val;

	if (read_dt_u64_or_u32(np, name, &val))
		return sysfs_emit(buf, "unknown\n");
	if (pad16)
		return sysfs_emit(buf, "0x%016llx\n", val);
	return sysfs_emit(buf, "0x%llx\n", val);
}

static ssize_t emit_dt_u64_dec(struct device_node *np, const char *name,
			       char *buf)
{
	u64 val;

	if (read_dt_u64_or_u32(np, name, &val))
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%llu\n", val);
}

static const char *prop_str(struct device_node *np, const char *name)
{
	const char *s;

	if (!np)
		return "";
	return of_property_read_string(np, name, &s) ? "" : s;
}

static const char *prop_or(struct device_node *np, const char *name,
			   const char *dflt)
{
	const char *s = prop_str(np, name);

	return *s ? s : dflt;
}

/* Whether an enforcing Stage 1 verified what it started. */
static bool stage1_enforced_verified(void)
{
	struct device_node *m;
	bool ok = false;

	if (!rec)
		return false;
	for_each_child_of_node(rec, m) {
		if (!strcmp(prop_str(m, "stage"), "stage1") &&
		    !strcmp(prop_str(m, "policy"), "enforce") &&
		    !strcmp(prop_str(m, "verdict"), "verified"))
			ok = true;
	}
	return ok;
}

/* The record's state, demoted unless an enforcing Stage 1 verified Stage 2. */
static const char *effective_state(void)
{
	const char *state = prop_str(rec, "state");

	if (!rec)
		return "none";
	if (!strcmp(state, "verified") && !stage1_enforced)
		return "partial";
	return *state ? state : "unverified";
}

static ssize_t state_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%s\n", chain_state);
}

static ssize_t advisory_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%d\n", !stage1_enforced);
}

/* Each stage's policy, in boot order: "stage1 enforce, stage2 audit, ..." */
static ssize_t policy_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	struct device_node *m, *prev_node = NULL;
	const char *prev = "";
	ssize_t n = 0;

	if (!rec)
		return sysfs_emit(buf, "\n");
	for_each_child_of_node(rec, m) {
		const char *stage = prop_str(m, "stage");

		if (!strcmp(stage, prev))
			continue;
		n += sysfs_emit_at(buf, n, "%s%s %s", n ? ", " : "", stage,
				   prop_str(m, "policy"));
		of_node_put(prev_node);
		prev_node = of_node_get(m);
		prev = stage;
	}
	of_node_put(prev_node);
	return n + sysfs_emit_at(buf, n, "\n");
}

static ssize_t stage1_flavour_show(struct kobject *k, struct kobj_attribute *a,
				   char *buf)
{
	return sysfs_emit(buf, "%s\n", prop_or(rec, "stage1-flavour", "unknown"));
}

static ssize_t uefi_secure_boot_show(struct kobject *k,
				     struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%s\n", prop_or(rec, "uefi-secure-boot", "unknown"));
}

static ssize_t lockdown_show(struct kobject *k, struct kobj_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%s\n", lockdown_reason);
}

static ssize_t lp_coih_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return emit_dt_hex(rec, "apple,lp-coih", buf);
}

static const char *evaluate_pnon_crosscheck(void)
{
	u8 sep_digest[AURORA_BOOT_SEC_PNON_DIGEST_LEN];
	const u8 *tbpm = NULL, *coih = NULL;
	int tbpm_len = 0, coih_len = 0;
	bool have_tbpm, have_coih;

	if (!copy_pnon_digest(sep_digest))
		return "unavailable (no pnon digest)";

	if (chosen_np)
		tbpm = of_get_property(chosen_np,
				       "trusted-boot-policy-measurement",
				       &tbpm_len);
	if (rec)
		coih = of_get_property(rec, "apple,lp-coih", &coih_len);

	have_tbpm = tbpm && tbpm_len == AURORA_BOOT_SEC_PNON_DIGEST_LEN;
	have_coih = coih && coih_len == AURORA_BOOT_SEC_PNON_DIGEST_LEN;

	if (!have_tbpm && !have_coih)
		return "unavailable (no dt digest)";

	if (have_tbpm && memcmp(tbpm, sep_digest,
				AURORA_BOOT_SEC_PNON_DIGEST_LEN) != 0)
		return "mismatch (trusted-boot-policy-measurement)";

	if (have_coih && memcmp(coih, sep_digest,
				AURORA_BOOT_SEC_PNON_DIGEST_LEN) != 0)
		return "mismatch (apple,lp-coih)";

	if (have_tbpm && have_coih)
		return "match (iboot+aurora)";
	if (have_tbpm)
		return "match (trusted-boot-policy-measurement)";
	return "match (apple,lp-coih)";
}

static ssize_t pnon_crosscheck_show(struct kobject *k, struct kobj_attribute *a,
				    char *buf)
{
	return sysfs_emit(buf, "%s\n", evaluate_pnon_crosscheck());
}

static const char *evaluate_bnch_crosscheck(void)
{
	const u8 *chosen_hash = NULL, *bnch = NULL;
	int chosen_len = 0, bnch_len = 0;

	if (chosen_np)
		chosen_hash = of_get_property(chosen_np, "boot-manifest-hash",
					      &chosen_len);
	if (manifest_np)
		bnch = of_get_property(manifest_np, "BNCH", &bnch_len);
	if (!chosen_hash || !bnch || chosen_len <= 0 || chosen_len != bnch_len)
		return "unavailable";
	return memcmp(chosen_hash, bnch, chosen_len) == 0 ? "match" : "mismatch";
}

static ssize_t bnch_crosscheck_show(struct kobject *k, struct kobj_attribute *a,
				    char *buf)
{
	return sysfs_emit(buf, "%s\n", evaluate_bnch_crosscheck());
}

static ssize_t format_measurements(char *buf, size_t size)
{
	struct device_node *m;
	ssize_t n = 0;

	if (!rec)
		return 0;
	for_each_child_of_node(rec, m) {
		int len;
		const u8 *h = of_get_property(m, "sha256", &len);

		n += scnprintf(buf + n, size - n, "%s %s %s %s %*phN\n",
			       prop_str(m, "stage"), prop_str(m, "policy"),
			       prop_str(m, "component"), prop_str(m, "verdict"),
			       h && len == 32 ? 32 : 0, h);
	}
	return n;
}

static ssize_t measurements_show(struct kobject *k, struct kobj_attribute *a,
				 char *buf)
{
	return format_measurements(buf, PAGE_SIZE);
}

static struct kobj_attribute state_attr = __ATTR_RO(state);
static struct kobj_attribute advisory_attr = __ATTR_RO(advisory);
static struct kobj_attribute policy_attr = __ATTR_RO(policy);
static struct kobj_attribute stage1_flavour_attr = __ATTR_RO(stage1_flavour);
static struct kobj_attribute uefi_secure_boot_attr = __ATTR_RO(uefi_secure_boot);
static struct kobj_attribute lockdown_attr = __ATTR_RO(lockdown);
static struct kobj_attribute lp_coih_attr = __ATTR_RO(lp_coih);
static struct kobj_attribute measurements_attr = __ATTR_RO(measurements);
static struct kobj_attribute pnon_crosscheck_attr = __ATTR_RO(pnon_crosscheck);

static struct attribute *bs_attrs[] = {
	&state_attr.attr, &advisory_attr.attr, &policy_attr.attr,
	&stage1_flavour_attr.attr, &uefi_secure_boot_attr.attr,
	&lockdown_attr.attr, &lp_coih_attr.attr, &measurements_attr.attr,
	&pnon_crosscheck_attr.attr,
	NULL,
};

static const struct attribute_group bs_group = {
	.attrs = bs_attrs,
};

/* --- iBoot /chosen hardware security properties ------------------------ */

#define IBOOT_U32_ATTR(_name, _prop)					\
static ssize_t _name##_show(struct kobject *k,				\
			    struct kobj_attribute *a, char *buf)	\
{									\
	return emit_dt_u32(chosen_np, _prop, buf);			\
}									\
static struct kobj_attribute iboot_##_name##_attr = __ATTR_RO(_name)

#define IBOOT_HEX_ATTR(_name, _prop)					\
static ssize_t _name##_show(struct kobject *k,				\
			    struct kobj_attribute *a, char *buf)	\
{									\
	return emit_dt_hex(chosen_np, _prop, buf);			\
}									\
static struct kobj_attribute iboot_##_name##_attr =			\
	__ATTR(_name, 0400, _name##_show, NULL)

IBOOT_U32_ATTR(effective_security_mode_ap, "effective-security-mode-ap");
IBOOT_U32_ATTR(effective_security_mode_sep, "effective-security-mode-sep");
IBOOT_U32_ATTR(effective_production_status_ap, "effective-production-status-ap");
IBOOT_U32_ATTR(chip_epoch, "chip-epoch");
IBOOT_U32_ATTR(mix_n_match_prevention_status, "mix-n-match-prevention-status");
IBOOT_U32_ATTR(system_trusted, "system-trusted");
IBOOT_HEX_ATTR(boot_manifest_hash, "boot-manifest-hash");
IBOOT_HEX_ATTR(trusted_boot_policy_measurement, "trusted-boot-policy-measurement");
static struct kobj_attribute iboot_bnch_crosscheck_attr = __ATTR_RO(bnch_crosscheck);

static struct attribute *iboot_attrs[] = {
	&iboot_effective_security_mode_ap_attr.attr,
	&iboot_effective_security_mode_sep_attr.attr,
	&iboot_effective_production_status_ap_attr.attr,
	&iboot_chip_epoch_attr.attr,
	&iboot_mix_n_match_prevention_status_attr.attr,
	&iboot_system_trusted_attr.attr,
	&iboot_boot_manifest_hash_attr.attr,
	&iboot_trusted_boot_policy_measurement_attr.attr,
	&iboot_bnch_crosscheck_attr.attr,
	NULL,
};

static umode_t iboot_attr_is_visible(struct kobject *kobj,
				     struct attribute *attr, int idx)
{
	if (!has_iboot_chosen_props())
		return idx == 0 ? SYSFS_GROUP_INVISIBLE : 0;
	if (idx < ARRAY_SIZE(iboot_chosen_props)) {
		return of_find_property(chosen_np, iboot_chosen_props[idx], NULL)
			? attr->mode : 0;
	}
	return attr->mode;
}

static const struct attribute_group iboot_group = {
	.name = "iboot",
	.attrs = iboot_attrs,
	.is_visible = iboot_attr_is_visible,
};

/* --- iBoot /chosen/manifest-properties --------------------------------- */

#define MANIFEST_U64_HEX_ATTR(_name, _pad16)				\
static ssize_t manifest_##_name##_show(struct kobject *k,		\
				       struct kobj_attribute *a,	\
				       char *buf)			\
{									\
	return emit_dt_u64_hex(manifest_np, #_name, _pad16, buf);	\
}									\
static struct kobj_attribute manifest_##_name##_attr =			\
	__ATTR(_name, 0400, manifest_##_name##_show, NULL)

#define MANIFEST_U64_DEC_ATTR(_name)					\
static ssize_t manifest_##_name##_show(struct kobject *k,		\
				       struct kobj_attribute *a,	\
				       char *buf)			\
{									\
	return emit_dt_u64_dec(manifest_np, #_name, buf);		\
}									\
static struct kobj_attribute manifest_##_name##_attr =			\
	__ATTR(_name, 0400, manifest_##_name##_show, NULL)

#define MANIFEST_U32_ATTR(_name)					\
static ssize_t manifest_##_name##_show(struct kobject *k,		\
				       struct kobj_attribute *a,	\
				       char *buf)			\
{									\
	return emit_dt_u32(manifest_np, #_name, buf);			\
}									\
static struct kobj_attribute manifest_##_name##_attr =			\
	__ATTR(_name, 0400, manifest_##_name##_show, NULL)

#define MANIFEST_HEX_ATTR(_name)					\
static ssize_t manifest_##_name##_show(struct kobject *k,		\
				       struct kobj_attribute *a,	\
				       char *buf)			\
{									\
	return emit_dt_hex(manifest_np, #_name, buf);			\
}									\
static struct kobj_attribute manifest_##_name##_attr =			\
	__ATTR(_name, 0400, manifest_##_name##_show, NULL)

MANIFEST_U64_HEX_ATTR(CHIP, false);
MANIFEST_U64_HEX_ATTR(BORD, false);
MANIFEST_U64_HEX_ATTR(ECID, true);
MANIFEST_U64_DEC_ATTR(CEPO);
MANIFEST_U64_HEX_ATTR(SDOM, false);
MANIFEST_U32_ATTR(CPRO);
MANIFEST_U32_ATTR(CSEC);
MANIFEST_HEX_ATTR(BNCH);
MANIFEST_HEX_ATTR(snon);
MANIFEST_HEX_ATTR(eply);

static struct attribute *manifest_attrs[] = {
	&manifest_CHIP_attr.attr,
	&manifest_BORD_attr.attr,
	&manifest_ECID_attr.attr,
	&manifest_CEPO_attr.attr,
	&manifest_SDOM_attr.attr,
	&manifest_CPRO_attr.attr,
	&manifest_CSEC_attr.attr,
	&manifest_BNCH_attr.attr,
	&manifest_snon_attr.attr,
	&manifest_eply_attr.attr,
	NULL,
};

static umode_t manifest_attr_is_visible(struct kobject *kobj,
					struct attribute *attr, int idx)
{
	if (!has_manifest_props())
		return idx == 0 ? SYSFS_GROUP_INVISIBLE : 0;
	if (idx < ARRAY_SIZE(manifest_props)) {
		return of_find_property(manifest_np, manifest_props[idx], NULL)
			? attr->mode : 0;
	}
	return 0;
}

static const struct attribute_group manifest_group = {
	.name = "manifest",
	.attrs = manifest_attrs,
	.is_visible = manifest_attr_is_visible,
};

static const struct attribute_group *bs_groups[] = {
	&bs_group,
	&iboot_group,
	&manifest_group,
	NULL,
};

#ifdef CONFIG_APPLE_AURORA_BOOT_SECURITY_LOCKDOWN
static bool __init firmware_secure_boot(void)
{
	if (rec && !strcmp(prop_str(rec, "uefi-secure-boot"), "enforcing"))
		return true;
	if (!efi_enabled(EFI_RUNTIME_SERVICES) ||
	    !efi_rt_services_supported(EFI_RT_SUPPORTED_GET_VARIABLE))
		return false;
	return efi_get_secureboot_mode(efi.get_variable) ==
	       efi_secureboot_mode_enabled;
}

static void __init lockdown_secure_path(void)
{
	const char *why = NULL;

	if (rec && !strcmp(chain_state, "verified"))
		why = "the verified boot chain";
	else if (firmware_secure_boot())
		why = "UEFI Secure Boot";
	if (!why)
		return;
	lockdown_reason = why;
	lockdown_from_firmware(why, LOCKDOWN_INTEGRITY_MAX);
}
#else
static inline void lockdown_secure_path(void)
{
}
#endif

/* The record as text: what the sysfs files show, one line per field. */
static void measure_record(void)
{
	char *buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	size_t n;

	if (!buf)
		return;
	n = scnprintf(buf, PAGE_SIZE, "state %s\nadvisory %d\nstage1-flavour %s\n"
		      "uefi-secure-boot %s\npnon-crosscheck %s\n",
		      chain_state, !stage1_enforced,
		      prop_or(rec, "stage1-flavour", "unknown"),
		      prop_or(rec, "uefi-secure-boot", "unknown"),
		      evaluate_pnon_crosscheck());
	if (has_iboot_chosen_props() && n < PAGE_SIZE) {
		u32 esec_ap = 0, esec_sep = 0, epro_ap = 0, trusted = 0;

		of_property_read_u32(chosen_np, "effective-security-mode-ap",
				     &esec_ap);
		of_property_read_u32(chosen_np, "effective-security-mode-sep",
				     &esec_sep);
		of_property_read_u32(chosen_np, "effective-production-status-ap",
				     &epro_ap);
		of_property_read_u32(chosen_np, "system-trusted", &trusted);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "iboot esec_ap=%u esec_sep=%u epro_ap=%u trusted=%u bnch=%s\n",
			       esec_ap, esec_sep, epro_ap, trusted,
			       evaluate_bnch_crosscheck());
	}
	n += format_measurements(buf + n, PAGE_SIZE - n);
	ima_measure_critical_data("aurora-boot-security", "boot-security-record",
				  buf, n, false, NULL, 0);
	kfree(buf);
}

#ifndef MODULE
/* Built in: IMA is ready only at late_initcall. */
static int __init aurora_boot_security_ima(void)
{
	if (rec || has_iboot_chosen_props() || has_manifest_props())
		measure_record();
	return 0;
}
late_initcall_sync(aurora_boot_security_ima);
#endif

static int __init aurora_boot_security_init(void)
{
	struct device_node *m, *last = NULL;
	const char *last_stage = "none", *last_policy = "none";
	bool iboot_present, manifest_present;
	int ret, count = 0;

	rec = of_find_node_by_path("/chosen/aurora,boot-security");
	if (rec && !of_device_is_compatible(rec, "aurora,boot-security-v1")) {
		of_node_put(rec);
		rec = NULL;
	}
	chosen_np = of_find_node_by_path("/chosen");
	manifest_np = of_find_node_by_path("/chosen/manifest-properties");
	iboot_present = has_iboot_chosen_props();
	manifest_present = has_manifest_props();

	if (rec) {
		stage1_enforced = stage1_enforced_verified();
		chain_state = effective_state();
	}
	lockdown_secure_path();
	if (!rec && !iboot_present && !manifest_present) {
		of_node_put(manifest_np);
		manifest_np = NULL;
		of_node_put(chosen_np);
		chosen_np = NULL;
		return -ENODEV;
	}

	if (rec) {
		for_each_child_of_node(rec, m) {
			count++;
			of_node_put(last);
			last = of_node_get(m);
			last_stage = prop_str(m, "stage");
			last_policy = prop_str(m, "policy");
		}
	}

	aurora_kobj = kobject_create_and_add("aurora", firmware_kobj);
	if (!aurora_kobj) {
		ret = -ENOMEM;
		goto err_node;
	}
	bs_kobj = kobject_create_and_add("boot_security", aurora_kobj);
	if (!bs_kobj) {
		ret = -ENOMEM;
		goto err_aurora;
	}
	ret = sysfs_create_groups(bs_kobj, bs_groups);
	if (ret)
		goto err_bs;

	pr_info("aurora: boot chain %s%s (%d measurements, last stage %s/%s, stage1 %s, uefi secure boot %s, lockdown from it: %s, iboot chosen: %s, manifest: %s)\n",
		chain_state, stage1_enforced ? "" : ", advisory", count,
		last_stage, last_policy,
		prop_or(rec, "stage1-flavour", "unknown"),
		prop_or(rec, "uefi-secure-boot", "unknown"), lockdown_reason,
		iboot_present ? "yes" : "no",
		manifest_present ? "yes" : "no");
	of_node_put(last);
#ifdef MODULE
	measure_record();
#endif
	return 0;

err_bs:
	kobject_put(bs_kobj);
	bs_kobj = NULL;
err_aurora:
	kobject_put(aurora_kobj);
	aurora_kobj = NULL;
err_node:
	of_node_put(last);
	of_node_put(manifest_np);
	manifest_np = NULL;
	of_node_put(chosen_np);
	chosen_np = NULL;
	of_node_put(rec);
	rec = NULL;
	chain_state = "none";
	stage1_enforced = false;
	return ret;
}

static void __exit aurora_boot_security_exit(void)
{
	sysfs_remove_groups(bs_kobj, bs_groups);
	kobject_put(bs_kobj);
	bs_kobj = NULL;
	kobject_put(aurora_kobj);
	aurora_kobj = NULL;
	of_node_put(manifest_np);
	manifest_np = NULL;
	of_node_put(chosen_np);
	chosen_np = NULL;
	of_node_put(rec);
	rec = NULL;
	chain_state = "none";
	stage1_enforced = false;
}

module_init(aurora_boot_security_init);
module_exit(aurora_boot_security_exit);
MODULE_DESCRIPTION("Report the boot chain record left by aura and U-Boot");
MODULE_LICENSE("Dual MIT/GPL");

#if IS_ENABLED(CONFIG_APPLE_AURORA_BOOT_SECURITY_KUNIT_TEST)
#include <kunit/visibility.h>

#include "aurora-boot-security-test.h"

static void aurora_bs_clear_pnon_digest(void)
{
	unsigned long flags;

	spin_lock_irqsave(&pnon_digest_lock, flags);
	memset(pnon_digest, 0, sizeof(pnon_digest));
	pnon_digest_valid = false;
	spin_unlock_irqrestore(&pnon_digest_lock, flags);
}

const struct aurora_boot_security_test aurora_bs_test = {
	.rec = &rec,
	.chosen_np = &chosen_np,
	.manifest_np = &manifest_np,
	.aurora_kobj = &aurora_kobj,
	.bs_kobj = &bs_kobj,
	.chain_state = &chain_state,
	.stage1_enforced = &stage1_enforced,
	.lockdown_reason = &lockdown_reason,
	.stage1_enforced_verified = stage1_enforced_verified,
	.effective_state = effective_state,
	.format_measurements = format_measurements,
	.measure_record = measure_record,
	.set_pnon_digest = aurora_boot_security_set_pnon_digest,
	.clear_pnon_digest = aurora_bs_clear_pnon_digest,
	.state = &state_attr,
	.advisory = &advisory_attr,
	.policy = &policy_attr,
	.stage1_flavour = &stage1_flavour_attr,
	.uefi_secure_boot = &uefi_secure_boot_attr,
	.lockdown = &lockdown_attr,
	.lp_coih = &lp_coih_attr,
	.measurements = &measurements_attr,
	.pnon_crosscheck = &pnon_crosscheck_attr,
	.iboot_esec_ap = &iboot_effective_security_mode_ap_attr,
	.iboot_esec_sep = &iboot_effective_security_mode_sep_attr,
	.iboot_epro_ap = &iboot_effective_production_status_ap_attr,
	.iboot_chip_epoch = &iboot_chip_epoch_attr,
	.iboot_mix_n_match = &iboot_mix_n_match_prevention_status_attr,
	.iboot_system_trusted = &iboot_system_trusted_attr,
	.iboot_boot_manifest_hash = &iboot_boot_manifest_hash_attr,
	.iboot_tbpm = &iboot_trusted_boot_policy_measurement_attr,
	.iboot_bnch_crosscheck = &iboot_bnch_crosscheck_attr,
	.manifest_chip = &manifest_CHIP_attr,
	.manifest_bord = &manifest_BORD_attr,
	.manifest_ecid = &manifest_ECID_attr,
	.manifest_cepo = &manifest_CEPO_attr,
	.manifest_sdom = &manifest_SDOM_attr,
	.manifest_cpro = &manifest_CPRO_attr,
	.manifest_csec = &manifest_CSEC_attr,
	.manifest_bnch = &manifest_BNCH_attr,
	.manifest_snon = &manifest_snon_attr,
	.manifest_eply = &manifest_eply_attr,
};
#endif

#if IS_MODULE(CONFIG_APPLE_AURORA_BOOT_SECURITY_KUNIT_TEST)
EXPORT_SYMBOL_IF_KUNIT(aurora_bs_test);
#elif IS_BUILTIN(CONFIG_APPLE_AURORA_BOOT_SECURITY_KUNIT_TEST)
#include "aurora-boot-security-test.c"
#endif
