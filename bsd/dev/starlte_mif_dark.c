/*
 * The Exynos 9810's memory bus (MIF) and interconnect (INT) lowered while the screen is dark, on the Galaxy S9 (STARLTE) under
 * iOS 27: mif_dark=, on by default (2), mif_dark=0 off. From cooblg's Note9 port on Scion's ios-16.5 kernel
 * (Scion-Project/scion-kernel drivers/soc/exynos/hakios.exynos_acpm.c: mif_dark_start(), mif_stage0/1(), mif_dark_loop();
 * measured on a Galaxy Note9, rounds 29-38: about 17 mA for MIF 1794 -> 1014 MHz), fitted to this tree: its requests go
 * through starlte_acpm.c's client (hakios.exynos_acpm_dvfs.c), and "dark" is the panel asleep (hakios_panel_asleep(),
 * hakios.s6e3ha8.c: panel_sleep=1 and the screen off), as Scion's hakios_dark_saving(): nothing is scanned out then.
 *
 * Samsung's kernel lowers MIF only after it has given the APM's FVP the MIF table (exynos9810_bus_mif.c
 * exynos9810_mif_constraint_parse(): on the devfreq node's channel, 1 on these phones, each level as {level, kHz, DATA_INIT 5,
 * INT's minimum for it}, then {levels, initial kHz, DATA_INIT, SET_CONST 1}). This tree once asked MIF for another rate
 * without that (boot69, starlte_acpm.c) and the phone froze, the display green. So, 45 s after the IOKit start:
 *   stage 0  read only: the APM's MIF levels (its fvmap) and MIF's rate now.
 *   stage 1  the table given to FVP as Samsung's kernel gives it, INT's minimum its lowest (107000) for every level; no rate
 *            asked. Refused or no answer: stage 2 does not run, and nothing else was changed.
 *   stage 2  (mif_dark=2) a thread for the rest of the boot, polling every 200 ms: with the panel asleep, MIF down a level a
 *            second (1539000, 1352000, 1014000: Samsung's suspend rate), then INT (400000, 267000, 178000), then with
 *            mif_deep=1 (the default; 0: 1014000 is the floor) MIF on through the APM's lower levels to 421000; when the
 *            panel wakes, INT to its top (534000) first and then MIF to 1794000, where S-Boot leaves it, at once. A request
 *            refused: both back to those rates and stage 2 stops for the boot (a deep step refused ends only the deep
 *            steps). Every step is said before it is asked.
 * mif_dark=1 stops after stage 1. Not here: Scion's video mode (MIF at 1352000 while the MFC decodes: this tree's MFC gives no
 * stamp), so lit is always 1794000. Lines "mif_dark: ...", in the console and the loader's log.
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <stdarg.h>
#include <stdint.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.s6e3ha8.h>
#include <sys/hakios.xnu.h>

#define MIF_DARK_DELAY_S        45              /* the boot's work done, as Scion's */
#define MIF_DATA_INIT           5               /* Samsung's exynos-devfreq.h */
#define MIF_SET_CONST           1
#define MIF_INT_MIN_FOR_FVP     107000          /* INT's lowest: stage 2 may lower INT itself (Scion's round 32) */
#define MIF_DARK_POLL_MS        200
#define MIF_LIT_KHZ             1794000
#define INT_LIT_KHZ             534000
#define MIF_DOMAIN              0               /* acpm_dvfs_exynos9810.h: dvfs_mif 0, dvfs_int 1 */
#define INT_DOMAIN              1
#define CMU_MIF_PA              0x1B800000u     /* CMU_MIF; PLL_CON0_PLL_MIF at +0x120 (cal-if exynos9810 cmucal-sfr.c) */
#define CMU_MIF_PLL_CON0        0x120

static uint32_t mif_dark = 2, mif_deep = 1;

static int
mif_say(const char *format, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("%s", line);
	loader_log_line(line);
	return 0;
}

/* PLL_MIF as the CMU has it, MHz (the DRAM's bus at about half); 0 when it cannot be read. Read only. */
static uint32_t
mif_pll_mhz(void)
{
	static vm_offset_t cmu_mif;
	uint32_t con0, m, p, s;

	if (cmu_mif == 0 && (cmu_mif = ml_io_map(CMU_MIF_PA, 0x1000)) == 0) {
		return 0;
	}
	con0 = *(volatile uint32_t *)(cmu_mif + CMU_MIF_PLL_CON0);
	m = (con0 >> 16) & 0x3ff;
	p = (con0 >> 8) & 0x3f;
	s = con0 & 7;
	return p != 0 && (con0 & (1u << 31)) ? (uint32_t)(26ull * m / p >> s) : 0;
}

static void
mif_stage0(uint32_t *levels, uint32_t *count)
{
	uint32_t khz[24], uv[24], n, now = 0;
	int e;

	n = hakios_acpm_dvfs_table(MIF_DOMAIN, khz, uv, 24, mif_say);
	*count = 0;
	for (uint32_t i = 0; i < n; i++) {
		mif_say("mif_dark 0: the APM's MIF level %u: %u kHz, %u uV\n", i, khz[i], uv[i]);
		if (khz[i] >= 208000 && khz[i] <= 2093000 && *count < 24) {   /* (Samsung's freq_info min and max) */
			levels[(*count)++] = khz[i];
		}
	}
	e = hakios_acpm_dvfs_get(MIF_DOMAIN, &now);
	mif_say("mif_dark 0: MIF now %u kHz (FREQ_GET %d), PLL_MIF %u MHz; %u levels for FVP\n", now, e, mif_pll_mhz(), *count);
}

static bool
mif_stage1(const uint32_t *levels, uint32_t count)
{
	uint32_t cmd[4], now = 0, initial = 0;
	int e;

	if (count == 0) {
		mif_say("mif_dark 1: no levels: FVP not told, stage 2 off\n");
		return false;
	}
	(void)hakios_acpm_dvfs_get(MIF_DOMAIN, &initial);
	if (initial == 0) {
		initial = MIF_LIT_KHZ;          /* (boot_info's, where S-Boot leaves it) */
	}
	for (uint32_t i = 0; i < count; i++) {
		cmd[0] = i;
		cmd[1] = levels[i];
		cmd[2] = MIF_DATA_INIT;
		cmd[3] = MIF_INT_MIN_FOR_FVP;
		mif_say("mif_dark 1: FVP: level %u = %u kHz, INT at least %u kHz: asking\n", i, levels[i], MIF_INT_MIN_FOR_FVP);
		delay(20000);
		e = hakios_acpm_request(HAKIOS_ACPM_CH_FVP_MIF, cmd);
		mif_say("mif_dark 1: FVP: level %u: %d (answer %#x %#x %#x %#x)\n", i, e, cmd[0], cmd[1], cmd[2], cmd[3]);
		if (e != 0) {
			return false;
		}
	}
	cmd[0] = count;
	cmd[1] = initial;
	cmd[2] = MIF_DATA_INIT;
	cmd[3] = MIF_SET_CONST;
	mif_say("mif_dark 1: FVP: %u levels, initial %u kHz, SET_CONST: asking\n", count, initial);
	delay(20000);
	e = hakios_acpm_request(HAKIOS_ACPM_CH_FVP_MIF, cmd);
	mif_say("mif_dark 1: FVP: SET_CONST: %d (answer %#x %#x %#x %#x)\n", e, cmd[0], cmd[1], cmd[2], cmd[3]);
	delay(1000000);
	(void)hakios_acpm_dvfs_get(MIF_DOMAIN, &now);
	mif_say("mif_dark 1: done; MIF %u kHz, PLL_MIF %u MHz (no rate asked)\n", now, mif_pll_mhz());
	return e == 0;
}

/* stage 2, for the rest of the boot (see above) */
static void
mif_dark_loop(void)
{
	static const struct { uint32_t domain, khz; } down[] = {
		{ MIF_DOMAIN, 1539000 }, { MIF_DOMAIN, 1352000 }, { MIF_DOMAIN, 1014000 },
		{ INT_DOMAIN, 400000 }, { INT_DOMAIN, 267000 }, { INT_DOMAIN, 178000 },
		{ MIF_DOMAIN, 845000 }, { MIF_DOMAIN, 676000 }, { MIF_DOMAIN, 546000 }, { MIF_DOMAIN, 421000 },     /* (deep) */
	};
	const uint32_t first_deep = 6;
	uint32_t mif_at = MIF_LIT_KHZ, int_at = INT_LIT_KHZ, step = 0, downs = 0, ups = 0, steps;
	uint64_t last_step = 0, second;
	int e;

	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	steps = mif_deep != 0 ? (uint32_t)(sizeof(down) / sizeof(down[0])) : first_deep;
	e = hakios_acpm_dvfs_set(INT_DOMAIN, INT_LIT_KHZ);
	mif_say("mif_dark 2: INT asked for its top, %u kHz, as the lit rate: %d\n", INT_LIT_KHZ, e);
	mif_say("mif_dark 2: with the panel asleep, MIF a level a second to 1014000 kHz, then INT to 178000 kHz%s; back to %u and "
	    "%u kHz at once when it wakes\n", mif_deep != 0 ? ", then MIF on to 421000 kHz (mif_deep)" : "", MIF_LIT_KHZ, INT_LIT_KHZ);
	for (;;) {
		uint64_t now = mach_absolute_time();
		bool dark = hakios_panel_asleep();

		if (!dark && (mif_at != MIF_LIT_KHZ || int_at != INT_LIT_KHZ)) {
			bool say_it = ups < 40;

			if (say_it) {
				mif_say("mif_dark 2: lit: INT %u -> %u, MIF %u -> %u kHz: asking\n", int_at, INT_LIT_KHZ, mif_at, MIF_LIT_KHZ);
			}
			e = int_at != INT_LIT_KHZ ? hakios_acpm_dvfs_set(INT_DOMAIN, INT_LIT_KHZ) : 0;
			if (e == 0 && mif_at != MIF_LIT_KHZ) {
				e = hakios_acpm_dvfs_set(MIF_DOMAIN, MIF_LIT_KHZ);
			}
			if (e != 0) {
				mif_say("mif_dark 2: the way up REFUSED (%d): both asked again, stage 2 stops\n", e);
				(void)hakios_acpm_dvfs_set(INT_DOMAIN, INT_LIT_KHZ);
				(void)hakios_acpm_dvfs_set(MIF_DOMAIN, MIF_LIT_KHZ);
				return;
			}
			int_at = INT_LIT_KHZ;
			mif_at = MIF_LIT_KHZ;
			step = 0;
			ups++;
			if (say_it) {
				mif_say("mif_dark 2: lit rates taken; PLL_MIF %u MHz (%u steps down, %u up so far)\n", mif_pll_mhz(), downs, ups);
			}
		} else if (dark && step < steps && now - last_step >= second) {
			uint32_t d = down[step].domain, khz = down[step].khz, from = d == MIF_DOMAIN ? mif_at : int_at;

			if (downs < 60) {
				mif_say("mif_dark 2: %s %u -> %u kHz: asking (PLL_MIF %u MHz)\n", d == MIF_DOMAIN ? "MIF" : "INT", from, khz,
				    mif_pll_mhz());
			}
			e = hakios_acpm_dvfs_set(d, khz);
			if (e != 0 && step >= first_deep) {
				int again = hakios_acpm_dvfs_set(MIF_DOMAIN, mif_at);

				mif_say("mif_dark 2: the deep step MIF %u kHz REFUSED (%d): no deep steps for the boot; MIF asked for %u kHz "
				    "again: %d (PLL_MIF %u MHz)\n", khz, e, mif_at, again, mif_pll_mhz());
				steps = step;
				if (again == 0) {
					delay(MIF_DARK_POLL_MS * 1000);
					continue;
				}
			}
			if (e != 0) {
				mif_say("mif_dark 2: %s %u kHz REFUSED (%d): back to the lit rates, stage 2 stops\n",
				    d == MIF_DOMAIN ? "MIF" : "INT", khz, e);
				(void)hakios_acpm_dvfs_set(INT_DOMAIN, INT_LIT_KHZ);
				(void)hakios_acpm_dvfs_set(MIF_DOMAIN, MIF_LIT_KHZ);
				return;
			}
			if (d == MIF_DOMAIN) {
				mif_at = khz;
			} else {
				int_at = khz;
			}
			last_step = now;
			step++;
			downs++;
			if (downs <= 60) {
				mif_say("mif_dark 2: %s %u kHz taken; PLL_MIF %u MHz\n", d == MIF_DOMAIN ? "MIF" : "INT", khz, mif_pll_mhz());
			}
		}
		delay(MIF_DARK_POLL_MS * 1000);
	}
}

static void
mif_dark_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t levels[24], count = 0;

	mif_say("mif_dark: mif_dark=%u, mif_deep=%u: the APM asked in %u s (mif_dark=0 turns it off)\n", mif_dark, mif_deep,
	    MIF_DARK_DELAY_S);
	delay((uint64_t)MIF_DARK_DELAY_S * 1000000);
	if (!starlte_acpm_dvfs_ready()) {
		mif_say("mif_dark: no ACPM: MIF and INT left as they are\n");
		return;
	}
	mif_stage0(levels, &count);
	if (!mif_stage1(levels, count)) {
		mif_say("mif_dark: stage 1 not taken: MIF and INT left as they are\n");
		return;
	}
	if (mif_dark >= 2) {
		mif_dark_loop();
	}
}

void
starlte_mif_dark_start(void)
{
	thread_t thread;

	(void)PE_parse_boot_argn("mif_dark", &mif_dark, sizeof(mif_dark));
	(void)PE_parse_boot_argn("mif_deep", &mif_deep, sizeof(mif_deep));
	if (mif_dark == 0) {
		mif_say("mif_dark: mif_dark=0: MIF and INT left as S-Boot set them\n");
		return;
	}
	if (kernel_thread_start(mif_dark_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
