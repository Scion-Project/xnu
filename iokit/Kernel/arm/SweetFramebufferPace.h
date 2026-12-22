/*
 * When the Pixel 10's display service (SweetFramebuffer.cpp) looks for a new frame, and what it tells iOS about the
 * panel's refresh rate.
 *
 * The rate is the display core's (scion-kernel drivers/display/core/hakios.disp_core.h), read once the panel's driver has
 * asked its panel for 120 Hz and the core has measured what came of it: 60 or 120.
 *
 * The tick comes from the core too, right after each refresh, when the frame due at it is on its way: whatever is drawn
 * then has the whole refresh to be drawn in and is shown at the next. A timer stands behind it, a few refreshes long, for
 * when no refreshes come (the panel asleep). With no controller (QEMU) or one that keeps its own time, the timer alone.
 *
 * iOS: a panel above 60 Hz is an iPhone's ProMotion one, "supports-apt" in the device tree's disp0, which MobileGestalt
 * reads. CoreAnimation then counts in half refreshes: it holds an app that has not asked for more to four of them (60 Hz),
 * and takes the count's length from "IOMFBDisplayRefresh". Without supports-apt it draws at the shortest interval always.
 */
#ifndef _SWEET_FRAMEBUFFER_PACE_H_
#define _SWEET_FRAMEBUFFER_PACE_H_

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSContainers.h>
#include <libkern/c++/OSData.h>
#include "hakios.disp_core.h"           /* scion-kernel, profiles/ios-27.copy */

#define SWEET_PACE_HZ           60u     /* no display controller, or one that does not say */
#define SWEET_PACE_SETTLE_MS    1500u   /* the panel asked, told its rate and its pulse measured: tenths of a second */
#define SWEET_PACE_LATE         4u      /* refreshes without word from the core before the timer ticks instead */

static struct {
	uint32_t hz;
	uint32_t period_us;
	bool by_core;                   /* the core calls after each refresh */
} sweet_pace = { SWEET_PACE_HZ, 1000000u / SWEET_PACE_HZ, false };

/* the core's, after a refresh: the tick is due now */
static void
sweet_pace_refreshed(void *vsync)
{
	((IOTimerEventSource *)vsync)->setTimeoutUS(0);
}

/* at start, once: the rate, and who gives the tick. The first tick is asked for */
static inline void
sweet_pace_start(IOTimerEventSource *vsync)
{
	bool settled = hakios_disp_wait_settled(SWEET_PACE_SETTLE_MS);
	uint32_t hz = hakios_disp_hz();

	if (hz != 0) {
		sweet_pace.hz = hz;
		sweet_pace.period_us = (1000000u + hz / 2) / hz;
	}
	vsync->setTimeoutUS(sweet_pace.period_us);
	sweet_pace.by_core = hakios_disp_on_refresh(sweet_pace_refreshed, vsync) == 0;
	IOLog("SWEET FB: %u Hz%s, ticks by %s\n", sweet_pace.hz, hz == 0 ? " (no display controller)" : settled ? "" :
	    " (the panel was not through in time)", sweet_pace.by_core ? "the panel's refreshes" : "a timer");
}

/*
 * The next tick asked for: at the beginning of one and at its end. With the core, at the beginning only, and that is the
 * late one: a refresh that comes while this tick still draws puts its own, sooner, in its place, and one asked for at the
 * end would undo that. Without, at the end only, so that a slow machine is not all ticks.
 */
static inline void
sweet_pace_begin(IOTimerEventSource *vsync)
{
	if (sweet_pace.by_core) {
		vsync->setTimeoutUS(sweet_pace.period_us * SWEET_PACE_LATE);
	}
}

static inline void
sweet_pace_end(IOTimerEventSource *vsync)
{
	if (!sweet_pace.by_core) {
		vsync->setTimeoutUS(sweet_pace.period_us);
	}
}

/* the device tree's word for a ProMotion panel, where MobileGestalt looks for it. False: there is no such node */
static inline bool
sweet_pace_say_promotion(void)
{
	IORegistryEntry *disp0 = IORegistryEntry::fromPath("/arm-io/disp0", gIODTPlane);
	uint32_t one = 1;
	OSData *yes = OSData::withBytes(&one, sizeof(one));
	bool said = disp0 != NULL && yes != NULL && disp0->setProperty("supports-apt", yes);

	OSSafeReleaseNULL(yes);
	OSSafeReleaseNULL(disp0);
	return said;
}

/* what CoreAnimation reads of the display's rate; at most `hz` */
static inline void
sweet_pace_publish(IOService *display, uint32_t hz)
{
	bool promotion = hz > SWEET_PACE_HZ && sweet_pace_say_promotion();
	uint64_t step = 0;

	nanoseconds_to_absolutetime(NSEC_PER_SEC / (promotion ? 2 * hz : hz), &step);
	OSDictionary *refresh = OSDictionary::withCapacity(2);
	OSNumber *interval = OSNumber::withNumber(((1ULL << 32) + hz / 2) / hz, 32);    /* seconds, in 2^-32 */
	OSNumber *ticks = OSNumber::withNumber(step, 32);

	if (refresh != NULL && interval != NULL && ticks != NULL) {
		refresh->setObject("displayMinRefreshInterval", interval);
		refresh->setObject("displayRefreshStepMachTime", ticks);
		display->setProperty("IOMFBDisplayRefresh", refresh);
	}
	OSSafeReleaseNULL(interval);
	OSSafeReleaseNULL(ticks);
	OSSafeReleaseNULL(refresh);
	IOLog("SWEET FB: iOS is told of at most %u Hz, steps of %llu ticks%s\n", hz, step, promotion ? ", ProMotion" : "");
}

#endif /* _SWEET_FRAMEBUFFER_PACE_H_ */
