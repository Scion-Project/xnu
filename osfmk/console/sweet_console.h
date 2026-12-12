/*
 * The A5 / S9 console's two Scion hooks (osfmk/console/serial_console.c): every byte of console text is appended to
 * the console ring (bsd/dev/a5xelte_emmc.c), which the persistent log and the USB console read; and the text is kept
 * off the screen while the GUI is up (set by pexpert/arm/pe_serial.c for a quiet boot, cleared and set again by the
 * framebuffer; a panic draws again).
 */
#ifndef _CONSOLE_SWEET_CONSOLE_H_
#define _CONSOLE_SWEET_CONSOLE_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void a5xelte_log_append(const char *c, int size);       /* any context: no locks, no I/O */
extern int sweet_console_muted;                 /* nonzero: console text is not drawn */

__END_DECLS

#endif /* _CONSOLE_SWEET_CONSOLE_H_ */
