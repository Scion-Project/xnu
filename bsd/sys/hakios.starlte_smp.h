/*
 * Galaxy S9 (STARLTE) secondary cores, bsd/dev/starlte_smp.c: the boot banner, what each core really
 * runs at, and the starsmpprobe= probe. Its startop= sampler starts itself.
 */
#ifndef _SYS_HAKIOS_STARLTE_SMP_H_
#define _SYS_HAKIOS_STARLTE_SMP_H_

#include <sys/cdefs.h>
#include <stdbool.h>

__BEGIN_DECLS

void starlte_brand_banner(bool full);   /* the console's banner; full: the long one (IOKitBSDInit.cpp), else one line */
void starlte_smp_probe(void);           /* boot-arg starsmpprobe=1: PSCI and the cores, read only */
void starlte_cpu_clock_report(void);    /* each core's clock, measured (after the CPU DVFS request, starlte_touch.c) */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_SMP_H_ */
