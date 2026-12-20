/*
 * Host test for bsd/dev/starlte_hwdog.h (the S9's SoC watchdog behind sweetwdog) against a simulated WDT1: the counter
 * runs at 793.457 Hz while WTCON's enable bit is set and resets the "SoC" at zero when the reset bit is set and the PMU
 * lets the request through. Good runs must never reset; the broken variants (the tick stops, a sleep entered with WDT1
 * counting and no feeding wait loop, a wait loop that hangs, a stop that is resumed when it must not be) must reset or
 * be caught.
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
	struct starlte_hwdog d = { wdt, pmu, HWDOG_OFF, 0, 0, 0 };
	hw_power_on();
	last_wtcnt_seen = wdt[STARLTE_WTCNT];
	return d;
}

/* a system sleep: the tick stopped, the wait loop turning every 50 ms (feeding = 0: a loop that does not feed) */
static void
sleep_for(struct starlte_hwdog *d, double secs, int feeding)
{
	for (double ms = 0; ms < secs * 1000 && !was_reset; ms += 50) {
		hw_advance(50);
		if (feeding) {
			uint64_t before = d->feeds;
			starlte_hwdog_core_sleep_feed(d);
			if (d->feeds != before) {
				cnt = wdt[STARLTE_WTCNT];
			}
		}
	}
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
	run_for(&d, 20, 1); d.test = 2; t0 = now_ms;
	run_for(&d, 200, 1);
	check("kern.sweethwdog_test=2 (the wedge; should a tick still run): no feed -> reset in 80 s", was_reset &&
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
	run_for(&d, 30, 1);
	sleep_for(&d, 600, 1);
	check("a 10 min sleep whose wait loop feeds WDT1: no reset, still running", !was_reset && d.state == HWDOG_RUNNING &&
	    d.sleep_feeds >= 11999);
	run_for(&d, 300, 1);
	check("awake again after it: the tick goes on feeding, no reset", !was_reset);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	run_for(&d, 30, 1); t0 = now_ms;
	sleep_for(&d, 300, 0);
	check("broken: a wait loop that does not feed -> reset 80 s into the sleep", was_reset &&
	    reset_at_ms - t0 > 78000 && reset_at_ms - t0 < 81000);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	sleep_for(&d, 20, 1); t0 = now_ms;
	sleep_for(&d, 200, 0);
	check("broken: the wait loop hangs mid-sleep (stops turning) -> reset 80 s later", was_reset &&
	    reset_at_ms - t0 > 79000 && reset_at_ms - t0 < 81000);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	d.test = 1; t0 = now_ms;
	sleep_for(&d, 200, 1);
	check("kern.sweethwdog_test=1 holds in a sleep too: no feed -> reset in 80 s", was_reset && d.sleep_feeds == 0 &&
	    reset_at_ms - t0 > 79000 && reset_at_ms - t0 < 81000);

	d = fresh(); sleep_for(&d, 300, 1);
	check("never armed: the sleep feed writes nothing", d.feeds == 0 && wdt[STARLTE_WTCON] == 0 && !was_reset);

	d = fresh(); starlte_hwdog_core_run(&d); cnt = wdt[STARLTE_WTCNT];
	starlte_hwdog_core_stop(&d, HWDOG_HANDED_OVER); sleep_for(&d, 1, 1);
	check("handed over: the sleep feed does not feed", d.sleep_feeds == 0);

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

	struct starlte_hwdog none = { NULL, pmu, HWDOG_OFF, 0, 0, 0 };
	starlte_hwdog_core_tick(&none); starlte_hwdog_core_stop(&none, HWDOG_SUSPENDED); starlte_hwdog_core_last_feed(&none);
	(void)starlte_hwdog_core_sleep_feed(&none);
	check("not mapped: every call is a no-op", none.state == HWDOG_OFF && !starlte_hwdog_core_sleep_unsafe(&none));


	/* ---- the SWD1 record: where a watchdog reset lands ---------------------------------------------------- */
	uint32_t rec[STARLTE_SWD_WORDS];
	struct starlte_swd prev; int pv, pw; uint32_t dest;

	for (int i = 0; i < STARLTE_SWD_WORDS; i++) rec[i] = 0xdeadbeef;
	dest = starlte_swd_boot(rec, 0x20000000, 0, &prev, &pv, &pw);
	check("garbage in the page: no valid record, not a watchdog end, BOOT", !pv && !pw && dest == STARLTE_INFORM3_BOOT);
	check("a fresh record written (magic, version, armed, checksum)", rec[0] == STARLTE_SWD_MAGIC && rec[1] == 1 &&
	    rec[2] == STARLTE_SWD_ARMED && rec[7] == starlte_swd_sum(rec) && rec[6] == 0x20000000);

	unsigned seed = 12345; int bad_recov = 0;
	for (int k = 0; k < 20000; k++) {
		for (int i = 0; i < STARLTE_SWD_WORDS; i++) { seed = seed * 1103515245u + 12345u; rec[i] = seed ^ (seed >> 7); }
		if (k % 3 == 0) { rec[0] = STARLTE_SWD_MAGIC; rec[1] = 1; rec[4] = 2; rec[5] = 10; rec[2] = 1; }   /* near-valid */
		if (starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw) != STARLTE_INFORM3_BOOT) bad_recov++;
	}
	check("20000 random / near-valid records with a bad checksum: never recovery", bad_recov == 0);

	struct starlte_swd v2 = { STARLTE_SWD_ARMED, 100, 2, 50, 0 };
	starlte_swd_write(rec, &v2); rec[1] = 2; rec[7] = starlte_swd_sum(rec);
	check("another version: treated as empty", !starlte_swd_read(rec, &prev));
	struct starlte_swd v9 = { STARLTE_SWD_ARMED, 100, 9, 50, 0 };
	starlte_swd_write(rec, &v9);
	check("a count beyond 3 (with a good checksum): treated as empty", !starlte_swd_read(rec, &prev));

	/* boot 1: nothing before; dies by the watchdog at 100 s */
	for (int i = 0; i < STARLTE_SWD_WORDS; i++) rec[i] = 0;
	dest = starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw);
	check("boot 1 (cold): BOOT", dest == STARLTE_INFORM3_BOOT && !pw);
	dest = starlte_swd_alive(rec, 100, 0);
	/* boot 2: the first watchdog end */
	dest = starlte_swd_boot(rec, 0x1, 0, &prev, &pv, &pw);
	check("boot 2: the previous boot ended by a watchdog (armed, not clean); its reset still goes to BOOT",
	    pv && pw && prev.up_s == 100 && dest == STARLTE_INFORM3_BOOT);
	starlte_swd_alive(rec, 50, 0);
	starlte_swd_end(rec, STARLTE_SWD_SWFIRE, 52);
	/* boot 3: two in a row, 152 s: a third within the window goes to recovery */
	dest = starlte_swd_boot(rec, 0x1, 0, &prev, &pv, &pw);
	check("boot 3: the previous one's sweetwdog fire is seen", pw && (prev.flags & STARLTE_SWD_SWFIRE) && prev.up_s == 52);
	check("boot 3: two watchdog ends in 152 s -> this boot's watchdog reset goes to recovery", dest == STARLTE_INFORM3_RECOV);
	check("boot 3: still recovery at 400 s (152 + 400 < 600)", starlte_swd_alive(rec, 400, 0) == STARLTE_INFORM3_RECOV);
	check("boot 3: back to BOOT at 450 s (152 + 450 >= 600)", starlte_swd_alive(rec, 450, 0) == STARLTE_INFORM3_BOOT);
	check("boot 3: 10 min up clears the run", starlte_swd_alive(rec, 600, 0) == STARLTE_INFORM3_BOOT &&
	    starlte_swd_read(rec, &prev) && prev.count == 0);

	/* a clean end (restart / power-off / panic / warm) breaks a run */
	for (int i = 0; i < STARLTE_SWD_WORDS; i++) rec[i] = 0;
	starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw); starlte_swd_alive(rec, 30, 0);
	starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw); starlte_swd_alive(rec, 30, 0);
	starlte_swd_end(rec, STARLTE_SWD_CLEAN, 31);
	dest = starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw);
	check("a restart between watchdog ends: not a watchdog end, the run starts again, BOOT", !pw && dest == STARLTE_INFORM3_BOOT &&
	    starlte_swd_read(rec, &prev) && prev.count == 0);

	for (int i = 0; i < STARLTE_SWD_WORDS; i++) rec[i] = 0xffffffff;
	check("sweetwdogrec=1 (test builds): recovery always, even with no record",
	    starlte_swd_boot(rec, 0, 1, &prev, &pv, &pw) == STARLTE_INFORM3_RECOV && starlte_swd_alive(rec, 900, 1) == STARLTE_INFORM3_RECOV);

	/* broken variant: a record that never notes the uptime (the tick does not call alive) still counts the boot as 0 s */
	for (int i = 0; i < STARLTE_SWD_WORDS; i++) rec[i] = 0;
	starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw);
	starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw);
	dest = starlte_swd_boot(rec, 0, 0, &prev, &pv, &pw);
	check("three armed boots that never noted their uptime: the third's reset goes to recovery (a boot loop)",
	    dest == STARLTE_INFORM3_RECOV);

	printf("hwdog_test: %d failed\n", fails);
	return fails != 0;
}
