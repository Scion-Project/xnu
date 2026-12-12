/*
 * The Galaxy S9's (STARLTE) screen as iOS last asked for it, for the drivers that do less while it is off
 * (docs/ios27/SLEEP.md in scion-kernel, stage 1). Contract: <sys/hakios.starlte_display_power.h>.
 *
 * Who says it: backboardd, through the display service's RequestPowerChange (selector 12; 0 = off: the side button,
 * auto-lock), which SweetFramebuffer.cpp answers by fading the picture to black and keeping it black; it calls
 * starlte_display_power_set() after that. Who reads it: the CPU governor (hakios.exynos_cpufreq.c: gov_off_big_min=,
 * gov_off_ms=) and the touch driver (starlte_touch.c: startouch_off_ms=), each only with its own boot-argument; without
 * any of them nothing reads it and nothing changes.
 *
 * The panel: with panel_sleep=1 (off by default, hakios.s6e3ha8.c) the change goes on to the S6E3HA8 (display off and
 * sleep-in; sleep-out, the brightness again and display on). The supplies stay on. If the picture does not come back,
 * panel_sleep=0 is the way back (the screen dark only by its pixels, as before).
 *
 * kern.hakios.display_off_ms (read): 0 while on, else how long the screen has been off. kern.hakios.display_test (write,
 * for a phone test without a hand on the phone): 1 = as if iOS asked for off, 2 = for on; the real requests go on to
 * overwrite it. Lines "STARLTE DISPLAY: ...".
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <mach/mach_time.h>
#include <sys/hakios.starlte_display_power.h>
#include <sys/hakios.s6e3ha8.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.sensors.h>

static LCK_GRP_DECLARE(starlte_display_grp, "starlte_display");
static LCK_MTX_DECLARE(starlte_display_lock, &starlte_display_grp);
static uint64_t starlte_display_off_at;         /* mach_absolute_time() of the last "off"; 0 while on (atomic loads) */
static uint32_t starlte_display_changes;        /* under the lock */

void
starlte_display_power_set(bool on)
{
	uint64_t now = mach_absolute_time();
	int panel;

	lck_mtx_lock(&starlte_display_lock);
	if (on == (__atomic_load_n(&starlte_display_off_at, __ATOMIC_RELAXED) == 0)) {
		lck_mtx_unlock(&starlte_display_lock);
		return;                                 /* (already so: backboardd says "on" at every boot) */
	}
	__atomic_store_n(&starlte_display_off_at, on ? 0 : (now != 0 ? now : 1), __ATOMIC_RELAXED);
	starlte_display_changes++;
	panel = hakios_s6e3ha8_power(on);          /* ENODEV without panel_sleep=1 */
	printf("STARLTE DISPLAY: the screen %s (change %u)%s\n", on ? "on" : "off", starlte_display_changes,
	    panel == ENODEV ? "" : panel == 0 ? "; the panel told (panel_sleep)" : "; the panel NOT told (panel_sleep: EIO)");
	lck_mtx_unlock(&starlte_display_lock);
	hakios_exynos_cpufreq_screen(on);       /* (nothing unless a screen-off rule of the governor is asked for) */
	hakios_ssp_screen(on);                  /* (a time stamped; the hub is told only with shub_lcd=) */
}

bool
starlte_display_is_off(void)
{
	return __atomic_load_n(&starlte_display_off_at, __ATOMIC_RELAXED) != 0;
}

uint64_t
starlte_display_off_ms(void)
{
	uint64_t at = __atomic_load_n(&starlte_display_off_at, __ATOMIC_RELAXED), now = mach_absolute_time(), ns = 0;

	if (at == 0) {
		return 0;
	}
	absolutetime_to_nanoseconds(now > at ? now - at : 0, &ns);
	return ns / NSEC_PER_MSEC + 1;                  /* (never 0 while off) */
}

SYSCTL_DECL(_kern_hakios);

static int
starlte_display_off_ms_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint64_t ms = starlte_display_off_ms();

	return SYSCTL_OUT(req, &ms, sizeof(ms));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, display_off_ms, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    starlte_display_off_ms_sysctl, "Q", "how long the screen has been off as iOS asked (ms; 0: on)");

static int
starlte_display_test_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value != 1 && value != 2) {
		return EINVAL;
	}
	printf("STARLTE DISPLAY: test: as if iOS asked for the screen %s\n", value == 1 ? "off" : "on");
	starlte_display_power_set(value == 2);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, display_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_display_test_sysctl, "I", "1: act as if iOS asked for the screen off, 2: on");
#endif /* ARM64_BOARD_CONFIG_STARLTE */
