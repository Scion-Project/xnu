/*
 * Galaxy S7 (HEROLTE) sec_ts touch screen on HSI2C, bsd/dev/herolte_touch.c, started from IOKitBSDInit.cpp.
 */
#ifndef _SYS_HAKIOS_HEROLTE_TOUCH_H_
#define _SYS_HAKIOS_HEROLTE_TOUCH_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void herolte_touch_probe(void);        /* the polled touch thread; boot never waits on the bus */

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_TOUCH_H_ */
