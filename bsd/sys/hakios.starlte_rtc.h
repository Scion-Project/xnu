/*
 * Galaxy S9 (STARLTE) S2MPS18 PMIC real-time clock, bsd/dev/starlte_rtc.c (rtc_pmic=1, rtc_pmic_set=1, sweetepoch=).
 */
#ifndef _SYS_HAKIOS_STARLTE_RTC_H_
#define _SYS_HAKIOS_STARLTE_RTC_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

long starlte_rtc_boot_time(void);               /* seconds since 1970 at boot; 0 unless sweetepoch= or rtc_pmic=1 */
void starlte_rtc_set_time(long secs);           /* the calendar was set: written to the clock when rtc_pmic_set=1; thread context */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_RTC_H_ */
