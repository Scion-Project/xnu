/*
 * Host test for bsd/dev/starlte_hwdog.h (the S9's SoC watchdog behind sweetwdog) against a simulated WDT1: the counter
 * runs at 793.457 Hz while WTCON's enable bit is set and resets the "SoC" at zero when the reset bit is set and the PMU
 * lets the request through. Good runs must never reset; the broken variants (the tick stops, a sleep entered with WDT1
 * counting, a stop that is resumed when it must not be) must reset or be caught.
 *   cc -I bsd/dev -o /tmp/hwdog_test tools/tests/sweet_hwdog/hwdog_test.c && /tmp/hwdog_test
 */
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#define STARLTE_HWDOG_BARRIER() do { } while (0)
#include "starlte_hwdog.h"

static uint32_t wdt[4], pmu[0x1000 / 4];
static double cnt;                      /* the simulated counter, in counts */
static int was_reset;
static double reset_at_ms, now_ms;
static int fails;

static void
hw_power_on(void)
{
	wdt[STARLTE_WTCON] = 0x8021;            /* the reset value: enabled, reset on (the loader stops it before XNU) */
	wdt[STARLTE_WTCON] = 0;                 /* as the loader leaves it */
	wdt[STARLTE_WTDAT] = wdt[STARLTE_WTCNT] = 0x8000;
	pmu[STARLTE_PMU_DISABLE_WDT] = pmu[STARLTE_PMU_MASK_WDT] = STARLTE_WDT_PMU_BIT | 0x5;   /* masked, other bits kept */
	cnt = 0x8000; was_reset = 0; now_ms = 0; reset_at_ms = -1;
}

/* the hardware between two register writes: a WTCNT write reloads the counter */
static uint32_t last_wtcnt_seen;
static void
hw_advance(double ms)
{
	for (double t = 0; t < ms && !was_reset; t += 1) {
		if (wdt[STARLTE_WTCNT] != last_wtcnt_seen) {
			cnt = wdt[STARLTE_WTCNT]; last_wtcnt_seen = wdt[STARLTE_WTCNT];
		}
		now_ms += 1;
		if (!(wdt[STARLTE_WTCON] & (1U << 5))) {
			continue;
		}
		cnt -= (double)STARLTE_WDT_MHZ / 1e6;   /* counts per ms */
		if (cnt <= 0) {
			int masked = (pmu[STARLTE_PMU_MASK_WDT] & STARLTE_WDT_PMU_BIT) || (pmu[STARLTE_PMU_DISABLE_WDT] & STARLTE_WDT_PMU_BIT);
			if ((wdt[STARLTE_WTCON] & 1U) && !masked) {
				was_reset = 1; reset_at_ms = now_ms;
			}
			cnt = wdt[STARLTE_WTDAT];
		}
	}
}

/* a feed is a WTCNT write of the same value: make it visible to the simulation */
static void
tick(struct starlte_hwdog *d)
{
	uint64_t before = d->feeds;
	starlte_hwdog_core_tick(d);
	if (d->feeds != before) {               /* a WTCNT write happened: the counter reloads */
		cnt = wdt[STARLTE_WTCNT];
	}
}

static void
check(const char *what, int ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fails += !ok;
}

static struct starlte_hwdog
fresh(void)
{
	struct starlte_hwdog d = { wdt, pmu, HWDOG_OFF, 0, 0 };
	hw_power_on();
	last_wtcnt_seen = wdt[STARLTE_WTCNT];
	return d;
}

/* run with ticks every 2 s for `secs` (ticking = 0: the tick has stopped) */
static void
run_for(struct starlte_hwdog *d, double secs, int ticking)
{
	for (double s = 0; s < secs && !was_reset; s += 2) {
		hw_advance(2000);
		if (ticking) {
			tick(d);
		}
	}
}

int
main(void)
{
	struct starlte_hwdog d;

	check("the count fits WTCNT's 16 bits", STARLTE_HWDOG_COUNT <= 0xFFFF);
	check("the timeout is 80 s (+- 0.1)", STARLTE_HWDOG_COUNT * 1000.0 / STARLTE_WDT_MHZ > 79.9 &&
	    STARLTE_HWDOG_COUNT * 1000.0 / STARLTE_WDT_MHZ < 80.1);

	d = fresh();
	run_for(&d, 300, 1);
	check("not armed: no reset in 5 min whatever the ticks", !was_reset && d.state == HWDOG_OFF);

	d = fresh();
	starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	check("armed: WTCON 0xFF39, both counts loaded", wdt[STARLTE_WTCON] == 0xFF39 &&
	    wdt[STARLTE_WTDAT] == STARLTE_HWDOG_COUNT && wdt[STARLTE_WTCNT] == STARLTE_HWDOG_COUNT);
	check("armed: the PMU's two WDT bits clear, the others kept", !(pmu[STARLTE_PMU_DISABLE_WDT] & STARLTE_WDT_PMU_BIT) &&
	    !(pmu[STARLTE_PMU_MASK_WDT] & STARLTE_WDT_PMU_BIT) && (pmu[STARLTE_PMU_MASK_WDT] & 0x5) == 0x5);
	run_for(&d, 3600, 1);
	check("fed every 2 s: no reset in an hour", !was_reset && d.feeds >= 1799);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 40, 1); double t0 = now_ms;
	run_for(&d, 200, 0);
	check("broken: the tick stops (a hard hang) -> the SoC resets 80 s later", was_reset &&
	    reset_at_ms - t0 > 79000 && reset_at_ms - t0 < 81000);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 20, 1); d.test = 1; t0 = now_ms;
	run_for(&d, 200, 1);
	check("kern.sweethwdog_test=1: the ticks run but do not feed -> reset in 80 s", was_reset &&
	    reset_at_ms - t0 > 79000 && reset_at_ms - t0 < 81000);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 60, 1);
	check("before the suspend a sleep would be unsafe (caught)", starlte_hwdog_core_sleep_unsafe(&d) == 1);
	starlte_hwdog_core_stop(&d, HWDOG_SUSPENDED);
	check("suspended: WTCON off, sleep safe", wdt[STARLTE_WTCON] == 0 && !starlte_hwdog_core_sleep_unsafe(&d));
	run_for(&d, 600, 0);                    /* 10 min asleep: no tick */
	starlte_hwdog_core_resume(&d); cnt = wdt[STARLTE_WTCNT];
	check("resumed after the wake: running from a full count", d.state == HWDOG_RUNNING && wdt[STARLTE_WTCON] == 0xFF39);
	run_for(&d, 600, 1);
	check("a 10 min sleep between suspend and resume: no reset", !was_reset);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 30, 1);
	int caught = starlte_hwdog_core_sleep_unsafe(&d);
	run_for(&d, 600, 0);                    /* the sleep path forgot to suspend it */
	check("broken: a sleep entered with WDT1 counting is caught before it and resets in it", caught && was_reset);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	starlte_hwdog_core_stop(&d, HWDOG_HANDED_OVER);
	starlte_hwdog_core_resume(&d); tick(&d);
	check("handed to the warm restart: stopped for good (resume and tick do nothing)", d.state == HWDOG_HANDED_OVER &&
	    wdt[STARLTE_WTCON] == 0);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	starlte_hwdog_core_stop(&d, HWDOG_DEBUGGER);
	starlte_hwdog_core_resume(&d);
	run_for(&d, 600, 0);
	check("stopped for the debugger: never resumed, no reset while KDP waits", d.state == HWDOG_DEBUGGER && !was_reset);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 70, 0);
	starlte_hwdog_core_last_feed(&d); cnt = wdt[STARLTE_WTCNT]; t0 = now_ms;
	run_for(&d, 200, 0);
	check("a reset path's last feed: 80 s more, then the backstop reset", was_reset && reset_at_ms - t0 > 79000);

	d = fresh(); starlte_hwdog_core_stop(&d, HWDOG_SUSPENDED); starlte_hwdog_core_resume(&d);
	check("never armed: a suspend/resume pair does not arm it", d.state == HWDOG_OFF && wdt[STARLTE_WTCON] == 0);

	struct starlte_hwdog none = { NULL, pmu, HWDOG_OFF, 0, 0 };
	starlte_hwdog_core_tick(&none); starlte_hwdog_core_stop(&none, HWDOG_SUSPENDED); starlte_hwdog_core_last_feed(&none);
	check("not mapped: every call is a no-op", none.state == HWDOG_OFF && !starlte_hwdog_core_sleep_unsafe(&none));

	printf("hwdog_test: %d failed\n", fails);
	return fails != 0;
}
