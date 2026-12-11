/*
 * Exynos GPIO keys (A5 and, with S9 pins, STARLTE), bsd/dev/a5xelte_keys.c: power, volume and home,
 * fed to SweetHID.
 */
#ifndef _SYS_HAKIOS_A5XELTE_KEYS_H_
#define _SYS_HAKIOS_A5XELTE_KEYS_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void a5xelte_keys_init(void);

__END_DECLS

#endif /* _SYS_HAKIOS_A5XELTE_KEYS_H_ */
