/*
 * SweetBacklight, iokit/Kernel/arm/SweetBacklight.cpp: what the framebuffer tells the backlight service.
 */
#ifndef _SYS_HAKIOS_SWEET_BL_H_
#define _SYS_HAKIOS_SWEET_BL_H_

#include <sys/cdefs.h>
#include <stdint.h>

__BEGIN_DECLS

/* a framebuffer client of backboardd (pid) went away after lived_ns (SweetFramebuffer.cpp); each process counts once */
void sweet_bl_backboardd_gone(int pid, uint64_t lived_ns);

__END_DECLS

#endif /* _SYS_HAKIOS_SWEET_BL_H_ */
