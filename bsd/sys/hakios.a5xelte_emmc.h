/*
 * Exynos eMMC (A5 A5XELTE), bsd/dev/a5xelte_emmc.c, and the console log ring that lives in the same file
 * and serves every board.
 */
#ifndef _SYS_HAKIOS_A5XELTE_EMMC_H_
#define _SYS_HAKIOS_A5XELTE_EMMC_H_

#include <sys/cdefs.h>
#include <sys/types.h>
#include <stdint.h>

__BEGIN_DECLS

void a5xelte_emmc_probe(void);                  /* boot-arg emmcprobe=1 */
int a5xelte_emmc_rootdev(dev_t *dev);           /* rd=emmcroot0; 0 or an errno */
void a5xelte_log_snapshot(const char **ring, uint32_t *size, uint64_t *total);  /* the console ring, its size, bytes ever written */

__END_DECLS

#endif /* _SYS_HAKIOS_A5XELTE_EMMC_H_ */
