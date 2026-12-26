/*
 * Scion's console diagnostics whose switch or code is in one of bsd/ and osfmk/ and whose callers are in the other:
 *  - sweettrace=N / sweettracename= (bsd/dev/arm/systemcalls.c): which process is traced, and how much is left;
 *  - the exit and signal log, sweetspeed&32 (bsd/kern/kern_sig.c);
 *  - the crash logger and the process sampler's walks (osfmk/kern/exception.c), for bsd/kern/kern_exit.c and
 *    bsd/dev/sweet_sample.c;
 *  - the traced process's Mach message dumps (osfmk/ipc/ipc_kmsg.c).
 * All thread context.
 */
#ifndef _KERN_SWEET_DIAG_H_
#define _KERN_SWEET_DIAG_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>
#include <mach/mach_types.h>
#include <mach/message.h>

__BEGIN_DECLS

/* bsd/dev/arm/systemcalls.c */
int sweet_trace_left(void);                     /* sweettrace=N: pid 1's syscalls still to log */
bool sweet_trace_match(const char *comm, int pid);      /* the process sweettracename= names */

/* bsd/kern/kern_sig.c */
int sweet_exitlog_on(void);                     /* sweetspeed&32: log signals and process ends */

/*
 * How often a line may be printed: `first` times as they come, then SWEET_SAY_MINUTE times in a minute of uptime. A loop cannot
 * fill the log, and what happens hours after the start is still in it.
 */
#define SWEET_SAY_MINUTE        20
struct sweet_say {
	int first;              /* set where it is declared; the rest starts at 0 */
	int left;               /* of this minute */
	int skipped;            /* since the last line */
	uint64_t minute;        /* of `left`, from 1 */
};
/* secs: the uptime. -1: do not print it; else print it, and that many before it were not printed. Two callers at once may miscount. */
static inline int
sweet_say_at(struct sweet_say *s, uint64_t secs)
{
	int skipped;

	if (s->first > 0) {
		s->first--;
		return 0;
	}
	if (s->minute != secs / 60 + 1) {
		s->minute = secs / 60 + 1;
		s->left = SWEET_SAY_MINUTE;
	}
	if (s->left <= 0) {
		s->skipped++;
		return -1;
	}
	s->left--;
	skipped = s->skipped;
	s->skipped = 0;
	return skipped;
}
int sweet_say(struct sweet_say *s);             /* sweet_say_at() now */

/* osfmk/kern/exception.c: the crash logger */
void sweet_crash_log(const char *name, int pid, int sig, uint64_t code, uint64_t subcode);
unsigned sweet_crash_frames(uint64_t *out, unsigned max, uint64_t *slide);

/* osfmk/kern/exception.c: the process sampler's walks (bsd/dev/sweet_sample.c, sweetsample=) */
struct sweet_burst_rec {
	uint64_t tid, key, pc, lr, bt[10];
	uint32_t count, running, nbt, pad;
};
void sweet_sample_task(const char *name, int pid, task_t task);
uint64_t sweet_sample_slide(task_t task, uint64_t *mh);
unsigned sweet_sample_burst(task_t task, struct sweet_burst_rec *tab, unsigned slots, uint64_t *tids, char (*names)[24],
    unsigned max_threads);

/* osfmk/ipc/ipc_kmsg.c */
void sweet_msg_dump(const char *dir, mach_vm_address_t uaddr, mach_msg_size_t size);

void sweet_memstat_summary(char *buf, size_t len);      /* memorystatus's half of the "SWEET VM:" line (sweet_vmlog=) */

extern void (*sweet_panic_hook)(void);                  /* set by the board (STARLTE: sweetreboot): save the log, reset */
extern void (*sweet_debugger_hook)(void);               /* set by the board (STARLTE: its SoC watchdog): KDP is about to wait */

__END_DECLS

#endif /* _KERN_SWEET_DIAG_H_ */
