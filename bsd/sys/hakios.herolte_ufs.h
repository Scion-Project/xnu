/*
 * Exynos UFS host (S7 HEROLTE and S9 STARLTE), bsd/dev/herolte_ufs.c: the root on UFS (rd=ufsroot0); and the
 * persistent console log kept on it and the way back to the loader, bsd/dev/herolte_log.c. (The pmsg ring and
 * the resets are bsd/dev/starlte_reboot.c, <sys/hakios.starlte_reboot.h>.)
 * (hakios_ufs_read_partition() is declared with the shared drivers' interface, <sys/hakios.input.h>.)
 */
#ifndef _SYS_HAKIOS_HEROLTE_UFS_H_
#define _SYS_HAKIOS_HEROLTE_UFS_H_

#include <sys/cdefs.h>
#include <sys/types.h>

__BEGIN_DECLS

void herolte_ufs_probe(void);                   /* boot-arg ufsprobe=1: host state and LUN 0's GPT, read only */
int herolte_ufs_rootdev(dev_t *dev);            /* rd=ufsroot0: the ufsroot= partition as the root device; 0 or an errno */
int starlte_ufs_hold_for_handoff(void);         /* warm restart: the UFS lock taken for good, the cache synced; 0 or an errno */
void herolte_log_flush_now(void);               /* the console log to flash now (herolte_log.c) */
void starlte_return_to_recovery(void);          /* the phone back to the loader (loader_return; herolte_log.c) */

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_UFS_H_ */
