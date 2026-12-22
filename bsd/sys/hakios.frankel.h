/*
 * The Pixel 10 (ARM64_BOARD_CONFIG_FRANKEL): what bsd/dev/frankel_stubs.c does for the root's search (IOKitBSDInit.cpp).
 */
#ifndef _SYS_HAKIOS_FRANKEL_H_
#define _SYS_HAKIOS_FRANKEL_H_

#include <sys/cdefs.h>
#include <sys/types.h>

__BEGIN_DECLS

void frankel_before_root(void);         /* the UFS driver and the process sampler, each only when its boot argument asks */
int sweet_ufs_rootdev(dev_t *dev);      /* rd=ufsroot0: the partition ufs_root= names; 0, or an errno */

__END_DECLS

#endif /* _SYS_HAKIOS_FRANKEL_H_ */
