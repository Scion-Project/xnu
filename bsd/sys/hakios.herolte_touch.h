/*
 * Galaxy S7 (HEROLTE) sec_ts touch screen on HSI2C, bsd/dev/herolte_touch.c, started from IOKitBSDInit.cpp.
 */
#ifndef _SYS_HAKIOS_HEROLTE_TOUCH_H_
#define _SYS_HAKIOS_HEROLTE_TOUCH_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

void herolte_touch_probe(void);        /* the polled touch thread; boot never waits on the bus */
bool herolte_apm_pmic_read(uint8_t reg, uint8_t *value);       /* an S2MPS16 register through the APM (herolte_gpu.c's stage 2) */

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_TOUCH_H_ */
