/*
 * SweetMedia, iokit/Kernel/arm/SweetMedia.cpp: the internal storage published as an IOMedia for
 * userspace (disk size), called by the UFS driver.
 */
#ifndef _SYS_HAKIOS_SWEET_MEDIA_H_
#define _SYS_HAKIOS_SWEET_MEDIA_H_

#include <sys/cdefs.h>
#include <stdint.h>

__BEGIN_DECLS

void sweet_media_publish(uint64_t bytes);       /* once; later calls do nothing */

__END_DECLS

#endif /* _SYS_HAKIOS_SWEET_MEDIA_H_ */
