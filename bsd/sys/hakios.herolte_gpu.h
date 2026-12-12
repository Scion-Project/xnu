/*
 * Galaxy S7 (HEROLTE) Mali-T880 MP12, bsd/dev/herolte_gpu.c: its read-only probe, started from IOKitBSDInit.cpp, and
 * the present, for iokit/Kernel/arm/SweetFramebuffer.cpp.
 */
#ifndef _SYS_HAKIOS_HEROLTE_GPU_H_
#define _SYS_HAKIOS_HEROLTE_GPU_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

void herolte_gpu_probe(void);          /* the read-only probe of the GPU, its clocks and its power domain */

/* the present: the Mali scales a surface to the whole panel */
int herolte_gpu_present_slot(uint32_t id, uint64_t first_pa);
int herolte_gpu_present_map(uint32_t id, const uint64_t *pages, unsigned n);
bool herolte_gpu_present_draw(int s, uint32_t off, uint32_t stride, uint32_t w, uint32_t h);

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_GPU_H_ */
