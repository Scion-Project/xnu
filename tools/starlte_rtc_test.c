/*
 * Host test of the S9's clock registers (bsd/sys/hakios.starlte_rtc_regs.h): a time as the seven counters hold it, held
 * against the C library's gmtime(), read back the way bsd/dev/starlte_rtc.c reads the clock at boot, and the rules for
 * which times are written and when. tools/starlte-rtc-test.sh builds and runs it.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../bsd/sys/hakios.starlte_rtc_regs.h"

static int fails, cases;

static void
ck(int ok, const char *what, unsigned long long v)
{
	cases++;
	if (!ok) {
		fails++;
		printf("FAIL %s (%llu)\n", what, v);
	}
}

/* the boot's read (starlte_rtc_boot_time): the masks it uses, and its own date arithmetic done by timegm here */
static unsigned long long
read_back(const uint8_t r[STARLTE_RTC_SET_REGS])
{
	struct tm tm;

	memset(&tm, 0, sizeof(tm));
	tm.tm_sec = r[0] & 0x7f;
	tm.tm_min = r[1] & 0x7f;
	tm.tm_hour = r[2] & 0x1f;
	tm.tm_mday = r[4] & 0x1f;
	tm.tm_mon = (r[5] & 0x0f) - 1;
	tm.tm_year = 2000 + (r[6] & 0x7f) - 1900;
	return (unsigned long long)timegm(&tm);
}

static void
one(unsigned long long secs)
{
	uint8_t r[STARLTE_RTC_SET_REGS];
	time_t t = (time_t)secs;
	struct tm tm;

	memset(r, 0xee, sizeof(r));
	ck(starlte_rtc_encode(secs, r), "a time in 2024..2099 is encoded", secs);
	gmtime_r(&t, &tm);
	ck(r[0] == tm.tm_sec && r[1] == tm.tm_min, "seconds and minutes", secs);
	ck((r[2] & 0x1f) == tm.tm_hour, "the hour, 24-hour", secs);
	ck(((r[2] & STARLTE_RTC_HOUR_PM) != 0) == (tm.tm_hour >= 12), "bit 6 of the hour from noon on", secs);
	ck((r[2] & ~(0x1f | STARLTE_RTC_HOUR_PM)) == 0, "no other bit in the hour", secs);
	ck(r[3] == (1u << tm.tm_wday), "the weekday as one bit, bit 0 Sunday", secs);
	ck(r[4] == tm.tm_mday && r[5] == tm.tm_mon + 1 && r[6] == tm.tm_year - 100, "day, month, year less 2000", secs);
	ck(read_back(r) == secs, "the boot's read gives the same time back", secs);
}

int
main(void)
{
	uint8_t r[STARLTE_RTC_SET_REGS];

	/* known dates */
	one(1797784751ULL);             /* 2026-12-20 16:39:11, the boot this was written after */
	one(STARLTE_RTC_FIRST);         /* 2024-01-01 00:00:00 */
	one(STARLTE_RTC_END - 1);       /* 2099-12-31 23:59:59 */
	one(1709164800ULL);             /* 2024-02-29 00:00:00, a leap day */
	one(1709251199ULL);             /* 2024-02-29 23:59:59 */
	one(1709251200ULL);             /* 2024-03-01 00:00:00 */
	one(1740787199ULL);             /* 2025-02-28 23:59:59, no leap day */
	one(1740787200ULL);             /* 2025-03-01 00:00:00 */
	one(1767225599ULL);             /* 2025-12-31 23:59:59 */
	one(1798761600ULL + 43200);     /* noon exactly */
	one(1798761600ULL + 43199);     /* a second before noon */
	/* every 41 h 13 min 7 s through the range: every weekday, month length and hour */
	for (unsigned long long s = STARLTE_RTC_FIRST; s < STARLTE_RTC_END; s += 148387) {
		one(s);
	}

	/* what is not written */
	ck(!starlte_rtc_encode(0, r), "1970 is not encoded", 0);
	ck(!starlte_rtc_encode(1518954078ULL, r), "2018 (the unset clock's own year) is not encoded", 1518954078ULL);
	ck(!starlte_rtc_encode(STARLTE_RTC_FIRST - 1, r), "the last second of 2023 is not encoded", STARLTE_RTC_FIRST - 1);
	ck(!starlte_rtc_encode(STARLTE_RTC_END, r), "2100 is not encoded", STARLTE_RTC_END);
	ck(starlte_rtc_settable(1797784751ULL, 1796936910ULL), "a time past sweetepoch= is set", 0);
	ck(!starlte_rtc_settable(1796936909ULL, 1796936910ULL), "a time behind sweetepoch= is not set", 0);
	ck(starlte_rtc_settable(1796936910ULL, 1796936910ULL), "sweetepoch= itself is set", 0);
	ck(starlte_rtc_settable(1797784751ULL, 0), "no floor: a 2026 time is set", 0);
	ck(!starlte_rtc_settable(STARLTE_RTC_END, 0), "no floor: 2100 is not set", 0);

	/* the UPDATE write */
	ck(starlte_rtc_update_for_write(0x00) == 0x02, "UPDATE 0x00 -> WUDR alone", 0);
	ck(starlte_rtc_update_for_write(0x17) == 0x02, "the four request bits are not written back", 0x17);
	ck(starlte_rtc_update_for_write(0xe8) == 0xea, "the other bits are kept", 0xe8);

	/* when a write is made */
	ck(starlte_rtc_differs(1797784751ULL, 0, 0, 500, 2), "nothing written this boot: write", 0);
	ck(!starlte_rtc_differs(1797784751ULL + 100, 1797784751ULL, 400, 500, 2), "the clock has run to this time: no write", 0);
	ck(!starlte_rtc_differs(1797784751ULL + 102, 1797784751ULL, 400, 500, 2), "two seconds ahead: no write", 0);
	ck(!starlte_rtc_differs(1797784751ULL + 98, 1797784751ULL, 400, 500, 2), "two seconds behind: no write", 0);
	ck(starlte_rtc_differs(1797784751ULL + 103, 1797784751ULL, 400, 500, 2), "three seconds ahead: write", 0);
	ck(starlte_rtc_differs(1797784751ULL + 97, 1797784751ULL, 400, 500, 2), "three seconds behind: write", 0);
	ck(starlte_rtc_differs(1797784751ULL + 864000, 1797784751ULL, 400, 500, 2), "ten days ahead: write", 0);

	printf(fails ? "starlte-rtc: %d of %d FAILED\n" : "starlte-rtc: all %2$d checks passed\n", fails, cases);
	return fails != 0;
}
