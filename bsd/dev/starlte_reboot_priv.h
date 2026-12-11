/*
 * Between bsd/dev/herolte_ufs.c (the UFS root and its persistent console log) and bsd/dev/starlte_reboot.c (the S9's
 * resets, pmsg ring and watchdog): the log thread's sweetreboot= reset goes through starlte_reboot.c, whose own
 * sweetreboot timer reads the log's state and prints the sweetdumpfile= dump first. Thread context.
 */
#ifndef _STARLTE_REBOOT_PRIV_H_
#define _STARLTE_REBOOT_PRIV_H_

#include <stdbool.h>

/* herolte_ufs.c */
bool herolte_log_is_started(void);      /* herolte_log_start() started the flash log thread */
void starlte_dump_file(void);           /* boot-arg sweetdumpfile=<path>: that file's last 128 KiB into the console */

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* starlte_reboot.c */
void starlte_reboot_setup(void);        /* map the PMU and the pmsg ring, and make every panic reset into recovery */
bool starlte_reboot_pmu_mapped(void);   /* the PMU is mapped (sweetreboot=, sweetwdog= or the USB console's "return") */
void starlte_reboot_recovery(void);     /* camera and modem quiesced, then the PMU reset into recovery; returns if unmapped */
#endif

#endif /* _STARLTE_REBOOT_PRIV_H_ */
