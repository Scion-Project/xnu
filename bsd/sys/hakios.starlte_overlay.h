/*
 * Galaxy S9 (STARLTE): the Starbite iOS overlay, bsd/dev/starlte_overlay.c (sboverlay=), written over the root from
 * the OS store before launchd starts.
 */
#ifndef _SYS_HAKIOS_STARLTE_OVERLAY_H_
#define _SYS_HAKIOS_STARLTE_OVERLAY_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_overlay_install(void);             /* bsd_init, right before load_init_program; thread context, root mounted */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_OVERLAY_H_ */
