/*
 * Between bsd/dev/starlte_acpm.c (the Galaxy S9's ACPM client) and bsd/dev/starlte_touch.c, which powers the touch IC's
 * supplies through it and asks for the fixed CPU rates from its thread. Every other driver uses the checked calls of
 * <sys/hakios.exynos_acpm.h> (starlte_pmic_read/write, starlte_acpm_dvfs*). Thread context only.
 */
#ifndef _STARLTE_ACPM_PRIV_H_
#define _STARLTE_ACPM_PRIV_H_

#include <stdbool.h>
#include <stdint.h>

/* Find the firmware's channel table and channel 2 on first use (under the client's lock); false: no ACPM. */
bool starlte_acpm_ready(void);
/* One PMIC register over channel 2 (type 1 = PMIC, 0 = TOP), logged when it fails. Only after starlte_acpm_ready(). */
bool starlte_acpm_pmic_rd(uint32_t type, uint32_t reg, uint8_t *val);
bool starlte_acpm_pmic_wr(uint32_t type, uint32_t reg, uint8_t val);
/* How many AP channels the firmware has (its ipc_ap_max); 0 until starlte_acpm_ready() found the table. */
uint32_t starlte_acpm_ap_channels(void);
/* The CPU clusters' fixed rates (boot-arg starcpu=; off with cpufreq_gov=), once, from the touch thread. */
void starlte_acpm_cpu_dvfs(void);

#endif /* _STARLTE_ACPM_PRIV_H_ */
