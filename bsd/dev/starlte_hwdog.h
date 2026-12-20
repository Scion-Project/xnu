/*
 * The S9's SoC watchdog behind sweetwdog (bsd/dev/starlte_reboot.c): its state and register writes, kept apart from the
 * kernel so that tools/tests/sweet_hwdog/hwdog_test.c runs the same code against a simulated WDT1 on a host.
 *
 * WDT1 at PA 0x10060000 has the Samsung watchdog's register layout (WTCON +0x0, WTDAT +0x4, WTCNT +0x8: the block Linux
 * drives as s3c2410_wdt). WTCON 0xFF39 = prescaler 255 [15:8], divider 128 [4:3] = 3, enabled [5], reset on expiry [0]:
 * the counter runs at PCLK 26 MHz / 256 / 128 = 793.457 Hz down from at most 0xFFFF (82.6 s). The PMU passes its expiry
 * on as a SoC reset once bit 23 is clear in DISABLE_WDT (+0x408) and MASK_WDT_RESET_REQUEST (+0x40c), as
 * bsd/dev/starlte_warm.c arms it for the warm restart.
 *
 * States: OFF (never armed, or sweethwdog=0), RUNNING (armed, fed by every tick), SUSPENDED (stopped for a system
 * sleep, resumed after the wake), HANDED_OVER (the warm restart arms it for its own 60 s), DEBUGGER (stopped for KDP).
 * Only RUNNING is fed; only SUSPENDED is resumed; the other stops are final for this boot.
 *
 * A system sleep (sweetsleep=, osfmk/arm64/sweet_suspend.c) keeps WDT1 RUNNING: the boot CPU's wait loop feeds it on
 * every turn (starlte_hwdog_core_sleep_feed), as the tick cannot run there (interrupts are off and
 * mach_absolute_time() is paused). A loop that stops turning is reset by WDT1 80 s later, the way back from a sleep
 * that never wakes.
 */
#ifndef _STARLTE_HWDOG_H_
#define _STARLTE_HWDOG_H_

#include <stddef.h>
#include <stdint.h>

#define STARLTE_WDT1_PA         0x10060000ULL
#define STARLTE_WDT_PMU_BIT     (1U << 23)
#define STARLTE_WDT_MHZ         793457ULL               /* 26 MHz / 256 / 128, in mHz */
#define STARLTE_HWDOG_SECS      80U                     /* at most 0xFFFF counts = 82.6 s */
#define STARLTE_HWDOG_COUNT     ((uint32_t)(STARLTE_HWDOG_SECS * STARLTE_WDT_MHZ / 1000))
#define STARLTE_WTCON_RUN       0xFF39U
#define STARLTE_WTCON           0                       /* register indices (32-bit words) */
#define STARLTE_WTDAT           1
#define STARLTE_WTCNT           2
#define STARLTE_PMU_DISABLE_WDT (0x408 / 4)
#define STARLTE_PMU_MASK_WDT    (0x40c / 4)

enum starlte_hwdog_state {
	HWDOG_OFF = 0,
	HWDOG_RUNNING = 1,
	HWDOG_SUSPENDED = 2,
	HWDOG_HANDED_OVER = 3,
	HWDOG_DEBUGGER = 4,
};

struct starlte_hwdog {
	volatile uint32_t *wdt;         /* WDT1's registers */
	volatile uint32_t *pmu;         /* the PMU's (DISABLE_WDT, MASK_WDT_RESET_REQUEST) */
	uint32_t state;
	uint32_t test;                  /* kern.sweethwdog_test: 1 = the tick no longer feeds it */
	uint64_t feeds;
	uint64_t sleep_feeds;           /* the feeds a system sleep's wait loop made */
};

#ifndef STARLTE_HWDOG_BARRIER
#define STARLTE_HWDOG_BARRIER() __asm__ volatile ("dsb sy" ::: "memory")
#endif

/* Armed, from the top: off while it is set up, both counts loaded, the PMU lets the reset through, then on. */
static inline void
starlte_hwdog_core_run(struct starlte_hwdog *d)
{
	d->wdt[STARLTE_WTCON] = 0;
	d->wdt[STARLTE_WTDAT] = STARLTE_HWDOG_COUNT;
	d->wdt[STARLTE_WTCNT] = STARLTE_HWDOG_COUNT;
	d->pmu[STARLTE_PMU_DISABLE_WDT] &= ~STARLTE_WDT_PMU_BIT;
	d->pmu[STARLTE_PMU_MASK_WDT] &= ~STARLTE_WDT_PMU_BIT;
	STARLTE_HWDOG_BARRIER();
	d->wdt[STARLTE_WTCON] = STARLTE_WTCON_RUN;
	STARLTE_HWDOG_BARRIER();
	d->state = HWDOG_RUNNING;
}

static inline void
starlte_hwdog_core_feed(struct starlte_hwdog *d)
{
	d->wdt[STARLTE_WTCNT] = STARLTE_HWDOG_COUNT;
	STARLTE_HWDOG_BARRIER();
	d->feeds++;
}

/* sweetwdog's tick (every 2 s, from the timer interrupt). */
static inline void
starlte_hwdog_core_tick(struct starlte_hwdog *d)
{
	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test == 0) {
		starlte_hwdog_core_feed(d);
	}
}

/*
 * The wait loop of a system sleep (interrupts off, the tick stopped), on each turn: fed while RUNNING, unless
 * kern.sweethwdog_test=1 asks for the hardware path (then WDT1 resets the sleeping phone in 80 s, as it would awake).
 * No lock and no log: one register write. 1 = fed.
 */
static inline int
starlte_hwdog_core_sleep_feed(struct starlte_hwdog *d)
{
	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test == 0) {
		starlte_hwdog_core_feed(d);
		d->sleep_feeds++;
		return 1;
	}
	return 0;
}

/* Stopped for `why` (SUSPENDED, HANDED_OVER, DEBUGGER); nothing unless it runs. */
static inline void
starlte_hwdog_core_stop(struct starlte_hwdog *d, uint32_t why)
{
	if (d->wdt != NULL && d->state == HWDOG_RUNNING) {
		d->wdt[STARLTE_WTCON] = 0;
		STARLTE_HWDOG_BARRIER();
		d->state = why;
	}
}

/* After a wake: running again, from a full count, only if a sleep stopped it. */
static inline void
starlte_hwdog_core_resume(struct starlte_hwdog *d)
{
	if (d->wdt != NULL && d->state == HWDOG_SUSPENDED) {
		starlte_hwdog_core_run(d);
	}
}

/* A reset path about to run with interrupts off: one last feed, left running as that path's backstop. */
static inline void
starlte_hwdog_core_last_feed(struct starlte_hwdog *d)
{
	if (d->wdt != NULL && d->state == HWDOG_RUNNING) {
		starlte_hwdog_core_feed(d);
	}
}

/* A system sleep whose wait loop does not feed WDT1 must not be entered with it counting: 1 = it would reset the phone. */
static inline int
starlte_hwdog_core_sleep_unsafe(const struct starlte_hwdog *d)
{
	return d->wdt != NULL && d->state == HWDOG_RUNNING && (d->wdt[STARLTE_WTCON] & (1U << 5)) != 0;
}

/*
 * Where a watchdog reset lands, and the record that decides it ("SWD1"). A watchdog reset (sweetwdog's, or WDT1's)
 * restarts into the system; only the third watchdog-ended boot in a row whose uptimes add up to less than 10 min goes
 * to recovery (TWRP) instead. Boot-arg sweetwdogrec=1 keeps the old way (every watchdog reset into recovery) for test
 * builds. The record lives in RAM only, 32 bytes at PA 0xFED17FC0: the top of the latch page above the pmsg ring
 * (ring header 0xFED14000, data 0xFED1400C + 0x3F00 = 0xFED17F0C; the woa UEFI's latches 0xFED17F10..0xFED17FB3:
 * BAT1 7F10, NRM1 7F18..7F3F, WATL 7F40/44, RAM_STATUS 7F60, WWR1 7F70..7F97, 7F80, 7FB0; xnuloader/sboot/xnu_boot.c),
 * so it survives warm and watchdog resets and is zeroed by a UEFI boot or lost on a cold one. Anything that is not a
 * whole valid record (magic, version, checksum) counts as empty: never as "go to recovery".
 *   w0 'SWD1'  w1 version 1  w2 flags (ARMED: this boot ran with the record; CLEAN: it ended by a restart, power-off,
 *   panic or warm restart, not a watchdog; SWFIRE: sweetwdog fired)  w3 the boot's uptime in s (kept up to date by the
 *   tick every 10 s)  w4 watchdog-ended boots in a row  w5 their uptimes added (s)  w6 rst_stat at this boot  w7 checksum
 * Both values written to INFORM3 are the ones the kernel already uses: 0x12345670 (S-Boot boots BOOT) and 0x12345674
 * (recovery), with INFORM2 = 0x12345678.
 */
#define STARLTE_SWD_PA          0xFED17FC0ULL
#define STARLTE_SWD_MAGIC       0x31445753U             /* "SWD1" */
#define STARLTE_SWD_VERSION     1U
#define STARLTE_SWD_ARMED       (1U << 0)
#define STARLTE_SWD_CLEAN       (1U << 1)
#define STARLTE_SWD_SWFIRE      (1U << 2)
#define STARLTE_SWD_WORDS       8
#define STARLTE_SWD_WINDOW_S    600U                    /* 10 min */
#define STARLTE_SWD_RESETS      3U                      /* the third in the window goes to recovery */
#define STARLTE_INFORM3_BOOT    0x12345670U
#define STARLTE_INFORM3_RECOV   0x12345674U

struct starlte_swd {
	uint32_t flags, up_s, count, window_s, rst_stat;
};

static inline uint32_t
starlte_swd_sum(const volatile uint32_t *r)
{
	uint32_t c = 0x5a17c0deU;
	for (int i = 0; i < STARLTE_SWD_WORDS - 1; i++) {
		c = (c ^ r[i]) * 0x01000193U + (uint32_t)i;
	}
	return c;
}

/* 1 = a whole valid record was read into *o */
static inline int
starlte_swd_read(const volatile uint32_t *r, struct starlte_swd *o)
{
	if (r == NULL || r[0] != STARLTE_SWD_MAGIC || r[1] != STARLTE_SWD_VERSION || r[7] != starlte_swd_sum(r)) {
		return 0;
	}
	o->flags = r[2]; o->up_s = r[3]; o->count = r[4]; o->window_s = r[5]; o->rst_stat = r[6];
	if (o->count > STARLTE_SWD_RESETS || o->window_s > 0x7fffffffU) {
		return 0;
	}
	return 1;
}

static inline void
starlte_swd_write(volatile uint32_t *r, const struct starlte_swd *v)
{
	if (r == NULL) {
		return;
	}
	r[0] = STARLTE_SWD_MAGIC; r[1] = STARLTE_SWD_VERSION; r[2] = v->flags; r[3] = v->up_s; r[4] = v->count;
	r[5] = v->window_s; r[6] = v->rst_stat; r[7] = starlte_swd_sum(r);
	STARLTE_HWDOG_BARRIER();
}

/* The INFORM3 for a watchdog reset of this boot at uptime up_s: recovery only when it would be the third
 * watchdog-ended boot in a row and the three uptimes add up to less than the window. */
static inline uint32_t
starlte_swd_dest(const struct starlte_swd *v, uint32_t up_s, int to_recovery_always)
{
	if (to_recovery_always) {
		return STARLTE_INFORM3_RECOV;
	}
	return (v->count + 1 >= STARLTE_SWD_RESETS && v->window_s + up_s < STARLTE_SWD_WINDOW_S) ? STARLTE_INFORM3_RECOV
	       : STARLTE_INFORM3_BOOT;
}

/*
 * At boot, before WDT1 is armed: what ended the previous boot (*prev_wdog: 1 = a watchdog, i.e. a boot that ran armed
 * and did not end cleanly), and the record for this boot. Returns the INFORM3 a watchdog reset of this boot must use.
 */
static inline uint32_t
starlte_swd_boot(volatile uint32_t *r, uint32_t rst_stat, int to_recovery_always, struct starlte_swd *prev,
    int *prev_valid, int *prev_wdog)
{
	struct starlte_swd n = { STARLTE_SWD_ARMED, 0, 0, 0, rst_stat };
	*prev_valid = starlte_swd_read(r, prev);
	*prev_wdog = *prev_valid && (prev->flags & STARLTE_SWD_ARMED) && !(prev->flags & STARLTE_SWD_CLEAN);
	if (*prev_wdog) {
		n.count = prev->count + 1;
		n.window_s = prev->window_s + prev->up_s;
		if (n.count > STARLTE_SWD_RESETS) {
			n.count = STARLTE_SWD_RESETS;
		}
	}
	starlte_swd_write(r, &n);
	return starlte_swd_dest(&n, 0, to_recovery_always);
}

/* From the tick, every 10 s: the uptime noted, and the INFORM3 a watchdog reset must use now (BOOT again once the run's
 * uptimes and this one pass the window); a boot that lives through the window clears the run. An invalid record:
 * BOOT, or recovery with sweetwdogrec=1. */
static inline uint32_t
starlte_swd_alive(volatile uint32_t *r, uint32_t up_s, int to_recovery_always)
{
	struct starlte_swd v;
	if (!starlte_swd_read(r, &v)) {
		return to_recovery_always ? STARLTE_INFORM3_RECOV : STARLTE_INFORM3_BOOT;
	}
	v.up_s = up_s;
	if (up_s >= STARLTE_SWD_WINDOW_S) {
		v.count = 0; v.window_s = 0;
	}
	starlte_swd_write(r, &v);
	return starlte_swd_dest(&v, up_s, to_recovery_always);
}

/* The boot ends by `flag` (CLEAN: a restart, power-off, panic or warm restart; SWFIRE: sweetwdog fired). */
static inline void
starlte_swd_end(volatile uint32_t *r, uint32_t flag, uint32_t up_s)
{
	struct starlte_swd v;
	if (starlte_swd_read(r, &v)) {
		v.flags |= flag; v.up_s = up_s;
		starlte_swd_write(r, &v);
	}
}

#endif /* _STARLTE_HWDOG_H_ */
