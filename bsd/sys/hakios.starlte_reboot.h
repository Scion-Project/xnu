/*
 * Galaxy S9 (STARLTE) resets and the ramoops pmsg ring that TWRP shows after them (/sys/fs/pstore/pmsg-ramoops-0),
 * bsd/dev/starlte_reboot.c. Both calls do nothing when the ring was not mapped at boot (no sweetreboot=, sweetwdog= or
 * console mapping).
 */
#ifndef _SYS_HAKIOS_STARLTE_REBOOT_H_
#define _SYS_HAKIOS_STARLTE_REBOOT_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_pmsg_note(const char *hdr);        /* a header and the console's tail into the pmsg ring */
void starlte_pmsg_append(const char *s);        /* one line appended to the pmsg ring; safe with interrupts off */

/* The SoC watchdog (WDT1) behind sweetwdog; each does nothing when it is not running. */
void starlte_hwdog_suspend(void);       /* a system sleep is next: stopped (the feeding tick does not run asleep) */
void starlte_hwdog_resume(void);        /* after the wake: running and fed again (only if suspend stopped it) */
void starlte_hwdog_handover(void);      /* the warm restart takes WDT1 over: no more feeding, stopped */
int starlte_hwdog_sleep_unsafe(void);   /* 1 = WDT1 still counts: a sleep entered now would reset the phone */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_REBOOT_H_ */
