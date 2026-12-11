/*
 * The process sampler, bsd/dev/sweet_sample.c (sweetsample=): user stacks of named daemons, printed
 * to the console.
 */
#ifndef _SYS_HAKIOS_SWEET_SAMPLE_H_
#define _SYS_HAKIOS_SWEET_SAMPLE_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

void sweet_sample_start(void);                  /* starts the sampler thread once; later calls do nothing */

__END_DECLS

#endif /* _SYS_HAKIOS_SWEET_SAMPLE_H_ */
