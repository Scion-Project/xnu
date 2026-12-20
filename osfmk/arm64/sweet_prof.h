/*
 * The 1 ms per-CPU sampling profiler, osfmk/arm64/sweet_prof.c (on with sweetspeed&16384 or sysctl kern.hakios.sweetprof;
 * the SWEET PROF lines). The
 * scheduler's running timer calls in (osfmk/kern/processor.c, sched_prim.c), the STARLTE TOP thread starts it and
 * prints its window (bsd/dev/starlte_smp.c), and the emulator (sweet_a64e.c) times itself while it is on. Other boards
 * get empty hooks.
 */
#ifndef _ARM64_SWEET_PROF_H_
#define _ARM64_SWEET_PROF_H_

#include <stdint.h>
#include <mach/mach_types.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t sweet_prof_on;                          /* the sampler runs */
extern uint64_t sweet_emu_n[2], sweet_emu_abs[2];       /* emulations and their time: [0] LSE/LRCPC, [1] the rest */

void sweet_prof_init(void);
void sweet_prof_set(uint32_t period_us);              /* on with that period (us, at least 100), or off with 0 */
uint32_t sweet_prof_period(void);                       /* the period, us */
void sweet_prof_irq(uint32_t intid, uint64_t abs);      /* sleh_irq: one interrupt took this long (absolute time) */
void sweet_prof_timer(void *func);                      /* timer_call.c: a timer callout is about to run */
void sweet_prof_report(uint64_t window_ns, void (*namefn)(int pid, char *buf, int size), void (*regionfn)(int pid, uint64_t pc));

#ifdef MACH_KERNEL_PRIVATE
#include <kern/timer_call.h>
void sweet_prof_expire(timer_call_param_t p0, timer_call_param_t p1);  /* the running timer's tick */
void sweet_prof_running_setup(processor_t processor, uint64_t now);    /* a processor starts running a thread */
void sweet_prof_wake(thread_t thread);                  /* thread_timer_expire: a wait timed out (thread locked, waiting) */
#endif

#ifdef __cplusplus
}
#endif

#endif /* _ARM64_SWEET_PROF_H_ */
