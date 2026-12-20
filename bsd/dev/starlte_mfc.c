/*
 * STARLTE (Galaxy S9) iOS 27 line: the Exynos 9810's video codec block (MFC v10): the block found, switched on, its
 * firmware read and started. Decoding is bsd/dev/starlte_mfc_dec.c, which owns /dev/hakios-mfc and calls
 * starlte_mfc_start() here when the device is first opened. Ported from the 16.5 line (scion-kernel
 * drivers/media/mfc/hakios.exynos_mfc.c); docs/ios27/VIDEO.md of scion-kernel has the plan and the phone tests.
 *
 * One switch, hakios_mfc_wanted() (osfmk/vm/vm_resident.c): boot-arg mfc=1 on, mfc=0 off; without the argument the
 * block is on exactly when the boot line inserts the decoder library (sweetinject= names /usr/lib/mfc27.dylib, which
 * the image's builder writes for a root built with ENABLE_VIDEO_MFC=1), so a root that has the library needs nothing
 * else. Off: nothing mapped, nothing read, nothing written, no device. (Until 20 Dec 2026 mfc= was a ladder of five
 * bring-up steps; any value but 0 now means on.)
 *
 * On, at boot (starlte_mfc_init): the power domain's and the clocks' registers mapped and logged as the boot chain
 * left them, the memory window below checked to be no page of XNU's, the stream reader's self-check, and the device
 * made. NO register of anything is written at boot: a phone whose video is never played never switches the block on.
 * On, at the device's first open (starlte_mfc_start, once): pd-mfc on, the DTZPC restore, the clock's gate and mux, the
 * Q-channels; the SysMMUs read (and set to pass addresses through if they do not); mfc_fw.bin read from the phone's own
 * VENDOR partition (read only, never mounted), checked, copied to the window, the block's processor started on it,
 * SYS_INIT, and the firmware's date read. A step that fails stops there: if the block's processor had been started it
 * is stopped again (RISC_ON 0), nothing else of the block is touched again this boot, and video stays in VideoToolbox's
 * software decoders. Once switched on the domain and its clocks stay on until the next boot (nothing here turns them
 * off yet).
 *
 * The firmware is Samsung's and travels with nothing of ours: it is read at boot from /firmware/mfc_fw.bin of VENDOR
 * (the phone's Android's /vendor/firmware/mfc_fw.bin) through the read-only ext4 reader the modem's driver uses for EFS
 * (bsd/dev/hakios.ext4ro.h over hakios_ufs_read_partition, which has no write path). Only when VENDOR has no such file
 * is a copy the image's builder put beside the kernel asked for (hakios_image_file("fw", "mfc_fw.bin"): the device
 * tree's /scion-firmware). With neither, the phone has no hardware video and says so.
 *
 * Memory. The block's addresses are 32 bits wide and physical (its SysMMUs pass through), so its firmware and buffers
 * live in the low DRAM bank, outside XNU's RAM: 0xCE000000-0xCFFFFFFF (sys/hakios.exynos9810_mem.h), the margin above
 * the boot chain's panel buffer that tools/ios27/adt-extra-ram.py never gave the kernel. The driver checks that no
 * page of it is the VM's and that it reads back before it puts anything there.
 *
 * Not carried from the 16.5 line: mfc_int_khz and mfc_mif_khz (they ask ACPM for other bus rates, and with a rate goes a
 * voltage: not this driver's to change), and the interrupt (answers are polled).
 * Log lines start with "STARLTE MFC:".
 *
 * SPDX-License-Identifier: MIT-0
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/hakios.exynos9810_mem.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.input.h>
#include <sys/hakios.physmap.h>
#include <sys/hakios.starlte_mfc.h>
#include <sys/hakios.xnu.h>
#include "hakios.ext4ro.h"
#include "hakios.mfc_fw.h"
#include "hakios.mfc_stream.h"
#include "hakios.mfc_selftest.h"

#define MFC_SIZE                0x10000UL
#define PMU_SIZE                0x5000UL
#define CMU_SIZE                0x8000UL
#define SYSMMU_SIZE             0x9000UL
#define PD_ON                   0xFu
#define TOP_GATE_MANUAL         (1u << 20)
#define TOP_GATE_ON             (1u << 21)
#define CMU_MFC_BUS_USER        0x0100          /* bit 4: CMU_TOP's clock rather than the oscillator's; bit 7: busy */
#define QCH_REQ                 (1u << 1)
#define MMU_CTRL                0x0000          /* bits 0 and 2: translating, blocking; 0: addresses pass through */
#define MMU_VERSION             0x0014
#define DTZPC_SMC               0x82000410u     /* the secure monitor's "a domain came on" call */
#define DTZPC_RESTORE           1

/* the block's registers (offsets from EXYNOS_MFC_PA); 0xF000 and up is the firmware's command and context area */
#define RISC_ON                 0x0000
#define RISC2HOST_INT           0x003C
#define HOST2RISC_INT           0x0044
#define RISC_BASE_ADDRESS       0x0054
#define MFC_RESET               0x1070
#define HOST2RISC_CMD           0x1100
#define RISC2HOST_CMD           0x1104
#define MFC_OFF                 0x7120
#define FW_VERSION              0xF000
#define CONTEXT_MEM_ADDR        0xF014
#define CONTEXT_MEM_SIZE        0xF018
#define MFC_VERSION             0xF028
#define ERROR_CODE              0xF074
#define H2R_SYS_INIT            1
#define R2H_MASK                0x1FFFF
#define R2H_SYS_INIT            1               /* SYS_INIT_RET; 8 is WAKEUP_RET, which stage 1 first had here */
#define R2H_FW_STATUS           12

static volatile uint8_t *regs, *pmu, *cmu_top, *cmu_busc, *cmu_mfc, *mmu0, *mmu1;
static uint8_t *mem;                    /* the window, write-combined: what the block writes is what is read */
static struct starlte_mfc_block block;  /* for the decoder, filled when the firmware runs */

static int mfc_say(const char *format, ...) __printflike(1, 2);

static int
mfc_say(const char *format, ...)
{
	char line[420];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	return printf("STARLTE MFC: %s", line);
}

static inline uint32_t
rd(volatile uint8_t *b, uint32_t off)
{
	return *(volatile uint32_t *)((uintptr_t)b + off);
}

static inline void
wr(volatile uint8_t *b, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)((uintptr_t)b + off) = v;
	__builtin_arm_dsb(15);
}

static uint64_t
mfc_smc(uint64_t function, uint64_t first, uint64_t second, uint64_t third)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = first;
	register uint64_t x2 __asm__("x2") = second;
	register uint64_t x3 __asm__("x3") = third;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
            "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static bool
wait_bits(volatile uint8_t *b, uint32_t off, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t i = 0; i < us; i += 10) {
		if ((rd(b, off) & mask) == want) {
			return true;
		}
		IODelay(10);
	}
	return (rd(b, off) & mask) == want;
}

/* is any page of the window the VM's? (it must not be: tools/ios27/adt-extra-ram.py leaves 0xCC000000-0xCFFFFFFF out) */
static bool
window_is_xnus(void)
{
	for (uint64_t pa = EXYNOS9810_MEM_MFC_PA; pa < EXYNOS9810_MEM_MFC_END; pa += PAGE_SIZE) {
		if (pmap_valid_page((ppnum_t)atop_64(pa))) {
			return true;
		}
	}
	return false;
}

/* ---- at boot: a look, read only ---- */

/*
 * The stream reader (hakios.mfc_stream.h) on the parameter sets of the self-test's two streams (hakios.mfc_selftest.h:
 * 176 x 144, H.264 baseline and HEVC Main): the kernel's build of it must say what the host test's does. No hardware.
 */
static bool
reader_check(void)
{
	struct mfc_fw_layout layout = { 0 };
	const bool window = mfc_fw_layout(EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_SIZE(MFC), &layout);

	for (uint32_t codec = MFC_STREAM_H264; codec <= MFC_STREAM_HEVC; codec++) {
		const struct mfc_selftest t = mfc_selftest_of(codec);
		struct mfc_stream_info s = { 0 };
		const int e = mfc_stream_probe(codec, t.stream, mfc_selftest_header_bytes(codec), &s);

		if (e != 0 || !window || s.width != MFC_SELFTEST_WIDTH || s.height != MFC_SELFTEST_HEIGHT || s.depth_luma != 8 || s.chroma != 1 ||
		    (codec == MFC_STREAM_H264 && (s.profile != 66 || s.level != 12 || s.dpb != 1))) {
			mfc_say("THE STREAM READER IS WRONG in this build (%s: errno %d, %ux%u, profile %u, level %u, holds %u; window %d)\n",
			    t.name, e, s.width, s.height, s.profile, s.level, s.dpb, window);
			return false;
		}
		mfc_say("the stream reader, %s: %ux%u, profile %u, level %u, holds %u: %s (a session of %llu KB; the window leaves %u KB "
		    "for sessions)\n", t.name, s.width, s.height, s.profile, s.level, s.dpb,
		    mfc_verdict_name(mfc_stream_verdict(&s, layout.sessions_bytes, 1u << 20, 1u << 20)),
		    mfc_session_bytes(&s, 1u << 20, 1u << 20) >> 10, layout.sessions_bytes >> 10);
	}
	return true;
}

static void
look(const char *when)
{
	mfc_say("%s: pd-mfc config %#x, status %#x (0xf: on); CMU_TOP CLKCMU_MFC_BUS mux %#x, divider %#x, gate %#x; "
	    "CMU_BUSC Q-channels D0 %#x, D1 %#x, P %#x\n", when, rd(pmu, EXYNOS_MFC_PMU_CONFIG), rd(pmu, EXYNOS_MFC_PMU_STATUS),
	    rd(cmu_top, EXYNOS_MFC_TOP_MUX), rd(cmu_top, EXYNOS_MFC_TOP_DIV), rd(cmu_top, EXYNOS_MFC_TOP_GATE), rd(cmu_busc, 0x30EC),
	    rd(cmu_busc, 0x30F8), rd(cmu_busc, 0x314C));
}

/* ---- at the first open: the block on ---- */

static bool
block_on(void)
{
	uint32_t int_khz = 0, mif_khz = 0, ctrl0, ctrl1;
	uint64_t answer;

	if ((rd(pmu, EXYNOS_MFC_PMU_STATUS) & PD_ON) != PD_ON) {
		wr(pmu, EXYNOS_MFC_PMU_CONFIG, rd(pmu, EXYNOS_MFC_PMU_CONFIG) | PD_ON);
		if (!wait_bits(pmu, EXYNOS_MFC_PMU_STATUS, PD_ON, PD_ON, 20000)) {
			mfc_say("power: the domain did not come on: status %#x\n", rd(pmu, EXYNOS_MFC_PMU_STATUS));
			return false;
		}
		/* before any register of the domain: without it the first access is an SError (the GPU's and ABOX's domains too) */
		answer = mfc_smc(DTZPC_SMC, DTZPC_RESTORE, EXYNOS_MFC_DTZPC_MFC, 0);
		mfc_say("power: the domain on; SMC %#x (1, %#x), the DTZPC restore, returned %#llx\n", DTZPC_SMC, EXYNOS_MFC_DTZPC_MFC,
		    answer);
		if ((uint32_t)answer != 0) {
			mfc_say("power: the protection was not restored: nothing of the block is touched\n");
			return false;
		}
	} else {
		mfc_say("power: the domain was on already (no DTZPC restore asked)\n");
	}
	wr(cmu_top, EXYNOS_MFC_TOP_GATE, rd(cmu_top, EXYNOS_MFC_TOP_GATE) | TOP_GATE_MANUAL | TOP_GATE_ON);
	cmu_mfc = (volatile uint8_t *)ml_io_map(EXYNOS_CMU_MFC_PA, CMU_SIZE);
	if (cmu_mfc == NULL) {
		mfc_say("power: CMU_MFC could not be mapped\n");
		return false;
	}
	wr(cmu_mfc, CMU_MFC_BUS_USER, rd(cmu_mfc, CMU_MFC_BUS_USER) | (1u << 4));
	if (!wait_bits(cmu_mfc, CMU_MFC_BUS_USER, 1u << 7, 0, 1000)) {
		mfc_say("power: the bus's mux stays busy (%#x)\n", rd(cmu_mfc, CMU_MFC_BUS_USER));
		return false;
	}
	for (uint32_t q = EXYNOS_MFC_MFC_QCH_FIRST; q <= EXYNOS_MFC_MFC_QCH_LAST; q += 4) {
		wr(cmu_mfc, q, rd(cmu_mfc, q) | QCH_REQ);
	}
	IODelay(100);
	/* the rates are read, never asked for: CLKCMU_MFC_BUS is in the INT domain */
	(void)hakios_acpm_dvfs_get(1, &int_khz);
	(void)hakios_acpm_dvfs_get(0, &mif_khz);
	mfc_say("power: INT at %u kHz, MIF at %u kHz (0: ACPM does not say)\n", int_khz, mif_khz);
	look("switched on");
	mfc_say("power: CMU_MFC: BUS_USER %#x, PLL_CON2 %#x, BUSP divider %#x; Q-channels MFC %#x (state %#x), SysMMU %#x, %#x\n",
	    rd(cmu_mfc, CMU_MFC_BUS_USER), rd(cmu_mfc, 0x108), rd(cmu_mfc, 0x1804), rd(cmu_mfc, 0x302C), rd(cmu_mfc, 0x702C),
	    rd(cmu_mfc, 0x3050), rd(cmu_mfc, 0x3054));
	regs = (volatile uint8_t *)ml_io_map(EXYNOS_MFC_PA, MFC_SIZE);
	mmu0 = (volatile uint8_t *)ml_io_map(EXYNOS_MFC_SYSMMU0_PA, SYSMMU_SIZE);
	mmu1 = (volatile uint8_t *)ml_io_map(EXYNOS_MFC_SYSMMU1_PA, SYSMMU_SIZE);
	if (regs == NULL || mmu0 == NULL || mmu1 == NULL) {
		mfc_say("power: the block's registers could not be mapped\n");
		return false;
	}
	ctrl0 = rd(mmu0, MMU_CTRL);
	ctrl1 = rd(mmu1, MMU_CTRL);
	mfc_say("power: the SysMMUs: CTRL %#x (version %#x) and %#x (version %#x)\n", ctrl0, rd(mmu0, MMU_VERSION), ctrl1,
	    rd(mmu1, MMU_VERSION));
	if ((ctrl0 | ctrl1) & 5) {
		wr(mmu0, MMU_CTRL, 0);
		wr(mmu1, MMU_CTRL, 0);
		mfc_say("power: they were not passing addresses through: now CTRL %#x, %#x\n", rd(mmu0, MMU_CTRL), rd(mmu1, MMU_CTRL));
		if ((rd(mmu0, MMU_CTRL) | rd(mmu1, MMU_CTRL)) & 5) {
			return false;           /* the block's addresses would mean something else: not gone on with */
		}
	}
	mfc_say("power: the block: version %#x, firmware register %#x\n", rd(regs, MFC_VERSION), rd(regs, FW_VERSION));
	return true;
}

/* ---- at the first open: the firmware ---- */

struct partition {
	const char *name;
	uint64_t reads;
};

static int
partition_read(void *ctx, uint64_t off, void *dst, uint32_t len)
{
	struct partition *p = ctx;

	p->reads++;
	return hakios_ufs_read_partition(p->name, off, dst, len, NULL);
}

/*
 * mfc_fw.bin into dst (MFC_FW_ROOM bytes): from VENDOR, else the builder's copy. Its size, or 0 with the reason said.
 * VENDOR is only read: hakios_ufs_read_partition() has no write path and the ext4 reader none either.
 */
static uint64_t
firmware_read(uint8_t *dst)
{
	struct partition part = { .name = MFC_FW_PARTITION };
	enum mfc_fw_fault fault = MFC_FW_SHORT;
	uint64_t size = 0, bytes = 0;
	const uint8_t *copy;
	uint8_t *blk, *blk2;
	int e = ENXIO, waited;

	/* the storage comes up a little after the kernel's drivers start: up to 60 s for the partition to answer */
	for (waited = 0; waited < 120; waited++) {
		e = hakios_ufs_read_partition(part.name, 0, NULL, 0, &bytes);
		if (e != ENXIO) {
			break;
		}
		IOSleep(500);
	}
	if (e != 0) {
		mfc_say("firmware: the %s partition cannot be read (errno %d after %d ms)\n", part.name, e, waited * 500);
	} else {
		blk = kalloc_data(65536, Z_WAITOK);
		blk2 = kalloc_data(65536, Z_WAITOK);
		if (blk == NULL || blk2 == NULL) {
			e = ENOMEM;
		} else {
			e = mfc_fw_from_partition(partition_read, &part, blk, blk2, 65536, dst, &size, &fault);
		}
		if (blk != NULL) {
			kfree_data(blk, 65536);
		}
		if (blk2 != NULL) {
			kfree_data(blk2, 65536);
		}
		if (e == 0 && fault == MFC_FW_OK) {
			mfc_say("firmware: %s of %s (%llu MB, answered after %d ms): %llu bytes in %llu reads, CRC-32 %08x\n", MFC_FW_PATH, part.name,
			    bytes >> 20, waited * 500, size, part.reads, mfc_fw_crc32(dst, size));
			return size;
		}
		if (e == 0) {
			mfc_say("firmware: %s of %s is %llu bytes, %s: not used\n", MFC_FW_PATH, part.name, size, mfc_fw_fault_name(fault));
		} else {
			mfc_say("firmware: %s of %s not read (errno %d: 2 no such file, 22 no ext4, 28 longer than 1 MB)\n", MFC_FW_PATH, part.name, e);
		}
	}
	copy = hakios_image_file("fw", "mfc_fw.bin", &size, NULL);
	if (copy == NULL) {
		mfc_say("firmware: mfc_fw.bin is neither on the phone's %s partition nor beside the kernel: no hardware video\n", part.name);
		return 0;
	}
	fault = mfc_fw_check(copy, size);
	if (fault != MFC_FW_OK) {
		mfc_say("firmware: the copy of mfc_fw.bin beside the kernel is %llu bytes, %s: not used\n", size, mfc_fw_fault_name(fault));
		return 0;
	}
	memcpy(dst, copy, size);
	mfc_say("firmware: mfc_fw.bin from the copy beside the kernel: %llu bytes, CRC-32 %08x\n", size, mfc_fw_crc32(dst, size));
	return size;
}

/* what the block's processor answers within `ms`, or 0 (polled: no interrupt is taken) */
static uint32_t
wait_answer(uint32_t ms, uint32_t *error)
{
	for (uint32_t i = 0; i < ms * 2; i++) {
		if (rd(regs, RISC2HOST_INT) != 0) {
			uint32_t answer = rd(regs, RISC2HOST_CMD) & R2H_MASK;

			*error = rd(regs, ERROR_CODE);
			wr(regs, RISC2HOST_CMD, 0);
			wr(regs, RISC2HOST_INT, 0);
			return answer;
		}
		if (i < 100) {
			IODelay(200);
		} else {
			IOSleep(1);
		}
	}
	*error = rd(regs, ERROR_CODE);
	return 0;
}

/*
 * The end of a start, once RISC_ON has been written 1: every ending but a running firmware stops the block's processor
 * again (hakios.mfc_fw.h: mfc_start_must_stop), and says what RISC_ON then reads. True only for a firmware left running.
 */
static bool
firmware_ended(enum mfc_start end)
{
	if (mfc_start_must_stop(end)) {
		wr(regs, RISC_ON, 0);
		mfc_say("firmware: %s: the block's processor stopped again (RISC_ON %#x)\n", mfc_start_name(end), rd(regs, RISC_ON));
	}
	return end == MFC_START_RUNS;
}

static bool
firmware_start(void)
{
	const uint32_t mark = 0x4D464321;
	struct mfc_fw_layout layout;
	struct mfc_fw_version v;
	uint32_t answer, error = 0, fw_reg;
	volatile uint32_t *first, *last;
	uint8_t *file;
	uint64_t size;

	if (!mfc_fw_layout(EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_SIZE(MFC), &layout)) {
		mfc_say("firmware: the window %#llx-%#llx cannot hold the firmware\n", EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_MFC_END);
		return false;
	}
	if (window_is_xnus()) {
		mfc_say("firmware: %#llx-%#llx has a page of XNU's RAM (an image whose extra RAM reaches it?): not taken\n",
		    EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_MFC_END);
		return false;
	}
	/* the file first, into the kernel's own memory: nothing of the window or the block is touched for a phone without one */
	file = kalloc_data(MFC_FW_ROOM, Z_WAITOK | Z_ZERO);
	if (file == NULL) {
		return false;
	}
	size = firmware_read(file);
	if (size == 0) {
		kfree_data(file, MFC_FW_ROOM);
		return false;
	}
	mem = (uint8_t *)hakios_physmap_wc(EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_SIZE(MFC));
	if (mem == NULL) {
		mfc_say("firmware: the window could not be mapped\n");
		kfree_data(file, MFC_FW_ROOM);
		return false;
	}
	first = (volatile uint32_t *)(uintptr_t)mem;
	last = (volatile uint32_t *)((uintptr_t)mem + EXYNOS9810_MEM_SIZE(MFC) - 4);
	*first = ~mark;
	*last = mark;
	__builtin_arm_dsb(15);
	if (*first != ~mark || *last != mark) {
		mfc_say("firmware: the window does not read back: not RAM, or not ours\n");
		kfree_data(file, MFC_FW_ROOM);
		return false;
	}
	bzero(mem, MFC_FW_ROOM + MFC_FW_DEV_CONTEXT);
	memcpy(mem, file, size);
	__builtin_arm_dsb(15);
	if (memcmp(mem, file, size) != 0) {
		mfc_say("firmware: the firmware does not read back from the window: not started\n");
		kfree_data(file, MFC_FW_ROOM);
		return false;
	}
	kfree_data(file, MFC_FW_ROOM);
	mfc_say("firmware: mfc_fw.bin, %llu bytes, at %#x; its context at %#x\n", size, layout.image, layout.context);
	/* reset: the firmware's register window cleared, MFC_RESET pulsed, RISC_BASE_ADDRESS pointed at the image */
	wr(regs, RISC2HOST_CMD, 0);
	wr(regs, HOST2RISC_CMD, 0);
	for (uint32_t i = 0; i < 1024; i++) {
		wr(regs, 0xF000 + 4 * i, 0);
	}
	wr(regs, MFC_RESET, 0x1FFF);
	wr(regs, MFC_RESET, 0);
	wr(regs, RISC_BASE_ADDRESS, layout.image);
	wr(regs, RISC2HOST_CMD, 0);
	wr(regs, RISC2HOST_INT, 0);
	wr(regs, RISC_ON, 1);
	wr(regs, MFC_OFF, 0);
	answer = wait_answer(2000, &error);
	if (answer != R2H_FW_STATUS) {
		mfc_say("firmware: the block's processor started: answer %u, wanted %u, error %#x; RISC_ON %#x\n", answer,
		    R2H_FW_STATUS, error, rd(regs, RISC_ON));
		return firmware_ended(MFC_START_SILENT);
	}
	wr(regs, CONTEXT_MEM_ADDR, layout.context);
	wr(regs, CONTEXT_MEM_SIZE, MFC_FW_DEV_CONTEXT);
	wr(regs, RISC2HOST_CMD, 0);
	wr(regs, HOST2RISC_CMD, H2R_SYS_INIT);
	wr(regs, HOST2RISC_INT, 1);
	answer = wait_answer(2000, &error);
	if (answer != R2H_SYS_INIT) {
		mfc_say("firmware: SYS_INIT: answer %u, wanted %u, error %#x%s\n", answer, R2H_SYS_INIT, error,
		    answer == 0 ? " (nothing in 2 s)" : "");
		return firmware_ended(MFC_START_NO_INIT);
	}
	fw_reg = rd(regs, FW_VERSION);
	v = mfc_fw_version(fw_reg);
	mfc_say("firmware: the firmware runs: its date %02u-%02u-%02u (kind %c)%s, register %#x; the block's version %#x\n", v.year, v.month,
	    v.day, v.kind, v.plausible ? "" : ", WHICH IS NO DATE", fw_reg, rd(regs, MFC_VERSION));
	block.regs = regs;
	block.window = mem;
	block.window_at = EXYNOS9810_MEM_MFC_PA;
	block.window_bytes = EXYNOS9810_MEM_SIZE(MFC);
	block.sessions = layout.sessions;
	block.sessions_bytes = layout.sessions_bytes;
	return firmware_ended(mfc_start_end(true, true, v.plausible));
}

/*
 * The block switched on and its firmware started: once, by the decoder, under its lock, when the device is first opened
 * (or by sysctl kern.hakios.mfc_start). NULL: a step failed, and the decoder does not ask again this boot.
 */
const struct starlte_mfc_block *
starlte_mfc_start(void)
{
	if (!block_on() || !firmware_start()) {
		mfc_say("A STEP FAILED: the block's processor is not running, what was switched on stays on until the restart; video "
		    "stays in software\n");
		return NULL;
	}
	return &block;
}

/* at boot: nothing without the switch; with it a look that writes nothing, and the device */
void
starlte_mfc_init(void)
{
	if (!hakios_mfc_wanted()) {
		return;
	}
	pmu = (volatile uint8_t *)ml_io_map(EXYNOS_PMU_PA, PMU_SIZE);
	cmu_top = (volatile uint8_t *)ml_io_map(EXYNOS_CMU_TOP_PA, CMU_SIZE);
	cmu_busc = (volatile uint8_t *)ml_io_map(EXYNOS_CMU_BUSC_PA, CMU_SIZE);
	if (pmu == NULL || cmu_top == NULL || cmu_busc == NULL) {
		mfc_say("the power and clock registers could not be mapped: nothing done, no device\n");
		return;
	}
	look("as found");
	if (window_is_xnus()) {
		mfc_say("the window %#llx-%#llx (%llu MB): A PAGE OF IT IS XNU'S RAM: it will not be used, no device\n", EXYNOS9810_MEM_MFC_PA,
		    EXYNOS9810_MEM_MFC_END, EXYNOS9810_MEM_SIZE(MFC) >> 20);
		return;
	}
	mfc_say("the window %#llx-%#llx (%llu MB): no page of it is XNU's\n", EXYNOS9810_MEM_MFC_PA, EXYNOS9810_MEM_MFC_END,
	    EXYNOS9810_MEM_SIZE(MFC) >> 20);
	if (!reader_check()) {
		return;
	}
	starlte_mfc_decoder_init();     /* /dev/hakios-mfc; the block is switched on when it is first opened */
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
