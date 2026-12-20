/*
 * Between osfmk/arm64/sweet_suspend.c (sweetsleep=: the sleep's entry, wake and stats) and sweet_suspend_wait.c (the
 * boot CPU's wait for a wake source). STARLTE only.
 */
#ifndef _ARM64_SWEET_SUSPEND_PRIV_H_
#define _ARM64_SWEET_SUSPEND_PRIV_H_

#include <arm64/sweet_suspend.h>

#if SWEET_SUSPEND
#include <mach/vm_types.h>
#include <arm64/hakios.sweet_suspend.h>

static inline uint32_t
sws_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

/* A breadcrumb step (sweet_suspend.c); the caller holds the lock or is the boot CPU with the others quiesced. */
void sws_bc_mark_locked(enum sws_bc_step step, unsigned int cpu);

struct sws_wait {
	vm_offset_t alive;              /* the ALIVE GPIO block (keys, PMIC line), 0 if not mapped */
	vm_offset_t dwc3;               /* the USB controller, mapped only for sweetsleep bit 7, else 0 */
	uint64_t tick;                  /* a turn, in CNTVCT counts (50 ms) */
	uint64_t auto_deadline;         /* CNTVCT of the unattended wake, 0 = none */
	unsigned int cpu;               /* the boot CPU */
};

/*
 * Interrupts off, the console suspended, the non-wake SPIs masked: waits in WFI, a turn every w->tick on the virtual
 * timer, until a wake source shows; marks the breadcrumb every 20 turns. Returns the decoded reason (never NONE).
 */
enum sws_wake_reason sws_wait_for_wake(const struct sws_wait *w);
#endif

#endif /* _ARM64_SWEET_SUSPEND_PRIV_H_ */
