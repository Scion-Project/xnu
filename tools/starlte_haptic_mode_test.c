/*
 * Host test of kern.hakios.haptics's rule (bsd/dev/hakios.starlte_haptic_mode.h): which writes a boot allows.
 * tools/starlte-haptic-mode-test.sh builds and runs it. Each line: ok or FAIL, then the case.
 */
#include <errno.h>
#include <stdio.h>
#include "../bsd/dev/hakios.starlte_haptic_mode.h"

static int fails;

static void
ck(const char *what, int boot_mode, int motor_ok, int started, int want, int expect)
{
	int got = starlte_haptic_mode_check(boot_mode, motor_ok, started, want);

	printf("%s boot haptics=%d motor %s thread %s: =%d -> %s (%s)\n", got == expect ? "ok  " : "FAIL", boot_mode,
	    motor_ok ? "set up" : "none", started ? "running" : "none", want, got == 0 ? "allowed" : got == EPERM ? "EPERM" :
	    got == EINVAL ? "EINVAL" : "?", what);
	fails += got != expect;
}

int
main(void)
{
	int b, m, s;

	/* 0 is never refused, whatever the boot made */
	for (b = 0; b <= 2; b++) {
		for (m = 0; m <= 1; m++) {
			for (s = 0; s <= 1; s++) {
				if (starlte_haptic_mode_check(b, m, s, 0) != 0) {
					printf("FAIL =0 refused (boot %d motor %d thread %d)\n", b, m, s);
					fails++;
				}
			}
		}
	}
	printf("ok   =0 allowed on every boot (12 cases)\n");
	ck("a motor boot: off, a dry run, the motor back", 1, 1, 1, 2, 0);
	ck("a motor boot: the motor back", 1, 1, 1, 1, 0);
	ck("a motor boot whose setup failed: no motor to give back", 1, 0, 1, 1, EPERM);
	ck("a motor boot whose setup failed: the dry run is fine", 1, 0, 1, 2, 0);
	ck("a dry-run boot: nothing mapped, the motor refused", 2, 0, 1, 1, EPERM);
	ck("a dry-run boot: back to the dry run", 2, 0, 1, 2, 0);
	ck("a boot without haptics=: nothing made, no dry run", 0, 0, 0, 2, EPERM);
	ck("a boot without haptics=: no motor", 0, 0, 0, 1, EPERM);
	ck("no thread (kernel_thread_start failed): no dry run", 2, 0, 0, 2, EPERM);
	ck("out of range", 1, 1, 1, 3, EINVAL);
	ck("negative", 1, 1, 1, -1, EINVAL);
	printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
