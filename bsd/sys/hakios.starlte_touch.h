/*
 * Galaxy S9 (STARLTE) S6SY761 touch screen, bsd/dev/starlte_touch.c, and the USB console's touch and
 * button commands that drive the same input path. (The ACPM mailbox, PMIC and DVFS client it powers its
 * supplies through is bsd/dev/starlte_acpm.c, declared in <sys/hakios.exynos_acpm.h>.)
 */
#ifndef _SYS_HAKIOS_STARLTE_TOUCH_H_
#define _SYS_HAKIOS_STARLTE_TOUCH_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_touch_probe(void);         /* the touch thread and the CPU DVFS defaults; startouch=0: nothing */
extern unsigned long long starlte_touch_script_t0;      /* mach_absolute_time() of the scripted input's first frame, 0 before */
void hakios_input_console_touch(const char *arg);       /* USB console "touch ..." */
void hakios_input_console_button(const char *arg);      /* USB console "button ..." */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_TOUCH_H_ */
