/*
 * Galaxy S9 (STARLTE) Mali-G72 MP18, bsd/dev/starlte_gpu.c: its probe (read only) and stage 2 jobs, started from
 * IOKitBSDInit.cpp; the present, for iokit/Kernel/arm/SweetFramebuffer.cpp; the apps' side, for
 * iokit/Kernel/arm/StarbiteMali.cpp (bsd/dev/frankel_stubs.c answers "no GPU" on FRANKEL); what the thermal governor and
 * the warm restart call. Declarations only: what each does is written above its definition.
 */
#ifndef _SYS_HAKIOS_STARLTE_GPU_H_
#define _SYS_HAKIOS_STARLTE_GPU_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

__BEGIN_DECLS

void starlte_gpu_probe(void);          /* stargpu=0 nothing, 1 the probe only, 2 (default) also the stage 2 jobs */

/* the present (the framebuffer's vsync thread): a surface scaled to the panel, or copied to one of the DPP's buffers */
int starlte_gpu_present_ready(void);
int starlte_gpu_present_slot(uint32_t id, uint64_t first_pa);
int starlte_gpu_present_map(uint32_t id, const uint64_t *pages, unsigned n);
bool starlte_gpu_present_draw(int s, uint32_t off, uint32_t stride, uint32_t w, uint32_t h);
int starlte_gpu_present_scan_map(uint64_t pa, uint64_t bytes);
bool starlte_gpu_present_copy(int s, uint32_t off, uint32_t stride, uint32_t w, uint32_t h, uint64_t dst_off,
    uint32_t dst_stride);
bool starlte_gpu_present_from_scan(uint64_t src_off, uint32_t stride, uint32_t w, uint32_t h);

/* the apps' side (StarbiteMali's user client): address space 1, command chains, their queue */
int starlte_gpu_user_ready(void);
bool starlte_gpu_user_param(uint32_t param, uint64_t *value);
bool starlte_gpu_user_map(uint64_t va, const uint64_t *pages, unsigned n);
bool starlte_gpu_user_map_prot(uint64_t va, const uint64_t *pages, unsigned n, bool gpu_writes);
void starlte_gpu_user_unmap(uint64_t va, unsigned n);
int starlte_gpu_user_submit(uint64_t jc, uint32_t requirements);
int starlte_gpu_user_submit2(uint64_t jc, uint32_t requirements, bool async, uint64_t *seq);
int starlte_gpu_user_wait_seq(uint64_t seq, bool block);
int starlte_gpu_user_wait_seq_for(uint64_t seq, uint64_t timeout_ns, uint64_t *done);
uint64_t starlte_gpu_user_seq(void);            /* the number of the last chain an app has submitted */
uint64_t starlte_gpu_user_done(void);           /* the number of the last chain the queue's worker has retired */
unsigned starlte_gpu_user_pending(void);        /* app chains queued or running */

/* iokit/Kernel/arm/StarbiteMali.cpp: the service apps open, published by the probe once the apps' side is ready */
void starbite_mali_publish(void);

/* the GPU fault hunt's counters: StarbiteMali.cpp counts, starlte_gpu.c prints */
extern uint64_t starlte_gpu_va_soon, starlte_gpu_va_soonest_us, starlte_gpu_kept, starlte_gpu_leaked;
extern uint32_t starlte_gpu_va_soon_ms;

/* bsd/dev/hakios.exynos_tmu.c: the G3D sensor's reading (millidegrees) and the thermal governor's level for the GPU */
void starlte_gpu_thermal(int32_t g3d_mc, unsigned at_least);

/* bsd/dev/starlte_warm.c: the GPU stopped before a warm restart; silent, what it did is written into out */
void starlte_gpu_quiesce(char *out, size_t outlen);

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_GPU_H_ */
