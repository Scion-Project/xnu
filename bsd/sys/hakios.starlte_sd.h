/*
 * Galaxy S9 (STARLTE) microSD, bsd/dev/starlte_sd.c: the Exynos DW-MMC host, a read-only root on the
 * card (rd=sdroot0), and the console log written to the card at a crash.
 */
#ifndef _SYS_HAKIOS_STARLTE_SD_H_
#define _SYS_HAKIOS_STARLTE_SD_H_

#include <sys/cdefs.h>
#include <sys/types.h>
#include <stdint.h>

__BEGIN_DECLS

void starlte_sd_probe(void);                    /* boot-arg sdprobe=1: the card, read only */
int starlte_sd_rootdev(dev_t *dev);             /* rd=sdroot0: the sdroot= range as the root device; 0 or an errno */
int starlte_sd_dump_log(const void *ring, uint32_t size, uint32_t bufx);       /* the console ring to the card */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_SD_H_ */
