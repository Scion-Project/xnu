/*
 * What the drivers use of XNU and of the port's kernel code that no public header declares. One place, so that a move to
 * another XNU has one list to check (docs/modular-kernel.md, "The seam").
 */
#ifndef _SYS_HAKIOS_XNU_H_
#define _SYS_HAKIOS_XNU_H_

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* osfmk/arm64: MMIO and cache maintenance */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern boolean_t pmap_valid_page(ppnum_t pn);

/* threads, scheduling, and time */
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
extern void thread_deallocate(thread_t);
extern kern_return_t thread_terminate(thread_t thread);
extern void thread_terminate_self(void);
extern void thread_set_thread_name(thread_t thread, const char *name);
extern wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t interruptible, uint64_t deadline);
extern kern_return_t thread_wakeup_prim(event_t event, boolean_t one_thread, wait_result_t result);
extern void sched_perfcontrol_update_recommended_cores(uint32_t recommended_cores);
extern int get_preemption_level(void);
extern int cpu_number(void);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
extern uint64_t get_task_phys_footprint(task_t);
extern int hz;
extern void delay(int usec);
extern void IOSleep(unsigned int milliseconds);
extern void IODelay(unsigned microseconds);                    /* iokit/IOKit/IOLib.h */

/* processors (kern/processor.h and kern/sched_prim.h keep these under MACH_KERNEL_PRIVATE, which bsd/ does not see) */
extern uint32_t processor_avail_count;
extern processor_t cpu_to_processor(int cpu);
extern processor_t thread_bind(processor_t processor);
extern wait_result_t thread_block(thread_continue_t continuation);

/* pexpert, console, and BSD */
extern vm_offset_t pe_arm_get_soc_base_phys(void);
extern int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
extern void console_suspend(void);
extern unsigned panic_active(void);

/* the port: the loader's log, and handing the phone back to it */
extern void loader_log_line(const char *line);
extern void loader_return(void);

#endif /* _SYS_HAKIOS_XNU_H_ */
