/*
 * Between bsd/dev/herolte_ufs.c (the Exynos UFS host and the root partition) and bsd/dev/herolte_log.c (the
 * persistent console log kept at the end of that partition): what the log needs of the driver, and the log's start,
 * which the driver calls once the partition is set up. Thread context.
 */
#ifndef _HEROLTE_UFS_PRIV_H_
#define _HEROLTE_UFS_PRIV_H_

#include <stdbool.h>
#include <stdint.h>
#include <kern/locks.h>

#define UFS_BLOCK       4096u                   /* device block */
#define BOUNCE_SIZE     (1u << 20)              /* the DMA bounce buffer */

/* herolte_ufs.c */
extern lck_mtx_t herolte_ufs_lock;              /* held around every command and every use of the bounce buffer */
uint8_t *herolte_ufs_bounce(void);              /* the bounce buffer, BOUNCE_SIZE bytes */
int herolte_ufs_write_blocks(uint64_t lba, uint32_t count);     /* count blocks from the bounce buffer to device block lba,
                                                                 * inside the root partition only; lock held; 0 or an errno */
int herolte_ufs_sync_cache(void);               /* SYNCHRONIZE CACHE of the LUN; lock held; 0 or an errno */
bool herolte_ufs_root_part(uint64_t *first, uint64_t *nblocks); /* the root partition's first device block and size
                                                                 * (either pointer may be NULL); true if writable (ufsrw=1) */

/* herolte_log.c */
void herolte_log_start(void);                   /* the flash log thread (herolog=, needs ufsrw=1) and the process sampler */

#endif /* _HEROLTE_UFS_PRIV_H_ */
