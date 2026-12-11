/*
 * Galaxy A5 2016 (A5XELTE, Exynos 7580) ZT7538 touch screen on I2C2, bsd/dev/a5xelte_touch.c, started from
 * IOKitBSDInit.cpp. It never programs the touch controller's NVM.
 */
#ifndef _SYS_HAKIOS_A5XELTE_TOUCH_H_
#define _SYS_HAKIOS_A5XELTE_TOUCH_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void a5xelte_touch_probe(void);        /* the bring-up probe and opt-in touch logging */

__END_DECLS

#endif /* _SYS_HAKIOS_A5XELTE_TOUCH_H_ */
