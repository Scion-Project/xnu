/*
 * (Starbite) The TMU driver's interface, bsd/dev/hakios.exynos_tmu.c: its start, and what it tells the CPU governor
 * (bsd/dev/hakios.exynos_cpufreq.c). The registers and the code-to-degrees arithmetic are <sys/hakios.exynos_tmu.h>, which
 * scion-kernel's drivers/power/exynos/ supplies at build time.
 */
#ifndef _SYS_HAKIOS_EXYNOS_TMU_DRIVER_H_
#define _SYS_HAKIOS_EXYNOS_TMU_DRIVER_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

struct tgov_caps;                               /* <sys/hakios.thermal_gov.h> */

/* from IOKitBSDInit, before hakios_exynos_cpufreq_gov_start(); with no tmu= (or tmu=0) nothing at all */
void hakios_exynos_tmu_start(void);

/* the last reading of a zone (milli-degrees), how old it is (ms), and a zone read now; NOT_READ_MC (and an age of
 * UINT64_MAX) without tmu= or before the first reading */
int32_t hakios_exynos_tmu_zone_mc(unsigned zone);
uint64_t hakios_exynos_tmu_age_ms(void);
int32_t hakios_exynos_tmu_zone_now_mc(unsigned zone);

/* the thermal governor's level and caps now; false: off, or no tmu= */
bool hakios_thermal_gov_caps(struct tgov_caps *caps, uint32_t *level, uint32_t *m3_keep, bool *stale);

__END_DECLS

#endif /* _SYS_HAKIOS_EXYNOS_TMU_DRIVER_H_ */
