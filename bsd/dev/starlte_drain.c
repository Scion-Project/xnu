/*
 * Boot-arg sweetdrain=SECONDS (0 or none: off; 60 to 3600): every SECONDS, one line with the battery's gauge as it reads
 * and the screen's state, for the screen-off drain tests of docs/ios27/SLEEP.md (scion-kernel). With the cable out the
 * USB console is gone, so the lines are read afterwards from the persistent log (herolte_log.c writes the console to
 * the UFS ring every 10 s; TWRP or the next boot reads it).
 *
 *   STARLTE DRAIN: 3600 s up, the screen off for 3300 s, cable out: 81 % 3912 mV -52 mA, 2380 of 2950 mAh
 *   STARLTE DRAIN: over 300 s: 4 mAh, 48 mA, 1.62 %/h
 *
 * The gauge is READ ONLY, through starlte_fg_read() (bsd/dev/starlte_muic.c, under its bus lock): RepSOC, VCELL, Current,
 * RepCap, FullCapRep, and the switch's VBUS bit. Nothing is written to the gauge or the charger, nothing about charging
 * changes; this adds one read of six registers every SECONDS to SweetBattery's every 30 s. The drain over a span is
 * RepCap's fall (mAh) and that over the span's length (mA, %/h of FullCapRep): RepCap moves in 1 mAh steps, so a span
 * of minutes at tens of mA is a few steps; the test takes hours (SLEEP.md). The Current register is the gauge's own
 * short average, for a look at a moment, not the span's.
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>          /* hz */
#include <sys/proc.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/startup.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.charger.h>
#include <sys/hakios.starlte_display_power.h>

static uint32_t starlte_drain_s;

static void
starlte_drain_thread(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	unsigned percent, mv, rem, full, last_rem = 0;
	int ma;
	bool vbus, have = false;
	uint64_t last_s = 0;

	for (;;) {
		(void)tsleep(&chan, PZERO, "sweetdrain", (int)(starlte_drain_s * hz));
		uint64_t ns, up_s;
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		up_s = ns / NSEC_PER_SEC;
		if (starlte_fg_read(&percent, &mv, &ma, &rem, &full, &vbus) != 0) {
			printf("STARLTE DRAIN: %llu s up: the gauge did not answer\n", up_s);
			have = false;
			continue;
		}
		printf("STARLTE DRAIN: %llu s up, the screen %s for %llu s, cable %s: %u %% %u mV %d mA, %u of %u mAh\n",
		    up_s, starlte_display_is_off() ? "off" : "on", starlte_display_off_ms() / 1000, vbus ? "in" : "out",
		    percent, mv, ma, rem, full);
		if (have && up_s > last_s && full != 0) {
			int64_t used = (int64_t)last_rem - (int64_t)rem;              /* mAh: above 0 while it drains */
			int64_t span = (int64_t)(up_s - last_s);
			int64_t avg_ma = used * 3600 / span;
			int64_t centi_ph = used * 100 * 100 * 3600 / ((int64_t)full * span);   /* hundredths of a % an hour */
			printf("STARLTE DRAIN: over %lld s: %lld mAh, %lld mA, %s%lld.%02lld %%/h\n", span, used, avg_ma,
			    centi_ph < 0 ? "-" : "", (centi_ph < 0 ? -centi_ph : centi_ph) / 100,
			    (centi_ph < 0 ? -centi_ph : centi_ph) % 100);
		}
		last_rem = rem;
		last_s = up_s;
		have = true;
	}
}

static void
starlte_drain_start(void)
{
	thread_t th;

	if (!PE_parse_boot_argn("sweetdrain", &starlte_drain_s, sizeof(starlte_drain_s)) || starlte_drain_s == 0) {
		return;
	}
	starlte_drain_s = starlte_drain_s < 60 ? 60 : starlte_drain_s > 3600 ? 3600 : starlte_drain_s;
	if (kernel_thread_start(starlte_drain_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		printf("STARLTE DRAIN: the gauge read every %u s (read only)\n", starlte_drain_s);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, starlte_drain_start);
#endif /* ARM64_BOARD_CONFIG_STARLTE */
