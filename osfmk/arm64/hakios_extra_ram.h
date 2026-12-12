/*
 * (Starbite) The S9's RAM above what the loader maps (boot-arg extra_ram=1, arm_vm_init.c): the call that gives its pages
 * to the VM (machine_routines.c) and the canary check's start (from IOKitBSDInit).
 */
#ifndef _ARM64_HAKIOS_EXTRA_RAM_H_
#define _ARM64_HAKIOS_EXTRA_RAM_H_

#include <sys/cdefs.h>
#include <mach/vm_types.h>

__BEGIN_DECLS

void hakios_extra_ram_give(ppnum_t first, ppnum_t end);         /* machine_routines.c: pages [first, end) to the VM */
void hakios_extra_ram_canary_start(void);                       /* extra_ram_canary=1: the canaries checked every 10 s */

__END_DECLS

#endif /* _ARM64_HAKIOS_EXTRA_RAM_H_ */
