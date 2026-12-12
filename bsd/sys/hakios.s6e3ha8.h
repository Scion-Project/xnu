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
int hakios_s6e3ha8_power(bool on);

__END_DECLS

#endif /* _SYS_HAKIOS_S6E3HA8_H_ */
