/*
 * SWEET C2: core power-down in idle for the Galaxy S9 (STARLTE) and the Pixel 10 (FRANKEL), stage one of scion-kernel
 * docs/ios27/CPU-IDLE.md and docs/pixel10-idle.md. The phones' numbers, and the rules both share, are scion-kernel's
 * drivers/power/idle (hakios.idle_down.h and a table per phone); this file is the kernel's half.
 *
 * NOT RUN ON A PHONE. Nothing here runs unless a boot-argument asks for it:
 *
 *   sweetc2=N        0 (default) off; 1 the little cores (the S9's A55s 1-3, the Pixel's little ones); 2 every core. The
 *                    kernel's core 0 never: it is the core that wakes the others for their timers (below).
 *   sweetc2cpu=N     only logical CPU N (one of those sweetc2 allows), for the first tests
 *   sweetc2max=N     at most N power-downs per core, then WFI again (0: no limit; the default is the phone's table's: none on
 *                    the S9, 100 on the Pixel)
 *   sweetc2dry=1     measure only: per core, how long each WFI was predicted (the next timer) and how long it lasted,
 *                    and how often the rule below would have powered the core down. Works with sweetc2=0.
 *   sweetc2delay=S   arm S seconds after every core has started (default 60)
 *   sweetc2log=S     print the counters every S seconds (default 30; 0: only kern.hakios.c2.stats)
 *   sweetc2flags=B   1: only idles with no timer at all (no wake-up from core 0 is ever needed); 2: none of the
 *                    Exynos PMU writes Samsung's kernel makes around c2 (diagnostic); 4: no history guard;
 *                    8: self-check only (arm, check every allowed core, print, never power one down);
 *                    16: allow logged readback clear of exact boot CPU_INFORM 0x10000 (STARLTE cpu1/cpu2)
 *
 * What a power-down is here (the facts and their sources are in CPU-IDLE.md): PSCI CPU_SUSPEND, function 0xC4000001,
 * power_state the table's (the device tree's arm,psci-suspend-param: 0x10000 on the S9, 0x40000003 on the Pixel), entry point the physical address of
 * sweet_secondary_entry, the entry CPU_ON already uses. When the call does not return, the core comes back through
 * LowResetVectorBase, whose handler for an idle core is resume_idle_cpu (cpu_machine_idle_init), into
 * arm_init_idle_cpu() and sweet_c2_resume(), and Idle_load_context() returns to the idle thread that Idle_context()
 * saved before cpu_idle() ran. The architected timer of a powered-down core is assumed lost (the S9's device tree does
 * not mark it always-on, and Samsung's kernel uses the MCT for its per-core events): a core with a timer pending asks
 * core 0, by cross-call, to arm a timer_call that sends it an IPI an exit latency before that timer, and on its way
 * back it reprograms its own. Around the call it makes the writes Samsung's kernel makes for c2 (exynos-powermode.c
 * cpu_disable/cpu_enable -> pmucal_cpu_disable/enable): the core's CPU_INFORM hint and the interrupt-generator bits.
 *
 * The rule: the core is allowed (sweetc2, sweetc2cpu), the self-check passed, nothing holds c2 off, the next timer is
 * at least the core's min-residency away (its kind's in the table) and the core's previous idle lasted as long.
 *
 * On the Pixel the call goes to the boot shim's EL2, which has to come back in between: the firmware starts a core that was
 * off at EL2, so the shim gives it an entry of its own, as for CPU_ON (scion-soc-lga shim/start.S). A shim that does not
 * loses the core's EL2 set-up. The shim answers PSCI_FEATURES as the firmware does, so this file cannot tell them apart:
 * scion-kernel's hakios.lga_idle_guard.c asks the shim by a number of its own, and holds c2 off (sweet_c2_block) without its answer.
 */
#include <arm64/sweet_c2.h>

#if SWEET_C2
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/timer_call.h>
#include <kern/misc_protos.h>
#include <machine/machine_routines.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/caches_internal.h>
#include <arm/rtclock.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <os/atomic_private.h>
#include <pexpert/arm64/sweet_gic.h>
#if defined(STARLTE)
#include <arm64/hakios.idle_exynos9810.h>
#include <arm64/hakios.sweet_suspend.h>
#include <arm64/sweet_suspend.h>
#include <arm64/sweet_m3off.h>
#else
#include <arm64/hakios.idle_lga.h>
#endif

#if defined(STARLTE)
#define C2_NAME "STARLTE C2"
static const struct idle_down_soc *const c2_soc = &idle_exynos9810;
#else
#define C2_NAME "SWEET C2"
static const struct idle_down_soc *const c2_soc = &idle_lga;
#endif

#define C2_NCPU                 IDLE_DOWN_CORES
#define C2_PSCI_VERSION         0x84000000ULL
#define C2_PSCI_FEATURES        0x8400000AULL
#define C2_PSCI_CPU_SUSPEND     0xC4000001ULL   /* the device tree's /psci cpu_suspend */
#define C2_MARGIN_US            100             /* the IPI's own delivery, on top of the exit latency */
#define C2_MAX_FAILS            8               /* consecutive failed calls before a core gives up c2 */
#define C2_WD_POLL_MS           500u            /* residency watchdog poll period on c2_thread */
#if defined(STARLTE)
#define C2_WD_UNTIMED_MS        SWS_C2_UNTIMED_PROBE_MS
#define C2_WD_TIMED_GRACE_MS    SWS_C2_TIMED_GRACE_MS
#define C2_WD_STUCK_GRACE_MS    SWS_C2_STUCK_GRACE_MS
#else
#define C2_WD_UNTIMED_MS        5000u
#define C2_WD_TIMED_GRACE_MS    1000u
#define C2_WD_STUCK_GRACE_MS    2000u
#endif

#define C2_F_UNTIMED            1
#define C2_F_NOPMU              2
#define C2_F_NOHISTORY          4
#define C2_F_CHECKONLY          8
#if defined(STARLTE)
#define C2_F_CLEAR_INFORM_C2STATE SWS_C2_F_CLEAR_INFORM_C2STATE
#else
#define C2_F_CLEAR_INFORM_C2STATE 16
#endif

struct c2_smc_res {
	uint64_t x0, x1, x2, x3;
};

struct c2_ret_snap {
	uint64_t x0, x1, x2, x3;
	uint64_t us, entry_no;
	uint32_t pstate;
	uint32_t pre_inform, pmu_stat, cl1_stat;
	uint32_t g2en, g1st, g2st, eg2;
	uint8_t cpu, kind, rc_class, valid;
};

enum { C2_OUT = 0, C2_IN = 1 };
enum { C2_WD_IDLE = 0, C2_WD_PROBING = 1, C2_WD_STUCK = 2 };

/* c2_soc's times in the kernel's ticks, and which of its kinds each core is */
static struct c2_lat {
	uint64_t exit_abs, residency_abs;
} c2_lat[IDLE_DOWN_KINDS];
static uint8_t c2_kind[C2_NCPU];

#define C2_BUCKETS 7
static const uint32_t c2_bucket_us[C2_BUCKETS - 1] = { 1000, 2000, 3500, 10000, 100000, UINT32_MAX };

struct sweet_c2_cpu {
	/* the core's own */
	uint64_t entries, resumes, returns, denied, fails, unexpected, gic_lost, bc_busy;
	uint64_t r_short, r_history, r_block, r_limit, r_timed, r_tripped, r_backoff;
	uint64_t asleep_abs, enter_abs, idle_start_abs, last_idle_abs, backoff_until_abs;
	int64_t last_err;
	uint32_t consecutive_fails, consecutive_denied;
	uint32_t state;                 /* C2_OUT, C2_IN: written by the core, read by core 0 */
	uint64_t gen;                   /* bumped at every entry and exit: a wake-up of an old entry does nothing */
	uint64_t bc_deadline;
	uint8_t checked, refused, disabled, timed, in_cpd, inform_cleared, pmu_bits_cleared, inform_clear_tried;
	uint32_t refuse_why, init_inform, inform_after, init_pmu_stat;
	uint32_t events;
	/* Round 2 diagnostics: pre-exit CPU_INFORM + full SMC return snapshots (x0..x3, PMU/INTR) */
	uint64_t non_psci_fails, ret_hi32_nz;
	uint32_t res_pre_inform_first, res_pre_inform_last, res_pre_inform_changes;
	uint64_t res_pre_inform_c2state;
	uint32_t ret_pre_inform_last;
	uint64_t ret_pre_inform_non1;
	uint32_t ret_fail_logged, ret_deny_logged, ret_ok_logged;
	struct c2_ret_snap fail_snap, deny_snap, ret_ok_snap;
	/* residency watchdog (written by c2_thread, read by resume/format) */
	uint64_t stuck, wd_probes, wd_recover_attempts, wd_recovered;
	uint64_t wd_probe_gen, wd_probe_abs;
	uint32_t wd_state, wd_pmu_before, wd_pmu_after;
	uint8_t wd_probe_retried;
	int64_t wd_cpu_on_rc;
	/* sweetc2dry */
	uint64_t idles, idle_abs, would, would_abs, would_short;
	uint64_t pred_hist[C2_BUCKETS], act_hist[C2_BUCKETS];
	/* core 0's, on this core's behalf */
	uint64_t bc_arms, bc_fires;
	timer_call_data_t bc_call;
} __attribute__((aligned(64)));

static struct sweet_c2_cpu c2_cpu[C2_NCPU];

uint32_t sweet_c2_on;                   /* the hook in cpu_idle() is live (a mode was asked for) */
uint32_t sweet_c2_enable = 1;           /* kern.hakios.c2.enable */
static uint32_t c2_armed;               /* the self-check passed: power-downs may happen */
static uint32_t c2_tripped;             /* latched 1 when watchdog catches an overdue/stuck core */
static uint32_t c2_dry, c2_mode, c2_flags, c2_max, c2_mask, c2_delay = 60, c2_log = 30;
static int32_t c2_only = -1;
static uint32_t c2_block_count;
static uint64_t c2_margin_abs, c2_wd_untimed_abs, c2_wd_timed_grace_abs, c2_wd_stuck_grace_abs;
static uint64_t c2_entry_pa, c2_raw_entry_pa, c2_resume_pa;
static uint64_t c2_wd_probes_total, c2_stuck_total, c2_wd_recover_attempts_total, c2_wd_recover_ok_total;
static int64_t c2_psci_version;

/* PA-only symbols: declared as data so that no pointer authentication is applied when their address is taken (cpu.c) */
extern uintptr_t sweet_secondary_entry;
extern uintptr_t resume_idle_cpu;
extern void pe_init_fiq(void);

/* the first events of each core, printed by the log thread */
struct c2_event {
	uint8_t cpu;
	char kind;              /* E entered, R back by reset, P PSCI returned 0, D EL3 denied (fast/live), F PSCI failed, U reset not ours, X refused, I inform, K inform-after, M pre-exit inform on resume, G GIC lost, C checked, S stuck, W watchdog recovered */
	int64_t value;
};
#define C2_RING 96
static struct c2_event c2_ring[C2_RING];
static uint32_t c2_ring_n, c2_ring_printed;

#define C2_RET_RING 32
static struct c2_ret_snap c2_ret_ring[C2_RET_RING];
static uint32_t c2_ret_ring_n, c2_ret_ring_printed;

static void
c2_ret_push(const struct c2_ret_snap *snap)
{
	uint32_t i = os_atomic_inc_orig(&c2_ret_ring_n, relaxed);
	if (i < C2_RET_RING) {
		struct c2_ret_snap tmp = *snap;
		tmp.valid = 0;
		c2_ret_ring[i] = tmp;
		os_atomic_store(&c2_ret_ring[i].valid, 1, release);
	}
}

static const char *
c2_rc_class_name(uint8_t rc_class)
{
#if defined(STARLTE)
	switch ((enum sws_psci_rc_class)rc_class) {
	case SWS_PSCI_RC_OK:       return "ok";
	case SWS_PSCI_RC_STD_ERR:  return "psci-err";
	default:                   return "non-psci";
	}
#else
	return rc_class == 0 ? "ok" : "err";
#endif
}

static void
c2_event_force(unsigned int cpu, char kind, int64_t value)
{
	uint32_t i = os_atomic_inc_orig(&c2_ring_n, relaxed);
	if (i < C2_RING) {
		c2_ring[i].cpu = (uint8_t)cpu;
		c2_ring[i].kind = kind;
		c2_ring[i].value = value;
	}
}

static void
c2_event(unsigned int cpu, char kind, int64_t value)
{
	if (c2_cpu[cpu].events >= 8) {
		return;
	}
	c2_cpu[cpu].events++;
	c2_event_force(cpu, kind, value);
}

static inline uint64_t
c2_us(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_USEC;
}

static unsigned int
c2_bucket(uint64_t abs, bool none)
{
	if (none) {
		return C2_BUCKETS - 1;
	}
	uint64_t us = c2_us(abs);
	for (unsigned int b = 0; b < C2_BUCKETS - 2; b++) {
		if (us < c2_bucket_us[b]) {
			return b;
		}
	}
	return C2_BUCKETS - 2;
}

/* SMCCC 1.0 by the board's conduit (STARLTE: SMC to Samsung's EL3; FRANKEL: HVC to its boot shim). Zeros x4-x7
 * (matching Linux arm_smccc_smc) and captures full 64-bit x0-x3 returned by EL3. */
static void
c2_psci_ex(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, struct c2_smc_res *out)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;
	__asm__ volatile (SWEET_PSCI_CONDUIT
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
	    :
	    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
	out->x0 = x0;
	out->x1 = x1;
	out->x2 = x2;
	out->x3 = x3;
}

static int64_t
c2_psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	struct c2_smc_res res;
	c2_psci_ex(fn, a1, a2, a3, &res);
	return (int64_t)(int32_t)res.x0;
}

#if defined(STARLTE)
/*
 * The Exynos 9810 PMU around c2. Samsung's c2 entry (exynos-powermode.c exynos_cpu_pm_enter -> cpu_disable ->
 * cal_cpu_disable -> pmucal_cpu_disable) writes the core's CPU_INFORM register with CPU_INFORM_C2 (1), then runs the
 * core's "off" sequence of flexpmu_cal_cpu_exynos9810.h (the !ACPM_FRAMEWORK half); its exit (exynos_cpu_pm_exit ->
 * pmucal_cpu_enable) writes CPU_INFORM 0 and runs the "on" sequence. For physical core p (A55 n: p = n, bit 4 + n;
 * M3 n: p = 4 + n, bit n), each a read-modify-write of one bit:
 *   off: INTR_GEN+0x200 (GRP2_INTR_BID_ENABLE) |= bit; if INTR_GEN+0x108 has bit: INTR_GEN+0x10c (GRP1_INTR_BID_CLEAR)
 *        |= bit; PMU+0x7f08 (PMU_EVENT_INTERRUPT_ENABLE_GRP2) |= bit
 *   on:  INTR_GEN+0x200 &= ~bit; if INTR_GEN+0x208 has bit: INTR_GEN+0x20c (GRP2_INTR_BID_CLEAR) |= bit;
 *        PMU+0x7f08 &= ~bit
 * Samsung holds a spin lock across these (pmucal_cpu_lock); so does this. What the bits do inside the PMU's
 * microcontroller is not documented anywhere this project has: they are reproduced, not understood.
 */
#define C2_PMU_PA               0x14060000u
#define C2_PMU_SIZE             0x8000u
#define C2_INTR_PA              0x14070000u
#define C2_INTR_SIZE            0x1000u
#define C2_PMU_CPU_INFORM(p)    (0x0860u + 4u * (p))
#define C2_PMU_STATUS(cpu)      ((cpu) < 4 ? 0x2024u + 8u * (cpu) : 0x2004u + 8u * ((cpu) - 4))
#define C2_PMU_EVT_GRP2_EN      0x7f08u
#define C2_INTR_GRP1_STAT       0x0108u
#define C2_INTR_GRP1_CLEAR      0x010cu
#define C2_INTR_GRP2_ENABLE     0x0200u
#define C2_INTR_GRP2_STAT       0x0208u
#define C2_INTR_GRP2_CLEAR      0x020cu

static vm_offset_t c2_pmu, c2_intr, c2_apm_mbox, c2_trampoline;
static uint32_t c2_pmu_lock;
static uint32_t c2_cpd_on, c2_m3_down_mask, c2_cpd_active;
static uint64_t c2_cpd_entries, c2_cpd_resumes, c2_cpd_returns, c2_cpd_denied, c2_cpd_fails;
static uint64_t c2_cpd_r_sib, c2_cpd_r_short, c2_cpd_r_sib_short, c2_cpd_r_active, c2_cpd_blk_cpu[4];

static inline uint32_t
c2_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
c2_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static inline void
c2_set(vm_offset_t base, uint32_t off, uint32_t bit, bool on)
{
	uint32_t v = c2_rd(base, off);
	c2_wr(base, off, on ? (v | bit) : (v & ~bit));
}

static inline uint32_t
c2_bit(unsigned int cpu)
{
	return cpu < 4 ? 1u << (4 + cpu) : 1u << (cpu - 4);
}

static void
c2_pmu_take(void)
{
	while (!os_atomic_cmpxchg(&c2_pmu_lock, 0, 1, acquire)) {
		while (os_atomic_load(&c2_pmu_lock, relaxed) != 0) {
			__builtin_arm_yield();
		}
	}
}

static void
c2_pmu_give(void)
{
	os_atomic_store(&c2_pmu_lock, 0, release);
}

static uint64_t
c2_pmu_enter(unsigned int cpu, uint64_t now, uint64_t pred)
{
	if (c2_flags & C2_F_NOPMU) {
		return c2_soc->power_state;
	}
	uint32_t bit = c2_bit(cpu);
	uint64_t pstate = c2_soc->power_state;
	uint32_t inform = SWS_CPU_INFORM_C2;
	c2_pmu_take();
	if (cpu >= SWS_M3_FIRST && cpu < C2_NCPU) {
		c2_m3_down_mask |= 1u << (cpu - SWS_M3_FIRST);
		if (c2_cpd_on != 0u) {
			uint32_t m3_down = c2_m3_down_mask;
			uint32_t min_sib_rem_us = UINT32_MAX;
			for (unsigned int m = SWS_M3_FIRST; m < C2_NCPU; m++) {
				uint32_t mb = 1u << (m - SWS_M3_FIRST);
				if ((m3_down & mb) == 0u) {
					if (sweet_m3off_is_off(m)) {
						m3_down |= mb;
					}
				} else if (m != cpu && c2_cpu[m].timed != 0) {
					uint64_t rem_abs = c2_cpu[m].bc_deadline > now ? (c2_cpu[m].bc_deadline - now) : 0ULL;
					uint64_t rem_us = c2_us(rem_abs);
					if (rem_us < (uint64_t)min_sib_rem_us) {
						min_sib_rem_us = (uint32_t)rem_us;
					}
				}
			}
			uint32_t pred_us = pred == UINT64_MAX ? UINT32_MAX :
			    (c2_us(pred) > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)c2_us(pred));
			enum sws_cpd_reject cr = sws_cpd_decide(c2_apm_mbox != 0, c2_cpd_active != 0u,
			    m3_down, pred_us, min_sib_rem_us);
			if (cr == SWS_CPD_OK) {
				c2_cpd_active = 1u;
				c2_cpd_entries++;
				c2_cpu[cpu].in_cpd = 1;
				inform = SWS_CPU_INFORM_CPD;
				pstate = SWS_PSCI_STATE_CPD;
				c2_set(c2_apm_mbox, SWS_APM_MBOX_CPD_OFF, SWS_APM_MBOX_CPD_BIT, true);
			} else if (cr == SWS_CPD_R_SIBLING_ON) {
				c2_cpd_r_sib++;
				for (unsigned int i = 0u; i < 4u; i++) {
					if ((m3_down & (1u << i)) == 0u) {
						c2_cpd_blk_cpu[i]++;
					}
				}
			} else if (cr == SWS_CPD_R_SHORT) {
				c2_cpd_r_short++;
			} else if (cr == SWS_CPD_R_SIBLING_SHORT) {
				c2_cpd_r_sib_short++;
			} else if (cr == SWS_CPD_R_ACTIVE) {
				c2_cpd_r_active++;
			}
		}
	}
	c2_wr(c2_pmu, C2_PMU_CPU_INFORM(cpu), inform);
	c2_set(c2_intr, C2_INTR_GRP2_ENABLE, bit, true);
	if ((c2_rd(c2_intr, C2_INTR_GRP1_STAT) & bit) == bit) {
		c2_set(c2_intr, C2_INTR_GRP1_CLEAR, bit, true);
	}
	c2_set(c2_pmu, C2_PMU_EVT_GRP2_EN, bit, true);
	__builtin_arm_dsb(DSB_SY);
	c2_pmu_give();
	return pstate;
}

static void
c2_pmu_exit(unsigned int cpu)
{
	if (c2_flags & C2_F_NOPMU) {
		return;
	}
	uint32_t bit = c2_bit(cpu);
	c2_pmu_take();
	if (cpu >= SWS_M3_FIRST && cpu < C2_NCPU) {
		c2_m3_down_mask &= ~(1u << (cpu - SWS_M3_FIRST));
		if (c2_cpd_active != 0u && c2_apm_mbox != 0) {
			c2_cpd_active = 0u;
			c2_set(c2_apm_mbox, SWS_APM_MBOX_CPD_OFF, SWS_APM_MBOX_CPD_BIT, false);
		}
	}
	c2_wr(c2_pmu, C2_PMU_CPU_INFORM(cpu), 0);
	c2_set(c2_intr, C2_INTR_GRP2_ENABLE, bit, false);
	if ((c2_rd(c2_intr, C2_INTR_GRP2_STAT) & bit) == bit) {
		c2_set(c2_intr, C2_INTR_GRP2_CLEAR, bit, true);
	}
	c2_set(c2_pmu, C2_PMU_EVT_GRP2_EN, bit, false);
	__builtin_arm_dsb(DSB_SY);
	c2_pmu_give();
}

/* Samsung's Exynos 9810 EL3 stores a 32-bit PSCI entry PA: route bank-1 symbols (>= 4 GiB) through the bank-0
 * trampoline at SWS_SMP_TRAMPOLINE_PA (0x8fffe000), identical to SweetCPU::startCPU(). */
static uint64_t
c2_prepare_trampoline(uint64_t raw_pa)
{
	uint64_t pa = sws_psci_entry_pa(raw_pa, SWS_SMP_TRAMPOLINE_PA);
	if (pa != (uint64_t)SWS_SMP_TRAMPOLINE_PA) {
		return pa;
	}
	if (c2_trampoline == 0) {
		c2_trampoline = ml_io_map(SWS_SMP_TRAMPOLINE_PA, PAGE_SIZE);
		if (c2_trampoline == 0) {
			return 0ULL;
		}
	}
	volatile uint32_t *code = (volatile uint32_t *)c2_trampoline;
	uint32_t w0 = 0x58000050u;      /* ldr x16, #8 */
	uint32_t w1 = 0xd61f0200u;      /* br x16 */
	uint32_t w2 = (uint32_t)raw_pa;
	uint32_t w3 = (uint32_t)(raw_pa >> 32);
	code[0] = w0;
	code[1] = w1;
	code[2] = w2;
	code[3] = w3;
	__builtin_arm_dsb(DSB_SY);
	if (code[0] != w0 || code[1] != w1 || code[2] != w2 || code[3] != w3) {
		return 0ULL;
	}
	return pa;
}

static void
c2_m3_pmu_defaults(void)
{
	static const struct {
		uint32_t offset, mask, value;
	} seq[] = {
		{ 0x1088u, 0xff000000u, 0x8d000000u },
		{ 0x2114u, 3u, 2u }, { 0x2180u, 3u, 2u }, { 0x21ecu, 3u, 2u }, { 0x2258u, 3u, 2u },
		{ 0x2384u, 3u, 2u },
	};
	if (c2_pmu == 0) {
		return;
	}
	for (unsigned int i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		uint32_t v = c2_rd(c2_pmu, seq[i].offset);
		c2_wr(c2_pmu, seq[i].offset, (v & ~seq[i].mask) | seq[i].value);
	}
	__builtin_arm_dsb(DSB_SY);
}

static void
c2_pmu_snapshot(void)
{
	uint32_t inf[C2_NCPU], st[C2_NCPU];
	for (unsigned int i = 0; i < C2_NCPU; i++) {
		inf[i] = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(i));
		st[i] = c2_rd(c2_pmu, C2_PMU_STATUS(i)) & 0xfu;
	}
	printf(C2_NAME ": pmu snapshot: cpu_inform 0x%x 0x%x 0x%x 0x%x | 0x%x 0x%x 0x%x 0x%x; "
	    "status %x%x%x%x|%x%x%x%x; intr grp2_en=0x%x grp1_st=0x%x grp2_st=0x%x evt_grp2=0x%x\n",
	    inf[0], inf[1], inf[2], inf[3], inf[4], inf[5], inf[6], inf[7],
	    st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
	    c2_rd(c2_intr, C2_INTR_GRP2_ENABLE), c2_rd(c2_intr, C2_INTR_GRP1_STAT),
	    c2_rd(c2_intr, C2_INTR_GRP2_STAT), c2_rd(c2_pmu, C2_PMU_EVT_GRP2_EN));
}

#else
static inline uint64_t
c2_pmu_enter(__unused unsigned int cpu, __unused uint64_t now, __unused uint64_t pred)
{
	return c2_soc->power_state;
}

static inline void
c2_pmu_exit(__unused unsigned int cpu)
{
}
#endif /* STARLTE */

/* Per-core facts, checked once on the core itself (MIDR and MPIDR are the running core's). 0: all true. */
static uint32_t
c2_check_core(cpu_data_t *cdp, struct sweet_c2_cpu *c, unsigned int cpu)
{
	uint32_t why = 0;
#if !defined(STARLTE)
	(void)c;
	(void)cpu;
#endif
#if defined(STARLTE)
	uint64_t midr = __builtin_arm_rsr64("MIDR_EL1");
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	uint32_t impl = (uint32_t)(midr >> 24) & 0xff, part = (uint32_t)(midr >> 4) & 0xfff;
	if (cpu < 4) {
		/* Cortex-A55: Arm (0x41), part 0xD05; MPIDR Aff1 = core, MT set (SweetCPU.cpp, start.s) */
		if (impl != 0x41 || part != 0xd05 || (mpidr & 0x0100ffffULL) != (0x01000000ULL | ((uint64_t)cpu << 8)) ||
		    cdp->cpu_phys_id != (cpu << 8)) {
			why |= 1;
		}
	} else {
		/* Samsung M3: implementer 0x53, part 0x002 (MIDR 0x531f0020); MPIDR 0x100 + n, no MT; ADT reg 0x10100 + n */
		if (impl != 0x53 || part != 0x002 || (mpidr & 0x0100ffffULL) != (0x100ULL + cpu - 4) ||
		    cdp->cpu_phys_id != 0x10100u + cpu - 4) {
			why |= 1;
		}
	}
#endif
	if (cdp->cpu_reset_handler != c2_resume_pa) {
		why |= 2;
	}
#if defined(STARLTE)
	c->init_pmu_stat = c2_rd(c2_pmu, C2_PMU_STATUS(cpu));
	if ((c->init_pmu_stat & 0xfu) != 0xfu) {
		why |= 4;               /* the PMU does not show this core on: the register map is not what we think */
	}
	c->init_inform = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
	c->inform_after = c->init_inform;
	enum sws_inform_class ic = sws_classify_cpu_inform(c->init_inform);
	bool allow_psci_c2 = (c2_flags & C2_F_CLEAR_INFORM_C2STATE) != 0u;
	uint32_t bit = c2_bit(cpu);
	bool stale_bits = ((c2_rd(c2_intr, C2_INTR_GRP2_ENABLE) & bit) != 0u) ||
	    ((c2_rd(c2_pmu, C2_PMU_EVT_GRP2_EN) & bit) != 0u);
	if (ic == SWS_INFORM_CLEAN) {
		if (stale_bits && (c2_flags & (C2_F_NOPMU | C2_F_CHECKONLY)) == 0u && why == 0) {
			c2_pmu_exit(cpu);
			c->pmu_bits_cleared = 1;
		}
	} else if (!sws_cpu_inform_may_clear(c->init_inform, allow_psci_c2) ||
	    (c2_flags & C2_F_NOPMU) != 0u) {
		/* Unknown value (or 0x10000 without sweetc2flags&16, or NOPMU): refuse without writing. */
		why |= 8;
	} else if (why == 0) {
		c->inform_clear_tried = 1;
		if (ic == SWS_INFORM_PSCI_C2) {
			/* Opt-in clear for exact 0x10000: write ONLY CPU_INFORM(cpu)=0 first and verify readback.
			 * No write outside CPU_INFORM unless readback == 0 and active (non-CHECKONLY) c2 needs it. */
			c2_pmu_take();
			c2_wr(c2_pmu, C2_PMU_CPU_INFORM(cpu), 0u);
			__builtin_arm_dsb(DSB_SY);
			uint32_t after = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
			c2_pmu_give();
			c->inform_after = after;
			c2_event_force(cpu, 'I', (int64_t)c->init_inform);
			c2_event_force(cpu, 'K', (int64_t)after);
			if (after != 0u) {
				why |= 8;
			} else {
				c->inform_cleared = 1;
				if (stale_bits && (c2_flags & C2_F_CHECKONLY) == 0u) {
					c2_pmu_exit(cpu);
					c->pmu_bits_cleared = 1;
					after = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
					c->inform_after = after;
					if (after != 0u) {
						why |= 8;
					}
				}
			}
		} else {
			/* Valid Exynos power-mode hint (1..6) persisting in ALIVE PMU across warm reset. */
			c2_pmu_exit(cpu);
			uint32_t after = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
			c->inform_after = after;
			c2_event_force(cpu, 'I', (int64_t)c->init_inform);
			c2_event_force(cpu, 'K', (int64_t)after);
			if (after != 0u) {
				why |= 8;
			} else {
				c->inform_cleared = 1;
				if (stale_bits) {
					c->pmu_bits_cleared = 1;
				}
			}
		}
	}
#endif
	return why;
}

/* No timer of any kind on this core: the only wake-up it needs is an IPI. (timer_resync_deadlines' three sources.) */
static bool
c2_untimed(cpu_data_t *cdp)
{
	rtclock_timer_t *t = &cdp->rtclock_timer;
	if (!t->has_expired && t->deadline != 0 && t->deadline != EndOfAllTime) {
		return false;
	}
	if (cdp->idle_timer_deadline != 0) {
		return false;
	}
	processor_t p = PERCPU_GET_RELATIVE(processor, cpu_data, cdp);
	return running_timers_deadline(p) == EndOfAllTime;
}

/* whether this core goes off now; the checks that are this kernel's, then hakios.idle_down.h's rule */
static bool
c2_decide(cpu_data_t *cdp, struct sweet_c2_cpu *c, unsigned int cpu, uint64_t now, uint64_t pred, bool untimed)
{
	if (!os_atomic_load(&c2_armed, acquire) || !os_atomic_load(&sweet_c2_enable, relaxed)) {
		return false;
	}
	if (os_atomic_load(&c2_tripped, acquire) != 0u) {
		c->r_tripped++;
		return false;
	}
	if (!(c2_mask & (1u << cpu)) || c->disabled) {
		return false;
	}
	if (!c->checked) {
		c->refuse_why = c2_check_core(cdp, c, cpu);
		c->refused = c->refuse_why != 0;
		c->checked = 1;
		if (c->refused) {
			c2_event_force(cpu, 'X', c->refuse_why);
			if ((c->refuse_why & 8u) != 0u && !c->inform_clear_tried) {
				c2_event_force(cpu, 'I', (int64_t)c->init_inform);
			}
		}
	}
	if (c->refused) {
		return false;
	}
	if (c2_flags & C2_F_CHECKONLY) {
		if (c->events == 0) {
			c2_event(cpu, 'C', 0);  /* this core's self-check passed */
		}
		return false;
	}
	struct idle_down_ask ask = {
		.held = os_atomic_load(&c2_block_count, relaxed) != 0,
		.has_timer = !untimed,
		.only_without = (c2_flags & C2_F_UNTIMED) != 0,
		.times = c->entries,
		.tries = c2_max,
		.now = now,
		.next = pred,
		.last_idle = (c2_flags & C2_F_NOHISTORY) ? IDLE_DOWN_NEVER : c->last_idle_abs,
		.stay = c2_lat[c2_kind[cpu]].residency_abs,
		.not_before = c->backoff_until_abs,
	};
	switch (idle_down_decide(&ask)) {
	case IDLE_DOWN_OFF:     return true;
	case IDLE_DOWN_HELD:    c->r_block++; break;
	case IDLE_DOWN_LIMIT:   c->r_limit++; break;
	case IDLE_DOWN_TIMED:   c->r_timed++; break;
	case IDLE_DOWN_SHORT:   c->r_short++; break;
	case IDLE_DOWN_HISTORY: c->r_history++; break;
	case IDLE_DOWN_BACKOFF: c->r_backoff++; break;
	}
	return false;
}

/* core 0, cross-call from a core going down with a timer pending */
static void
c2_bc_arm(void *arg)
{
	unsigned int cpu = (unsigned int)((uintptr_t)arg - 1);
	struct sweet_c2_cpu *c = &c2_cpu[cpu];
	uint64_t gen = os_atomic_load(&c->gen, acquire);
	if (os_atomic_load(&c->state, acquire) == C2_IN) {
		c->bc_arms++;
		timer_call_enter1(&c->bc_call, (timer_call_param_t)gen, c->bc_deadline,
		    TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
	}
}

/* core 0, at that core's timer less its exit latency: wake it with an IPI */
static void
c2_bc_fire(timer_call_param_t p0, timer_call_param_t p1)
{
	unsigned int cpu = (unsigned int)(uintptr_t)p0;
	struct sweet_c2_cpu *c = &c2_cpu[cpu];
	if (os_atomic_load(&c->state, acquire) == C2_IN && os_atomic_load(&c->gen, acquire) == (uint64_t)p1) {
		c->bc_fires++;
		cpu_signal(cpu_datap((int)cpu), SIGPnop, NULL, NULL);
	}
}

/* Returns true when the core slept (PSCI returned); false when nothing was done and the caller should WFI. */
static bool
c2_enter(cpu_data_t *cdp, struct sweet_c2_cpu *c, unsigned int cpu, uint64_t now, bool untimed)
{
	const struct c2_lat *l = &c2_lat[c2_kind[cpu]];
	if (!untimed) {
		c->bc_deadline = idle_down_wake_at(now, cdp->rtcPop, l->exit_abs + c2_margin_abs);
	}
	c->timed = !untimed;
	c->enter_abs = now;
	os_atomic_inc(&c->gen, release);
	os_atomic_store(&c->state, C2_IN, release);
	if (!untimed) {
		cpu_data_t *keeper = cpu_datap(0);
		if ((os_atomic_load(&keeper->cpu_signal, relaxed) & (SIGPxcall | SIGPdisabled)) != 0 ||
		    cpu_signal(keeper, SIGPxcall, (void *)c2_bc_arm, (void *)(uintptr_t)(cpu + 1)) != KERN_SUCCESS) {
			os_atomic_store(&c->state, C2_OUT, release);
			os_atomic_inc(&c->gen, release);
			c->bc_busy++;
			return false;
		}
	}
	c->in_cpd = 0;
	uint64_t pred = untimed ? UINT64_MAX : (cdp->rtcPop > now ? cdp->rtcPop - now : 0);
	uint64_t pstate = c2_pmu_enter(cpu, now, pred);
	c->entries++;
	/* The reset path reads this core's cpu_data with the MMU and caches off (reset_vector: cpu_phys_id,
	 * cpu_reset_handler; start_cpu: the stack tops): it must be in memory, not only in a cache. */
	CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(*cdp));
	CleanPoC_DcacheRegion_Force((vm_offset_t)c, sizeof(*c));
	if (c->entries <= 4) {
		c2_event(cpu, 'E', (int64_t)(untimed ? -1 : (int64_t)c2_us(cdp->rtcPop - now)));
	}
	__builtin_arm_dsb(DSB_SY);

	struct c2_smc_res res;
	c2_psci_ex(C2_PSCI_CPU_SUSPEND, pstate, c2_entry_pa, 0, &res);

	/* Returned: the core did not lose power (a wake-up was already pending), or the firmware refused.
	 * Snapshot PMU/INTR state BEFORE c2_pmu_exit() clears CPU_INFORM and GRP2 bits. */
	uint64_t t = mach_absolute_time();
	bool was_cpd = c->in_cpd != 0;
	struct c2_ret_snap snap = { 0 };
	snap.x0 = res.x0;
	snap.x1 = res.x1;
	snap.x2 = res.x2;
	snap.x3 = res.x3;
	snap.us = c2_us(t - now);
	snap.entry_no = c->entries;
	snap.pstate = (uint32_t)pstate;
	snap.cpu = (uint8_t)cpu;
	snap.valid = 1;
#if defined(STARLTE)
	if (c2_pmu != 0) {
		snap.pre_inform = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
		snap.pmu_stat = c2_rd(c2_pmu, C2_PMU_STATUS(cpu));
		snap.cl1_stat = c2_rd(c2_pmu, SWS_PMU_CL1_NONCPU_STAT);
		snap.eg2 = c2_rd(c2_pmu, C2_PMU_EVT_GRP2_EN);
	}
	if (c2_intr != 0) {
		snap.g2en = c2_rd(c2_intr, C2_INTR_GRP2_ENABLE);
		snap.g1st = c2_rd(c2_intr, C2_INTR_GRP1_STAT);
		snap.g2st = c2_rd(c2_intr, C2_INTR_GRP2_STAT);
	}
	c->ret_pre_inform_last = snap.pre_inform;
	uint32_t expected_inf = was_cpd ? SWS_CPU_INFORM_CPD : SWS_CPU_INFORM_C2;
	if ((c2_flags & C2_F_NOPMU) == 0u && snap.pre_inform != expected_inf) {
		c->ret_pre_inform_non1++;
	}
	enum sws_psci_rc_class rcc = sws_classify_psci_suspend_rc(res.x0);
	snap.rc_class = (uint8_t)rcc;
#else
	snap.rc_class = (res.x0 == 0ULL) ? 0 : 1;
#endif
	c->in_cpd = 0;
	c2_pmu_exit(cpu);
	os_atomic_store(&c->state, C2_OUT, release);
	os_atomic_inc(&c->gen, release);
	if (!untimed) {
		timer_call_cancel(&c->bc_call);
	}
	int64_t rc = (int64_t)(int32_t)res.x0;
#if defined(STARLTE)
	bool core_alive = (c2_pmu == 0 || (snap.pmu_stat & 0xfu) == 0xfu);
	enum sws_c2_ret_class rcls = sws_classify_c2_return(res.x0, snap.us, core_alive);
#else
	int rcls = (res.x0 == 0ULL) ? 0 : 2;
#endif
	if (rcls == 0) {
		snap.kind = 'P';
		c->returns++;
		if (!c->ret_ok_snap.valid) {
			c->ret_ok_snap = snap;
			if (c->ret_ok_logged < 2) {
				c->ret_ok_logged++;
				c2_ret_push(&snap);
			}
		}
#if defined(STARLTE)
		if (was_cpd) {
			c2_cpd_returns++;
		}
#else
		(void)was_cpd;
#endif
		c->consecutive_fails = 0;
		c->consecutive_denied = 0;
		c->backoff_until_abs = 0;
		c2_event(cpu, 'P', (int64_t)snap.us);
		return true;
	}
#if defined(STARLTE)
	if (rcls == SWS_C2_RET_DENIED) {
		snap.kind = 'D';
		c->denied++;
		c->consecutive_fails = 0;
		if ((res.x0 >> 32) != 0ULL) {
			c->ret_hi32_nz++;
		}
		if (rcc == SWS_PSCI_RC_NON_PSCI) {
			c->non_psci_fails++;
		}
		if (was_cpd) {
			c2_cpd_denied++;
		}
		c->deny_snap = snap;
		uint32_t bo_ms = sws_c2_denied_backoff_ms(++c->consecutive_denied);
		uint64_t bo_abs = 0;
		nanoseconds_to_absolutetime((uint64_t)bo_ms * NSEC_PER_MSEC, &bo_abs);
		c->backoff_until_abs = t + bo_abs;
		if (c->ret_deny_logged < 4) {
			c->ret_deny_logged++;
			c2_ret_push(&snap);
		}
		c2_event(cpu, 'D', rc);
		return false;           /* fall back to __builtin_arm_wfi() for this idle period */
	}
#endif
	snap.kind = 'F';
	c->fails++;
	if ((res.x0 >> 32) != 0ULL) {
		c->ret_hi32_nz++;
	}
#if defined(STARLTE)
	if (rcc == SWS_PSCI_RC_NON_PSCI) {
		c->non_psci_fails++;
	}
	if (was_cpd) {
		c2_cpd_fails++;
	}
#endif
	c->last_err = rc;
	c->fail_snap = snap;
	if (c->ret_fail_logged < 4) {
		c->ret_fail_logged++;
		c2_ret_push(&snap);
	}
	c2_event(cpu, 'F', rc);
	if (++c->consecutive_fails >= C2_MAX_FAILS) {
		c->disabled = 1;
	}
	return false;                   /* fall back to __builtin_arm_wfi() on real failure too */
}

void
sweet_c2_idle(cpu_data_t *cdp)
{
	unsigned int cpu = cdp->cpu_number;
	if (cpu >= C2_NCPU) {
		__builtin_arm_wfi();
		return;
	}
	struct sweet_c2_cpu *c = &c2_cpu[cpu];
	uint64_t now = mach_absolute_time();
	bool untimed = c2_untimed(cdp);
	uint64_t pop = cdp->rtcPop;
	uint64_t pred = untimed ? UINT64_MAX : (pop > now ? pop - now : 0);
	const struct c2_lat *l = &c2_lat[c2_kind[cpu]];
	bool would = cpu != 0 && idle_down_worth(pred, c->last_idle_abs, l->residency_abs);

	c->idle_start_abs = now;
	if (c2_dry) {
		c->idles++;
		c->pred_hist[c2_bucket(pred, untimed)]++;
		if (would) {
			c->would++;
		}
	}

	bool slept = false;
	if (c2_decide(cdp, c, cpu, now, pred, untimed)) {
		slept = c2_enter(cdp, c, cpu, now, untimed);     /* does not come back here if the core lost power */
	}
	if (!slept) {
		__builtin_arm_wfi();
	}

	uint64_t d = mach_absolute_time() - now;
	c->last_idle_abs = d;
	if (c2_dry) {
		c->idle_abs += d;
		c->act_hist[c2_bucket(d, false)]++;
		if (would) {
			c->would_abs += d;
			if (d < l->residency_abs) {
				c->would_short++;
			}
		}
	}
}

void
sweet_c2_resume(cpu_data_t *cdp)
{
	unsigned int cpu = cdp->cpu_number;
	uint64_t now = mach_absolute_time();
	if (cpu >= C2_NCPU) {
		return;
	}
	struct sweet_c2_cpu *c = &c2_cpu[cpu];
	bool ours = os_atomic_load(&c->state, acquire) == C2_IN;

	if (ours) {
#if defined(STARLTE)
		if (c2_pmu != 0) {
			/* Read CPU_INFORM BEFORE c2_pmu_exit() zeroes it to prove whether EL3 writes 0x10000 during c2. */
			uint32_t pre_inf = c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu));
			if (c->resumes == 0) {
				c->res_pre_inform_first = pre_inf;
				c2_event_force(cpu, 'M', (int64_t)pre_inf);
			} else if (pre_inf != c->res_pre_inform_last && c->res_pre_inform_changes < 4) {
				c->res_pre_inform_changes++;
				c2_event_force(cpu, 'M', (int64_t)pre_inf);
			}
			c->res_pre_inform_last = pre_inf;
			if (pre_inf == SWS_CPU_INFORM_PSCI_C2) {
				c->res_pre_inform_c2state++;
			}
		}
		if (c->in_cpd != 0) {
			c2_cpd_resumes++;
		}
#endif
		c->in_cpd = 0;
		c2_pmu_exit(cpu);
		bool was_stuck = (os_atomic_load(&c->wd_state, acquire) == C2_WD_STUCK);
		os_atomic_store(&c->wd_state, C2_WD_IDLE, release);
		os_atomic_store(&c->state, C2_OUT, release);
		os_atomic_inc(&c->gen, release);
		if (c->timed) {
			timer_call_cancel(&c->bc_call);
		}
		c->resumes++;
		c->consecutive_fails = 0;
		c->consecutive_denied = 0;
		c->backoff_until_abs = 0;
		c->asleep_abs += now - c->enter_abs;
		c->last_idle_abs = now - c->idle_start_abs;
		if (was_stuck) {
			c->wd_recovered++;
			os_atomic_inc(&c2_wd_recover_ok_total, relaxed);
			c2_event_force(cpu, 'W', (int64_t)(c2_us(now - c->enter_abs) / 1000));
		}
		if (c2_dry) {
			const struct c2_lat *l = &c2_lat[c2_kind[cpu]];
			c->idle_abs += c->last_idle_abs;
			c->act_hist[c2_bucket(c->last_idle_abs, false)]++;
			/* an entry was a "would" by construction unless sweetc2flags lifted the history guard */
			if (c->last_idle_abs < l->residency_abs) {
				c->would_short++;
			}
			c->would_abs += c->last_idle_abs;
		}
		c2_event(cpu, 'R', (int64_t)c2_us(now - c->enter_abs));
	} else {
		c->unexpected++;
		c2_event(cpu, 'U', 0);
	}

	/* The GIC: on STARLTE the GIC-400's CPU interface is outside the core, so its state should have survived;
	 * count the resumes where it did not, then set it up as a cold start does (pe_init_fiq is per-core and
	 * idempotent). On FRANKEL (GICv3) the CPU interface is the core's system registers and is always lost. */
#if defined(STARLTE)
	uint32_t lost = a5xelte_gic_cpu_lost();
	if (lost != 0) {
		c->gic_lost++;
		c2_event(cpu, 'G', lost);
	}
#endif
	pe_init_fiq();

	/* The timer: fiq_context_init() has enabled CNTV again with an unknown compare value; program the pending
	 * deadline (rtcPop) as cpu_idle() does after its WFI. A deadline already past fires at once. */
	ClearIdlePop(FALSE);
}

void
sweet_c2_block(int on)
{
	if (on) {
		os_atomic_inc(&c2_block_count, relaxed);
	} else {
		os_atomic_dec(&c2_block_count, relaxed);
	}
}

size_t
sweet_c2_format(char *buf, size_t len)
{
	size_t n = 0;
	if (len == 0) {
		return 0;
	}
	buf[0] = 0;
	n += (size_t)scnprintf(buf + n, len - n,
	    "mode %u mask 0x%x flags %u max %u armed %u enable %u tripped %u block %u dry %u psci %lld "
	    "wd(probes %llu stuck %llu rec %llu/%llu)\n",
	    c2_mode, c2_mask, c2_flags, c2_max, c2_armed, sweet_c2_enable, os_atomic_load(&c2_tripped, relaxed),
	    c2_block_count, c2_dry, c2_psci_version, c2_wd_probes_total, c2_stuck_total,
	    os_atomic_load(&c2_wd_recover_ok_total, relaxed), c2_wd_recover_attempts_total);
#if defined(STARLTE)
	if (c2_cpd_on != 0u && n < len) {
		uint32_t cl1 = c2_pmu != 0 ? (c2_rd(c2_pmu, SWS_PMU_CL1_NONCPU_STAT) & 0xfu) : 0u;
		n += (size_t)scnprintf(buf + n, len - n,
		    "cpd on %u entries %llu resumes %llu returns %llu denied %llu fails %llu cl1_noncpu 0x%x\n",
		    c2_cpd_on, c2_cpd_entries, c2_cpd_resumes, c2_cpd_returns, c2_cpd_denied, c2_cpd_fails, cl1);
		if (n < len) {
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpd rej: sib %llu (c4=%llu c5=%llu c6=%llu c7=%llu) short %llu sib_short %llu active %llu\n",
			    c2_cpd_r_sib, c2_cpd_blk_cpu[0], c2_cpd_blk_cpu[1], c2_cpd_blk_cpu[2], c2_cpd_blk_cpu[3],
			    c2_cpd_r_short, c2_cpd_r_sib_short, c2_cpd_r_active);
		}
	}
#endif
	for (unsigned int cpu = 0; cpu < C2_NCPU && n + 1 < len; cpu++) {
		struct sweet_c2_cpu *c = &c2_cpu[cpu];
		if (c->entries + c->unexpected + c->idles + (uint64_t)c->checked + (uint64_t)c->refused +
		    (uint64_t)c->inform_cleared + c->stuck == 0) {
			continue;
		}
		/* Keep every line well under 256 bytes so the serial/USB console never drops newlines. */
		n += (size_t)scnprintf(buf + n, len - n,
		    "cpu%u %s: in %llu back-by-reset %llu psci-returned %llu denied %llu failed %llu (last %lld) stuck %llu wd-rec %llu%s, "
		    "asleep %llu ms\n",
		    cpu, c2_soc->kinds[c2_kind[cpu]].name, c->entries, c->resumes, c->returns, c->denied, c->fails, c->last_err,
		    c->stuck, c->wd_recovered, c->disabled ? " DISABLED" : "", c2_us(c->asleep_abs) / 1000);
		char inf_tag[32];
		if (c->inform_cleared) {
			scnprintf(inf_tag, sizeof(inf_tag), "->0x%x%s", c->inform_after,
			    c->pmu_bits_cleared ? "+pmu" : "");
		} else if (c->inform_clear_tried) {
			scnprintf(inf_tag, sizeof(inf_tag), "->0x%x(FAIL)", c->inform_after);
		} else if (c->pmu_bits_cleared) {
			scnprintf(inf_tag, sizeof(inf_tag), "+pmu");
		} else {
			inf_tag[0] = 0;
		}
		n += (size_t)scnprintf(buf + n, len - n,
		    "cpu%u aux: core0 %llu/%llu/%llu gic-lost %llu unexp %llu inf 0x%x%s; refused%s%s "
		    "short %llu hist %llu timed %llu blk %llu lim %llu boff %llu trip %llu\n",
		    cpu, c->bc_arms, c->bc_fires, c->bc_busy, c->gic_lost, c->unexpected, c->init_inform, inf_tag,
		    c->refused ? " BY SELF-CHECK" : "",
		    c->refused ? (c->refuse_why & 1 ? " (ids)" : c->refuse_why & 2 ? " (reset handler)" :
		    c->refuse_why & 4 ? " (pmu status)" : " (cpu inform)") : "",
		    c->r_short, c->r_history, c->r_timed, c->r_block, c->r_limit, c->r_backoff, c->r_tripped);
#if defined(STARLTE)
		if (c->resumes + c->returns + c->denied + c->fails > 0 && n < len) {
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpu%u inf-pre: res 0x%x/0x%x(c2s=%llu) ret 0x%x(non1=%llu) hi32=%llu nonpsci=%llu\n",
			    cpu, c->res_pre_inform_first, c->res_pre_inform_last, c->res_pre_inform_c2state,
			    c->ret_pre_inform_last, c->ret_pre_inform_non1, c->ret_hi32_nz, c->non_psci_fails);
		}
#endif
		if (c->deny_snap.valid && n < len) {
			const struct c2_ret_snap *ds = &c->deny_snap;
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpu%u deny-last: #%llu %s us=%llu ps=0x%x x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
			    cpu, ds->entry_no, c2_rc_class_name(ds->rc_class), ds->us, ds->pstate,
			    ds->x0, ds->x1, ds->x2, ds->x3);
#if defined(STARLTE)
			if (n < len) {
				n += (size_t)scnprintf(buf + n, len - n,
				    "cpu%u deny-pmu: pre_inf=0x%x stat=0x%x cl1=0x%x g2en=0x%x g1st=0x%x g2st=0x%x eg2=0x%x\n",
				    cpu, ds->pre_inform, ds->pmu_stat, ds->cl1_stat, ds->g2en, ds->g1st, ds->g2st, ds->eg2);
			}
#endif
		}
		if (c->fail_snap.valid && n < len) {
			const struct c2_ret_snap *fs = &c->fail_snap;
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpu%u fail-last: #%llu %s us=%llu ps=0x%x x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
			    cpu, fs->entry_no, c2_rc_class_name(fs->rc_class), fs->us, fs->pstate,
			    fs->x0, fs->x1, fs->x2, fs->x3);
#if defined(STARLTE)
			if (n < len) {
				n += (size_t)scnprintf(buf + n, len - n,
				    "cpu%u fail-pmu: pre_inf=0x%x stat=0x%x cl1=0x%x g2en=0x%x g1st=0x%x g2st=0x%x eg2=0x%x\n",
				    cpu, fs->pre_inform, fs->pmu_stat, fs->cl1_stat, fs->g2en, fs->g1st, fs->g2st, fs->eg2);
			}
#endif
		}
		if (c->ret_ok_snap.valid && n < len) {
			const struct c2_ret_snap *os = &c->ret_ok_snap;
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpu%u ok-first: #%llu us=%llu ps=0x%x x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx pre_inf=0x%x stat=0x%x\n",
			    cpu, os->entry_no, os->us, os->pstate, os->x0, os->x1, os->x2, os->x3,
			    os->pre_inform, os->pmu_stat);
		}
		if (c2_dry && n < len) {
			const uint64_t *p = c->pred_hist, *a = c->act_hist;
			n += (size_t)scnprintf(buf + n, len - n,
			    "cpu%u dry: idle %llu x %llu ms; pred %llu %llu %llu %llu %llu %llu %llu; "
			    "act %llu %llu %llu %llu %llu %llu; would %llu (%llu ms, early %llu)\n",
			    cpu, c->idles, c2_us(c->idle_abs) / 1000, p[0], p[1], p[2], p[3], p[4], p[5], p[6],
			    a[0], a[1], a[2], a[3], a[4], a[5], c->would, c2_us(c->would_abs) / 1000, c->would_short);
		}
	}
	return n;
}

/* The global facts stage one depends on. 0: all true; otherwise a reason, printed. */
static const char *
c2_check_system(void)
{
	const ml_topology_info_t *topo = ml_get_topology_info();
	if (topo->boot_cpu == NULL || topo->boot_cpu->cpu_id != 0) {
		return "the boot core is not logical 0 (core 0 is the one that wakes the others)";
	}
#if defined(STARLTE)
	if (topo->boot_cpu->phys_id != 0) {
		return "the boot core is not MPIDR 0";
	}
#endif
	if (topo->num_cpus < 2 || topo->num_cpus > C2_NCPU) {
		return "fewer than two cores, or more than eight";
	}
	for (unsigned int i = 0; i < topo->num_cpus; i++) {
#if defined(STARLTE)
		if (sweet_m3off_is_off(i)) {
			continue;
		}
#endif
		cpu_data_t *cdp = cpu_datap((int)i);
		if (cdp == NULL || (os_atomic_load(&cdp->cpu_signal, relaxed) & SIGPdisabled)) {
			return "a core is not running (cpus= did not start it, or it is not up yet)";
		}
	}
	c2_raw_entry_pa = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	c2_resume_pa = ml_static_vtop((vm_offset_t)&resume_idle_cpu);
	if (c2_raw_entry_pa == 0 || c2_resume_pa == 0) {
		return "no physical address for sweet_secondary_entry or resume_idle_cpu";
	}
#if defined(STARLTE)
	c2_entry_pa = c2_prepare_trampoline(c2_raw_entry_pa);
	if (c2_entry_pa == 0) {
		return "cannot set up 32-bit bank-0 trampoline for sweet_secondary_entry";
	}
#else
	c2_entry_pa = c2_raw_entry_pa;
#endif
	if ((__builtin_arm_rsr64("CurrentEL") >> 2) != 1) {
		return "not at EL1";
	}
	/* PSCI 0.1 (the S9's device tree: function numbers from /psci, no PSCI_VERSION) answers NOT_SUPPORTED (-1);
	 * 0.2 and later answer their version. From 1.0, PSCI_FEATURES says in which format CPU_SUSPEND takes its power_state. */
	c2_psci_version = c2_psci(C2_PSCI_VERSION, 0, 0, 0);
	const char *bad = idle_down_refuse(c2_soc, c2_psci_version,
	    c2_psci_version >= 0x10000 ? c2_psci(C2_PSCI_FEATURES, C2_PSCI_CPU_SUSPEND, 0, 0) : 0);
	if (bad != NULL) {
		return bad;
	}
#if defined(STARLTE)
	c2_pmu = ml_io_map(C2_PMU_PA, C2_PMU_SIZE);
	c2_intr = ml_io_map(C2_INTR_PA, C2_INTR_SIZE);
	if (c2_pmu == 0 || c2_intr == 0) {
		return "cannot map the PMU";
	}
	c2_pmu_snapshot();
	if (c2_cpd_on != 0u) {
		c2_apm_mbox = ml_io_map(SWS_APM_MBOX_PA, SWS_APM_MBOX_SIZE);
		if (c2_apm_mbox == 0) {
			return "cannot map APM mailbox for CPD";
		}
	}
	for (unsigned int i = 0; i < topo->num_cpus; i++) {
		if (sweet_m3off_is_off(i)) {
			continue;
		}
		if ((c2_rd(c2_pmu, C2_PMU_STATUS(i)) & 0xf) != 0xf) {
			return "the PMU does not show every running core on (CLUSTERn_CPUm_STATUS)";
		}
	}
#endif
	return NULL;
}

static void
c2_print(void)
{
	static char buf[8192];
	size_t n = sweet_c2_format(buf, sizeof(buf));
	buf[n < sizeof(buf) ? n : sizeof(buf) - 1] = 0;
	char *line = buf;
	while (*line) {
		char *e = line;
		while (*e && *e != '\n') {
			e++;
		}
		char was = *e;
		*e = 0;
		printf(C2_NAME ": %s\n", line);
		if (!was) {
			break;
		}
		line = e + 1;
	}
	uint32_t total = os_atomic_load(&c2_ring_n, relaxed);
	if (total > C2_RING) {
		total = C2_RING;
	}
	for (; c2_ring_printed < total; c2_ring_printed++) {
		struct c2_event *ev = &c2_ring[c2_ring_printed];
		printf(C2_NAME ": event cpu%u %c %lld\n", ev->cpu, ev->kind, ev->value);
		if (ev->kind == 'K' && ev->cpu < C2_NCPU) {
			printf(C2_NAME ": cpu%u CPU_INFORM clear 0x%x -> 0x%llx (%s)\n", ev->cpu,
			    c2_cpu[ev->cpu].init_inform, (unsigned long long)ev->value,
			    ev->value == 0 ? "ok" : "FAILED");
		}
	}
	uint32_t rtotal = os_atomic_load(&c2_ret_ring_n, relaxed);
	if (rtotal > C2_RET_RING) {
		rtotal = C2_RET_RING;
	}
	for (; c2_ret_ring_printed < rtotal; c2_ret_ring_printed++) {
		struct c2_ret_snap *rs = &c2_ret_ring[c2_ret_ring_printed];
		if (os_atomic_load(&rs->valid, acquire) == 0) {
			break;
		}
		printf(C2_NAME ": ret cpu%u %c(%s) #%llu us=%llu ps=0x%x x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
		    rs->cpu, rs->kind, c2_rc_class_name(rs->rc_class), rs->entry_no, rs->us, rs->pstate,
		    rs->x0, rs->x1, rs->x2, rs->x3);
#if defined(STARLTE)
		printf(C2_NAME ": ret cpu%u pmu: pre_inf=0x%x stat=0x%x cl1=0x%x g2en=0x%x g1st=0x%x g2st=0x%x eg2=0x%x\n",
		    rs->cpu, rs->pre_inform, rs->pmu_stat, rs->cl1_stat, rs->g2en, rs->g1st, rs->g2st, rs->eg2);
#endif
	}
}

static void
c2_sleep_ms(uint32_t ms)
{
	assert_wait_timeout((event_t)&c2_delay, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Bounded residency watchdog run on c2_thread (another core): probes overdue c2 cores with SIGPnop, trips global
 * c2 disable if the core does not return within C2_WD_STUCK_GRACE_MS, and attempts safe PSCI CPU_ON recovery ONLY
 * when hardware PMU_STATUS confirms the core is powered off. Returns true when an urgent log flush is warranted. */
static bool
c2_watchdog_tick(void)
{
	bool urgent = false;
	uint64_t now = mach_absolute_time();

	for (unsigned int cpu = 1; cpu < C2_NCPU; cpu++) {
		if ((c2_mask & (1u << cpu)) == 0u) {
			continue;
		}
		struct sweet_c2_cpu *c = &c2_cpu[cpu];
		if (os_atomic_load(&c->state, acquire) != C2_IN) {
			if (os_atomic_load(&c->wd_state, acquire) != C2_WD_IDLE) {
				os_atomic_store(&c->wd_state, C2_WD_IDLE, release);
			}
			continue;
		}
		uint64_t gen1 = os_atomic_load(&c->gen, acquire);
		uint64_t enter = c->enter_abs;
		uint8_t timed = c->timed;
		uint64_t bc_dl = c->bc_deadline;
		if (os_atomic_load(&c->state, acquire) != C2_IN || os_atomic_load(&c->gen, acquire) != gen1) {
			continue;
		}
		uint32_t wst = os_atomic_load(&c->wd_state, acquire);
		if (wst != C2_WD_IDLE && c->wd_probe_gen != gen1) {
			os_atomic_store(&c->wd_state, C2_WD_IDLE, release);
			wst = C2_WD_IDLE;
		}
		if (wst == C2_WD_IDLE) {
			uint64_t probe_at = timed ? (bc_dl + c2_wd_timed_grace_abs) : (enter + c2_wd_untimed_abs);
			if (now < probe_at) {
				continue;
			}
#if defined(STARLTE)
			c->wd_pmu_before = c2_pmu != 0 ? c2_rd(c2_pmu, C2_PMU_STATUS(cpu)) : 0xffffffffu;
#else
			c->wd_pmu_before = 0u;
#endif
			c->wd_probe_gen = gen1;
			c->wd_probe_abs = now;
			c->wd_probe_retried = 0;
			c->wd_probes++;
			c2_wd_probes_total++;
			os_atomic_store(&c->wd_state, C2_WD_PROBING, release);
			cpu_signal(cpu_datap((int)cpu), SIGPnop, NULL, NULL);
			if (c2_wd_probes_total <= 8) {
				printf(C2_NAME ": watchdog probing cpu%u (%s, asleep %llu ms, pmu_before=0x%x) with SIGPnop\n",
				    cpu, timed ? "timed" : "untimed", c2_us(now - enter) / 1000, c->wd_pmu_before);
			}
		} else if (wst == C2_WD_PROBING) {
			if (!c->wd_probe_retried && now >= c->wd_probe_abs + (c2_wd_stuck_grace_abs / 2)) {
				c->wd_probe_retried = 1;
				cpu_signal(cpu_datap((int)cpu), SIGPnop, NULL, NULL);
			}
			if (now < c->wd_probe_abs + c2_wd_stuck_grace_abs) {
				continue;
			}
			if (os_atomic_load(&c->state, acquire) != C2_IN || os_atomic_load(&c->gen, acquire) != gen1) {
				continue;
			}
			os_atomic_store(&c->wd_state, C2_WD_STUCK, release);
			c->stuck++;
			c2_stuck_total++;
			c->disabled = 1;
			os_atomic_store(&c2_tripped, 1, release);
			os_atomic_store(&sweet_c2_enable, 0, release);
			urgent = true;
			uint64_t asleep_ms = c2_us(now - enter) / 1000;
			c2_event_force(cpu, 'S', (int64_t)asleep_ms);
#if defined(STARLTE)
			uint32_t pmu_after = c2_pmu != 0 ? c2_rd(c2_pmu, C2_PMU_STATUS(cpu)) : 0xffffffffu;
			uint32_t inf = c2_pmu != 0 ? c2_rd(c2_pmu, C2_PMU_CPU_INFORM(cpu)) : 0xffffffffu;
			uint32_t g2en = c2_intr != 0 ? c2_rd(c2_intr, C2_INTR_GRP2_ENABLE) : 0xffffffffu;
			uint32_t g2st = c2_intr != 0 ? c2_rd(c2_intr, C2_INTR_GRP2_STAT) : 0xffffffffu;
			uint32_t eg2 = c2_pmu != 0 ? c2_rd(c2_pmu, C2_PMU_EVT_GRP2_EN) : 0xffffffffu;
			c->wd_pmu_after = pmu_after;
			printf(C2_NAME ": OVERDUE/STUCK cpu%u (%s, asleep %llu ms, gen %llu) -- disabling c2 globally\n",
			    cpu, timed ? "timed" : "untimed", asleep_ms, gen1);
			printf(C2_NAME ": OVERDUE/STUCK cpu%u pmu: before=0x%x after=0x%x inform=0x%x grp2_en=0x%x grp2_st=0x%x evt_grp2=0x%x\n",
			    cpu, c->wd_pmu_before, pmu_after, inf, g2en, g2st, eg2);
			if ((pmu_after & 0xfu) == 0u && os_atomic_load(&c->state, acquire) == C2_IN &&
			    os_atomic_load(&c->gen, acquire) == gen1) {
				uint64_t ent = c2_prepare_trampoline(c2_raw_entry_pa);
				if (ent != 0ULL) {
					cpu_data_t *tcdp = cpu_datap((int)cpu);
					CleanPoC_DcacheRegion_Force((vm_offset_t)tcdp, sizeof(*tcdp));
					CleanPoC_DcacheRegion_Force((vm_offset_t)c, sizeof(*c));
					__builtin_arm_dsb(DSB_SY);
					if (cpu >= SWS_M3_FIRST) {
						c2_m3_pmu_defaults();
					}
					uint64_t target = cpu < 4 ? (uint64_t)cpu : (0x100ULL + (uint64_t)(cpu - 4));
					c->wd_recover_attempts++;
					c2_wd_recover_attempts_total++;
					int64_t rc = c2_psci(SWS_PSCI_CPU_ON, target, ent, 0);
					c->wd_cpu_on_rc = rc;
					printf(C2_NAME ": watchdog recovery cpu%u: PMU off (0x%x), PSCI CPU_ON(target=0x%llx "
					    "entry=0x%llx) rc=%lld\n", cpu, pmu_after, target, ent, rc);
				}
			} else {
				printf(C2_NAME ": watchdog recovery cpu%u skipped: PMU status 0x%x != 0 (core still on)\n",
				    cpu, pmu_after);
			}
#else
			printf(C2_NAME ": OVERDUE/STUCK cpu%u (%s, asleep %llu ms, gen %llu) -- disabling c2 globally\n",
			    cpu, timed ? "timed" : "untimed", asleep_ms, gen1);
#endif
		}
	}
	return urgent;
}

__attribute__((noreturn)) static void
c2_thread(__unused void *arg, __unused wait_result_t wr)
{
	if (c2_mode != 0) {
		if (c2_delay != 0u) {
			c2_sleep_ms(c2_delay * 1000u);
		}
		const char *bad = c2_check_system();
		if (bad != NULL) {
			printf(C2_NAME ": NOT armed: %s\n", bad);
		} else {
			for (unsigned int i = 0; i < C2_NCPU; i++) {
				timer_call_setup(&c2_cpu[i].bc_call, c2_bc_fire, (timer_call_param_t)(uintptr_t)i);
			}
			/* every core's cpu_data, once, to memory (its reset handler was set to resume_idle_cpu after the
			 * cold start had cleaned it); each entry cleans its own again */
			unsigned int ncpus = ml_get_topology_info()->num_cpus;
			for (unsigned int i = 0; i < ncpus; i++) {
				CleanPoC_DcacheRegion_Force((vm_offset_t)cpu_datap((int)i), sizeof(cpu_data_t));
			}
			__builtin_arm_dsb(DSB_SY);
			os_atomic_store(&c2_armed, 1, release);
			printf(C2_NAME ": armed: sweetc2=%u mask 0x%x flags %u max %u; PSCI_VERSION %lld; CPU_SUSPEND 0x%llx power_state 0x%x\n",
			    c2_mode, c2_mask, c2_flags, c2_max, c2_psci_version, C2_PSCI_CPU_SUSPEND, c2_soc->power_state);
			printf(C2_NAME ": armed-cfg: entry 0x%llx (-> 0x%llx, resume_idle_cpu 0x%llx); wd %u/%u/%u ms\n",
			    c2_entry_pa, c2_raw_entry_pa, c2_resume_pa, C2_WD_UNTIMED_MS, C2_WD_TIMED_GRACE_MS, C2_WD_STUCK_GRACE_MS);
			for (unsigned int k = 0; k < c2_soc->nkinds; k++) {
				const struct idle_down_kind *kind = &c2_soc->kinds[k];
				printf(C2_NAME ": armed-cfg: %s cores enter/leave/stay %u/%u/%u us\n",
				    kind->name, kind->enter_us, kind->leave_us, kind->stay_us);
			}
			/* Nudge allowed cores out of long WFI so per-core self-checks run promptly after arming. */
			for (unsigned int i = 1; i < ncpus && i < C2_NCPU; i++) {
				if ((c2_mask & (1u << i)) == 0u) {
					continue;
				}
#if defined(STARLTE)
				if (sweet_m3off_is_off(i)) {
					continue;
				}
#endif
				cpu_data_t *cdp = cpu_datap((int)i);
				if (cdp != NULL && (os_atomic_load(&cdp->cpu_signal, relaxed) & SIGPdisabled) == 0) {
					cpu_signal(cdp, SIGPnop, NULL, NULL);
				}
			}
		}
	}
	if (c2_log == 0 && os_atomic_load(&c2_armed, acquire) == 0u) {
		thread_terminate(current_thread());
	}
	uint32_t elapsed_ms = 0;
	for (;;) {
		if (os_atomic_load(&c2_armed, acquire) != 0u) {
			c2_sleep_ms(C2_WD_POLL_MS);
			elapsed_ms += C2_WD_POLL_MS;
			bool urgent = c2_watchdog_tick();
			if (!urgent && os_atomic_load(&c2_tripped, relaxed) != 0u &&
			    c2_ring_printed < os_atomic_load(&c2_ring_n, relaxed)) {
				urgent = true;
			}
			if (urgent || (c2_log != 0u && elapsed_ms >= c2_log * 1000u)) {
				c2_print();
				elapsed_ms = 0;
			}
		} else {
			c2_sleep_ms(c2_log * 1000u);
			c2_print();
		}
	}
}

void
sweet_c2_start(void)
{
	uint32_t v;
	uint32_t sws_mask = 0;
	if (PE_parse_boot_argn("sweetc2", &v, sizeof(v))) {
		c2_mode = v;
	}
	if (PE_parse_boot_argn("sweetc2dry", &v, sizeof(v))) {
		c2_dry = v != 0;
	}
#if defined(STARLTE)
	uint32_t sws = sweet_suspend_mode();
	sws_mask = sws_idle_cpu_mask(sws);
	if (c2_mode == 0 && sws_mask != 0) {
		c2_mode = (sws_mask & 0xf0u) != 0u ? 2u : 1u;
	}
	if (sws_cpd_allowed(sws)) {
		c2_cpd_on = 1u;
	}
#endif
	if (c2_mode == 0 && !c2_dry) {
		return;                 /* the default: nothing below runs, cpu_idle() is unchanged */
	}
	int32_t only;
	if (PE_parse_boot_argn("sweetc2cpu", &only, sizeof(only))) {
		c2_only = only;
	}
	c2_max = PE_parse_boot_argn("sweetc2max", &v, sizeof(v)) ? v : c2_soc->tries;
	if (PE_parse_boot_argn("sweetc2delay", &v, sizeof(v))) {
		c2_delay = v;
	}
	if (PE_parse_boot_argn("sweetc2log", &v, sizeof(v))) {
		c2_log = v;
	}
	if (PE_parse_boot_argn("sweetc2flags", &v, sizeof(v))) {
		c2_flags = v;
	}
	const ml_topology_info_t *topo = ml_get_topology_info();
	for (unsigned int i = 0; i < topo->num_cpus && i < C2_NCPU; i++) {
		c2_kind[i] = (uint8_t)c2_soc->kind_of(i, topo->cpus[i].phys_id);
	}
	c2_mask = sws_mask != 0 ? sws_mask : idle_down_mask(c2_mode, c2_kind, C2_NCPU);
	if (c2_only >= 0) {
		c2_mask &= (c2_only < C2_NCPU) ? (1u << c2_only) : 0;
	}
	for (unsigned int k = 0; k < c2_soc->nkinds; k++) {
		nanoseconds_to_absolutetime((uint64_t)c2_soc->kinds[k].leave_us * NSEC_PER_USEC, &c2_lat[k].exit_abs);
		nanoseconds_to_absolutetime((uint64_t)c2_soc->kinds[k].stay_us * NSEC_PER_USEC, &c2_lat[k].residency_abs);
	}
	nanoseconds_to_absolutetime((uint64_t)C2_MARGIN_US * NSEC_PER_USEC, &c2_margin_abs);
	nanoseconds_to_absolutetime((uint64_t)C2_WD_UNTIMED_MS * NSEC_PER_MSEC, &c2_wd_untimed_abs);
	nanoseconds_to_absolutetime((uint64_t)C2_WD_TIMED_GRACE_MS * NSEC_PER_MSEC, &c2_wd_timed_grace_abs);
	nanoseconds_to_absolutetime((uint64_t)C2_WD_STUCK_GRACE_MS * NSEC_PER_MSEC, &c2_wd_stuck_grace_abs);
	printf(C2_NAME ": sweetc2=%u (mask 0x%x) sweetc2dry=%u flags %u max %u; %s in %u s.\n",
	    c2_mode, c2_mask, c2_dry, c2_flags, c2_max, c2_mode ? "self-check and arming" : "measuring only", c2_delay);
	os_atomic_store(&sweet_c2_on, 1, release);

	thread_t thread;
	if (kernel_thread_start(c2_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* SWEET_C2 */
