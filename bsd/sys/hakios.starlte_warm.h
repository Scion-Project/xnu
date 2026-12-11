/*
 * Galaxy S9 (STARLTE) warm restart, bsd/dev/starlte_warm.c: a restart that keeps the loader's state
 * (sweetwarm=), asked for by the reboot path in bsd/dev/herolte_ufs.c.
 */
#ifndef _SYS_HAKIOS_STARLTE_WARM_H_
#define _SYS_HAKIOS_STARLTE_WARM_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_warm_from_restart(void);           /* sweetwarm=2: a warm restart instead of a cold one; returns if it cannot */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_WARM_H_ */
