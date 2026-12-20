/*
 * The power domains of the Exynos 9810's blocks that nothing uses under iOS 27 on the Galaxy S9 (STARLTE), switched off once,
 * 45 s after the IOKit start, for the rest of the boot: pd_off=1, on by default; pd_off=0 leaves them on. From cooblg's Note9
 * port on Scion's ios-16.5 kernel (Scion-Project/scion-kernel drivers/soc/exynos/hakios.exynos_acpm.c: pd_survey(),
 * pd_off_unused(); round 30 on a Galaxy Note9), fitted to this tree as a file and a thread of its own.
 *
 * The domains: IVA, DSPS, DSPM and G2D (a child before its parent: DSPS before DSPM). Nothing in this kernel or in iOS 27's
 * drivers here powers or touches them (the M2M scaler of docs/ios27/M2M-SCALER.md is software today; its hardware would be
 * MSCL, not these). The boot loader leaves all sixteen of the SoC's domains on, and nothing turned them off (round 29).
 * Not: VTS (round 30 switched it off too, and 5 s later the battery thread's next transfer on CMGP's HSI2C, the MAX77705's bus,
 * ended in a synchronous external abort: the AP reaches CMGP through VTS's side of the bus; Samsung's tree marks VTS
 * power-down-ok = <2>), AUD (sound), DPU and ISPPRE's tree (the display, the camera's CSIS), G3D (the GPU), MFC (video), CHUB
 * (the sensors), DCF/DCPOST/DCRD (Samsung's tree leaves them alone).
 *
 * How, as Samsung's exynos-pd.c exynos_pd_power_off(): the DTZPC save through its SiP call (SMC 0x82000410, 0, the domain's
 * need_smc from the device tree) -- the protection controller is inside the domain -- and then pmucal's "off" sequence
 * (flexpmu_cal_local_exynos9810.h: CONFIGURATION [3:0] := 0, STATUS waited to read 0, 10 ms at most). A save refused or a
 * domain that does not go off: switched on again (CONFIGURATION [3:0] := 0xF, the restore's SMC) and left on. Every domain's
 * STATUS is read and said before and after (lines "pd_off: ..."); the PMU's page at 0x14064000 is the one starlte_gpu.c reads
 * G3D's STATUS from.
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <stdarg.h>
#include <stdint.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.xnu.h>

#define PD_OFF_DELAY_S          45
#define PD_PMU_PA               0x14064000ull   /* the PMU's local power domains: CONFIGURATION +0x4000 + 8 n's page */
#define PD_SMC                  0x82000410u     /* SMC_CMD_PREPARE_PD_ONOFF */

static uint32_t pd_off = 1;
static vm_offset_t pd_pmu;

static const struct { const char *name; uint32_t status; } pd_list[] = {
	{ "AUD", 0x004 }, { "DCF", 0x00c }, { "DCPOST", 0x014 }, { "DCRD", 0x01c }, { "DPU", 0x024 }, { "DSPM", 0x02c },
	{ "DSPS", 0x034 }, { "G2D", 0x03c }, { "G3D", 0x044 }, { "ISPPRE", 0x04c }, { "ISPHQ", 0x054 }, { "ISPLP", 0x05c },
	{ "IVA", 0x064 }, { "MFC", 0x06c }, { "VTS", 0x07c }, { "CHUB", 0x084 },
};
static const struct { const char *name; uint32_t config; uint32_t need_smc; } pd_unused[] = {
	{ "IVA", 0x060, 0x17010204 }, { "DSPS", 0x030, 0x16f10204 }, { "DSPM", 0x028, 0x16c10204 },
	{ "G2D", 0x038, 0x17610204 },
};

static void
pd_say(const char *format, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("%s", line);
	loader_log_line(line);
}

static inline uint32_t
pd_rd(uint32_t off)
{
	return *(volatile uint32_t *)(pd_pmu + off);
}

static inline void
pd_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(pd_pmu + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint64_t
pd_smc(uint64_t function, uint64_t first, uint64_t second, uint64_t third)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = first;
	register uint64_t x2 __asm__("x2") = second;
	register uint64_t x3 __asm__("x3") = third;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
            "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static void
pd_survey(const char *when)
{
	char line[400];
	uint32_t n, on = 0;

	n = (uint32_t)snprintf(line, sizeof(line), "pd_off: power domains %s (0xF on, 0 off):", when);
	for (uint32_t i = 0; i < sizeof(pd_list) / sizeof(pd_list[0]) && n < sizeof(line) - 16; i++) {
		uint32_t st = pd_rd(pd_list[i].status) & 0xfu;

		on += st == 0xf;
		n += (uint32_t)snprintf(line + n, sizeof(line) - n, " %s %x", pd_list[i].name, st);
	}
	pd_say("%s; %u on\n", line, on);
}

static void
pd_off_unused(void)
{
	uint32_t off = 0;

	for (uint32_t i = 0; i < sizeof(pd_unused) / sizeof(pd_unused[0]); i++) {
		uint32_t cfg = pd_unused[i].config, st = cfg + 4, waited = 0;
		uint64_t answer;

		if ((pd_rd(st) & 0xfu) == 0) {
			pd_say("pd_off: %s is off already\n", pd_unused[i].name);
			continue;
		}
		pd_say("pd_off: %s: the DTZPC save (SMC %#x, 0, %#x), then off\n", pd_unused[i].name, PD_SMC, pd_unused[i].need_smc);
		answer = pd_smc(PD_SMC, 0, pd_unused[i].need_smc, 0);
		if ((uint32_t)answer != 0) {
			pd_say("pd_off: %s: the save answered %#llx: left on\n", pd_unused[i].name, answer);
			continue;
		}
		pd_wr(cfg, pd_rd(cfg) & ~0xfu);
		while ((pd_rd(st) & 0xfu) != 0 && waited < 10000) {
			delay(10);
			waited += 10;
		}
		if ((pd_rd(st) & 0xfu) != 0) {
			pd_say("pd_off: %s did not go off (status %x after %u us): on again, left on\n", pd_unused[i].name,
			    pd_rd(st) & 0xfu, waited);
			pd_wr(cfg, pd_rd(cfg) | 0xfu);
			(void)pd_smc(PD_SMC, 1, pd_unused[i].need_smc, 0);     /* (the restore, as a power-on makes it) */
			continue;
		}
		off++;
		pd_say("pd_off: %s off in %u us\n", pd_unused[i].name, waited);
	}
	pd_say("pd_off: %u of %u unused domains switched off (pd_off=0 leaves them on)\n", off,
	    (uint32_t)(sizeof(pd_unused) / sizeof(pd_unused[0])));
}

static void
pd_off_thread(__unused void *arg, __unused wait_result_t wr)
{
	delay((uint64_t)PD_OFF_DELAY_S * 1000000);
	if ((pd_pmu = ml_io_map(PD_PMU_PA, 0x1000)) == 0) {
		pd_say("pd_off: the PMU cannot be mapped: nothing switched off\n");
		return;
	}
	pd_survey("at the start");
	pd_off_unused();
	pd_survey("after pd_off");
}

void
starlte_pd_off_start(void)
{
	thread_t thread;

	(void)PE_parse_boot_argn("pd_off", &pd_off, sizeof(pd_off));
	if (pd_off == 0) {
		pd_say("pd_off: pd_off=0: the unused blocks' power domains left on\n");
		return;
	}
	pd_say("pd_off: IVA, DSPS, DSPM and G2D off in %u s (pd_off=0 leaves them on)\n", PD_OFF_DELAY_S);
	if (kernel_thread_start(pd_off_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
