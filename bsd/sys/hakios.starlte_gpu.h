/*
 * Galaxy S9 (STARLTE) Mali-G72 MP18, bsd/dev/starlte_gpu.c: its probe (read only) and stage 2 jobs, started from
 * IOKitBSDInit.cpp.
 */
#ifndef _SYS_HAKIOS_STARLTE_GPU_H_
#define _SYS_HAKIOS_STARLTE_GPU_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_gpu_probe(void);          /* stargpu=0 nothing, 1 the probe only, 2 (default) also the stage 2 jobs */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_GPU_H_ */
