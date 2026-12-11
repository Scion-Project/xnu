/*
 * Exynos UFS host (S7 HEROLTE and S9 STARLTE), bsd/dev/herolte_ufs.c, and what lives in that file with it:
 * the root on UFS (rd=ufsroot0), the persistent console log and pmsg ring, and the way back to the loader.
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
void herolte_log_flush_now(void);               /* the console log to flash now */
void starlte_pmsg_note(const char *hdr);        /* a header and the console's tail into the pmsg ring */
void starlte_pmsg_append(const char *s);        /* one line appended to the pmsg ring */
void starlte_return_to_recovery(void);          /* the phone back to the loader (loader_return) */

__END_DECLS

#endif /* _SYS_HAKIOS_HEROLTE_UFS_H_ */
