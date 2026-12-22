/*
 * Copyright (c) 2026 Scion Project. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Device interrupts (SPIs, INTID 32 to 1019) for drivers, on a GICv3 with affinity routing: the Pixel 10 (FRANKEL). The
 * GICv3 half of what Scion's iOS 16.5 kernel does in osfmk/arm64/gic_v3_irq.c, whose names and meaning these keep, so
 * that a driver is the same on both.
 *
 * An attached interrupt is configured (Group 1 non-secure, the timer's priority, level or edge), routed to the boot
 * processor, which is never switched off, and enabled; sleh_irq() (osfmk/arm64/sleh.c) calls its handler between the
 * acknowledge and the end, interrupts off. A handler quiets its device or masks the line (a level-triggered one stays up
 * until then) and wakes a thread, no more.
 *
 * Which group an interrupt is in is the secure world's to set where the GIC has two security states: the write here is
 * then ignored, and one left in Group 0 reads as not enabled, which gic_v3_spi_attach() reports as KERN_FAILURE.
 * An interrupt that arrives and is nobody's is masked, once and for all: a level line would otherwise never let go.
 *
 * Sources: Arm IHI 0069 (GICv3), the distributor's registers. Seen to work in QEMU (gic_spi_test=); not on a phone yet.
 */
#include <stdbool.h>
#include <stdint.h>
#include <arm64/proc_reg.h>
#include <kern/simple_lock.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <pexpert/arm64/sweet_gic.h>

#if defined(FRANKEL)

#define GICD_IGROUPR(n)         (0x0080 + 4 * ((n) / 32))
#define GICD_ISENABLER(n)       (0x0100 + 4 * ((n) / 32))
#define GICD_ICENABLER(n)       (0x0180 + 4 * ((n) / 32))
#define GICD_ISPENDR(n)         (0x0200 + 4 * ((n) / 32))
#define GICD_ICPENDR(n)         (0x0280 + 4 * ((n) / 32))
#define GICD_ICACTIVER(n)       (0x0380 + 4 * ((n) / 32))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0c00 + 4 * ((n) / 16))
#define GICD_IGRPMODR(n)        (0x0d00 + 4 * ((n) / 32))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))

#define SPI_FIRST               32u
#define SPI_END                 1020u
#define SPI_PRIORITY            0xa0            /* as the timer's */
#define SPI_MOST                32u             /* attached at a time */
#define SPI_TAKING              UINT32_MAX      /* a slot being filled */

/*
 * A slot is filled before its interrupt is enabled, and free again only when that is off and no handler of it runs
 * (busy): the exception vector reads the table without a lock.
 */
static struct spi {
	uint32_t intid;                         /* 0: free */
	uint32_t busy;
	void (*handler)(void *context, uint32_t intid);
	void *context;
	uint64_t count;
} spis[SPI_MOST];

/* registers shared by several interrupts (group, trigger) are read and written back under this */
static SIMPLE_LOCK_DECLARE(spi_config_lock, 0);

static inline uint32_t
rd(uint32_t offset)
{
	return *(volatile uint32_t *)(sweet_gicd_base() + offset);
}

static inline void
wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(sweet_gicd_base() + offset) = value;
}

static inline uint32_t
bit(uint32_t intid)
{
	return 1u << (intid % 32);
}

static inline bool
valid(uint32_t intid)
{
	return sweet_gicd_base() != 0 && intid >= SPI_FIRST && intid < SPI_END;
}

static void
settle(void)
{
	while (rd(GICD_CTLR) & GICD_CTLR_RWP) {
		/* the distributor is still passing the change on */
	}
}

static struct spi *
find(uint32_t intid)
{
	for (uint32_t i = 0; i < SPI_MOST; i++) {
		if (os_atomic_load(&spis[i].intid, acquire) == intid) {
			return &spis[i];
		}
	}
	return NULL;
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (valid(intid)) {
		wr(GICD_ICENABLER(intid), bit(intid));
		settle();
	}
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (valid(intid)) {
		__builtin_arm_dsb(DSB_SY);      /* what the driver wrote to its device, before the line may fire again */
		wr(GICD_ISENABLER(intid), bit(intid));
	}
}

/* As if the device had raised it: whether an interrupt reaches its handler can be seen without the device. */
void
gic_v3_spi_pend(uint32_t intid)
{
	if (valid(intid)) {
		wr(GICD_ISPENDR(intid), bit(intid));
	}
}

void
gic_v3_spi_unpend(uint32_t intid)
{
	if (valid(intid)) {
		wr(GICD_ICPENDR(intid), bit(intid));
	}
}

static void
configure(uint32_t intid, bool edge)
{
	const uint32_t shift = intid % 16 * 2;
	const boolean_t were_on = ml_set_interrupts_enabled(FALSE);

	simple_lock(&spi_config_lock, LCK_GRP_NULL);
	wr(GICD_IGROUPR(intid), rd(GICD_IGROUPR(intid)) | bit(intid));
	wr(GICD_IGRPMODR(intid), rd(GICD_IGRPMODR(intid)) & ~bit(intid));
	wr(GICD_ICFGR(intid), (rd(GICD_ICFGR(intid)) & ~(3u << shift)) | (edge ? 2u : 0u) << shift);
	simple_unlock(&spi_config_lock);
	ml_set_interrupts_enabled(were_on);
	*(volatile uint8_t *)(sweet_gicd_base() + GICD_IPRIORITYR(intid)) = SPI_PRIORITY;
	*(volatile uint64_t *)(sweet_gicd_base() + GICD_IROUTER(intid)) = sweet_gic_boot_route();
}

/*
 * Thread context. KERN_NAME_EXISTS: somebody has it; KERN_RESOURCE_SHORTAGE: no slot; KERN_FAILURE: the enable does not
 * read back, the line is the secure world's.
 */
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	struct spi *spi = NULL;

	if (!valid(intid) || handler == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	if (find(intid) != NULL) {
		return KERN_NAME_EXISTS;
	}
	for (uint32_t i = 0; i < SPI_MOST && spi == NULL; i++) {
		if (os_atomic_load(&spis[i].busy, acquire) == 0 && os_atomic_cmpxchg(&spis[i].intid, 0, SPI_TAKING, acq_rel)) {
			spi = &spis[i];
		}
	}
	if (spi == NULL) {
		return KERN_RESOURCE_SHORTAGE;
	}
	spi->handler = handler;
	spi->context = context;
	spi->count = 0;

	gic_v3_spi_mask(intid);
	configure(intid, edge);
	wr(GICD_ICPENDR(intid), bit(intid));
	wr(GICD_ICACTIVER(intid), bit(intid));
	settle();
	os_atomic_store(&spi->intid, intid, release);
	gic_v3_spi_unmask(intid);
	if ((rd(GICD_ISENABLER(intid)) & bit(intid)) == 0) {
		gic_v3_spi_detach(intid);
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
}

/* Off, nothing pending, and no handler of it running when this returns. Not from its handler. */
void
gic_v3_spi_detach(uint32_t intid)
{
	struct spi *spi;

	if (!valid(intid) || (spi = find(intid)) == NULL) {
		return;
	}
	gic_v3_spi_mask(intid);
	wr(GICD_ICPENDR(intid), bit(intid));
	os_atomic_store(&spi->intid, 0, seq_cst);
	while (os_atomic_load(&spi->busy, seq_cst) != 0) {
		/* the handler is finishing on another processor */
	}
}

/* How many have arrived since it was attached. */
uint64_t
gic_v3_spi_count(uint32_t intid)
{
	struct spi *spi = valid(intid) ? find(intid) : NULL;

	return spi != NULL ? os_atomic_load(&spi->count, relaxed) : 0;
}

/* From sleh_irq(), for every interrupt that is not the timer's nor a signal between processors. */
void
gic_v3_spi_handle(uint32_t intid)
{
	struct spi *spi = valid(intid) ? find(intid) : NULL;

	if (spi != NULL) {
		os_atomic_inc(&spi->busy, seq_cst);
		if (os_atomic_load(&spi->intid, seq_cst) == intid) {
			os_atomic_inc(&spi->count, relaxed);
			spi->handler(spi->context, intid);
		}
		os_atomic_dec(&spi->busy, release);
		return;
	}
	gic_v3_spi_mask(intid);
	kprintf("gic: interrupt %u is nobody's: masked\n", intid);
}

#endif /* FRANKEL */
