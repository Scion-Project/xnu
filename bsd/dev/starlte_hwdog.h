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
 */
#ifndef _STARLTE_HWDOG_H_
#define _STARLTE_HWDOG_H_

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
	if (d->wdt != NULL && d->state == HWDOG_RUNNING && d->test != 1) {
		starlte_hwdog_core_feed(d);
	}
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

/* A system sleep must not be entered with WDT1 counting (nothing feeds it asleep): 1 = it would reset the phone. */
static inline int
starlte_hwdog_core_sleep_unsafe(const struct starlte_hwdog *d)
{
	return d->wdt != NULL && d->state == HWDOG_RUNNING && (d->wdt[STARLTE_WTCON] & (1U << 5)) != 0;
}

#endif /* _STARLTE_HWDOG_H_ */
