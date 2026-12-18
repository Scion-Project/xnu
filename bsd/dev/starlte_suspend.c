/*
 * kern.hakios.suspend: telemetry and unattended gate controls for Galaxy S9 (STARLTE) Stage A PSCI probe
 * and Stage B suspend-to-idle (osfmk/arm64/sweet_suspend.c, boot-argument sweetsleep=).
 *
 *   kern.hakios.suspend.stats   (read) sweetsleep mode, PSCI probe results, cycle count, wake reasons,
 *                               wake latencies (us), secondary CPU_OFF ok/fallback counts, ordering errors.
 *   kern.hakios.suspend.wake_s  (read/write, root/console) override Stage B auto-wake timer seconds
 *                               (0 = use boot-arg default, 1..3600 = override for automated gate tests).
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <machine/atomic.h>
#include <kern/kalloc.h>

#include <arm64/sweet_suspend.h>

SYSCTL_DECL(_kern_hakios);
SYSCTL_NODE(_kern_hakios, OID_AUTO, suspend, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
    "Exynos 9810 CPU idle and suspend-to-idle (osfmk/arm64/sweet_suspend.c, sweetsleep=)");

static int
starlte_suspend_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	const size_t len = 2048;
	char *buf = kalloc_data(len, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	size_t n = sweet_suspend_format(buf, len - 1);
	buf[n] = '\0';
	int err = SYSCTL_OUT(req, buf, n + 1);
	kfree_data(buf, len);
	return err;
}
SYSCTL_PROC(_kern_hakios_suspend, OID_AUTO, stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_suspend_stats, "A", "Exynos 9810 suspend/idle probe, cycle, wake-reason and latency counters");

static int
starlte_suspend_wake_s(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int v = (int)os_atomic_load(&sweet_suspend_wake_secs, relaxed);
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (v < 0) {
		v = 0;
	} else if (v > 3600) {
		v = 3600;
	}
	os_atomic_store(&sweet_suspend_wake_secs, (uint32_t)v, relaxed);
	return 0;
}
SYSCTL_PROC(_kern_hakios_suspend, OID_AUTO, wake_s, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    starlte_suspend_wake_s, "I", "Stage B auto-wake timer override in seconds (0 = boot-arg default, 1..3600)");
#endif
