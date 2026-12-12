/*
 * Galaxy S9 (STARLTE) Exynos video codec block, bsd/dev/starlte_mfc.c (mfc=N; off without it).
 */
#ifndef _SYS_HAKIOS_STARLTE_MFC_H_
#define _SYS_HAKIOS_STARLTE_MFC_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_mfc_init(void);            /* boot-arg mfc=1|2|3: a look, the block on, its firmware started; else nothing */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_MFC_H_ */
