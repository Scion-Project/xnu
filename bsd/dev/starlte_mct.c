/*
 * STARLTE MCT: a first look at the Exynos 9810's multi-core timer (mct@10040000), which deep idle of every core at once
 * needs as its wake-up (scion-kernel docs/ios27/SLEEP.md, stage 2; CPU-IDLE.md). Nothing runs at boot and nothing is
 * mapped until asked: sysctl kern.hakios.mct_test (root).
 *
 *   1   read only. The block is mapped; MCT_CFG, G_TCON, G_INT_ENB, G_INT_CSTAT and the free-running counter are read
 *       and printed; the counter is read again 100 ms later and its rate compared with the one MCT_CFG gives at 26 MHz.
 *       Nothing is written. If the counter does not run, it says so and leaves it.
 *   2   the same, then one comparator match: only if the counter runs at the expected rate and global comparator 3 is
 *       not armed and has no interrupt enabled, it is set 100 ms ahead and armed (no interrupt, no auto-reload), the
 *       value and G_TCON are read back, the match flag is watched for 200 ms, the counter is read again to tell a
 *       comparator that did not latch G_INT_CSTAT without G_INT_ENB from one that was never armed or a stopped counter,
 *       and comparator 3's bits in G_TCON are put back as they were (START stays set) with the flag cleared. Refused
 *       otherwise.
 *
 * kern.hakios.mct_stats has the last result as text. The rules (the counter's read, the rate, what arming may touch)
 * are scion-kernel's hakios.exynos_mct.h, tested on a host. No interrupt is taken here: wiring SPIs 466 to 469 belongs
 * to stage 2, after this says the block answers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <sys/hakios.xnu.h>                /* ml_io_map() */

#include "hakios.exynos_mct.h"          /* scion-kernel drivers/power/exynos, profiles/ios-27.copy */

static LCK_GRP_DECLARE(starlte_mct_grp, "starlte_mct");
static LCK_MTX_DECLARE(starlte_mct_lock, &starlte_mct_grp);
static volatile uint32_t *starlte_mct_va;
static char starlte_mct_last[768] = "no test run yet (sysctl kern.hakios.mct_test=1)";

static uint32_t
mct_rd(uint32_t off)
{
	return starlte_mct_va[off / 4];
}

static void
mct_wr(uint32_t off, uint32_t v)
{
	starlte_mct_va[off / 4] = v;
}

static bool
mct_count(uint64_t *out)
{
	for (int i = 0; i < 8; i++) {
		uint32_t h1 = mct_rd(MCT_G_CNT_U), lo = mct_rd(MCT_G_CNT_L), h2 = mct_rd(MCT_G_CNT_U);

		if (mct_cnt_join(h1, lo, h2, out)) {
			return true;
		}
	}
	return false;
}

static uint64_t
mct_now_ns(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* a write to a global register has landed when its bit of G_WSTAT is set; cleared by writing it back */
static bool
mct_landed(uint32_t bit)
{
	for (int i = 0; i < 1000; i++) {
		if (mct_rd(MCT_G_WSTAT) & bit) {
			mct_wr(MCT_G_WSTAT, bit);
			return true;
		}
		delay(10);
	}
	return false;
}

static int
starlte_mct_run(int mode)
{
	uint32_t cfg, tcon, enb, cstat, want_hz;
	uint64_t c0 = 0, c1 = 0, t0, t1, rate;
	bool ok;
	size_t n;

	lck_mtx_lock(&starlte_mct_lock);
	if (starlte_mct_va == NULL) {
		starlte_mct_va = (volatile uint32_t *)ml_io_map(MCT_PA, MCT_SIZE);
	}
	if (starlte_mct_va == NULL) {
		lck_mtx_unlock(&starlte_mct_lock);
		return ENOMEM;
	}
	cfg = mct_rd(MCT_CFG);
	tcon = mct_rd(MCT_G_TCON);
	enb = mct_rd(MCT_G_INT_ENB);
	cstat = mct_rd(MCT_G_INT_CSTAT);
	want_hz = mct_cfg_hz(MCT_SRC_HZ, cfg);
	t0 = mct_now_ns();
	ok = mct_count(&c0);
	delay(100 * 1000);
	t1 = mct_now_ns();
	ok = ok && mct_count(&c1);
	rate = ok && c1 >= c0 ? mct_rate_hz(c1 - c0, t1 - t0) : 0;
	n = (size_t)scnprintf(starlte_mct_last, sizeof(starlte_mct_last),
	    "cfg %#x (%u Hz expected) tcon %#x (the counter %s) int_enb %#x int_cstat %#x count %#llx then %#llx: %llu Hz measured, %s",
	    cfg, want_hz, tcon, (tcon & MCT_G_TCON_START) ? "started" : "NOT started", enb, cstat, (unsigned long long)c0,
	    (unsigned long long)c1, (unsigned long long)rate,
	    !ok ? "the counter could not be read" : mct_rate_ok(rate, want_hz, MCT_RATE_PPM) ? "as expected" : "NOT as expected");
	if (mode >= 2) {
		if (!ok || !mct_rate_ok(rate, want_hz, MCT_RATE_PPM) || !mct_comp_free(tcon, enb, MCT_TEST_COMP)) {
			(void)scnprintf(starlte_mct_last + n, sizeof(starlte_mct_last) - n,
			    "; comparator %u test refused (the counter not as expected, or the comparator in use)", MCT_TEST_COMP);
		} else {
			uint64_t comp = mct_comp_after(c1, want_hz, 100), start = mct_now_ns(), at = 0, comp_read, c2 = 0;
			uint32_t tcon_read;
			bool landed, ok2;
			enum mct_match verdict;

			mct_wr(MCT_G_INT_CSTAT, 1u << MCT_TEST_COMP);          /* (a stale flag) */
			mct_wr(MCT_G_COMP_L(MCT_TEST_COMP), (uint32_t)comp);
			landed = mct_landed(MCT_G_WSTAT_COMP_L(MCT_TEST_COMP));
			mct_wr(MCT_G_COMP_U(MCT_TEST_COMP), (uint32_t)(comp >> 32));
			landed = mct_landed(MCT_G_WSTAT_COMP_U(MCT_TEST_COMP)) && landed;
			mct_wr(MCT_G_TCON, mct_tcon_arm(tcon, MCT_TEST_COMP));
			landed = mct_landed(MCT_G_WSTAT_TCON) && landed;
			comp_read = ((uint64_t)mct_rd(MCT_G_COMP_U(MCT_TEST_COMP)) << 32) |
			    mct_rd(MCT_G_COMP_L(MCT_TEST_COMP));
			tcon_read = mct_rd(MCT_G_TCON);
			for (int i = 0; i < 200 && at == 0; i++) {
				delay(1000);
				if (mct_rd(MCT_G_INT_CSTAT) & (1u << MCT_TEST_COMP)) {
					at = mct_now_ns() - start;
				}
			}
			ok2 = mct_count(&c2);
			verdict = mct_match_verdict(at != 0, comp, comp_read, tcon_read, MCT_TEST_COMP, ok2 ? c2 : 0);
			mct_wr(MCT_G_TCON, mct_tcon_disarm(mct_rd(MCT_G_TCON), tcon, MCT_TEST_COMP));
			(void)mct_landed(MCT_G_WSTAT_TCON);
			mct_wr(MCT_G_INT_CSTAT, 1u << MCT_TEST_COMP);
			(void)scnprintf(starlte_mct_last + n, sizeof(starlte_mct_last) - n,
			    "; comparator %u set %#llx (writes %s, read back %#llx tcon %#x): %s after %llu us "
			    "(count %s%#llx); tcon back to %#x", MCT_TEST_COMP, (unsigned long long)comp,
			    landed ? "landed" : "NOT seen to land", (unsigned long long)comp_read, tcon_read,
			    mct_match_name(verdict), (unsigned long long)(at / 1000), ok2 ? "" : "unreadable/",
			    (unsigned long long)c2, mct_rd(MCT_G_TCON));
		}
	}
	printf("STARLTE MCT: test %d: %s\n", mode, starlte_mct_last);
	lck_mtx_unlock(&starlte_mct_lock);
	return 0;
}

SYSCTL_DECL(_kern_hakios);

static int
starlte_mct_test SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value != 1 && value != 2) {
		return EINVAL;
	}
	return starlte_mct_run(value);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, mct_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_mct_test, "I", "the multi-core timer: 1 read it and measure its counter's rate; 2 also one comparator match");

static int
starlte_mct_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[sizeof(starlte_mct_last)];

	lck_mtx_lock(&starlte_mct_lock);
	strlcpy(buf, starlte_mct_last, sizeof(buf));
	lck_mtx_unlock(&starlte_mct_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, mct_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_mct_stats, "A", "the last kern.hakios.mct_test result");
#endif /* ARM64_BOARD_CONFIG_STARLTE */
