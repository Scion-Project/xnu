/*
 * SWEET SUSPEND: Galaxy S9 (STARLTE, Exynos 9810) Stage A PSCI probe and Stage B suspend-to-idle (s2idle).
 *
 * Gated off by default (sweetsleep=0). Policy, hardware wake-source encodings, breadcrumb/RST_STAT codecs, and
 * save/restore ordering state machine live in scion-kernel drivers/power/exynos/hakios.sweet_suspend{,_hw}.h
 * (copied to osfmk/arm64/ by profiles/ios-27.copy).
 *
 * Stage B (sweetsleep bit 0 = 1):
 *   - Non-boot CPUs halted by IOCPUSleepKernel() park cleanly in WFE with ARM_CPU_ON_SLEEP_PATH (default) or
 *     power off via PSCI CPU_OFF 0x84000002 when bit 4 (SWS_F_SEC_CPU_OFF) is set, with automatic fallback to
 *     WFE-park if EL3 rejects CPU_OFF on any core.
 *   - Boot CPU saves/masks non-wake GIC SPIs, captures wake_abstime (pausing mach_absolute_time() across sleep
 *     so sweetwdog= does not false-fire), and waits in WFI waking on ALIVE Power (GPA2-4) / Bixby (GPA0-6) /
 *     PMIC (GPA0-1 falling edge) / enabled wake GIC SPIs / optional unattended auto-wake timer (bit 6 or
 *     kern.hakios.suspend.wake_s).
 *   - On wake, restores GIC SPIs and enters arm_init_cpu(&BootCpuData, 0) -> SweetCPU::initCPU(false) ->
 *     IOCPUSleepKernel() secondary wake -> sched_restore_available_cores_after_sleep() -> sweet_suspend_post_resume().
 *   - Every Stage B transition stamps a 64-byte checksummed breadcrumb in non-secure reserved RAM (0x9105f000,
 *     uncached Device mapping, aligned 32-bit stores + dsb sy) so a silent death during console-suspended sleep
 *     is printed at the next boot alongside Exynos PMU RST_STAT (+0x404) and INFORM2/3.
 */
#include <arm64/sweet_suspend.h>

#if SWEET_SUSPEND
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm64/proc_reg.h>
#include <arm64/hakios.sweet_suspend.h>
#include <arm64/sweet_c2.h>
#include <arm64/sweet_m3off.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/sweet_gic.h>

/* bsd/dev/starlte_reboot.c (sys/hakios.starlte_reboot.h): WDT1 is fed from the wait loop below, the tick cannot run there */
extern void starlte_hwdog_sleep_feed(void);
extern uint64_t starlte_hwdog_sleep_feeds(void);

#define SWS_NAME                "STARLTE SUSPEND"
#define SWS_PMU_CPU_INFORM(p)   (0x0860u + 4u * (p))
#define SWS_PMU_STATUS(cpu)     ((cpu) < 4u ? 0x2024u + 8u * (cpu) : 0x2004u + 8u * ((cpu) - 4u))
#define SWS_PMU_EVT_GRP2_EN     0x7f08u
#define SWS_INTR_GRP1_STAT      0x0108u
#define SWS_INTR_GRP1_CLEAR     0x010cu
#define SWS_INTR_GRP2_ENABLE    0x0200u
#define SWS_INTR_GRP2_STAT      0x0208u
#define SWS_INTR_GRP2_CLEAR     0x020cu

uint32_t sweet_suspend_wake_secs;

static uint32_t sws_mode;
static vm_offset_t sws_pmu, sws_intr, sws_alive, sws_bc_va;
static uint32_t sws_lock;
static struct sws_machine sws_m;

static uint32_t sws_sec_wake[SWS_MAX_CPUS];
static uint32_t sws_sec_mode[SWS_MAX_CPUS];
static uint8_t sws_sec_was_cpuoff[SWS_MAX_CPUS];
static int32_t sws_sec_cpuoff_rc[SWS_MAX_CPUS];
static uint32_t sws_boot_resuming;

/* Previous-boot warm-reset breadcrumb + PMU RST_STAT / INFORM2 / INFORM3 captured at boot. */
static struct sws_breadcrumb sws_prev_bc, sws_cur_bc;
static bool sws_prev_bc_valid;
static uint32_t sws_boot_rst_stat, sws_boot_inform2, sws_boot_inform3;

/* Read-only PSCI & PMU probe results (SWS_F_PSCI_PROBE). */
static bool sws_probed, sws_pmu_probed;
static int64_t sws_psci_ver, sws_feat_suspend, sws_feat_off, sws_feat_on, sws_feat_aff, sws_feat_syssusp;
static uint32_t sws_boot_inform[SWS_MAX_CPUS], sws_boot_status[SWS_MAX_CPUS];
static uint32_t sws_boot_grp2_en, sws_boot_grp1_stat, sws_boot_grp2_stat, sws_boot_evt_grp2;

/* Wake latency telemetry (CNTVCT_EL0 ticks -> microseconds). */
static uint64_t sws_wake_start_cnt;
static uint64_t sws_wake_us_last, sws_wake_us_min, sws_wake_us_max;
static uint64_t sws_sleep_ms_last;
static uint64_t sws_sleep_start_cnt;

static inline uint32_t
sws_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
sws_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static inline void
sws_set(vm_offset_t base, uint32_t off, uint32_t bit, bool on)
{
	uint32_t v = sws_rd(base, off);
	sws_wr(base, off, on ? (v | bit) : (v & ~bit));
}

static inline uint32_t
sws_pmu_bit(unsigned int cpu)
{
	return cpu < 4u ? (1u << (4u + cpu)) : (1u << (cpu - 4u));
}

static void
sws_lock_take(void)
{
	while (!os_atomic_cmpxchg(&sws_lock, 0u, 1u, acquire)) {
		while (os_atomic_load(&sws_lock, relaxed) != 0u) {
			__builtin_arm_yield();
		}
	}
}

static void
sws_lock_give(void)
{
	os_atomic_store(&sws_lock, 0u, release);
}

/* Aligned 32-bit Device-memory accessors for persistent warm-reset breadcrumb at SWS_BREADCRUMB_PA (0x9105f000). */
static void
sws_bc_read_raw(struct sws_breadcrumb *out)
{
	if (sws_bc_va == 0) {
		return;
	}
	volatile uint32_t *src = (volatile uint32_t *)sws_bc_va;
	uint32_t *dst = (uint32_t *)(void *)out;
	for (unsigned int i = 0u; i < SWS_BREADCRUMB_WORDS; i++) {
		dst[i] = src[i];
	}
}

static void
sws_bc_write_raw(const struct sws_breadcrumb *in)
{
	if (sws_bc_va == 0) {
		return;
	}
	volatile uint32_t *dst = (volatile uint32_t *)sws_bc_va;
	const uint32_t *src = (const uint32_t *)(const void *)in;
	for (unsigned int i = 0u; i < SWS_BREADCRUMB_WORDS; i++) {
		dst[i] = src[i];
	}
	__builtin_arm_dsb(DSB_SY);
}

/* Caller holds sws_lock (or runs on boot CPU while all secondaries are quiesced). */
static void
sws_bc_mark_locked(enum sws_bc_step step, unsigned int cpu)
{
	if (sws_bc_va == 0) {
		return;
	}
	uint64_t cnt = __builtin_arm_rsr64("CNTVCT_EL0");
	sws_cur_bc.seq++;
	sws_cur_bc.cycle = (uint32_t)sws_m.cycles;
	sws_cur_bc.step = (uint32_t)step;
	sws_cur_bc.phase = (uint32_t)sws_m.phase;
	sws_cur_bc.cpu = (uint32_t)cpu;
	sws_cur_bc.saved_mask = sws_m.saved_mask;
	sws_cur_bc.wake_reason = (uint32_t)sws_m.last_wake;
	sws_cur_bc.order_err = (uint32_t)sws_m.order_errors;
	sws_cur_bc.err_info = sws_pack_err_info(&sws_m);
	sws_cur_bc.cnt_lo = (uint32_t)cnt;
	sws_cur_bc.cnt_hi = (uint32_t)(cnt >> 32);
	sws_breadcrumb_seal(&sws_cur_bc);
	sws_bc_write_raw(&sws_cur_bc);
}

static int64_t
sws_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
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
	return (int64_t)(int32_t)x0;
}

static void
sws_pmu_core_off(unsigned int cpu)
{
	if (!sws_pmu || !sws_intr || cpu >= SWS_MAX_CPUS) {
		return;
	}
	uint32_t bit = sws_pmu_bit(cpu);
	sws_lock_take();
	sws_wr(sws_pmu, SWS_PMU_CPU_INFORM(cpu), SWS_CPU_INFORM_C2);
	sws_set(sws_intr, SWS_INTR_GRP2_ENABLE, bit, true);
	if ((sws_rd(sws_intr, SWS_INTR_GRP1_STAT) & bit) == bit) {
		sws_set(sws_intr, SWS_INTR_GRP1_CLEAR, bit, true);
	}
	sws_set(sws_pmu, SWS_PMU_EVT_GRP2_EN, bit, true);
	__builtin_arm_dsb(DSB_SY);
	sws_lock_give();
}

static void
sws_pmu_core_on(unsigned int cpu)
{
	if (!sws_pmu || !sws_intr || cpu >= SWS_MAX_CPUS) {
		return;
	}
	uint32_t bit = sws_pmu_bit(cpu);
	sws_lock_take();
	sws_wr(sws_pmu, SWS_PMU_CPU_INFORM(cpu), SWS_CPU_INFORM_C1);
	sws_set(sws_intr, SWS_INTR_GRP2_ENABLE, bit, false);
	if ((sws_rd(sws_intr, SWS_INTR_GRP2_STAT) & bit) == bit) {
		sws_set(sws_intr, SWS_INTR_GRP2_CLEAR, bit, true);
	}
	sws_set(sws_pmu, SWS_PMU_EVT_GRP2_EN, bit, false);
	__builtin_arm_dsb(DSB_SY);
	sws_lock_give();
}

static uint32_t
sws_collect_wake_spis(void)
{
	static const uint32_t ids[] = {
		SWS_INTID_POWER, SWS_INTID_BIXBY, SWS_INTID_PMIC, SWS_INTID_RTC_ALARM,
		SWS_INTID_WLAN_WAKE, SWS_INTID_PCIE_WAKE, SWS_INTID_PCIE_RC,
		SWS_INTID_MODEM_IPC, SWS_INTID_MODEM_ACTIVE, SWS_INTID_MODEM_FAIL,
		SWS_INTID_MCT_G0
	};
	uint32_t mask = 0u;
	for (unsigned int i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		if (starlte_gic_spi_is_pending(ids[i])) {
			mask |= sws_intid_to_wspi_bit(ids[i]);
		}
	}
	return mask;
}

static void
sws_build_wake_gic_words(uint32_t words[16])
{
	for (unsigned int i = 0; i < 16u; i++) {
		words[i] = 0u;
	}
	for (uint32_t id = 32u; id < 512u; id++) {
		if (sws_is_wake_intid(id)) {
			words[id / 32u] |= 1u << (id % 32u);
		}
	}
}

void
sweet_suspend_init(void)
{
	uint32_t mode = 0u;
	if (!PE_parse_boot_argn("sweetsleep", &mode, sizeof(mode)) || mode == SWS_OFF) {
		return;
	}
	const ml_topology_info_t *topo = ml_get_topology_info();
	uint32_t ncpus = topo != NULL ? topo->num_cpus : 1u;
	if (ncpus > SWS_MAX_CPUS) {
		ncpus = SWS_MAX_CPUS;
	}
	sws_machine_init(&sws_m, mode, ncpus);
	sws_pmu = ml_io_map(SWS_PMU_PA, SWS_PMU_SIZE);
	sws_intr = ml_io_map(SWS_INTR_GEN_PA, SWS_INTR_GEN_SIZE);
	sws_alive = ml_io_map(SWS_ALIVE_PA, SWS_ALIVE_SIZE);
	sws_bc_va = ml_io_map(SWS_BREADCRUMB_PA, PAGE_SIZE);
	os_atomic_store(&sws_mode, mode, release);

	/* Read PMU reset reason + previous boot's warm-reset Stage B breadcrumb before overwriting it. */
	if (sws_pmu != 0) {
		sws_boot_rst_stat = sws_rd(sws_pmu, SWS_PMU_RST_STAT);
		sws_boot_inform2 = sws_rd(sws_pmu, SWS_PMU_INFORM2);
		sws_boot_inform3 = sws_rd(sws_pmu, SWS_PMU_INFORM3);
		printf(SWS_NAME ": reset: rst_stat=0x%x (%s) inform2=0x%x inform3=0x%x\n",
		    sws_boot_rst_stat, sws_rst_stat_name(sws_boot_rst_stat),
		    sws_boot_inform2, sws_boot_inform3);
	}
	if (sws_bc_va != 0) {
		sws_bc_read_raw(&sws_prev_bc);
		sws_prev_bc_valid = sws_breadcrumb_valid(&sws_prev_bc);
		if (sws_prev_bc_valid) {
			printf(SWS_NAME ": prev boot #%u: mode=0x%x cyc=%u step=%s phase=%s cpu=%u "
			    "saved=0x%x wake=%s oerr=%u err=0x%x seq=%u\n",
			    sws_prev_bc.boot_seq, sws_prev_bc.mode, sws_prev_bc.cycle,
			    sws_bc_step_name((enum sws_bc_step)sws_prev_bc.step),
			    sws_phase_name((enum sws_sys_phase)sws_prev_bc.phase),
			    sws_prev_bc.cpu, sws_prev_bc.saved_mask,
			    sws_wake_reason_name((enum sws_wake_reason)sws_prev_bc.wake_reason),
			    sws_prev_bc.order_err, sws_prev_bc.err_info, sws_prev_bc.seq);
		} else {
			printf(SWS_NAME ": prev boot: none (bc magic=0x%x ver=%u)\n",
			    sws_prev_bc.magic, sws_prev_bc.version);
		}
		sws_cur_bc.boot_seq = sws_prev_bc_valid ? (sws_prev_bc.boot_seq + 1u) : 1u;
		sws_cur_bc.mode = mode;
		sws_cur_bc.seq = 0u;
		sws_bc_mark_locked(SWS_BC_INIT, (unsigned int)boot_cpu_id);
	}

	if (sws_psci_probe_wanted(mode)) {
		sws_psci_ver = sws_smc(SWS_PSCI_VERSION, 0, 0, 0);
		sws_feat_suspend = sws_smc(SWS_PSCI_FEATURES, SWS_PSCI_CPU_SUSPEND, 0, 0);
		sws_feat_off = sws_smc(SWS_PSCI_FEATURES, SWS_PSCI_CPU_OFF, 0, 0);
		sws_feat_on = sws_smc(SWS_PSCI_FEATURES, SWS_PSCI_CPU_ON, 0, 0);
		sws_feat_aff = sws_smc(SWS_PSCI_FEATURES, SWS_PSCI_AFFINITY_INFO, 0, 0);
		sws_feat_syssusp = sws_smc(SWS_PSCI_FEATURES, SWS_PSCI_SYSTEM_SUSPEND, 0, 0);
		sws_probed = true;
		printf(SWS_NAME ": psci probe: version=0x%llx (%lld) features(suspend=%lld off=%lld on=%lld aff=%lld syssusp=%lld)\n",
		    (unsigned long long)(uint32_t)sws_psci_ver, sws_psci_ver, sws_feat_suspend, sws_feat_off,
		    sws_feat_on, sws_feat_aff, sws_feat_syssusp);
		if (sws_pmu != 0 && sws_intr != 0) {
			for (unsigned int i = 0; i < SWS_MAX_CPUS; i++) {
				sws_boot_inform[i] = sws_rd(sws_pmu, SWS_PMU_CPU_INFORM(i));
				sws_boot_status[i] = sws_rd(sws_pmu, SWS_PMU_STATUS(i)) & 0xfu;
			}
			sws_boot_grp2_en = sws_rd(sws_intr, SWS_INTR_GRP2_ENABLE);
			sws_boot_grp1_stat = sws_rd(sws_intr, SWS_INTR_GRP1_STAT);
			sws_boot_grp2_stat = sws_rd(sws_intr, SWS_INTR_GRP2_STAT);
			sws_boot_evt_grp2 = sws_rd(sws_pmu, SWS_PMU_EVT_GRP2_EN);
			sws_pmu_probed = true;
			printf(SWS_NAME ": pmu probe: cpu_inform 0x%x 0x%x 0x%x 0x%x | 0x%x 0x%x 0x%x 0x%x; "
			    "status %x%x%x%x|%x%x%x%x; intr grp2_en=0x%x grp1_st=0x%x grp2_st=0x%x evt_grp2=0x%x\n",
			    sws_boot_inform[0], sws_boot_inform[1], sws_boot_inform[2], sws_boot_inform[3],
			    sws_boot_inform[4], sws_boot_inform[5], sws_boot_inform[6], sws_boot_inform[7],
			    sws_boot_status[0], sws_boot_status[1], sws_boot_status[2], sws_boot_status[3],
			    sws_boot_status[4], sws_boot_status[5], sws_boot_status[6], sws_boot_status[7],
			    sws_boot_grp2_en, sws_boot_grp1_stat, sws_boot_grp2_stat, sws_boot_evt_grp2);
		}
	}
	printf(SWS_NAME ": sweetsleep=0x%x (s2idle=%u idle_mask=0x%x cpd=%u sec_cpuoff=%u auto_wake=%u s, ncpus=%u)\n",
	    mode, sws_system_sleep_allowed(mode) ? 1u : 0u, sws_idle_cpu_mask(mode),
	    sws_cpd_allowed(mode) ? 1u : 0u, sws_sec_cpu_off_wanted(mode) ? 1u : 0u,
	    sws_auto_wake_secs(mode), ncpus);
}

uint32_t
sweet_suspend_mode(void)
{
	return os_atomic_load(&sws_mode, acquire);
}

bool
sweet_suspend_s2idle_enabled(void)
{
	return sws_system_sleep_allowed(os_atomic_load(&sws_mode, acquire));
}

void
sweet_suspend_pre_sleep(void)
{
	if (!sweet_suspend_s2idle_enabled()) {
		return;
	}
	sweet_c2_block(1);
	/* Bring back any m3off-offlined M3s before sched_override_available_cores_for_sleep() tries to power all cores. */
	for (uint32_t c = SWS_M3_FIRST + 1u; c < sws_m.ncpus; c++) {
		if (sweet_m3off_is_off(c)) {
			(void)sweet_m3off_give(c);
		}
	}
	sws_lock_take();
	for (uint32_t c = SWS_M3_FIRST + 1u; c < sws_m.ncpus; c++) {
		bool off = sweet_m3off_is_off(c);
		if (off && sws_m.cpu[c] == SWS_CPU_ONLINE) {
			(void)sws_m3off_set(&sws_m, c, true);
		} else if (!off && sws_m.cpu[c] == SWS_CPU_M3OFF) {
			(void)sws_m3off_set(&sws_m, c, false);
		}
	}
	(void)sws_begin_sleep(&sws_m);
	sws_bc_mark_locked(SWS_BC_PRE_SLEEP, (unsigned int)boot_cpu_id);
	sws_lock_give();
}

void
sweet_suspend_halt_secondary(unsigned int cpu)
{
	if (cpu == (unsigned int)boot_cpu_id || cpu >= SWS_MAX_CPUS) {
		return;
	}
	sws_lock_take();
	(void)sws_halt_secondary(&sws_m, cpu);
	sws_bc_mark_locked(SWS_BC_HALT_SEC, cpu);
	sws_lock_give();
}

void
sweet_suspend_console_suspended(void)
{
	if (!sweet_suspend_s2idle_enabled()) {
		return;
	}
	sws_lock_take();
	(void)sws_suspend_console(&sws_m);
	sws_bc_mark_locked(SWS_BC_CONSOLE_OFF, (unsigned int)boot_cpu_id);
	sws_lock_give();
}

void
sweet_suspend_console_resumed(void)
{
	if (!sweet_suspend_s2idle_enabled()) {
		return;
	}
	sws_lock_take();
	(void)sws_resume_console(&sws_m);
	sws_bc_mark_locked(SWS_BC_CONSOLE_ON, (unsigned int)boot_cpu_id);
	sws_lock_give();
}

void
sweet_suspend_post_resume(void)
{
	if (!sweet_suspend_s2idle_enabled()) {
		return;
	}
	uint64_t now_cnt = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t frq = __builtin_arm_rsr64("CNTFRQ_EL0");
	if (frq == 0ULL) {
		frq = 26000000ULL;
	}
	uint64_t lat_us = (now_cnt >= sws_wake_start_cnt) ?
	    ((now_cnt - sws_wake_start_cnt) * 1000000ULL) / frq : 0ULL;
	sws_wake_us_last = lat_us;
	if (sws_wake_us_min == 0ULL || lat_us < sws_wake_us_min) {
		sws_wake_us_min = lat_us;
	}
	if (lat_us > sws_wake_us_max) {
		sws_wake_us_max = lat_us;
	}
	sws_lock_take();
	(void)sws_finish_resume(&sws_m);
	sws_bc_mark_locked(SWS_BC_FINISH_RESUME, (unsigned int)boot_cpu_id);
	uint64_t cycles = sws_m.cycles;
	enum sws_wake_reason wr = sws_m.last_wake;
	uint64_t ok = sws_m.sec_cpuoff_ok, fb = sws_m.sec_cpuoff_fallback, oerr = sws_m.order_errors;
	enum sws_err_op eop = sws_m.last_err_op;
	enum sws_sys_phase eph = sws_m.last_err_phase;
	uint32_t emask = sws_m.last_err_mask, ecpu = sws_m.last_err_cpu;
	sws_lock_give();
	sweet_c2_block(0);
	if (oerr == 0ULL) {
		printf(SWS_NAME ": cycle %llu woke by %s after %llu ms; kernel wake %llu us (min %llu max %llu); "
		    "cpuoff ok=%llu fb=%llu order_err=0; hwdog sleep feeds %llu\n", cycles, sws_wake_reason_name(wr),
		    sws_sleep_ms_last, lat_us, sws_wake_us_min, sws_wake_us_max, ok, fb,
		    (unsigned long long)starlte_hwdog_sleep_feeds());
	} else {
		printf(SWS_NAME ": cycle %llu woke by %s after %llu ms; kernel wake %llu us (min %llu max %llu); "
		    "cpuoff ok=%llu fb=%llu order_err=%llu (%s@%s m=0x%x c=%u)\n",
		    cycles, sws_wake_reason_name(wr), sws_sleep_ms_last, lat_us, sws_wake_us_min, sws_wake_us_max,
		    ok, fb, oerr, sws_err_op_name(eop), sws_phase_name(eph), emask, ecpu);
	}
}

void __dead2
sweet_suspend_quiesce(void)
{
	cpu_data_t *cdp = getCpuDatap();
	unsigned int cpu = (unsigned int)cdp->cpu_number;
	uint32_t mode = os_atomic_load(&sws_mode, acquire);

	if (cpu != (unsigned int)boot_cpu_id) {
		/* Non-boot CPU: quiesce timer, optionally PSCI CPU_OFF, or WFE-park with ARM_CPU_ON_SLEEP_PATH. */
		ml_broadcast_cpu_event(CPU_DOWN, (int)cpu);
		__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
		__builtin_arm_wsr64("CNTP_CTL_EL0", 0ULL);
		__builtin_arm_isb(ISB_SY);
		os_atomic_store(&sws_sec_wake[cpu], 0u, release);

		if (sws_sec_cpu_off_wanted(mode) && sws_pmu != 0 && sws_intr != 0) {
			sws_pmu_core_off(cpu);
			sws_lock_take();
			os_atomic_store(&sws_sec_mode[cpu], (uint32_t)SWS_CPU_OFF_PSCI, release);
			sws_sec_was_cpuoff[cpu] = 1u;
			(void)sws_quiesce_secondary(&sws_m, cpu, true, 0);
			sws_bc_mark_locked(SWS_BC_QUIESCE_SEC, cpu);
			sws_lock_give();
			cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
			CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(*cdp));
			__builtin_arm_dsb(DSB_SY);

			int32_t rc = (int32_t)sws_smc(SWS_PSCI_CPU_OFF, SWS_PSCI_STATE_C2, 0, 0);
			/* EL3 refused CPU_OFF: undo PMU off bits and fall back to WFE-park so resume still works. */
			sws_pmu_core_on(cpu);
			sws_sec_cpuoff_rc[cpu] = rc;
			sws_lock_take();
			if (sws_m.sec_cpuoff_ok > 0u) {
				sws_m.sec_cpuoff_ok--;
			}
			sws_m.sec_cpuoff_fallback++;
			sws_m.cpu[cpu] = SWS_CPU_PARKED_WFE;
			sws_sec_was_cpuoff[cpu] = 0u;
			os_atomic_store(&sws_sec_mode[cpu], (uint32_t)SWS_CPU_PARKED_WFE, release);
			sws_bc_mark_locked(SWS_BC_QUIESCE_SEC, cpu);
			sws_lock_give();
		} else {
			sws_lock_take();
			sws_sec_was_cpuoff[cpu] = 0u;
			os_atomic_store(&sws_sec_mode[cpu], (uint32_t)SWS_CPU_PARKED_WFE, release);
			(void)sws_quiesce_secondary(&sws_m, cpu, false, 0);
			sws_bc_mark_locked(SWS_BC_QUIESCE_SEC, cpu);
			sws_lock_give();
		}

		cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
		CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(*cdp));
		__builtin_arm_dsb(DSB_SY);

		while (os_atomic_load(&sws_sec_wake[cpu], acquire) == 0u) {
			__builtin_arm_wfe();
		}
		os_atomic_store(&sws_sec_wake[cpu], 0u, release);
		arm_init_cpu(cdp, 0);
		__builtin_unreachable();
	}

	/* Boot CPU: ensure every secondary reached ARM_CPU_ON_SLEEP_PATH (and settled CPU_OFF vs WFE fallback). */
	const ml_topology_info_t *topo = ml_get_topology_info();
	for (unsigned int i = 0; i < topo->num_cpus; i++) {
		if (i == (unsigned int)boot_cpu_id) {
			continue;
		}
		cpu_data_t *target = cpu_datap((int)i);
		if (target == NULL) {
			continue;
		}
		while (*(volatile unsigned int *)&target->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH) {
			__builtin_arm_yield();
		}
		if (sws_sec_cpu_off_wanted(mode) && sws_pmu != 0 &&
		    os_atomic_load(&sws_sec_mode[i], acquire) == (uint32_t)SWS_CPU_OFF_PSCI) {
			for (unsigned int tries = 0u; tries < 500u; tries++) {
				if ((sws_rd(sws_pmu, SWS_PMU_STATUS(i)) & 0xfu) == 0u ||
				    os_atomic_load(&sws_sec_mode[i], acquire) != (uint32_t)SWS_CPU_OFF_PSCI) {
					break;
				}
				delay(100);
			}
		}
	}

	ml_broadcast_cpu_event(CPU_DOWN, (int)cpu);
	uint64_t abs_now = ml_get_timebase();
	uint64_t hw_start = __builtin_arm_rsr64("CNTVCT_EL0");
	ml_set_wake_timebase(abs_now);
	ml_set_reset_time(UINT64_MAX);
	cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
	sws_sleep_start_cnt = hw_start;
	sws_lock_take();
	(void)sws_quiesce_boot(&sws_m, abs_now, hw_start);
	sws_bc_mark_locked(SWS_BC_QUIESCE_BOOT, cpu);
	sws_lock_give();

	uint32_t wake_words[16];
	sws_build_wake_gic_words(wake_words);
	starlte_gic_sleep_save(wake_words, 16u);
	sws_bc_mark_locked(SWS_BC_GIC_SAVE, cpu);

	uint64_t frq = __builtin_arm_rsr64("CNTFRQ_EL0");
	if (frq == 0ULL) {
		frq = 26000000ULL;
	}
	uint64_t tick_50ms = frq / 20ULL;
	uint32_t wake_s = os_atomic_load(&sweet_suspend_wake_secs, relaxed);
	if (wake_s == 0u) {
		wake_s = sws_auto_wake_secs(mode);
	}
	uint64_t auto_deadline = wake_s != 0u ? (hw_start + (uint64_t)wake_s * frq) : 0ULL;
	/* Snapshot GPA0 at entry so an unserviced pre-existing low PMIC_IRQB (GPA0-1) never loops wakeups. */
	uint32_t gpa0_entry = sws_alive != 0 ? sws_rd(sws_alive, SWS_GPA0_DAT) : 0xffu;

	__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
	__builtin_arm_wsr64("CNTP_CTL_EL0", 0ULL);
	__builtin_arm_isb(ISB_SY);
	sws_bc_mark_locked(SWS_BC_WFI_ENTER, cpu);

	enum sws_wake_reason reason = SWS_WAKE_NONE;
	uint32_t wfi_ticks = 0u;
	for (;;) {
		starlte_hwdog_sleep_feed();     /* WDT1 (80 s): fed while this loop turns, every 50 ms at most */
		uint64_t now_cnt = __builtin_arm_rsr64("CNTVCT_EL0");
		uint32_t gpa0 = sws_alive != 0 ?
		    (sws_rd(sws_alive, SWS_GPA0_DAT) | (~gpa0_entry & SWS_PIN_PMIC_GPA0)) : 0xffu;
		uint32_t gpa2 = sws_alive != 0 ? sws_rd(sws_alive, SWS_GPA2_DAT) : 0xffu;
		uint32_t wspi = sws_collect_wake_spis();
		bool auto_exp = (auto_deadline != 0ULL && now_cnt >= auto_deadline);
		reason = sws_decode_wake_reason(gpa0, gpa2, wspi, auto_exp);
		if (reason != SWS_WAKE_NONE) {
			break;
		}
		if (++wfi_ticks >= 20u) {
			wfi_ticks = 0u;
			sws_bc_mark_locked(SWS_BC_WFI_TICK, cpu);
		}
		uint64_t next = now_cnt + tick_50ms;
		if (auto_deadline != 0ULL && auto_deadline < next) {
			next = auto_deadline;
		}
		__builtin_arm_wsr64("CNTV_CVAL_EL0", next);
		__builtin_arm_wsr64("CNTV_CTL_EL0", 1ULL);     /* ENABLE=1, IMASK=0: wakes WFI with DAIF.I=1 */
		__builtin_arm_isb(ISB_SY);
		__builtin_arm_wfi();
		__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
		__builtin_arm_isb(ISB_SY);
	}

	uint64_t wake_cnt = __builtin_arm_rsr64("CNTVCT_EL0");
	sws_wake_start_cnt = wake_cnt;
	sws_sleep_ms_last = (wake_cnt >= sws_sleep_start_cnt) ?
	    ((wake_cnt - sws_sleep_start_cnt) * 1000ULL) / frq : 0ULL;
	sws_bc_mark_locked(SWS_BC_WFI_EXIT, cpu);
	starlte_gic_sleep_restore();
	sws_bc_mark_locked(SWS_BC_GIC_RESTORE, cpu);
	sws_lock_take();
	(void)sws_wake_boot(&sws_m, reason, wake_cnt);
	os_atomic_store(&sws_boot_resuming, 1u, release);
	sws_bc_mark_locked(SWS_BC_WAKE_BOOT, cpu);
	sws_lock_give();

	arm_init_cpu(cdp, 0);
	__builtin_unreachable();
}

bool
sweet_suspend_may_start(unsigned int cpu)
{
	if (cpu == (unsigned int)boot_cpu_id || cpu >= SWS_MAX_CPUS || !sweet_suspend_s2idle_enabled()) {
		return false;
	}
	uint32_t st = os_atomic_load(&sws_sec_mode[cpu], acquire);
	return st == (uint32_t)SWS_CPU_PARKED_WFE || st == (uint32_t)SWS_CPU_OFF_PSCI;
}

bool
sweet_suspend_wake_secondary(unsigned int cpu)
{
	if (cpu == (unsigned int)boot_cpu_id || cpu >= SWS_MAX_CPUS) {
		return false;
	}
	sws_lock_take();
	uint32_t st = os_atomic_load(&sws_sec_mode[cpu], acquire);
	(void)sws_kick_secondary(&sws_m, cpu);
	os_atomic_store(&sws_sec_mode[cpu], (uint32_t)SWS_CPU_WAKING, release);
	sws_bc_mark_locked(SWS_BC_KICK_SEC, cpu);
	sws_lock_give();

	if (st == (uint32_t)SWS_CPU_PARKED_WFE) {
		os_atomic_store(&sws_sec_wake[cpu], 1u, release);
		__builtin_arm_dsb(DSB_SY);
		__asm__ volatile ("sev" ::: "memory");
		return true;
	}
	if (st == (uint32_t)SWS_CPU_OFF_PSCI && sws_pmu != 0) {
		for (unsigned int tries = 0; tries < 5000u; tries++) {
			if ((sws_rd(sws_pmu, SWS_PMU_STATUS(cpu)) & 0xfu) == 0u) {
				break;
			}
			delay(100);
		}
	}
	return false;
}

bool
sweet_suspend_cpu_back(unsigned int cpu)
{
	if (!sweet_suspend_s2idle_enabled() || cpu >= SWS_MAX_CPUS) {
		return false;
	}
	if (cpu == (unsigned int)boot_cpu_id && ml_is_quiescing()) {
		if (os_atomic_xchg(&sws_boot_resuming, 0u, acq_rel) == 0u) {
			return false;
		}
		sws_lock_take();
		(void)sws_boot_active(&sws_m);
		sws_bc_mark_locked(SWS_BC_BOOT_ACTIVE, cpu);
		sws_lock_give();
		return true;
	}
	if (cpu != (unsigned int)boot_cpu_id) {
		uint32_t st = os_atomic_load(&sws_sec_mode[cpu], acquire);
		if (st == (uint32_t)SWS_CPU_WAKING || st == (uint32_t)SWS_CPU_PARKED_WFE ||
		    st == (uint32_t)SWS_CPU_OFF_PSCI) {
			if (sws_sec_was_cpuoff[cpu] != 0u) {
				sws_pmu_core_on(cpu);
				sws_sec_was_cpuoff[cpu] = 0u;
			}
			sws_lock_take();
			(void)sws_wake_secondary(&sws_m, cpu);
			os_atomic_store(&sws_sec_mode[cpu], (uint32_t)SWS_CPU_ONLINE, release);
			sws_bc_mark_locked(SWS_BC_SEC_BACK, cpu);
			sws_lock_give();
			return true;
		}
	}
	return false;
}

size_t
sweet_suspend_format(char *buf, size_t len)
{
	uint32_t mode = os_atomic_load(&sws_mode, acquire);
	size_t n = 0;

	if (mode == SWS_OFF) {
		return (size_t)scnprintf(buf, len, "mode 0x0 (off)\n");
	}
	n += (size_t)scnprintf(buf + n, len - n,
	    "mode 0x%x s2idle %u idle_mask 0x%x cpd %u sec_cpuoff %u auto_wake_s %u (override %u)\n",
	    mode, sws_system_sleep_allowed(mode) ? 1u : 0u, sws_idle_cpu_mask(mode),
	    sws_cpd_allowed(mode) ? 1u : 0u, sws_sec_cpu_off_wanted(mode) ? 1u : 0u,
	    sws_auto_wake_secs(mode), os_atomic_load(&sweet_suspend_wake_secs, relaxed));
	if (sws_pmu != 0 && n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "reset rst_stat=0x%x (%s) inform2=0x%x inform3=0x%x\n",
		    sws_boot_rst_stat, sws_rst_stat_name(sws_boot_rst_stat),
		    sws_boot_inform2, sws_boot_inform3);
	}
	if (n < len) {
		if (sws_prev_bc_valid) {
			n += (size_t)scnprintf(buf + n, len - n,
			    "prev_boot #%u mode=0x%x cyc=%u step=%s phase=%s cpu=%u saved=0x%x wake=%s oerr=%u err=0x%x seq=%u\n",
			    sws_prev_bc.boot_seq, sws_prev_bc.mode, sws_prev_bc.cycle,
			    sws_bc_step_name((enum sws_bc_step)sws_prev_bc.step),
			    sws_phase_name((enum sws_sys_phase)sws_prev_bc.phase),
			    sws_prev_bc.cpu, sws_prev_bc.saved_mask,
			    sws_wake_reason_name((enum sws_wake_reason)sws_prev_bc.wake_reason),
			    sws_prev_bc.order_err, sws_prev_bc.err_info, sws_prev_bc.seq);
		} else {
			n += (size_t)scnprintf(buf + n, len - n,
			    "prev_boot none (bc magic=0x%x ver=%u)\n", sws_prev_bc.magic, sws_prev_bc.version);
		}
	}
	if (sws_probed && n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "psci version 0x%llx (%lld) features suspend=%lld off=%lld on=%lld aff=%lld syssusp=%lld\n",
		    (unsigned long long)(uint32_t)sws_psci_ver, sws_psci_ver, sws_feat_suspend,
		    sws_feat_off, sws_feat_on, sws_feat_aff, sws_feat_syssusp);
	}
	if (sws_pmu_probed && n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "pmu_boot cpu_inform 0x%x 0x%x 0x%x 0x%x | 0x%x 0x%x 0x%x 0x%x "
		    "status %x%x%x%x|%x%x%x%x intr grp2_en=0x%x grp1_st=0x%x grp2_st=0x%x evt_grp2=0x%x\n",
		    sws_boot_inform[0], sws_boot_inform[1], sws_boot_inform[2], sws_boot_inform[3],
		    sws_boot_inform[4], sws_boot_inform[5], sws_boot_inform[6], sws_boot_inform[7],
		    sws_boot_status[0], sws_boot_status[1], sws_boot_status[2], sws_boot_status[3],
		    sws_boot_status[4], sws_boot_status[5], sws_boot_status[6], sws_boot_status[7],
		    sws_boot_grp2_en, sws_boot_grp1_stat, sws_boot_grp2_stat, sws_boot_evt_grp2);
	}
	if (n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "cycles %llu last_wake %s last_sleep_ms %llu wake_us last=%llu min=%llu max=%llu "
		    "cpuoff ok=%llu fb=%llu order_err=%llu\n",
		    sws_m.cycles, sws_wake_reason_name(sws_m.last_wake), sws_sleep_ms_last,
		    sws_wake_us_last, sws_wake_us_min, sws_wake_us_max,
		    sws_m.sec_cpuoff_ok, sws_m.sec_cpuoff_fallback, sws_m.order_errors);
	}
	if (sws_m.order_errors > 0 && n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "last_order_err op=%s phase=%s mask=0x%x cpu=%u\n",
		    sws_err_op_name(sws_m.last_err_op), sws_phase_name(sws_m.last_err_phase),
		    sws_m.last_err_mask, sws_m.last_err_cpu);
	}
	if (n < len) {
		n += (size_t)scnprintf(buf + n, len - n,
		    "wakes power=%llu bixby=%llu pmic=%llu soc_rtc=%llu wlan=%llu modem=%llu mct=%llu auto=%llu\n",
		    sws_m.wake_counts[SWS_WAKE_POWER_KEY], sws_m.wake_counts[SWS_WAKE_BIXBY_KEY],
		    sws_m.wake_counts[SWS_WAKE_PMIC_RTC], sws_m.wake_counts[SWS_WAKE_SOC_RTC],
		    sws_m.wake_counts[SWS_WAKE_WLAN], sws_m.wake_counts[SWS_WAKE_MODEM],
		    sws_m.wake_counts[SWS_WAKE_MCT], sws_m.wake_counts[SWS_WAKE_AUTO_TIMER]);
	}
	if (sws_m.sec_cpuoff_fallback > 0 && n < len) {
		n += (size_t)scnprintf(buf + n, len - n, "cpuoff_rc");
		for (unsigned int c = 1u; c < sws_m.ncpus && n < len; c++) {
			if (sws_sec_cpuoff_rc[c] != 0) {
				n += (size_t)scnprintf(buf + n, len - n, " cpu%u=%d", c, sws_sec_cpuoff_rc[c]);
			}
		}
		n += (size_t)scnprintf(buf + n, len - n, "\n");
	}
	return n;
}
#endif /* SWEET_SUSPEND */
