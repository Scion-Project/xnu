/*
 * kern.sweet_cnt_{frq,vct,pct}: how many EL0 reads of CNTFRQ/CNTVCT/CNTPCT_EL0
 * the sweetcntfrq= trap-and-emulate handled (osfmk/arm64/sweet_cntfrq.c). The
 * counters live in that file; this just surfaces them. Compiled with the same
 * scion_generic_arm64 option (bsd/conf/files), and guarded by the same board
 * config as the counters, which sweet_cntfrq.h declares.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <arm64/sweet_cntfrq.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)

SYSCTL_QUAD(_kern, OID_AUTO, sweet_cnt_frq, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &sweet_cnt_frq,
    "EL0 CNTFRQ_EL0 reads emulated (sweetcntfrq)");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_cnt_vct, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &sweet_cnt_vct, "");
SYSCTL_QUAD(_kern, OID_AUTO, sweet_cnt_pct, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &sweet_cnt_pct, "");

#endif /* SWEET || A5XELTE */
