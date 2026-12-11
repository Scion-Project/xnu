/*
 * Galaxy S7 (HEROLTE) Mali-T880 MP12, bsd/dev/herolte_gpu.c: its read-only probe, started from IOKitBSDInit.cpp.
 */
#ifndef _SYS_HAKIOS_HEROLTE_GPU_H_
#define _SYS_HAKIOS_HEROLTE_GPU_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void herolte_gpu_probe(void);          /* the read-only probe of the GPU, its clocks and its power domain */

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_GPU_H_ */
