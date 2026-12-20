/*
 * STARLTE (Galaxy S9) iOS 27 line: the calendar at start-up. This tree's platform expert answers 0 for the time of day, so
 * every boot starts on 1 January 1970 (the lock screen says "Wed Dec 31" in Pacific time) until timed hears from the
 * network. Two sources, both OFF by default:
 *   sweetepoch=SECONDS  a floor: the calendar starts no earlier than this (the time the image was made; mkimg writes it)
 *   rtc_pmic=1          read the S2MPS18 PMIC's real-time clock (block 2) through ACPM, READ ONLY, and use it when it is
 *                       valid and not behind sweetepoch=. Port of scion-kernel drivers/power/hakios.s2mps18_rtc.c (16.5 line),
 *                       with this tree's ACPM path (starlte_pmic_read, bsd/dev/starlte_acpm.c).
 * And one that writes, OFF by default too:
 *   rtc_pmic_set=1      when iOS sets the calendar (settimeofday: timed, from the network), the same time is written to the
 *                       PMIC's clock, so the next boot's rtc_pmic=1 read finds the real time instead of the 2018 the clock
 *                       has counted from since it was last reset. See starlte_rtc_set_time() below.
 * Without rtc_pmic_set=1 nothing is written to the PMIC. Log lines start with "STARLTE RTC:".
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.starlte_rtc.h>
#include <sys/hakios.starlte_rtc_regs.h>

#define RTC_CTRL        0x00
#define RTC_UPDATE      0x02
#define RTC_CAPSEL      0x03
#define RTC_MSEC        0x04
#define RTC_SEC         0x05
#define RTC_MIN         0x06
#define RTC_HOUR        0x07
#define RTC_WEEK        0x08
#define RTC_DAY         0x09
#define RTC_MONTH       0x0A
#define RTC_YEAR        0x0B
#define RTC_REGS        12              /* 0x00 to 0x0B */

#define CTRL_BCD        0x01
#define CTRL_24H        0x02

static int rtc_say(const char *format, ...) __printflike(1, 2);

static int
rtc_say(const char *format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	return printf("STARLTE RTC: %s", line);
}

/* seconds since 1970 of a UTC date (year 1970 and on) */
static uint64_t
rtc_days_secs(uint32_t year, uint32_t month, uint32_t day, uint32_t hour, uint32_t min, uint32_t sec)
{
	static const uint16_t before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	uint64_t days = (uint64_t)(year - 1970) * 365 + (year - 1969) / 4 - (year - 1901) / 100 + (year - 1601) / 400 +
	    before[month - 1] + (day - 1);
	bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;

	if (month > 2 && leap) {
		days++;
	}
	return days * 86400 + (uint64_t)hour * 3600 + (uint64_t)min * 60 + sec;
}

/* the date of seconds since 1970, for the log */
static void
rtc_date(uint64_t t, uint32_t *y, uint32_t *mo, uint32_t *d, uint32_t *h, uint32_t *mi, uint32_t *s)
{
	uint64_t days = t / 86400, rest = t % 86400;
	uint32_t year = 1970;

	for (;;) {
		uint32_t len = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0) ? 366 : 365;

		if (days < len) {
			break;
		}
		days -= len;
		year++;
	}
	*y = year;
	*mo = 1;
	for (; *mo < 12; (*mo)++) {
		uint64_t next = rtc_days_secs(year, *mo + 1, 1, 0, 0, 0) - rtc_days_secs(year, *mo, 1, 0, 0, 0);

		if (days < next / 86400) {
			break;
		}
		days -= next / 86400;
	}
	*d = (uint32_t)days + 1;
	*h = (uint32_t)(rest / 3600);
	*mi = (uint32_t)(rest / 60 % 60);
	*s = (uint32_t)(rest % 60);
}


/* seconds since 1970 for the platform expert's getGMTTimeOfDay(); 0 when neither boot-arg is given (the old answer) */

long
starlte_rtc_boot_time(void)
{
	uint64_t epoch = 0;
	uint32_t on = 0, year, month, day, hour, min, sec, y, mo, d, h, mi, s;
	uint8_t r[RTC_REGS];
	uint64_t clock, now, up_ns;
	const char *why = NULL;
	static bool said;
	static long answer;

	(void)PE_parse_boot_argn("sweetepoch", &epoch, sizeof(epoch));
	if (!PE_parse_boot_argn("rtc_pmic", &on, sizeof(on)) || on == 0) {
		if (epoch != 0 && !said) {
			said = true;
			rtc_say("rtc_pmic off: the calendar starts at sweetepoch= %llu\n", epoch);
		}
		return (long)epoch;
	}
	if (said) {             /* asked again (wake, power-management logs): the first answer, no second read */
		return answer;
	}
	said = true;
	answer = (long)epoch;
	for (uint32_t i = 0; i < RTC_REGS; i++) {
		if (!starlte_pmic_read(HAKIOS_ACPM_PMIC_RTC, i, &r[i])) {
			rtc_say("reading register 0x%02x failed: not used; the calendar starts at sweetepoch= %llu\n", i, epoch);
			return (long)epoch;
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &up_ns);
	rtc_say("CTRL 0x%02x UPDATE 0x%02x CAPSEL 0x%02x MSEC 0x%02x SEC 0x%02x MIN 0x%02x HOUR 0x%02x WEEK 0x%02x "
	    "DAY 0x%02x MONTH 0x%02x YEAR 0x%02x\n", r[RTC_CTRL], r[RTC_UPDATE], r[RTC_CAPSEL], r[RTC_MSEC], r[RTC_SEC],
	    r[RTC_MIN], r[RTC_HOUR], r[RTC_WEEK], r[RTC_DAY], r[RTC_MONTH], r[RTC_YEAR]);
	sec = r[RTC_SEC] & 0x7f;
	min = r[RTC_MIN] & 0x7f;
	hour = r[RTC_HOUR] & 0x1f;
	day = r[RTC_DAY] & 0x1f;
	month = r[RTC_MONTH] & 0x0f;
	year = 2000 + (r[RTC_YEAR] & 0x7f);
	if ((r[RTC_CTRL] & (CTRL_BCD | CTRL_24H)) != CTRL_24H) {
		why = "CTRL is not binary, 24-hour: not set up";
	} else if ((r[RTC_CAPSEL] & 0xf0) != 0xf0) {
		why = "CAPSEL[7:4] is not 0xF: the clock was reset";
	} else if (sec > 59 || min > 59 || hour > 23 || day < 1 || day > 31 || month < 1 || month > 12) {
		why = "a field out of range";
	}
	if (why != NULL) {
		rtc_say("not used (%s); the calendar starts at sweetepoch= %llu\n", why, epoch);
		return (long)epoch;
	}
	clock = rtc_days_secs(year, month, day, hour, min, sec);
	now = clock;
	if (up_ns >= 2 * NSEC_PER_SEC && up_ns <= 600 * NSEC_PER_SEC) {
		now += up_ns / NSEC_PER_SEC - 1;
	}
	rtc_say("the clock says %u-%02u-%02u %02u:%02u:%02u (%llu); uptime %llu s: %llu\n",
	    year, month, day, hour, min, sec, clock, up_ns / NSEC_PER_SEC, now);
	if (year < 2024 || year > 2099) {
		why = "the year is not 2024-2099: the clock was never set";
	} else if (epoch != 0 && now < epoch) {
		why = "it is behind sweetepoch=, the time the image was made";
	}
	if (why != NULL) {
		rtc_say("not used (%s); the calendar starts at sweetepoch= %llu\n", why, epoch);
		return (long)epoch;
	}
	rtc_date(now, &y, &mo, &d, &h, &mi, &s);
	rtc_say("using the clock: %u-%02u-%02u %02u:%02u:%02u UTC\n", y, mo, d, h, mi, s);
	answer = (long)now;
	return answer;
}

/*
 * Setting the clock (rtc_pmic_set=1). The only writes this tree makes to the PMIC's clock, and only these registers:
 * the seven counters 0x05..0x0B and UPDATE (0x02). The sequence is the one Samsung's kernel uses for this PMIC
 * (drivers/rtc/rtc-s2mps18.c, s2m_rtc_set_time and s2m_rtc_update; read for the facts): the counters are written into
 * the clock's write buffer, then UPDATE is written with WUDR (bit 1) added to what it holds less the four request bits,
 * and the clock takes the buffer within 1 to 2 ms. CTRL, CAPSEL, WTSR/SMPL and the alarms are never written: when the
 * clock is not already running binary and 24-hour with CAPSEL[7:4] = 0xF (as S-Boot leaves it, and as the boot's read
 * demands), nothing is written at all.
 *
 * Called by the platform expert's setGMTTimeOfDay(), which clock_set_calendar_microtime() calls with interrupts on
 * ("this call might block"): thread context, as the ACPM requests need. A time is written when it is one the boot's
 * read would use (2024..2099, not behind sweetepoch=) and the clock, as far as this boot knows, is more than two
 * seconds from it: once when iOS first sets the time, and again only when the time is stepped.
 */
void
starlte_rtc_set_time(long secs)
{
	static uint32_t on = UINT32_MAX;
	static volatile UInt32 busy;
	static uint64_t written, written_up;
	static uint32_t writes, refused_said, setup_said;
	uint8_t r[STARLTE_RTC_SET_REGS], ctrl = 0, capsel = 0, update = 0;
	uint64_t epoch = 0, up_ns, up;
	uint32_t y, mo, d, h, mi, s;

	if (on == UINT32_MAX) {
		uint32_t v = 0;

		(void)PE_parse_boot_argn("rtc_pmic_set", &v, sizeof(v));
		on = v;
	}
	if (on == 0 || secs <= 0) {
		return;
	}
	(void)PE_parse_boot_argn("sweetepoch", &epoch, sizeof(epoch));
	if (!starlte_rtc_settable((uint64_t)secs, epoch)) {
		if (refused_said++ == 0) {
			rtc_say("rtc_pmic_set: %ld is not a time the clock is set to (2024-2099, not behind sweetepoch= %llu): "
			    "not written\n", secs, epoch);
		}
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &up_ns);
	up = up_ns / NSEC_PER_SEC;
	if (!starlte_rtc_differs((uint64_t)secs, written, written_up, up, 2)) {
		return;
	}
	if (!OSCompareAndSwap(0, 1, &busy)) {
		return;                 /* another thread is writing a time now; the next step of the calendar comes here again */
	}
	if (!starlte_pmic_read(HAKIOS_ACPM_PMIC_RTC, RTC_CTRL, &ctrl) ||
	    !starlte_pmic_read(HAKIOS_ACPM_PMIC_RTC, RTC_CAPSEL, &capsel)) {
		rtc_say("rtc_pmic_set: CTRL or CAPSEL could not be read: not written\n");
		goto out;
	}
	if ((ctrl & (CTRL_BCD | CTRL_24H)) != CTRL_24H || (capsel & 0xf0) != 0xf0) {
		if (setup_said++ == 0) {
			rtc_say("rtc_pmic_set: CTRL 0x%02x CAPSEL 0x%02x: the clock is not set up (binary, 24-hour, CAPSEL[7:4] "
			    "0xF), and setting it up is not done here: not written\n", ctrl, capsel);
		}
		goto out;
	}
	if (!starlte_rtc_encode((uint64_t)secs, r)) {
		goto out;
	}
	for (uint32_t i = 0; i < STARLTE_RTC_SET_REGS; i++) {
		if (!starlte_pmic_write(HAKIOS_ACPM_PMIC_RTC, RTC_SEC + i, r[i])) {
			rtc_say("rtc_pmic_set: writing register 0x%02x failed: the clock keeps its time (UPDATE not written)\n",
			    RTC_SEC + i);
			goto out;
		}
	}
	if (!starlte_pmic_read(HAKIOS_ACPM_PMIC_RTC, RTC_UPDATE, &update) ||
	    !starlte_pmic_write(HAKIOS_ACPM_PMIC_RTC, RTC_UPDATE, starlte_rtc_update_for_write(update))) {
		rtc_say("rtc_pmic_set: UPDATE could not be read or written: the clock keeps its time\n");
		goto out;
	}
	delay(2000);            /* the clock takes the buffer in 1 to 2 ms */
	written = (uint64_t)secs;
	written_up = up;
	writes++;
	rtc_date((uint64_t)secs, &y, &mo, &d, &h, &mi, &s);
	rtc_say("rtc_pmic_set: the clock is set to %u-%02u-%02u %02u:%02u:%02u UTC (UPDATE was 0x%02x; write %u of this boot)\n",
	    y, mo, d, h, mi, s, update, writes);
out:
	busy = 0;
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
