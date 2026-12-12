/*
 * The Galaxy S9's (STARLTE) screen as iOS last asked for it: backboardd's RequestPowerChange to the display service
 * (iokit/Kernel/arm/SweetFramebuffer.cpp), kept by bsd/dev/starlte_display_power.c for the drivers that do less while
 * the screen is off (the CPU governor, the touch controller; docs/ios27/SLEEP.md in scion-kernel, stage 1). Readers take
 * no lock and may be called from any thread; starlte_display_power_set() is thread context only (it may wait for the
 * panel).
 */
#ifndef _SYS_HAKIOS_STARLTE_DISPLAY_POWER_H_
#define _SYS_HAKIOS_STARLTE_DISPLAY_POWER_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

void starlte_display_power_set(bool on);        /* SweetFramebuffer's RequestPowerChange: iOS asks for the screen on or off */
bool starlte_display_is_off(void);              /* the last request was "off" */
uint64_t starlte_display_off_ms(void);          /* how long ago that was, in ms; 0 while the screen is on */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_DISPLAY_POWER_H_ */
