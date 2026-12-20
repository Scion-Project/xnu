/*
 * The Galaxy S9's (STARLTE, Exynos 9810) ways out of a boot, and the traces they leave for TWRP: the PMU reset into
 * recovery or into the system (INFORM2/INFORM3 + SWRESET), power-off by PS_HOLD, the ramoops pmsg ring at 0xFED14000
 * that TWRP shows as /sys/fs/pstore/pmsg-ramoops-0, and the boot-args that use them: sweetreboot= (a reset after N
 * seconds, and every panic's), sweetpanic= (every panic's reset alone), sweethalt= (iOS's own restart and power-off), sweetwdog= (a hang watchdog), scionup=
 * (the loader's boot record marked when user space is up).
 *
 * Contract: <sys/hakios.starlte_reboot.h> for the warm restart's notes into the pmsg ring; starlte_reboot_priv.h for
 * the persistent log (bsd/dev/herolte_log.c, on the UFS root), whose thread resets through here and whose console dump
 * (sweetdumpfile=) and log state this file reads. Everything that must work inside a panic or from the timer interrupt
 * is mapped at boot (STARTUP hooks); nothing here allocates or takes a lock on those paths.
 * (Split out of bsd/dev/herolte_ufs.c.)
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/msgbuf.h>
#include <sys/errno.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/sweet_diag.h>
#include <kern/debug.h>                  /* DB_HALT */
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOPlatformExpert.h>        /* PE_halt_restart, kPE* (sweethalt=) */
#include <libkern/libkern.h>
#include <sys/hakios.input.h>
#include <sys/hakios.a5xelte_emmc.h>
#include <sys/hakios.s6e3ha8.h>
#include <sys/hakios.starlte_haptic.h>
#include <sys/hakios.starlte_reboot.h>
#include <sys/hakios.starlte_sd.h>
#include <sys/hakios.starlte_torch.h>
#include <sys/hakios.starlte_warm.h>
#include <sys/hakios.xnu.h>
#include "starlte_reboot_priv.h"

/*
 * Boot-arg sweetreboot=N: N seconds after the log thread starts, flush the
 * persistent log and reset into recovery (TWRP), like the loader's menu does:
 * PMU INFORM2 = 0x12345678, INFORM3 = 0x12345674 (recovery), SWRESET.
 * Lets a test boot run unattended: flash, auto-boot, log, back to TWRP.
 * A kernel panic in such a boot does the same (sweet_panic_hook, called from
 * panic_spin_forever): the panic log's tail goes to the ramoops pmsg ring at
 * 0xFED14000 ("DBGC" sig/start/size, as the loader and the woa UEFI write it),
 * which TWRP shows as /sys/fs/pstore/pmsg-ramoops-0, then the reset. Both
 * mappings are made at boot: nothing may be mapped inside a panic.
 *
 * Boot-arg sweetpanic=1: that way out of a panic without sweetreboot's reset after N seconds (sweetwdog= arms it too).
 * sweetreboot=86400 on the built-in line (osfmk/arm/arm_init.c) has been the only thing that armed it on a phone,
 * which is why a line without sweetreboot (9 November) left a panicked phone on screen until someone held the keys,
 * and why every boot went back to TWRP after a day; sweetpanic=1 keeps the first without the second
 * (docs/ios27/SLEEP.md in scion-kernel). Off by default: nothing changes until a line names it.
 */
#define STARLTE_PMU_PA          0x14060000
#define STARLTE_PMSG_PA         0xFED14000
#define STARLTE_PMSG_DATA       0x3F00u         /* the loader's cap, clear of the UEFI latches */
static volatile uint32_t *starlte_pmu_va;
static volatile uint8_t *starlte_pmsg_va;
extern char *debug_buf_base;
extern char *debug_buf_ptr;
static void starlte_hwdog_last_feed(void);      /* the SoC watchdog (below): one feed before a reset path */
static void starlte_swd_clean_end(void);        /* its record (below): this boot ends by a deliberate reset */

/* The PMU reset with INFORM3 = 0x12345674 (recovery) or 0x12345670 (S-Boot boots BOOT); INFORM2 = 0x12345678. */
static void
starlte_reset_inform(uint32_t inform3)
{
	volatile uint32_t *pmu = starlte_pmu_va;
	if (pmu == NULL) {
		return;
	}
	(void)ml_set_interrupts_enabled(FALSE);
	pmu[0x808 / 4] = 0x12345678U;
	pmu[0x80c / 4] = inform3;
	__asm__ volatile ("dsb sy" ::: "memory");
	pmu[0x400 / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

static void
starlte_reset_to_recovery(void)
{
	if (starlte_pmu_va == NULL) {
		return;
	}
	starlte_swd_clean_end();
	starlte_reset_inform(0x12345674U);
}

static void
starlte_pmsg_put(volatile uint8_t *d, uint32_t *o, const char *s, uint32_t n)
{
	while (n-- > 0 && *o < STARLTE_PMSG_DATA) {
		d[(*o)++] = (uint8_t)*s++;
	}
}

/*
 * The panic log's head (panic string, panicked thread, backtrace; its tail is
 * the binary stackshot) and the console's last lines before the panic, into
 * the ramoops pmsg ring that TWRP shows as /sys/fs/pstore/pmsg-ramoops-0.
 * With panic_head false (the warm restart's handoff, starlte_pmsg_note) only
 * the header and the console's last lines.
 */
static void
starlte_pmsg_console(const char *hdr, bool panic_head)
{
	static const char mid[] = "\n--- console before the panic:\n";
	volatile uint32_t *h = (volatile uint32_t *)(void *)starlte_pmsg_va;
	volatile uint8_t *d;
	const char *b = debug_buf_base, *e = debug_buf_ptr;
	const char *ring;
	uint32_t rsize, o = 0;
	uint64_t total;

	if (h != NULL) {
		d = starlte_pmsg_va + 12;
		starlte_pmsg_put(d, &o, hdr, (uint32_t)strlen(hdr));
		if (panic_head) {
			if (b != NULL && e > b) {
				starlte_pmsg_put(d, &o, b, (uint32_t)MIN(e - b, 11 * 1024));
			}
			starlte_pmsg_put(d, &o, mid, sizeof(mid) - 1);
		}
		a5xelte_log_snapshot(&ring, &rsize, &total);
		/* a note leaves 2 KiB for the loader's lines after it (the ring wraps over the oldest bytes) */
		uint64_t n = MIN(total, MIN((uint64_t)rsize, (uint64_t)(STARLTE_PMSG_DATA - o - (panic_head ? 0 : 2048))));
		for (uint64_t k = total - n; k < total; k++) {
			starlte_pmsg_put(d, &o, &ring[k % rsize], 1);
		}
		h[0] = 0x43474244U;                     /* "DBGC" */
		h[1] = o % STARLTE_PMSG_DATA;
		h[2] = o;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
starlte_panic_to_recovery(void)
{
	starlte_hwdog_last_feed();
	starlte_pmsg_console("STARBITE: XNU panic (sweetreboot), panic log head:\n", true);
	starlte_reset_to_recovery();
}

/*
 * The warm restart (bsd/dev/starlte_warm.c) right before it leaves this kernel: `hdr` and the console's last lines into
 * the pmsg ring (the loader appends its own lines after them), so that TWRP shows how far a warm restart got whatever
 * ends it. Nothing when the ring was not mapped (no sweetreboot=, sweetwdog= or console mapping at boot).
 */
void
starlte_pmsg_note(const char *hdr)
{
	starlte_pmsg_console(hdr, false);
}

/*
 * One line appended to the pmsg ring as the loader appends (xnuloader/sboot xnu_boot.c pmsg_put: a ring that is not a
 * ring is started again). For the warm restart's steps once interrupts are off, when printf may not be called (XNU
 * panics "Console I/O from interrupt-disabled context"). Nothing when the ring was not mapped.
 */
void
starlte_pmsg_append(const char *s)
{
	volatile uint32_t *h = (volatile uint32_t *)(void *)starlte_pmsg_va;
	volatile uint8_t *d;

	if (h == NULL) {
		return;
	}
	d = starlte_pmsg_va + 12;
	if (h[0] != 0x43474244U || h[1] >= STARLTE_PMSG_DATA || h[2] > STARLTE_PMSG_DATA) {
		h[0] = 0x43474244U;                     /* "DBGC" */
		h[1] = 0;
		h[2] = 0;
	}
	for (; *s != '\0'; s++) {
		uint32_t start = h[1];
		d[start] = (uint8_t)*s;
		h[1] = (start + 1) % STARLTE_PMSG_DATA;
		if (h[2] < STARLTE_PMSG_DATA) {
			h[2] = h[2] + 1;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

void
starlte_reboot_setup(void)
{
	starlte_pmu_va = (volatile uint32_t *)ml_io_map(STARLTE_PMU_PA, PAGE_SIZE);
	starlte_pmsg_va = (volatile uint8_t *)ml_io_map(STARLTE_PMSG_PA, 0x4000);
	if (starlte_pmu_va != NULL && starlte_pmsg_va != NULL) {
		sweet_panic_hook = starlte_panic_to_recovery;
	}
	printf("HEROLTE LOG: sweetreboot armed (PMU %p, pmsg %p, panics reset too)\n",
	    starlte_pmu_va, starlte_pmsg_va);       /* (the same line for sweetpanic= and sweetwdog=: logs are read for it) */
}

bool
starlte_reboot_pmu_mapped(void)
{
	return starlte_pmu_va != NULL;
}

/* Armed as soon as kmem works, so early panics reach TWRP too. */
/*
 * Boot-arg sweethalt=1: restart and power off from iOS (the power menu's slider, Settings > General > Shut Down, a
 * restart asked by any daemon). Without it this tree has no PE_halt_restart, so halt_all_cpus() printed "MACH Reboot" or
 * "CPU halted" and spun: the panel kept its last frame and the phone looked hung until someone held the keys.
 *   restart (kPERestartCPU; never during a panic, which keeps sweetreboot's way to recovery): INFORM2 = 0x12345678, INFORM3 = 0x12345670 (Samsung's reset reason
 *     "unknown" = a plain restart: S-Boot boots BOOT, i.e. iOS again; 0x12345674 would be recovery), SWRESET.
 *   power off (kPEHaltCPU, kPEUPSDelayHaltCPU): PS_HOLD low (PMU PS_HOLD_CONTROL 0x330C bit 8, as Samsung's kernel ends a
 *     power-off). A charger or a held power key keeps the PMIC up; if the phone still runs a second later it restarts
 *     as above instead (Samsung goes to its charging screen there).
 * Off by default. Lines "STARLTE HALT: ...".
 *
 * Boot-arg halt_off= (the Note9's halt_off from cooblg's port on Scion's ios-16.5 kernel, hakios.exynos_poweroff.c; on by
 * default on the 9810 phones): the power-off half of the above without sweethalt=, so that a shut-down phone is off and not a
 * phone frozen on its last frame. 1 (the default): a power-off (kPEHaltCPU) first darkens the panel (DCS display off, 28, or
 * with panel_sleep=1 its sleep-in: hakios_s6e3ha8_display(), hakios_s6e3ha8_power()), then PS_HOLD low as above; still running
 * a second later (a charger, the power key), a restart into the system. A restart, and every panic, stay as they were without
 * sweethalt= (nothing here). sweethalt=1 is as before, and takes the panel dark too; it is among this kernel's built-in
 * defaults (osfmk/arm/arm_init.c), so on the phones halt_off=1 adds the panel step. halt_off=0: the power-off exactly as before
 * (PS_HOLD alone with sweethalt=1; without it, no power-off: the CPU halted on its last frame). (Scion's halt_off=2, the APM stopped first, has never been run anywhere: not here.)
 */
#define STARLTE_PS_HOLD_PAGE    0x14063000
#define STARLTE_PS_HOLD_OFF     0x30C
static volatile uint32_t *starlte_halt_pmu_va, *starlte_halt_ps_hold_page;
static bool starlte_halt_all;           /* sweethalt=1: restart and power off; else halt_off=1 alone: power off only */
static uint32_t starlte_halt_off = 1;   /* halt_off= (0: the power-off exactly as before, no panel step) */

__attribute__((noreturn))
static void
starlte_reset_normal(void)
{
	volatile uint32_t *pmu = starlte_halt_pmu_va;
	(void)ml_set_interrupts_enabled(FALSE);
	starlte_swd_clean_end();
	pmu[0x808 / 4] = 0x12345678U;
	pmu[0x80c / 4] = 0x12345670U;
	__asm__ volatile ("dsb sy" ::: "memory");
	pmu[0x400 / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

static int
starlte_halt_restart(unsigned int type)
{
	/* A panic keeps its own way out (sweetreboot's hook: the log into pmsg, recovery), never a restart into the system:
	 * a panic at every boot must end in TWRP, not in a loop. */
	if (panic_active()) {
		if (!starlte_halt_all) {
			return -1;      /* (halt_off= alone: a panic's way out is as without either) */
		}
		if (sweet_panic_hook != NULL && (type == kPERestartCPU || type == kPEPanicRestartCPU ||
		    type == kPEPanicRestartCPUNoCallouts)) {
			sweet_panic_hook();
		}
		return -1;
	}
	switch (type) {
	case kPERestartCPU:
		if (!starlte_halt_all) {
			return -1;      /* (halt_off= alone: a restart as without it) */
		}
		starlte_warm_from_restart();    /* sweetwarm=2: a warm restart instead, when it can be had (returns if not) */
		starlte_hwdog_last_feed();
		printf("STARLTE HALT: restart (type %u): PMU reset into the system\n", type);
		delay(50 * 1000);               /* the line out on the USB console */
		starlte_reset_normal();
	case kPEHaltCPU:
	case kPEUPSDelayHaltCPU: {
		volatile uint32_t *ps_hold = starlte_halt_ps_hold_page + STARLTE_PS_HOLD_OFF / 4;
		uint32_t v = *ps_hold;
		starlte_hwdog_last_feed();
		if (starlte_halt_off != 0) {
			/* the panel dark first: with only PS_HOLD a phone that stays up (a charger) shows its last frame */
			int e = ml_get_interrupts_enabled() ? hakios_s6e3ha8_display(false) : EDEADLK;  /* (its lock: not with interrupts off) */

			if (e == EBUSY) {
				e = hakios_s6e3ha8_power(false);        /* (panel_sleep=1: its sleep-in) */
			}
			printf("STARLTE HALT: power off: the panel %s (%d)\n", e == 0 ? "dark" : "NOT darkened", e);
		}
		printf("STARLTE HALT: power off (type %u): PS_HOLD_CONTROL %08x, PS_HOLD low\n", type, v);
		delay(50 * 1000);
		*ps_hold = v & ~(1u << 8);
		__asm__ volatile ("dsb sy" ::: "memory");
		delay(1000 * 1000);
		printf("STARLTE HALT: still running a second after PS_HOLD (%08x: a charger or the power key): restart instead\n",
		    *ps_hold);
		delay(50 * 1000);
		starlte_reset_normal();
	}
	default:
		return -1;
	}
}

static void
starlte_halt_setup(void)
{
	uint32_t on = 0, halt_off = 1;
	(void)PE_parse_boot_argn("sweethalt", &on, sizeof(on));
	(void)PE_parse_boot_argn("halt_off", &halt_off, sizeof(halt_off));
	starlte_halt_off = halt_off;
	if (on == 0 && halt_off == 0) {
		printf("STARLTE HALT: halt_off=0, no sweethalt=: a power-off halts the CPU on its last frame\n");
		return;
	}
	starlte_halt_all = on != 0;
	starlte_halt_pmu_va = (volatile uint32_t *)ml_io_map(STARLTE_PMU_PA, PAGE_SIZE);
	starlte_halt_ps_hold_page = (volatile uint32_t *)ml_io_map(STARLTE_PS_HOLD_PAGE, PAGE_SIZE);
	if (starlte_halt_pmu_va != NULL && starlte_halt_ps_hold_page != NULL) {
		PE_halt_restart = starlte_halt_restart;
	}
	printf("STARLTE HALT: sweethalt=%u halt_off=%u: %s %s (PMU %p, PS_HOLD page %p)\n", on, halt_off,
	    on != 0 ? "restart and power off" : "power off (the panel dark, PS_HOLD)",
	    PE_halt_restart == starlte_halt_restart ? "armed" : "NOT armed", starlte_halt_pmu_va, starlte_halt_ps_hold_page);
}

/*
 * kern.sweethalt_test (USB console "sysctl kern.sweethalt_test=N"; 1 only with sweethalt=1, 2 with it or halt_off=1): the system's own way down, as
 * reboot(2) takes it (file systems synced and unmounted), from a kernel thread: 1 = restart, 2 = power off.
 */
#include <sys/sysctl.h>
#include <sys/reboot.h>
static void
starlte_halt_test_thread(void *arg, __unused wait_result_t wr)
{
	int howto = (int)(uintptr_t)arg;
	printf("STARLTE HALT: test: reboot_kernel(%s)\n", howto == RB_HALT ? "RB_HALT" : "RB_AUTOBOOT");
	(void)reboot_kernel(howto, NULL);
}

static int
starlte_halt_test_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);
	thread_t thread;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (PE_halt_restart != starlte_halt_restart || (value != 1 && value != 2) || (value == 1 && !starlte_halt_all)) {
		return EINVAL;
	}
	if (kernel_thread_start(starlte_halt_test_thread, (void *)(uintptr_t)(value == 2 ? RB_HALT : RB_AUTOBOOT), &thread) ==
	    KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweethalt_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_halt_test_sysctl, "I", "sweethalt=1 test: 1 = restart, 2 = power off, the way reboot(2) goes");

static void
starlte_reboot_early(void)
{
	uint32_t secs = 0, panics = 0;
	(void)PE_parse_boot_argn("sweetpanic", &panics, sizeof(panics));
	if ((PE_parse_boot_argn("sweetreboot", &secs, sizeof(secs)) && secs != 0) || panics != 0) {
		starlte_reboot_setup();
		if (secs == 0) {
			printf("HEROLTE LOG: sweetpanic=%u: a panic resets into TWRP with its log in pmsg; no timed reset\n", panics);
		}
	} else {
		/* The USB console's "return" resets through the PMU too (starlte_reboot_recovery): mapped here, at boot, with
		 * or without sweetreboot, so that a command line without it still has its way out (9 Nov: a test cmdline
		 * without sweetreboot left "return" printing "PMU mapping failed" in a loop). Nothing is written until asked. */
		starlte_pmu_va = (volatile uint32_t *)ml_io_map(STARLTE_PMU_PA, PAGE_SIZE);
	}
	starlte_halt_setup();
}
STARTUP(KMEM, STARTUP_RANK_LAST, starlte_reboot_early);

/*
 * sweetreboot=N with no UFS log (rd=sdroot0, rd=md0, a read-only UFS root):
 * herolte_log_start() never starts the log thread there, so its N-second reset
 * never came and a hang needed the buttons (macOS t0 boot, 2026-11-03). This
 * thread does it N seconds after boot unless the UFS log thread took over:
 * the console tail goes to the ramoops pmsg ring, then the reset into TWRP.
 */
static void
starlte_reboot_timer_thread(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	uint32_t secs = 0;
	PE_parse_boot_argn("sweetreboot", &secs, sizeof(secs));
	(void)tsleep(&chan, PZERO, "sweetreboot", (int)(secs * hz));
	if (herolte_log_is_started()) {
		/* herolte_log_thread flushes and resets itself; iOS 27 on STARLTE: if it
		 * is stuck (UFS write hung, or it stopped on a write error), reset anyway
		 * 60 s later with the console tail in pmsg. */
		(void)tsleep(&chan, PZERO, "sweetreboot", (int)(60 * hz));
	}
	printf("HEROLTE LOG: sweetreboot=%u reached, log thread %s: console tail to pmsg, reset to recovery\n",
	    secs, herolte_log_is_started() ? "did not reset in 60 s" : "never started");
	{
		/* sdlog=1: the whole kernel log ring to the card's test range too (starlte_sd.c) */
		int lr = starlte_sd_dump_log(msgbufp->msg_bufc, (uint32_t)msgbufp->msg_size, (uint32_t)msgbufp->msg_bufx);
		printf("HEROLTE LOG: kernel log to card: %d\n", lr);
	}
	starlte_dump_file();
	starlte_panic_to_recovery();    /* no panic log: header + console tail */
}

static void
starlte_reboot_timer(void)
{
	uint32_t secs = 0;
	thread_t th;
	if (PE_parse_boot_argn("sweetreboot", &secs, sizeof(secs)) && secs > 1 && starlte_pmu_va != NULL &&
	    kernel_thread_start(starlte_reboot_timer_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		printf("HEROLTE LOG: sweetreboot timer %u s armed (independent of the UFS log)\n", secs);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, starlte_reboot_timer);

/*
 * Boot-arg sweetwdog=SECONDS (0 or absent: off; at least 60): a watchdog for hard hangs. A phone that stops with no
 * panic (9 November: dead 66 s into a boot, the console gone, nothing in pstore) never comes back by itself.
 *
 * Every 2 s a timer call (so: from the timer interrupt, with no thread to schedule and no lock taken) looks at two signs
 * of life. The kernel's: a thread of ordinary priority that wakes every second and notes the time. User space's: a
 * system call or Mach trap from EL0 since the last look (sweet_wdog_mark, osfmk/arm64/sleh.c). The watchdog is armed
 * by the first system call it sees, so a boot that never reaches user space is the panic paths' business, not its.
 * When either sign is older than SECONDS it writes one line (which sign, both ages, the uptime) and the console's
 * tail into the ramoops pmsg ring, as a panic does (TWRP: /sys/fs/pstore/pmsg-ramoops-0), and resets into recovery
 * through the PMU. It cannot see a hang in which no CPU takes timer interrupts any more (that needs the SoC's own
 * watchdog timer, which this kernel does not drive), nor one on the single CPU its timer call lives on.
 *
 * kern.sweetwdog_test (the USB console: "sysctl kern.sweetwdog_test=N") provokes it without hanging anything:
 * 1 = signs of life from user space are not counted any more, 2 = the kernel thread stops noting the time.
 * kern.sweetwdog_ages reads "kernel-age user-age" in ms as the last look saw them.
 */
#include <kern/timer_call.h>
#include <sys/sysctl.h>
#include <arm64/sweet_a64e.h>          /* sweet_wdog_mark */
static uint32_t starlte_wdog_secs, starlte_wdog_test, starlte_wdog_armed;
static volatile uint64_t starlte_wdog_kbeat, starlte_wdog_ubeat;
static uint64_t starlte_wdog_limit, starlte_wdog_step, starlte_wdog_kage_ms, starlte_wdog_uage_ms;
static timer_call_data_t starlte_wdog_tc;
static char starlte_wdog_why[160];
/* (CTLFLAG_KERN: the USB console's "sysctl kern.sweetwdog_test=N" is the kernel's own kernel_sysctlbyname) */
SYSCTL_UINT(_kern, OID_AUTO, sweetwdog_test, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &starlte_wdog_test, 0,
    "hang watchdog test: 1 = ignore user space's signs of life, 2 = stop the kernel thread's");
SYSCTL_QUAD(_kern, OID_AUTO, sweetwdog_kernel_age_ms, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &starlte_wdog_kage_ms,
    "hang watchdog: ms since the kernel thread's last sign of life, at the last look");
SYSCTL_QUAD(_kern, OID_AUTO, sweetwdog_user_age_ms, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &starlte_wdog_uage_ms,
    "hang watchdog: ms since user space's last system call, at the last look");


/*
 * The SoC's own watchdog behind sweetwdog: WDT1 (registers, clock and PMU bits in starlte_hwdog.h, which the host test
 * tools/tests/sweet_hwdog runs too). Armed for 80 s by sweetwdog's thread as it starts the tick, and fed by every tick
 * (2 s) after, so a hang the software watchdog cannot see (no CPU takes the timer interrupt any more, or the tick's own
 * CPU is stuck) resets the phone within 80 s.
 * Boot-arg sweethwdog=0 leaves it off (on wherever sweetwdog= is on the line). Never armed with debug= DB_HALT.
 *
 * Who stops it, and how (lines "STARLTE HWDOG: ..."):
 *   - a system sleep does not stop it: the boot CPU's wait loop (osfmk/arm64/sweet_suspend.c) calls
 *     starlte_hwdog_sleep_feed() on every turn, since the tick does not run asleep (mach_absolute_time() is paused
 *     there). A sleep whose loop hangs is reset 80 s later. starlte_hwdog_suspend()/_resume() stay for a sleep path
 *     that cannot feed it;
 *   - the warm restart: starlte_hwdog_handover() (no more feeding; starlte_warm.c then arms WDT1 for its own 60 s and
 *     the loader stops it);
 *   - the kernel debugger: sweet_debugger_hook, before KDP waits (stopped, for good);
 *   - a restart or power-off (starlte_halt_restart), a panic (the reset into recovery) and the software watchdog's own
 *     reset: fed once and left running, the backstop of that path should it hang.
 * kern.sweethwdog reads 0 off, 1 running, 2 suspended, 3 handed over, 4 stopped for the debugger.
 * kern.sweethwdog_test=1 stops the feeding (the test of the hardware path: the phone resets within 80 s with no line).
 * kern.sweethwdog_test=2 wedges: the next tick spins forever in its timer interrupt (interrupts off on that CPU, so the
 * tick, the software watchdog and that CPU are all stuck: the hang sweetwdog cannot see). Only WDT1 gets the phone out.
 */
#include "starlte_hwdog.h"
static struct starlte_hwdog starlte_hwdog;
static uint32_t starlte_hwdog_want, starlte_hwdog_state_ro;
static volatile uint32_t *starlte_swd_rec;      /* the SWD1 record (starlte_hwdog.h), in the pmsg mapping */
static uint32_t starlte_swd_rec_always, starlte_swd_inform3 = STARLTE_INFORM3_BOOT, starlte_swd_ticks;
static char starlte_swd_last[200] = "none";
SYSCTL_STRING(_kern, OID_AUTO, sweetwdog_last, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, starlte_swd_last,
    sizeof(starlte_swd_last), "how the previous boot ended, as the watchdog record saw it");

static uint32_t
starlte_uptime_s(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / NSEC_PER_SEC);
}

static void
starlte_swd_clean_end(void)
{
	starlte_swd_end(starlte_swd_rec, STARLTE_SWD_CLEAN, starlte_uptime_s());
}

/* INFORM2/3 preset for a reset no code sees (WDT1's): only the two values every reset path here writes. */
static void
starlte_swd_preset(uint32_t inform3)
{
	if (starlte_pmu_va != NULL && starlte_hwdog.state == HWDOG_RUNNING) {
		starlte_pmu_va[0x808 / 4] = 0x12345678U;
		starlte_pmu_va[0x80c / 4] = inform3;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}
static int
starlte_hwdog_state_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	starlte_hwdog_state_ro = starlte_hwdog.state;
	return sysctl_handle_int(oidp, &starlte_hwdog_state_ro, 0, req);
}
SYSCTL_PROC(_kern, OID_AUTO, sweethwdog, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_hwdog_state_sysctl, "I",
    "SoC watchdog (WDT1): 0 off, 1 running, 2 suspended for a sleep, 3 handed to the warm restart, 4 stopped for the debugger");
/* The wedge is announced here, as the value is written: the tick itself runs in the timer interrupt with interrupts off,
 * where a console line panics the kernel ("Console I/O from interrupt-disabled context", phone 1, 18 Dec), and a panic
 * would take the phone down the panic path instead of leaving it for WDT1. */
static int
starlte_hwdog_test_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint32_t v = starlte_hwdog.test;
	int e = sysctl_handle_int(oidp, &v, 0, req);

	if (e != 0 || req->newptr == USER_ADDR_NULL) {
		return e;
	}
	if (v == 2) {
		printf("STARLTE HWDOG: test wedge: the next tick sticks with interrupts off, WDT1 must reset within %u s\n",
		    STARLTE_HWDOG_SECS);
	} else if (v == 1) {
		printf("STARLTE HWDOG: test: feeding stopped, WDT1 must reset within %u s\n", STARLTE_HWDOG_SECS);
	}
	starlte_hwdog.test = v;
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweethwdog_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_hwdog_test_sysctl, "I",
    "SoC watchdog test: 1 = sweetwdog's tick stops feeding WDT1, 2 = the tick wedges with interrupts off (resets within 80 s)");

void
starlte_hwdog_suspend(void)
{
	boolean_t on = ml_set_interrupts_enabled(FALSE);
	starlte_hwdog_core_stop(&starlte_hwdog, HWDOG_SUSPENDED);
	(void)ml_set_interrupts_enabled(on);
}

void
starlte_hwdog_resume(void)
{
	boolean_t on = ml_set_interrupts_enabled(FALSE);
	starlte_hwdog_core_resume(&starlte_hwdog);
	starlte_swd_preset(starlte_swd_inform3);
	(void)ml_set_interrupts_enabled(on);
}

void
starlte_hwdog_handover(void)
{
	boolean_t on = ml_set_interrupts_enabled(FALSE);
	starlte_hwdog_core_stop(&starlte_hwdog, HWDOG_HANDED_OVER);
	starlte_swd_clean_end();                        /* a warm restart is deliberate */
	(void)ml_set_interrupts_enabled(on);
}

/* From the wait loop of a system sleep (interrupts off, console suspended): no lock, no log. */
void
starlte_hwdog_sleep_feed(void)
{
	(void)starlte_hwdog_core_sleep_feed(&starlte_hwdog);
}

uint64_t
starlte_hwdog_sleep_feeds(void)
{
	return starlte_hwdog.sleep_feeds;
}

int
starlte_hwdog_sleep_unsafe(void)
{
	return starlte_hwdog_core_sleep_unsafe(&starlte_hwdog);
}

static void
starlte_hwdog_last_feed(void)
{
	starlte_hwdog_core_last_feed(&starlte_hwdog);
}

static void
starlte_hwdog_debugger(void)
{
	starlte_hwdog_core_stop(&starlte_hwdog, HWDOG_DEBUGGER);
	starlte_swd_clean_end();
}

/* At boot: the record read (how the previous boot ended) and rewritten for this one; one line to the console and pmsg. */
static void
starlte_swd_boot_note(void)
{
	struct starlte_swd prev;
	int pv = 0, pw = 0;
	uint32_t rst = starlte_pmu_va != NULL ? starlte_pmu_va[0x404 / 4] : 0;

	if (starlte_pmsg_va == NULL) {
		return;
	}
	(void)PE_parse_boot_argn("sweetwdogrec", &starlte_swd_rec_always, sizeof(starlte_swd_rec_always));
	starlte_swd_rec = (volatile uint32_t *)(uintptr_t)(starlte_pmsg_va + (STARLTE_SWD_PA - STARLTE_PMSG_PA));
	starlte_swd_inform3 = starlte_swd_boot(starlte_swd_rec, rst, starlte_swd_rec_always != 0, &prev, &pv, &pw);
	if (pw) {
		snprintf(starlte_swd_last, sizeof(starlte_swd_last),
		    "the last boot ended by %s after %u s (rst_stat now 0x%x); %u watchdog ends in a row, %u s; a watchdog reset "
		    "now goes to %s", (prev.flags & STARLTE_SWD_SWFIRE) ? "sweetwdog (no sign of life)" :
		    "no clean end (WDT1, or the keys held)", prev.up_s, rst, starlte_swd_rec[4], starlte_swd_rec[5],
		    starlte_swd_inform3 == STARLTE_INFORM3_RECOV ? "recovery" : "the system");
	} else {
		snprintf(starlte_swd_last, sizeof(starlte_swd_last), "%s (rst_stat 0x%x); a watchdog reset goes to %s",
		    pv ? "the last boot ended cleanly" : "no record (a cold boot, or a UEFI boot cleared it)", rst,
		    starlte_swd_inform3 == STARLTE_INFORM3_RECOV ? "recovery" : "the system");
	}
	printf("STARLTE HWDOG: %s\n", starlte_swd_last);
	if (pw) {
		char l[240];
		snprintf(l, sizeof(l), "STARBITE: watchdog record: %s\n", starlte_swd_last);
		starlte_pmsg_append(l);
	}
}

static void
starlte_hwdog_setup(void)
{
	uint32_t on = 1, dbg = 0;
	(void)PE_parse_boot_argn("sweethwdog", &on, sizeof(on));
	(void)PE_parse_boot_argn("debug", &dbg, sizeof(dbg));
	if (on == 0 || (dbg & DB_HALT)) {
		printf("STARLTE HWDOG: off (%s)\n", on == 0 ? "sweethwdog=0" : "debug= has DB_HALT");
		return;
	}
	starlte_hwdog.pmu = starlte_pmu_va;
	starlte_hwdog.wdt = (volatile uint32_t *)ml_io_map(STARLTE_WDT1_PA, PAGE_SIZE);
	if (starlte_hwdog.wdt == NULL) {
		printf("STARLTE HWDOG: off (WDT1 not mapped)\n");
		return;
	}
	sweet_debugger_hook = starlte_hwdog_debugger;
	starlte_hwdog_want = 1;
	starlte_swd_boot_note();
}

/* From the timer interrupt: the reason and the console's tail into the pmsg ring, then the reset. No lock, no allocation. */
static void
starlte_wdog_fire(void)
{
	static const char mid[] = "--- console before the hang:\n";
	volatile uint32_t *h = (volatile uint32_t *)(void *)starlte_pmsg_va;
	const char *ring;
	uint32_t rsize, o = 0;
	uint64_t total;

	if (h != NULL) {
		volatile uint8_t *d = starlte_pmsg_va + 12;
		starlte_pmsg_put(d, &o, starlte_wdog_why, (uint32_t)strlen(starlte_wdog_why));
		starlte_pmsg_put(d, &o, mid, sizeof(mid) - 1);
		a5xelte_log_snapshot(&ring, &rsize, &total);
		uint64_t n = MIN(total, MIN((uint64_t)rsize, (uint64_t)(STARLTE_PMSG_DATA - o)));
		for (uint64_t k = total - n; k < total; k++) {
			starlte_pmsg_put(d, &o, &ring[k % rsize], 1);
		}
		h[0] = 0x43474244U;                     /* "DBGC" */
		h[1] = o % STARLTE_PMSG_DATA;
		h[2] = o;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	starlte_hwdog_last_feed();
	if (starlte_swd_rec != NULL) {
		starlte_swd_end(starlte_swd_rec, STARLTE_SWD_SWFIRE, starlte_uptime_s());
		starlte_reset_inform(starlte_swd_alive(starlte_swd_rec, starlte_uptime_s(), starlte_swd_rec_always != 0));
	}
	starlte_reset_to_recovery();                    /* (no record: as before) */
}

static void
starlte_wdog_tick(__unused timer_call_param_t p0, __unused timer_call_param_t p1)
{
	uint64_t now = mach_absolute_time(), kage = 0, uage = 0;

	if (starlte_hwdog.test == 2 && starlte_hwdog.state == HWDOG_RUNNING) {
		/* the deliberate wedge (kern.sweethwdog_test=2): stuck here, in the timer interrupt, for good; silent (no console
		 * I/O with interrupts off: that panics), announced by the sysctl that set it */
		for (;;) {
			__asm__ volatile ("yield" ::: "memory");
		}
	}
	if (sweet_wdog_mark != 0) {
		if (starlte_wdog_test != 1) {
			starlte_wdog_ubeat = now;
			if (!starlte_wdog_armed) {
				starlte_wdog_armed = 1;         /* (the first system call: user space is up) */
				starlte_wdog_kbeat = now;
			}
		}
		sweet_wdog_mark = 0;
	}
	if (starlte_wdog_armed) {
		kage = now - starlte_wdog_kbeat;
		uage = now - starlte_wdog_ubeat;
		absolutetime_to_nanoseconds(kage, &starlte_wdog_kage_ms);
		absolutetime_to_nanoseconds(uage, &starlte_wdog_uage_ms);
		starlte_wdog_kage_ms /= NSEC_PER_MSEC;
		starlte_wdog_uage_ms /= NSEC_PER_MSEC;
		if (kage > starlte_wdog_limit || uage > starlte_wdog_limit) {
			uint64_t up = 0;
			absolutetime_to_nanoseconds(now, &up);
			snprintf(starlte_wdog_why, sizeof(starlte_wdog_why),
			    "STARBITE: HANG WATCHDOG (sweetwdog=%u): no sign of life from %s; kernel thread %llu ms ago, user space %llu ms ago, "
			    "up %llu s, test %u\n", starlte_wdog_secs, kage > starlte_wdog_limit ? "the kernel's thread" : "user space",
			    starlte_wdog_kage_ms, starlte_wdog_uage_ms, up / NSEC_PER_SEC, starlte_wdog_test);
			starlte_wdog_fire();
		}
	}
	starlte_hwdog_core_tick(&starlte_hwdog);
	if (starlte_swd_rec != NULL && ++starlte_swd_ticks % 5 == 0) {        /* every 10 s */
		uint32_t i3 = starlte_swd_alive(starlte_swd_rec, starlte_uptime_s(), starlte_swd_rec_always != 0);
		if (i3 != starlte_swd_inform3) {
			starlte_swd_inform3 = i3;
			starlte_swd_preset(i3);
		}
	}
	timer_call_enter(&starlte_wdog_tc, now + starlte_wdog_step, TIMER_CALL_SYS_CRITICAL);
}

static void
starlte_wdog_thread(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	/* armed from here, a running thread, not from the start-up hook: the timer calls are surely up */
	timer_call_setup(&starlte_wdog_tc, starlte_wdog_tick, NULL);
	if (starlte_hwdog_want) {
		/* armed right before the tick that feeds it starts: no boot phase runs under WDT1 without the tick */
		boolean_t on = ml_set_interrupts_enabled(FALSE);
		starlte_hwdog_core_run(&starlte_hwdog);
		starlte_swd_preset(starlte_swd_inform3);
		(void)ml_set_interrupts_enabled(on);
		printf("STARLTE HWDOG: WDT1 armed for %u s (count %u), fed every 2 s by sweetwdog's tick\n",
		    STARLTE_HWDOG_SECS, STARLTE_HWDOG_COUNT);
	}
	timer_call_enter(&starlte_wdog_tc, mach_absolute_time() + starlte_wdog_step, TIMER_CALL_SYS_CRITICAL);
	for (;;) {
		if (starlte_wdog_test != 2) {
			starlte_wdog_kbeat = mach_absolute_time();
		}
		(void)tsleep(&chan, PZERO, "sweetwdog", hz);
	}
}

static void
starlte_wdog_start(void)
{
	uint32_t secs = 0;
	thread_t th;
	if (!PE_parse_boot_argn("sweetwdog", &secs, sizeof(secs)) || secs == 0) {
		return;
	}
	if (secs < 60) {
		secs = 60;
	}
	if (starlte_pmu_va == NULL || starlte_pmsg_va == NULL) {
		starlte_reboot_setup();                 /* (no sweetreboot on the line: the reset's mappings are still needed) */
	}
	if (starlte_pmu_va == NULL) {
		printf("HEROLTE LOG: sweetwdog: not armed (no PMU mapping)\n");
		return;
	}
	starlte_wdog_secs = secs;
	starlte_hwdog_setup();
	nanoseconds_to_absolutetime((uint64_t)secs * NSEC_PER_SEC, &starlte_wdog_limit);
	nanoseconds_to_absolutetime(2ull * NSEC_PER_SEC, &starlte_wdog_step);
	starlte_wdog_kbeat = starlte_wdog_ubeat = mach_absolute_time();
	sweet_wdog_mark = 0;                            /* the first system call arms it */
	if (kernel_thread_start(starlte_wdog_thread, NULL, &th) != KERN_SUCCESS) {
		sweet_wdog_mark = 1;
		printf("HEROLTE LOG: sweetwdog: not armed (no thread)\n");
		return;
	}
	thread_deallocate(th);
	printf("HEROLTE LOG: sweetwdog=%u: the hang watchdog starts with the first system call (looks every 2 s; "
	    "kern.sweetwdog_test provokes it)\n", secs);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, starlte_wdog_start);

/*
 * Boot-arg scionup=1 (off by default): the loader's boot record gets its "user space is up" mark, so that the loader
 * can tell a boot that reached user space from one that did not (its failed-boot fallback; the record's layout and
 * owner: the loader's docs/BOOT-RECORD.md). The record is 64 bytes at PA 0x91ffe000, the loader's but for two words:
 * when its first eight bytes are the magic "SCIONBR1", the sequence number at +0x08 is copied to +0x2c and "SNUP" is
 * written at +0x28, once per boot, at the first system call from user space (the same sign of life the hang watchdog
 * uses, seen within a second by a thread that then ends). No other byte of the page is written; without the magic,
 * nothing is. The page is mapped at boot, not when the mark is made.
 */
#define SCION_BOOT_RECORD_PA    0x91ffe000ULL
#define SCION_BOOT_RECORD_MAGIC 0x3152424e4f494353ULL   /* "SCIONBR1" */
#define SCION_BOOT_RECORD_UP    0x50554e53U             /* "SNUP" */
static volatile uint8_t *starlte_bootrec_va;

static void
starlte_upmark_thread(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	/* (with the watchdog on, its look clears the mark every 2 s: its "armed" says the same) */
	while (sweet_wdog_mark == 0 && !starlte_wdog_armed) {
		(void)tsleep(&chan, PZERO, "scionup", hz);
	}
	volatile uint8_t *r = starlte_bootrec_va;
	if (*(volatile uint64_t *)(void *)r == SCION_BOOT_RECORD_MAGIC) {
		uint32_t seq = *(volatile uint32_t *)(void *)(r + 0x08);
		*(volatile uint32_t *)(void *)(r + 0x2c) = seq;
		__asm__ volatile ("dsb sy" ::: "memory");
		*(volatile uint32_t *)(void *)(r + 0x28) = SCION_BOOT_RECORD_UP;
		__asm__ volatile ("dsb sy" ::: "memory");
		printf("HEROLTE LOG: scionup: the loader's boot record (sequence %u) is marked: user space is up\n", seq);
	} else {
		printf("HEROLTE LOG: scionup: no boot record of the loader's at %#llx (no magic): nothing written\n", SCION_BOOT_RECORD_PA);
	}
}

static void
starlte_upmark_start(void)
{
	uint32_t on = 0;
	thread_t th;
	if (!PE_parse_boot_argn("scionup", &on, sizeof(on)) || on == 0) {
		return;
	}
	starlte_bootrec_va = (volatile uint8_t *)ml_io_map(SCION_BOOT_RECORD_PA, PAGE_SIZE);
	if (starlte_bootrec_va == NULL) {
		printf("HEROLTE LOG: scionup: the boot record's page is not mapped: no mark\n");
		return;
	}
	if (starlte_wdog_secs == 0) {
		sweet_wdog_mark = 0;                    /* (no watchdog: this is the only reader; the first system call sets it for good) */
	}
	if (kernel_thread_start(starlte_upmark_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, starlte_upmark_start);

void
starlte_reboot_recovery(void)
{
	if (starlte_pmu_va == NULL) {
		starlte_pmu_va = (volatile uint32_t *)ml_io_map(STARLTE_PMU_PA, PAGE_SIZE);   /* last try */
	}
	/* the flashlight dark, if torch=1 lit it (nothing without torch=) */
	starlte_torch_quiesce();
	/* the front camera's sensor, lens and supplies off again, if a stream had them on (nothing without cam_s9=) */
	hakios_exynos_camera_quiesce();
	/* the vibration motor still, if haptics=1 drove it (nothing without haptics=) */
	starlte_haptic_quiesce();
	/* the modem back in reset, if cp=3 or 4 started it (nothing without cp=) */
	extern void hakios_shannon_quiesce(void);
	hakios_shannon_quiesce();
	starlte_reset_to_recovery();
	printf("HEROLTE LOG: PMU mapping failed, no reboot\n");
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
