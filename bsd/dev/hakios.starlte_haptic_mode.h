/*
 * kern.hakios.haptics (bsd/dev/starlte_haptic.c): which mode a write may set. Plain C, no kernel headers, so it is
 * checked on a computer (tools/starlte-haptic-mode-test.sh). EPERM and EINVAL come from the includer (sys/errno.h in the
 * kernel, errno.h in the test).
 *
 *   boot_mode    what the boot asked for: 0 nothing (no haptics=), 1 the motor, 2 the dry run
 *   motor_ok     the boot set the motor up (haptics=1, motor_setup() succeeded, no bus failure since, no reset quiesce)
 *   started      /dev/hakios-haptic made and the motor's thread running
 *   want         the value written
 *
 * 0 is always allowed (stilling the motor is never refused; on a boot that made nothing it changes nothing). 2 needs the
 * device and the thread (a boot without haptics= made neither: nothing to count). 1 needs a boot that made the motor: a
 * dry-run boot mapped nothing and set up no pin, so there is no motor to give back.
 */
#ifndef HAKIOS_STARLTE_HAPTIC_MODE_H
#define HAKIOS_STARLTE_HAPTIC_MODE_H

#include <stdbool.h>

static inline int
starlte_haptic_mode_check(int boot_mode, bool motor_ok, bool started, int want)
{
	if (want < 0 || want > 2) {
		return EINVAL;
	}
	if (want == 0) {
		return 0;
	}
	if (!started) {
		return EPERM;
	}
	if (want == 1 && (boot_mode != 1 || !motor_ok)) {
		return EPERM;
	}
	return 0;
}

#endif /* HAKIOS_STARLTE_HAPTIC_MODE_H */
