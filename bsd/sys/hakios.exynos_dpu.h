/*
 * (Starbite) Scion's DPU scan-out service, bsd/dev/hakios.exynos_dpu.c: what the rest of the kernel calls.
 */
#ifndef _SYS_HAKIOS_EXYNOS_DPU_H_
#define _SYS_HAKIOS_EXYNOS_DPU_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

/* boot-arg dpu_probe=1: the read-only probe at start (from IOKitBSDInit), so a run's log says how S-Boot left the DECON */
void hakios_exynos_dpu_boot_probe(void);

__END_DECLS

#endif /* _SYS_HAKIOS_EXYNOS_DPU_H_ */
