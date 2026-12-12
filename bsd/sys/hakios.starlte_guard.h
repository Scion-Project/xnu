/*
 * Galaxy S9 (STARLTE): acknowledging the Scion loader's boot-loop guard, bsd/dev/starlte_guard.c (scion_guard=).
 */
#ifndef _SYS_HAKIOS_STARLTE_GUARD_H_
#define _SYS_HAKIOS_STARLTE_GUARD_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void scion_guard_exec(const char *comm, int pid);       /* set_proc_name (kern_exec.c), every exec; cheap when off */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_GUARD_H_ */
