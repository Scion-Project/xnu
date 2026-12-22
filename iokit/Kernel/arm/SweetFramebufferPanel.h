/*
 * What the display service (SweetFramebuffer.cpp) tells the Pixel 10's display core and panel: a frame was drawn, iOS wants
 * the screen off or on, iOS wants this brightness. The core is scion-kernel's drivers/display/core/hakios.disp_core.h, the
 * panel's brightness bsd/dev/hakios.s6e3ha8.c's hakios_panel_brightness() (the driver that registered there). All of it is
 * nothing without a controller or a panel (QEMU): they answer ENODEV. The S9's way is its own, in SweetFramebuffer.cpp.
 */
#ifndef _SWEET_FRAMEBUFFER_PANEL_H_
#define _SWEET_FRAMEBUFFER_PANEL_H_

#include <IOKit/IOLib.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/hakios.s6e3ha8.h>
#include "hakios.disp_core.h"           /* scion-kernel, profiles/ios-27.copy */
#include "hakios.sweetfb_swapbright.h"  /* the swap record's brightness (scion-kernel drivers/display/sweetfb) */

/* pixels went into the buffer the panel shows: send them at its next refresh */
static inline void
sweet_panel_presented(void)
{
	(void)hakios_disp_present(0, 0);
}

/* iOS turns the screen off or on. Thread context: the panel's sleep commands wait. True: the panel did it itself */
static inline bool
sweet_panel_power(bool on)
{
	int err = hakios_disp_power(on);

	if (err != ENODEV) {
		IOLog("SWEET FB: the panel %s%s\n", on ? "awake" : "asleep", err == 0 ? "" : ": NOT, it did not take it");
	}
	return err == 0;
}

/* a swap's record: its brightness, when it has one and it changed, to the panel */
static inline void
sweet_panel_swap_brightness(const uint8_t *rec, uint32_t size)
{
	static uint64_t last = ~0ULL;
	static unsigned said;
	uint64_t bits;
	uint32_t nits;
	int level;

	if (!sfsb_read(rec, size, &bits) || bits == last) {
		return;
	}
	last = bits;
	if (sfsb_decode(bits, &level, &nits)) {
		level = hakios_panel_brightness_nits(nits);
	} else if (hakios_panel_brightness(level) != 0) {
		level = -1;
	}
	if (said < 60) {
		said++;
		IOLog("SWEET FB: swap brightness %#llx -> panel level %d\n", bits, level);
	}
}

#endif /* _SWEET_FRAMEBUFFER_PANEL_H_ */
