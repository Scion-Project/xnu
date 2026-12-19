/*
 * The Exynos GIC-400 interrupt controller of the A5 (A5XELTE) and Galaxy S9 (STARLTE) boards, pexpert/arm/pe_fiq.c:
 * the IRQ acknowledge and end-of-interrupt for the exception vector, device interrupts (SPIs) attached by S9 drivers,
 * and the checks and quiesce used around core power-down and warm restart.
 */
#ifndef _PEXPERT_ARM64_SWEET_GIC_H_
#define _PEXPERT_ARM64_SWEET_GIC_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>
#include <mach/kern_return.h>

__BEGIN_DECLS

/* The exception vector (osfmk/arm64/sleh.c), interrupts masked. */
uint32_t a5xelte_irq_ack(void);                 /* GICC_IAR */
void a5xelte_irq_eoi(uint32_t iar);             /* GICC_EOIR */

/* S9 device interrupts. attach: thread context; KERN_FAILURE when the enable bit does not read back (a Group 0 line,
 * the secure world's). handle: from the vector; true if a driver took the interrupt. */
kern_return_t starlte_gic_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void starlte_gic_spi_rearm(uint32_t intid);
void starlte_gic_spi_detach(uint32_t intid);
uint64_t starlte_gic_spi_count(uint32_t intid);
bool starlte_gic_spi_handle(uint32_t intid);

uint32_t a5xelte_gic_cpu_lost(void);            /* osfmk/arm64/sweet_c2.c: which of this core's GIC settings a power-down lost */
void a5xelte_gic_quiesce(void);                 /* bsd/dev/starlte_warm.c: every interrupt off before a warm restart */
void starlte_gic_sleep_save(const uint32_t *wake_mask, unsigned int nwords);
void starlte_gic_sleep_restore(void);
bool starlte_gic_spi_is_pending(uint32_t intid);

__END_DECLS

#endif /* _PEXPERT_ARM64_SWEET_GIC_H_ */
