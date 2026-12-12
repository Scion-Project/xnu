/* SPDX-License-Identifier: MIT-0 */
/*
 * The Galaxy S9's big cores (the four M3s) while nobody uses the phone (iOS 27; docs/ios27/SLEEP.md, stage 1), as plain C
 * tested on the host (tools/idle-big-test.sh). Copied into the fork as bsd/dev/hakios.idle_big.h (profiles/ios-27.copy);
 * the governor (bsd/dev/hakios.exynos_cpufreq.c) goes through it.
 *
 * Why: the built-in boot-arguments hold the M3s' floor at their four-core ceiling (cpufreq_gov_big_min=1794000 =
 * 1794000), so the cluster sat at 1794 MHz in 591 of 591 idle samples: the governor has nothing to lower. Two rules, each
 * off unless its boot-argument names a value (0, or none: exactly today's behaviour):
 *
 *   gov_idle_big_min=KHZ   the M3s' floor lowered to KHZ once no finger and no moving frame has been seen for
 *                          gov_idle_after_ms (3000 if not given), whatever the screen's state (so it also works while iOS
 *                          never says "off"). Never under Samsung's min-freq (650000), never above the floor it replaces;
 *                          today's floor again in the same look that sees a finger or a frame.
 *   gov_off_park=1         two M3s (cpus 7 and 6, the two the m3off path has taken and given 136 times on a phone) taken
 *                          offline once the screen has been off for gov_off_after_s seconds, the interface is still and
 *                          the cluster's load fits two cores with room; all four back in the same look that sees the
 *                          screen on, a finger, a frame, the thermal stop, or two looks running of a load two cannot
 *                          carry. Needs m3off=2 processor_exit=1 (the path that moves the cores).
 *
 * How long the way back takes is part of the rule: ibig_wake_us() is the bound the test holds the model to.
 *
 * Nothing here talks to hardware, takes a lock or allocates; the caller owns the state.
 */
#ifndef HAKIOS_IDLE_BIG_H
#define HAKIOS_IDLE_BIG_H

#include <stdbool.h>
#include <stdint.h>

#define IBIG_MIN_KHZ            650000u         /* cpucl1 min-freq (Samsung's tree): the floor is never lower */
#define IBIG_AFTER_MS_DEFAULT   3000u           /* gov_idle_after_ms= when not given */
#define IBIG_AFTER_MS_MAX       600000u
#define IBIG_OFF_AFTER_S_MAX    3600u           /* gov_off_after_s= at most (as hakios.screen_off.h) */
#define IBIG_PARK_LOAD          60u             /* the cluster's summed load (percent of one core) that fits two cores with room */
#define IBIG_UNPARK_LOAD        150u            /* of the 200 two cores have: more than this and they cannot carry it */
#define IBIG_FIT_LOOKS          3u              /* looks running the load must fit before two cores go */
#define IBIG_OVER_LOOKS         2u              /* looks running of too much load before they come back */
#define IBIG_REPARK_MS          5000u           /* after the cores came back: no parking again for this long */
#define IBIG_GIVE_US            300u            /* one core back: 249 to 257 us measured on a phone (docs/ios27/BIG-CORES.md) */
#define IBIG_TAKE_US            700u            /* one core offline: 637 to 691 us measured */
#define IBIG_PARKED_CORES       2u

/* the M3s' floor in kHz: `floor_khz` unless gov_idle_big_min= (`idle_khz`, 0: not given) is set, nothing uses the phone now
 * (`in_use`: a finger held or frames moving) and nothing has for `after_ms` */
static inline uint32_t
ibig_idle_floor(uint32_t floor_khz, uint32_t idle_khz, bool in_use, uint64_t idle_for_ms, uint32_t after_ms)
{
	uint32_t want;

	if (idle_khz == 0 || in_use) {
		return floor_khz;
	}
	if (after_ms > IBIG_AFTER_MS_MAX) {
		after_ms = IBIG_AFTER_MS_MAX;
	}
	if (idle_for_ms < after_ms) {
		return floor_khz;
	}
	want = idle_khz < IBIG_MIN_KHZ ? IBIG_MIN_KHZ : idle_khz;
	return want < floor_khz ? want : floor_khz;
}

/* gov_off_park=: what the governor remembers between looks (zeroed at start) */
struct ibig_park {
	bool            parked;         /* the two cores are asked offline */
	bool            ever;           /* they have been, at least once (changed_ms is a time) */
	uint32_t        fit;            /* looks running the load fitted */
	uint32_t        over;           /* looks running the load did not, while parked */
	uint64_t        changed_ms;     /* when `parked` last changed */
};

/* one look of the governor at the M3s */
struct ibig_look {
	uint32_t        enabled;        /* gov_off_park= (0: the rule off) */
	bool            screen_off;     /* iOS says the screen is off */
	uint64_t        off_for_ms;     /* for how long */
	uint32_t        after_s;        /* gov_off_after_s= */
	bool            in_use;         /* a finger held or frames moving */
	bool            safe;           /* the path may move cores now (started, not stopped, the zone's temperature fresh and under its limit) */
	uint32_t        online;         /* M3s online */
	uint32_t        load;           /* their summed load, percent of one core (0 to 100 * online) */
	uint64_t        now_ms;
};

enum ibig_act { IBIG_KEEP = 0, IBIG_PARK = 1, IBIG_UNPARK = 2 };

/* what to do at this look: IBIG_PARK (ask two cores offline), IBIG_UNPARK (ask all four back) or IBIG_KEEP */
static inline enum ibig_act
ibig_park_step(struct ibig_park *s, const struct ibig_look *l)
{
	uint32_t after_s = l->after_s > IBIG_OFF_AFTER_S_MAX ? IBIG_OFF_AFTER_S_MAX : l->after_s;
	bool idle = l->enabled != 0 && l->screen_off && !l->in_use && l->safe;

	if (s->parked) {
		s->over = l->load >= IBIG_UNPARK_LOAD ? s->over + 1 : 0;
		/* the phone in use, the screen on, the rule or the path off: back in this very look, no waiting */
		if (!idle || s->over >= IBIG_OVER_LOOKS) {
			s->parked = false;
			s->ever = true;
			s->changed_ms = l->now_ms;
			s->fit = 0;
			s->over = 0;
			return IBIG_UNPARK;
		}
		return IBIG_KEEP;
	}
	if (!idle || l->off_for_ms < (uint64_t)after_s * 1000u) {
		s->fit = 0;
		return IBIG_KEEP;
	}
	s->fit = l->online >= 4 && l->load <= IBIG_PARK_LOAD ? (s->fit < IBIG_FIT_LOOKS ? s->fit + 1 : s->fit) : 0;
	if (s->fit >= IBIG_FIT_LOOKS && (!s->ever || l->now_ms - s->changed_ms >= IBIG_REPARK_MS)) {
		s->parked = true;
		s->ever = true;
		s->changed_ms = l->now_ms;
		s->over = 0;
		return IBIG_PARK;
	}
	return IBIG_KEEP;
}

/*
 * The longest the way back takes, in microseconds, from the moment the screen comes on (or a finger lands) to every M3
 * running: the wait for the governor's next look (`wait_ms`: 0 when the event wakes its thread, as the display's and the
 * touch screen's do; otherwise up to one window), then one start per parked core.
 */
static inline uint64_t
ibig_wake_us(uint32_t wait_ms, uint32_t cores)
{
	return (uint64_t)wait_ms * 1000u + (uint64_t)cores * IBIG_GIVE_US;
}

#endif /* HAKIOS_IDLE_BIG_H */
