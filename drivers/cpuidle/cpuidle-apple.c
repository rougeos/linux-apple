// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright The Asahi Linux Contributors
 *
 * CPU idle support for Apple SoCs
 */

#include <linux/bits.h>
#include <linux/init.h>
#include <linux/cpuidle.h>
#include <linux/cpu_pm.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <linux/soc/apple/cpuidle.h>
#include <asm/barrier.h>
#include <asm/cpuidle.h>
#include <asm/sysreg.h>

/*
 * Architectural idle system registers (Generation A: M1-M3; Generation B: M4/M5+).
 *
 * CYC_OVRD[0] (DISABLE_WFI_RET) disables retentive WFI and requires an RVBAR
 * cold-reset wake (S2R only). Awake-idle MUST keep CYC_OVRD[0] strictly clear.
 */
#define SYS_APL_CYC_OVRD_EL1		sys_reg(3, 5, 15, 5, 0)
#define APPLE_CYC_OVRD_DISABLE_WFI_RET	BIT_ULL(0)
#define APPLE_CYC_OVRD_WFI_MODE_MASK	GENMASK_ULL(25, 24)
#define APPLE_CYC_OVRD_WFI_MODE_STAY_UP	(2ULL << 24)
#define APPLE_CYC_OVRD_WFI_MODE_PWRDOWN	(3ULL << 24)

/* Cluster WFE/idle recommendation (T6000+ Gen A and Gen B; absent on T8103). */
#define SYS_APL_SIQ_CFG_EL1		sys_reg(3, 4, 15, 10, 4)
#define APPLE_SIQ_CFG_MODE_MASK		GENMASK_ULL(1, 0)
#define APPLE_SIQ_CFG_MODE_DISABLED	0ULL
#define APPLE_SIQ_CFG_MODE_WFE_REC	2ULL
#define APPLE_SIQ_CFG_MODE_PWRDOWN	3ULL

/* Generation B (M4/M5+) per-core idle/clock-gate control & fast IPI status. */
#define SYS_APL_GENB_IDLE_CTL_EL1	sys_reg(3, 1, 15, 7, 4)
#define APPLE_GENB_IDLE_CTL_STAY_UP	BIT_ULL(0)

#define SYS_APL_IPI_SR_EL1		sys_reg(3, 5, 15, 1, 1)
#define APPLE_IPI_SR_LOCAL_PENDING	BIT_ULL(0)

#define APPLE_GENB_MAX_SPURIOUS_WFI	8U

static bool gen_b_pwrdown;
module_param(gen_b_pwrdown, bool, 0444);
MODULE_PARM_DESC(gen_b_pwrdown,
		 "Enable Generation B (M4/M5) per-core awake-idle power-down via S3_4_C15_C10_4 and S3_1_C15_C7_4 (default 0)");

static bool t6000_siq_cfg;
module_param(t6000_siq_cfg, bool, 0444);
MODULE_PARM_DESC(t6000_siq_cfg,
		 "Program S3_4_C15_C10_4[1:0]=0b11 around Generation A deep WFI on T6000+ (never T8103; default 0)");

enum apple_cpuidle_mode {
	APPLE_CPUIDLE_MODE_WFI_PARK,
	APPLE_CPUIDLE_MODE_GEN_A,
	APPLE_CPUIDLE_MODE_GEN_A_SIQ,
	APPLE_CPUIDLE_MODE_GEN_B_PWRDOWN,
};

static enum apple_cpuidle_mode apple_active_mode = APPLE_CPUIDLE_MODE_WFI_PARK;

struct apple_cpuidle_sysreg_ops {
	u64 (*read_cyc_ovrd)(void *ctx);
	void (*write_cyc_ovrd)(void *ctx, u64 val);
	u64 (*read_siq_cfg)(void *ctx);
	void (*write_siq_cfg)(void *ctx, u64 val);
	u64 (*read_genb_idle_ctl)(void *ctx);
	void (*write_genb_idle_ctl)(void *ctx, u64 val);
	u64 (*read_isr)(void *ctx);
	void (*write_ipi_sr)(void *ctx, u64 val);
	void (*isb_barrier)(void *ctx);
	void (*dsb_sy_barrier)(void *ctx);
	void (*wfi_exec)(void *ctx);
};

enum idle_state {
	STATE_WFI,
	STATE_PWRDOWN,
	STATE_COUNT
};

asm(
	".pushsection .cpuidle.text, \"ax\"\n"
	".type apple_cpu_deep_wfi, @function\n"
	"apple_cpu_deep_wfi:\n"
		"str x30, [sp, #-16]!\n"
		"stp x28, x29, [sp, #-16]!\n"
		"stp x26, x27, [sp, #-16]!\n"
		"stp x24, x25, [sp, #-16]!\n"
		"stp x22, x23, [sp, #-16]!\n"
		"stp x20, x21, [sp, #-16]!\n"
		"stp x18, x19, [sp, #-16]!\n"

		"mrs x0, s3_5_c15_c5_0\n"
		"bic x0, x0, #1\n"
		"orr x0, x0, #(3L << 24)\n"
		"msr s3_5_c15_c5_0, x0\n"
		"isb\n"

	"1:\n"
		"dsb sy\n"
		"isb\n"
		"wfi\n"

		"mrs x0, ISR_EL1\n"
		"cbz x0, 1b\n"

		"mrs x0, s3_5_c15_c5_0\n"
		"bic x0, x0, #(1L << 24)\n"
		"bic x0, x0, #1\n"
		"orr x0, x0, #(1L << 25)\n"
		"msr s3_5_c15_c5_0, x0\n"
		"isb\n"

		"ldp x18, x19, [sp], #16\n"
		"ldp x20, x21, [sp], #16\n"
		"ldp x22, x23, [sp], #16\n"
		"ldp x24, x25, [sp], #16\n"
		"ldp x26, x27, [sp], #16\n"
		"ldp x28, x29, [sp], #16\n"
		"ldr x30, [sp], #16\n"

		"ret\n"
	".popsection\n"
);

void apple_cpu_deep_wfi(void);

/*
 * Generation A (M1-M3) register-op state machine matching apple_cpu_deep_wfi()
 * plus optional T6000+ S3_4_C15_C10_4[1:0] idle entry/restore. Exercised by
 * KUnit against fake sysreg ops without executing unemulated Apple sysregs.
 */
static __maybe_unused unsigned int
apple_cpuidle_gen_a_wfi_seq(const struct apple_cpuidle_sysreg_ops *ops,
			    void *ctx, bool use_siq_cfg,
			    unsigned int max_spurious)
{
	u64 saved_siq = 0, cyc;
	unsigned int spurious = 0;

	if (use_siq_cfg) {
		saved_siq = ops->read_siq_cfg(ctx);
		ops->write_siq_cfg(ctx, (saved_siq & ~APPLE_SIQ_CFG_MODE_MASK) |
					APPLE_SIQ_CFG_MODE_PWRDOWN);
		ops->isb_barrier(ctx);
	}

	cyc = ops->read_cyc_ovrd(ctx);
	cyc &= ~APPLE_CYC_OVRD_DISABLE_WFI_RET;
	cyc |= APPLE_CYC_OVRD_WFI_MODE_PWRDOWN;
	ops->write_cyc_ovrd(ctx, cyc);
	ops->isb_barrier(ctx);

	for (;;) {
		ops->dsb_sy_barrier(ctx);
		ops->isb_barrier(ctx);
		ops->wfi_exec(ctx);
		if (ops->read_isr(ctx))
			break;
		if (spurious >= max_spurious)
			break;
		spurious++;
	}

	cyc = ops->read_cyc_ovrd(ctx);
	cyc &= ~(APPLE_CYC_OVRD_WFI_MODE_MASK | APPLE_CYC_OVRD_DISABLE_WFI_RET);
	cyc |= APPLE_CYC_OVRD_WFI_MODE_STAY_UP;
	ops->write_cyc_ovrd(ctx, cyc);
	ops->isb_barrier(ctx);

	if (use_siq_cfg) {
		ops->write_siq_cfg(ctx, saved_siq);
		ops->isb_barrier(ctx);
	}

	return spurious;
}

/*
 * Generation B (M4/M5+) per-core awake-idle power-down sequence:
 *   1. S3_4_C15_C10_4[1:0] = 0b11; ISB
 *   2. S3_1_C15_C7_4 &= ~1ULL; ISB
 *   3. DSB SY; ISB; WFI (on spurious wake with ISR_EL1 == 0, clear stale local
 *      fast IPI via S3_5_C15_C1_1 = 1; ISB and retry up to @max_spurious times)
 *   4. Restore S3_1_C15_C7_4; ISB; restore S3_4_C15_C10_4; ISB.
 *
 * S3_5_C15_C6_2 (cluster/SoC deep sleep) is intentionally untouched: it is
 * reserved for full S2R in drivers/soc/apple/sleep.c.
 */
static __cpuidle unsigned int
apple_cpuidle_gen_b_wfi_seq(const struct apple_cpuidle_sysreg_ops *ops,
			    void *ctx, unsigned int max_spurious)
{
	u64 saved_siq, saved_idle_ctl;
	unsigned int spurious = 0;

	saved_siq = ops->read_siq_cfg(ctx);
	ops->write_siq_cfg(ctx, (saved_siq & ~APPLE_SIQ_CFG_MODE_MASK) |
				APPLE_SIQ_CFG_MODE_PWRDOWN);
	ops->isb_barrier(ctx);

	saved_idle_ctl = ops->read_genb_idle_ctl(ctx);
	ops->write_genb_idle_ctl(ctx, saved_idle_ctl & ~APPLE_GENB_IDLE_CTL_STAY_UP);
	ops->isb_barrier(ctx);

	for (;;) {
		ops->dsb_sy_barrier(ctx);
		ops->isb_barrier(ctx);
		ops->wfi_exec(ctx);
		if (ops->read_isr(ctx))
			break;
		ops->write_ipi_sr(ctx, APPLE_IPI_SR_LOCAL_PENDING);
		ops->isb_barrier(ctx);
		if (spurious >= max_spurious)
			break;
		spurious++;
	}

	ops->write_genb_idle_ctl(ctx, saved_idle_ctl);
	ops->isb_barrier(ctx);

	ops->write_siq_cfg(ctx, saved_siq);
	ops->isb_barrier(ctx);

	return spurious;
}

static __cpuidle u64 apple_hw_read_siq_cfg(void *ctx)
{
	return read_sysreg_s(SYS_APL_SIQ_CFG_EL1);
}

static __cpuidle void apple_hw_write_siq_cfg(void *ctx, u64 val)
{
	write_sysreg_s(val, SYS_APL_SIQ_CFG_EL1);
}

static __cpuidle u64 apple_hw_read_genb_idle_ctl(void *ctx)
{
	return read_sysreg_s(SYS_APL_GENB_IDLE_CTL_EL1);
}

static __cpuidle void apple_hw_write_genb_idle_ctl(void *ctx, u64 val)
{
	write_sysreg_s(val, SYS_APL_GENB_IDLE_CTL_EL1);
}

static __cpuidle u64 apple_hw_read_isr(void *ctx)
{
	return read_sysreg(isr_el1);
}

static __cpuidle void apple_hw_write_ipi_sr(void *ctx, u64 val)
{
	write_sysreg_s(val, SYS_APL_IPI_SR_EL1);
}

static __cpuidle void apple_hw_isb(void *ctx)
{
	isb();
}

static __cpuidle void apple_hw_dsb_sy(void *ctx)
{
	dsb(sy);
}

static __cpuidle void apple_hw_wfi(void *ctx)
{
	wfi();
}

static const struct apple_cpuidle_sysreg_ops apple_gen_b_hw_ops = {
	.read_siq_cfg		= apple_hw_read_siq_cfg,
	.write_siq_cfg		= apple_hw_write_siq_cfg,
	.read_genb_idle_ctl	= apple_hw_read_genb_idle_ctl,
	.write_genb_idle_ctl	= apple_hw_write_genb_idle_ctl,
	.read_isr		= apple_hw_read_isr,
	.write_ipi_sr		= apple_hw_write_ipi_sr,
	.isb_barrier		= apple_hw_isb,
	.dsb_sy_barrier		= apple_hw_dsb_sy,
	.wfi_exec		= apple_hw_wfi,
};

static __cpuidle void apple_cpu_gen_b_deep_wfi(void)
{
	apple_cpuidle_gen_b_wfi_seq(&apple_gen_b_hw_ops, NULL,
				    APPLE_GENB_MAX_SPURIOUS_WFI);
}

static __cpuidle int apple_enter_wfi(struct cpuidle_device *dev, struct cpuidle_driver *drv, int index)
{
	cpu_do_idle();
	return index;
}

/* WFI in a state with CPUIDLE_FLAG_RCU_IDLE. */
static __cpuidle int apple_enter_wfi_rcu(struct cpuidle_device *dev,
					 struct cpuidle_driver *drv, int index)
{
	ct_cpuidle_enter();
	cpu_do_idle();
	ct_cpuidle_exit();
	return index;
}

/*
 * Cluster parking hooks, see <linux/soc/apple/cpuidle.h>. They belong to the
 * cpufreq driver, which may be a module. A CPU runs @enter, its WFI and @exit
 * with interrupts off from start to end, so a CPU that takes an interrupt is
 * outside the hooks, and reads anything stored before it was sent the next
 * time it idles: apple_cpuidle_park_sync() waits for that.
 */
static const struct apple_cpuidle_park_ops *apple_park_ops;
static DEFINE_MUTEX(apple_park_lock);

/* WFI, calling the parking hooks around it. */
static __cpuidle int apple_enter_wfi_park(struct cpuidle_device *dev,
					  struct cpuidle_driver *drv, int index)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie = NULL;

	instrumentation_begin();
	/* Pairs with the release in apple_cpuidle_set_park_ops(). */
	ops = smp_load_acquire(&apple_park_ops);
	if (ops)
		cookie = ops->enter(dev->cpu, READ_ONCE(dev->next_hrtimer),
				    cpuidle_governor_latency_req(dev->cpu));
	instrumentation_end();

	apple_enter_wfi_rcu(dev, drv, index);

	if (cookie) {
		instrumentation_begin();
		ops->exit(cookie);
		instrumentation_end();
	}

	return index;
}

/**
 * apple_cpuidle_set_park_ops - set the cluster parking hooks
 * @ops: the hooks, see <linux/soc/apple/cpuidle.h>
 *
 * Return: 0, or -EBUSY if hooks are set already.
 */
int apple_cpuidle_set_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	guard(mutex)(&apple_park_lock);
	if (apple_park_ops)
		return -EBUSY;
	/* Pairs with the acquire in apple_enter_wfi_park(). */
	smp_store_release(&apple_park_ops, ops);
	return 0;
}
EXPORT_SYMBOL_GPL(apple_cpuidle_set_park_ops);

static void apple_cpuidle_park_nop(void *info)
{
}

/**
 * apple_cpuidle_park_sync - wait for some CPUs to leave the parking hooks
 * @cpus: the CPUs to wait for
 *
 * Interrupts each online CPU of @cpus and returns once it has taken the
 * interrupt. A CPU between the hooks takes it only once it has called @exit,
 * and the next time it idles, its @enter reads what the caller stored before
 * the call. A CPU in WFI wakes for it, so the wait is bounded. Offline CPUs
 * are outside the hooks; the caller keeps them from coming online, or stores
 * before they do.
 */
void apple_cpuidle_park_sync(const struct cpumask *cpus)
{
	on_each_cpu_mask(cpus, apple_cpuidle_park_nop, NULL, true);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_park_sync);

/**
 * apple_cpuidle_clear_park_ops - clear the cluster parking hooks
 * @ops: the hooks given to apple_cpuidle_set_park_ops()
 *
 * Returns once no CPU is between the two hooks of @ops, and none calls them
 * again.
 */
void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	scoped_guard(mutex, &apple_park_lock) {
		if (apple_park_ops != ops)
			return;
		WRITE_ONCE(apple_park_ops, NULL);
	}
	apple_cpuidle_park_sync(cpu_possible_mask);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_clear_park_ops);

static __cpuidle int apple_enter_idle(struct cpuidle_device *dev, struct cpuidle_driver *drv, int index)
{
	bool use_siq = (READ_ONCE(apple_active_mode) == APPLE_CPUIDLE_MODE_GEN_A_SIQ);
	u64 saved_siq = 0;

	/*
	 * Deep WFI will clobber FP state, among other things.
	 * The CPU PM notifier will take care of saving that and anything else
	 * that needs to be notified of the CPU powering down.
	 */
	if (cpu_pm_enter())
		return -1;

	ct_cpuidle_enter();

	switch(index) {
	case STATE_PWRDOWN:
		if (use_siq) {
			saved_siq = read_sysreg_s(SYS_APL_SIQ_CFG_EL1);
			write_sysreg_s((saved_siq & ~APPLE_SIQ_CFG_MODE_MASK) |
				       APPLE_SIQ_CFG_MODE_PWRDOWN,
				       SYS_APL_SIQ_CFG_EL1);
			isb();
		}
		apple_cpu_deep_wfi();
		if (use_siq) {
			write_sysreg_s(saved_siq, SYS_APL_SIQ_CFG_EL1);
			isb();
		}
		break;
	default:
		WARN_ON(1);
		break;
	}

	ct_cpuidle_exit();

	cpu_pm_exit();

	return index;
}

static __cpuidle int apple_enter_gen_b_s2idle(struct cpuidle_device *dev,
					      struct cpuidle_driver *drv,
					      int index)
{
	if (cpu_pm_enter())
		return -1;

	ct_cpuidle_enter();
	apple_cpu_gen_b_deep_wfi();
	ct_cpuidle_exit();

	cpu_pm_exit();
	return index;
}

static __cpuidle int apple_enter_gen_b_idle(struct cpuidle_device *dev,
					    struct cpuidle_driver *drv,
					    int index)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie = NULL;

	instrumentation_begin();
	ops = smp_load_acquire(&apple_park_ops);
	if (ops)
		cookie = ops->enter(dev->cpu, READ_ONCE(dev->next_hrtimer),
				    cpuidle_governor_latency_req(dev->cpu));
	instrumentation_end();

	if (cpu_pm_enter()) {
		if (cookie) {
			instrumentation_begin();
			ops->exit(cookie);
			instrumentation_end();
		}
		return -1;
	}

	ct_cpuidle_enter();
	apple_cpu_gen_b_deep_wfi();
	ct_cpuidle_exit();

	cpu_pm_exit();

	if (cookie) {
		instrumentation_begin();
		ops->exit(cookie);
		instrumentation_end();
	}

	return index;
}

static struct cpuidle_driver apple_idle_driver = {
	.name = "apple_idle",
	.owner = THIS_MODULE,
	.states = {
		[STATE_WFI] = {
			.enter			= apple_enter_wfi,
			.enter_s2idle		= apple_enter_wfi,
			.exit_latency		= 1,
			.target_residency	= 1,
			.power_usage            = UINT_MAX,
			.name			= "WFI",
			.desc			= "CPU clock-gated",
			.flags			= 0,
		},
		/*
		 * The cluster only grants its top P-states while few of its
		 * cores are out of this state: a core idling in WFI counts as
		 * active. With a 10 ms residency the governor almost never
		 * picked CPU PD on busy systems, so a single busy M2 P core saw
		 * 2-3 "active" WFI siblings and was held at 2208-2724 MHz
		 * instead of 3204 MHz. 100 us is where the grant and the idle
		 * cluster power stop improving on T8112; shorter only adds
		 * wake latency.
		 *
		 * The exit latency is the measured cost of waking from this
		 * state over WFI: on T8112 the cyclictest p99 delta was 13-17 us
		 * on a P core and 18-26 us on an E core. PM QoS and the
		 * governor's latency limit compare against it.
		 */
		[STATE_PWRDOWN] = {
			.enter			= apple_enter_idle,
			.enter_s2idle		= apple_enter_idle,
			.exit_latency		= 30,
			.target_residency	= 100,
			.power_usage            = 0,
			.name			= "CPU PD",
			.desc			= "CPU/cluster powered down",
			.flags			= CPUIDLE_FLAG_RCU_IDLE,
		},
	},
	.safe_state_index = STATE_WFI,
	.state_count = STATE_COUNT,
};

/* SoCs whose CYC_OVRD the OS can write: M1 to M3. */
static const char *const apple_cyc_ovrd_machines[] = {
	"apple,t8103", "apple,t6000", "apple,t6001", "apple,t6002",
	"apple,t8112", "apple,t6020", "apple,t6021", "apple,t6022",
	"apple,t8122", "apple,t6030", "apple,t6031", "apple,t6032",
	"apple,t6034",
	NULL
};

/* Generation A SoCs that also expose S3_4_C15_C10_4 (T6000+; excludes T8103). */
static const char *const apple_siq_cfg_gen_a_machines[] = {
	"apple,t6000", "apple,t6001", "apple,t6002",
	"apple,t8112", "apple,t6020", "apple,t6021", "apple,t6022",
	"apple,t8122", "apple,t6030", "apple,t6031", "apple,t6032",
	"apple,t6034",
	NULL
};

/* Generation B SoCs (M4/M5+): S3_4_C15_C10_4 + S3_1_C15_C7_4 core idle. */
static const char *const apple_gen_b_machines[] = {
	"apple,t8132", "apple,t6040", "apple,t6041",
	"apple,t8140", "apple,t8142", "apple,t6050", "apple,t8152",
	NULL
};

static enum apple_cpuidle_mode
apple_cpuidle_select_mode(bool is_gen_a, bool is_siq_gen_a, bool is_gen_b,
			  bool opt_t6000_siq, bool opt_gen_b)
{
	if (is_gen_a) {
		if (is_siq_gen_a && opt_t6000_siq)
			return APPLE_CPUIDLE_MODE_GEN_A_SIQ;
		return APPLE_CPUIDLE_MODE_GEN_A;
	}

	if (is_gen_b && opt_gen_b)
		return APPLE_CPUIDLE_MODE_GEN_B_PWRDOWN;

	return APPLE_CPUIDLE_MODE_WFI_PARK;
}

static void apple_cpuidle_configure_driver(struct cpuidle_driver *drv,
					   enum apple_cpuidle_mode mode)
{
	struct cpuidle_state *state = &drv->states[STATE_PWRDOWN];

	switch (mode) {
	case APPLE_CPUIDLE_MODE_GEN_A:
	case APPLE_CPUIDLE_MODE_GEN_A_SIQ:
		state->enter = apple_enter_idle;
		state->enter_s2idle = apple_enter_idle;
		state->exit_latency = 30;
		state->target_residency = 100;
		state->power_usage = 0;
		strscpy(state->name, "CPU PD", CPUIDLE_NAME_LEN);
		strscpy(state->desc, "CPU/cluster powered down", CPUIDLE_DESC_LEN);
		state->flags = CPUIDLE_FLAG_RCU_IDLE;
		break;
	case APPLE_CPUIDLE_MODE_GEN_B_PWRDOWN:
		state->enter = apple_enter_gen_b_idle;
		state->enter_s2idle = apple_enter_gen_b_s2idle;
		state->exit_latency = 30;
		state->target_residency = 100;
		state->power_usage = 0;
		strscpy(state->name, "CPU PD", CPUIDLE_NAME_LEN);
		strscpy(state->desc, "CPU/cluster powered down (Gen B)", CPUIDLE_DESC_LEN);
		state->flags = CPUIDLE_FLAG_RCU_IDLE;
		break;
	case APPLE_CPUIDLE_MODE_WFI_PARK:
	default:
		*state = drv->states[STATE_WFI];
		state->enter = apple_enter_wfi_park;
		state->enter_s2idle = apple_enter_wfi_rcu;
		state->flags = CPUIDLE_FLAG_RCU_IDLE;
		break;
	}
}

static int apple_cpuidle_probe(struct platform_device *pdev)
{
	bool is_gen_a = of_machine_compatible_match(apple_cyc_ovrd_machines);
	bool is_siq_gen_a = of_machine_compatible_match(apple_siq_cfg_gen_a_machines);
	bool is_gen_b = of_machine_compatible_match(apple_gen_b_machines);
	enum apple_cpuidle_mode mode;

	/*
	 * CPU PD writes CYC_OVRD, which only M1 to M3 let the OS write. From
	 * M4 on it is locked and the write is undefined. By default M4/M5 keep
	 * WFI + cluster parking (index 1 retained so s2idle freezes the tick);
	 * opt-in cpuidle_apple.gen_b_pwrdown=1 arms the Generation B
	 * S3_4_C15_C10_4 + S3_1_C15_C7_4 per-core power-down sequence.
	 */
	mode = apple_cpuidle_select_mode(is_gen_a, is_siq_gen_a, is_gen_b,
					 READ_ONCE(t6000_siq_cfg),
					 READ_ONCE(gen_b_pwrdown));
	WRITE_ONCE(apple_active_mode, mode);
	apple_cpuidle_configure_driver(&apple_idle_driver, mode);

	return cpuidle_register(&apple_idle_driver, NULL);
}

static const struct of_device_id apple_cpuidle_of_match[] = {
	{ .compatible = "apple,t6041-cpuidle" },
	{ .compatible = "apple,t8132-cpuidle" },
	{ .compatible = "apple,t8140-cpuidle" },
	{ }
};

static struct platform_driver apple_cpuidle_driver = {
	.driver = {
		.name = "cpuidle-apple",
		.of_match_table = apple_cpuidle_of_match,
	},
	.probe = apple_cpuidle_probe,
};

static int __init apple_cpuidle_init(void)
{
	struct platform_device *pdev;
	struct device_node *np;
	int ret;

	ret = platform_driver_register(&apple_cpuidle_driver);
	if (ret)
		return ret;

	/* DT-described systems are populated by the OF platform code. */
	np = of_find_matching_node(NULL, apple_cpuidle_of_match);
	if (np) {
		of_node_put(np);
		return 0;
	}

	if (!of_machine_is_compatible("apple,arm-platform"))
		return 0;

	/*
	 * The M1 to M3 machines (CPU PD) plus the M4-and-later ones that load
	 * the driver for its WFI state. The device-tree parts above are matched
	 * by their cpuidle node instead.
	 */
	if (!of_machine_compatible_match(apple_cyc_ovrd_machines) &&
	    !of_machine_is_compatible("apple,t6050") &&
	    !of_machine_is_compatible("apple,t8140") &&
	    !of_machine_is_compatible("apple,t8142") &&
	    !of_machine_is_compatible("apple,t8152"))
		return 0;

	/*
	 * T8142 and T8152 under aura's PSCI monitor idle through cpuidle-psci.
	 * Raw aura has no /psci node and would otherwise have no cpuidle
	 * driver, leaving idle cluster parking inactive and preventing s2idle
	 * from freezing the tick.
	 */
	if (of_machine_is_compatible("apple,t8142") ||
	    of_machine_is_compatible("apple,t8152")) {
		np = of_find_node_by_path("/psci");
		if (np) {
			of_node_put(np);
			return 0;
		}
	}

	pdev = platform_device_register_simple("cpuidle-apple", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&apple_cpuidle_driver);
		return PTR_ERR(pdev);
	}

	return 0;
}
device_initcall(apple_cpuidle_init);

#if IS_ENABLED(CONFIG_ARM_APPLE_CPUIDLE_KUNIT_TEST)
#include "cpuidle-apple-test.c"
#endif
