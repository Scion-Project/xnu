/*
 * The Galaxy S9's panel, the S6E3HA8 on DSIM0 (bsd/dev/hakios.s6e3ha8.c): what other files of the tree call.
 */
#ifndef _SYS_HAKIOS_S6E3HA8_H_
#define _SYS_HAKIOS_S6E3HA8_H_

#include <sys/cdefs.h>
#include <stdbool.h>

__BEGIN_DECLS

/* panel_sleep=1: the screen's off puts the panel to sleep (28, 10), its on wakes it (11, the brightness, 29). Thread
 * context; waits about 120 ms. 0 sent, ENODEV without panel_sleep=1 (or the panel not set up), EIO if the DSIM did not
 * take a packet. */
void hakios_s6e3ha8_init(void);

int hakios_panel_brightness(int level);

int hakios_panel_brightness_nits(unsigned int nits);

int hakios_s6e3ha8_power(bool on);

/* the panel asleep (panel_sleep=1 and the screen off): nothing scanned out to it */
bool hakios_panel_asleep(void);

/* The display off (28) or on (29) alone, the panel powered and set up as it is (SweetFramebuffer.cpp's sweetfb_fadeoff).
 * Thread context, no wait. 0 sent, ENODEV without the panel, EBUSY with panel_sleep=1, EIO if the DSIM did not take it. */
int hakios_s6e3ha8_display(bool on);

/* DCS 0A read back (bit 2: the display on), -1 if the read failed; for a phone test's evidence. */
int hakios_s6e3ha8_power_mode(void);

/* The colour block's DF read back and compared with what panel_color sent: 1 the same, 0 otherwise (logged), -1 not
 * read or nothing sent; for a phone test's evidence. Thread context. */
int hakios_s6e3ha8_color_check(void);

/* kern.hakios.brightness's writes handed to `hook' (SweetFramebuffer.cpp's ramp) instead of the panel; NULL: back */
void hakios_panel_want_hook(void (*hook)(int level));

/* nits as a brightness level 0-255, nothing sent */
int hakios_panel_level_of_nits(unsigned int nits);

__END_DECLS

#endif /* _SYS_HAKIOS_S6E3HA8_H_ */
