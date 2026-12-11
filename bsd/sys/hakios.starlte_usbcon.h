/*
 * Galaxy S9 (STARLTE) USB console glue, bsd/dev/starlte_usbcon.c: the console's text copied to the USB
 * serial gadget.
 */
#ifndef _SYS_HAKIOS_STARLTE_USBCON_H_
#define _SYS_HAKIOS_STARLTE_USBCON_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void starlte_usb_tap_text(const char *c, int size);     /* console text for the USB console's ring */

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_USBCON_H_ */
