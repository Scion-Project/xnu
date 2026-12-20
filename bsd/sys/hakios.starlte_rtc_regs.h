/*
 * Galaxy S9 (STARLTE) S2MPS18 real-time clock: a time as the clock's seven counter registers hold it, and whether a
 * time is one this driver writes (bsd/dev/starlte_rtc.c, rtc_pmic_set=1). Pure: no kernel headers, so
 * tools/starlte-rtc-test.sh runs it on the host.
 *
 * The layout is the register description in Samsung's kernel for this phone (drivers/rtc/rtc-s2mps18.c,
 * include/linux/mfd/samsung/rtc-s2mp.h; read for the facts, nothing copied): counters at 0x05..0x0B in binary --
 * seconds, minutes, hours with bit 6 set from noon on (kept in 24-hour mode too), the weekday as one bit (bit 0 Sunday),
 * the day of the month, the month 1..12, the year less 2000 -- taken by the clock when bit 1 (WUDR) of UPDATE (0x02)
 * is written.
 */
#ifndef _SYS_HAKIOS_STARLTE_RTC_REGS_H_
#define _SYS_HAKIOS_STARLTE_RTC_REGS_H_

#include <stdbool.h>
#include <stdint.h>

#define STARLTE_RTC_SET_REGS    7               /* SEC MIN HOUR WEEK DAY MONTH YEAR, registers 0x05 to 0x0B */
#define STARLTE_RTC_HOUR_PM     0x40
#define STARLTE_RTC_UPDATE_RUDR 0x01
#define STARLTE_RTC_UPDATE_WUDR 0x02
#define STARLTE_RTC_UPDATE_FREEZE 0x04
#define STARLTE_RTC_UPDATE_AUDR 0x10

#define STARLTE_RTC_FIRST       1704067200ULL   /* 2024-01-01 00:00:00 UTC: the first time the boot's read believes */
#define STARLTE_RTC_END         4102444800ULL   /* 2100-01-01 00:00:00 UTC: the first it does not */

/* is `secs` a time the clock is set to: one the next boot's read would use (2024..2099), and not behind `floor` */
static inline bool
starlte_rtc_settable(uint64_t secs, uint64_t floor)
{
	return secs >= STARLTE_RTC_FIRST && secs < STARLTE_RTC_END && secs >= floor;
}

/* the seven counter registers for `secs` (seconds since 1970, UTC); false when starlte_rtc_settable(secs, 0) is not */
static inline bool
starlte_rtc_encode(uint64_t secs, uint8_t r[STARLTE_RTC_SET_REGS])
{
	static const uint8_t month_days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	uint64_t days = secs / 86400, rest = secs % 86400;
	uint32_t year = 1970, month = 0, wday = (uint32_t)((days + 4) % 7);        /* 1 January 1970 was a Thursday */

	if (!starlte_rtc_settable(secs, 0)) {
		return false;
	}
	for (;;) {
		uint32_t len = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0) ? 366 : 365;

		if (days < len) {
			break;
		}
		days -= len;
		year++;
	}
	for (;; month++) {
		uint32_t len = month_days[month];

		if (month == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
			len = 29;
		}
		if (days < len) {
			break;
		}
		days -= len;
	}
	r[0] = (uint8_t)(rest % 60);
	r[1] = (uint8_t)(rest / 60 % 60);
	r[2] = (uint8_t)(rest / 3600);
	if (r[2] >= 12) {
		r[2] |= STARLTE_RTC_HOUR_PM;
	}
	r[3] = (uint8_t)(1u << wday);
	r[4] = (uint8_t)(days + 1);
	r[5] = (uint8_t)(month + 1);
	r[6] = (uint8_t)(year - 2000);
	return true;
}

/* what is written to UPDATE to have the clock take the counters: what is there, less the four request bits, plus WUDR */
static inline uint8_t
starlte_rtc_update_for_write(uint8_t update)
{
	return (uint8_t)((update & ~(STARLTE_RTC_UPDATE_RUDR | STARLTE_RTC_UPDATE_WUDR | STARLTE_RTC_UPDATE_FREEZE |
	       STARLTE_RTC_UPDATE_AUDR)) | STARLTE_RTC_UPDATE_WUDR);
}

/*
 * Is a write worth making: the clock, as far as this boot knows, is more than `slack` seconds from `secs`.
 * `written` is the time last written this boot (0: none), `written_up` and `up` the uptime in seconds then and now.
 */
static inline bool
starlte_rtc_differs(uint64_t secs, uint64_t written, uint64_t written_up, uint64_t up, uint64_t slack)
{
	uint64_t holds;

	if (written == 0) {
		return true;
	}
	holds = written + (up - written_up);
	return secs > holds ? secs - holds > slack : holds - secs > slack;
}

#endif /* _SYS_HAKIOS_STARLTE_RTC_REGS_H_ */
