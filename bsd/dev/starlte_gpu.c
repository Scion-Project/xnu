/*
 * STARLTE (Galaxy S9 SM-G960F, Exynos 9810) Mali-G72 MP18 (Bifrost), stage 1:
 * read-only probe, the S9 counterpart of herolte_gpu.c (Mali-T880).
 *
 * From the S9+ mainline port (SheroAbi/galaxy-s9plus-mainline-linux, which
 * drives this GPU with Panfrost on the same SoC): gpu@17500000 (0x5000; SPIs
 * job 282, mmu 281, gpu 283), G3D domain PMU EMBEDDED_G3D_CONFIGURATION/STATUS
 * 0x14064040/0x14064044, CMU_G3D 0x17400000 (PLL_G3D CON0 at +0x140),
 * vdd_g3d = S2MPS18 BUCK6 (reg 0x2b, 300 mV + n * 6.25 mV; S-Boot leaves
 * 644 mV, jobs need 950 mV). S-Boot hands the domain over switched on; after
 * a power cycle the domain's TZPC must be restored through EL3
 * (SMC 0x82000410(1, 0x17410204, 0)) or the first GPU access is an SError.
 *
 * The probe writes nothing. CMU_G3D and the GPU are read only while the
 * domain status low nibble is 0xf. Boot-arg stargpu=0 skips everything,
 * 1 probes only, 2 (default) also runs the stage 2 jobs (below).
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <sys/errno.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.starlte_gpu.h>
#include <sys/hakios.starlte_touch.h>
#include <sys/hakios.sweet_fb.h>
#include <sys/hakios.xnu.h>
#include <arm64/sweet_speed.h>
#include <pexpert/arm64/sweet_gic.h>
#include "hakios.starlte_gpu_irq.h"

static void sg_clock_up(void);
static uint32_t sg_boot_khz;            /* the rate sg_clock_up() got from the APM; 0: the clock was never raised */
static unsigned sg_cool_level;          /* starlte_gpu_thermal(): 0 the boot's rate, 1 455 MHz at most, 2 260 MHz */

#define SG_PMU_G3D_PA   0x14064000u     /* page with CONFIGURATION +0x40, STATUS +0x44 */
#define SG_PMU_G3D_CONF 0x40u
#define SG_PMU_G3D_STAT 0x44u
#define SG_CMU_PA       0x17400000u
#define SG_GPU_PA       0x17500000u

/* Mali Bifrost register offsets (Linux Panfrost panfrost_regs.h). */
#define GPU_ID                  0x000
#define L2_FEATURES             0x004
#define CORE_FEATURES           0x008
#define TILER_FEATURES          0x00c
#define MEM_FEATURES            0x010
#define MMU_FEATURES            0x014
#define AS_PRESENT              0x018
#define JS_PRESENT              0x01c
#define GPU_IRQ_RAWSTAT         0x020
#define GPU_STATUS              0x034
#define THREAD_MAX_THREADS      0x0a0
#define SHADER_PRESENT_LO       0x100
#define TILER_PRESENT_LO        0x110
#define L2_PRESENT_LO           0x120
#define SHADER_READY_LO         0x140
#define TILER_READY_LO          0x150
#define L2_READY_LO             0x160
#define COHERENCY_FEATURES      0x300

static vm_offset_t sg_gpu;

static uint32_t
sg_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__builtin_arm_dmb(0xb);
	return v;
}

static void
sg_msleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	clock_delay_until(deadline);
}

static void
sg_probe(vm_offset_t pmu, const char *when)
{
	uint32_t conf = sg_rd(pmu, SG_PMU_G3D_CONF), stat = sg_rd(pmu, SG_PMU_G3D_STAT);
	printf("STARLTE GPU: %s: PMU G3D conf=%#x status=%#x\n", when, conf, stat);
	if ((stat & 0xf) != 0xf) {
		printf("STARLTE GPU: %s: G3D domain off; CMU and Mali not read\n", when);
		return;
	}
	static vm_offset_t cmu;
	if (!cmu) {
		cmu = ml_io_map(SG_CMU_PA, 0x2000);
	}
	if (!sg_gpu) {
		sg_gpu = ml_io_map(SG_GPU_PA, 0x5000);
	}
	vm_offset_t gpu = sg_gpu;
	if (!cmu || !gpu) {
		printf("STARLTE GPU: MMIO mapping failed\n");
		return;
	}
	uint32_t con0 = sg_rd(cmu, 0x140);
	uint64_t m = (con0 >> 16) & 0x3ff, p = (con0 >> 8) & 0x3f, s = con0 & 7;
	uint64_t khz = (con0 & 0x10) && p ? 26000ull * m / (p << s) : 26000;
	printf("STARLTE GPU: %s: PLL_G3D CON0=%#x CON2=%#x (%llu kHz%s), USER mux=%#x BUSD mux=%#x div=%#x busp=%#x\n",
	    when, con0, sg_rd(cmu, 0x148), khz, (con0 & (1u << 29)) ? ", locked" : ", not stable",
	    sg_rd(cmu, 0x100), sg_rd(cmu, 0x1000), sg_rd(cmu, 0x1800), sg_rd(cmu, 0x1804));
	if ((sg_rd(pmu, SG_PMU_G3D_STAT) & 0xf) != 0xf) {
		printf("STARLTE GPU: %s: domain went off; Mali not read\n", when);
		return;
	}
	uint32_t id = sg_rd(gpu, GPU_ID);
	printf("STARLTE GPU: %s: GPU_ID=%#x product %#x (0x6221 = Mali-G72) r%up%u\n",
	    when, id, id >> 16, (id >> 12) & 0xf, (id >> 4) & 0xff);
	printf("STARLTE GPU: L2_FEATURES=%#x CORE=%#x TILER=%#x MEM=%#x MMU=%#x AS=%#x JS=%#x THREADS=%u\n",
	    sg_rd(gpu, L2_FEATURES), sg_rd(gpu, CORE_FEATURES), sg_rd(gpu, TILER_FEATURES),
	    sg_rd(gpu, MEM_FEATURES), sg_rd(gpu, MMU_FEATURES), sg_rd(gpu, AS_PRESENT),
	    sg_rd(gpu, JS_PRESENT), sg_rd(gpu, THREAD_MAX_THREADS));
	printf("STARLTE GPU: present shader=%#x tiler=%#x l2=%#x; ready shader=%#x tiler=%#x l2=%#x\n",
	    sg_rd(gpu, SHADER_PRESENT_LO), sg_rd(gpu, TILER_PRESENT_LO), sg_rd(gpu, L2_PRESENT_LO),
	    sg_rd(gpu, SHADER_READY_LO), sg_rd(gpu, TILER_READY_LO), sg_rd(gpu, L2_READY_LO));
	printf("STARLTE GPU: GPU_STATUS=%#x IRQ_RAWSTAT=%#x COHERENCY_FEATURES=%#x\n",
	    sg_rd(gpu, GPU_STATUS), sg_rd(gpu, GPU_IRQ_RAWSTAT), sg_rd(gpu, COHERENCY_FEATURES));
}

/*
 * Stage 2: the first GPU jobs, polled (no interrupts yet), as herolte_gpu.c
 * did on the T880 (herogpu=3). Steps:
 *   1. checks: domain on, GPU_ID 0x6221, PLL_G3D locked (S-Boot's 260 MHz,
 *      the lowest Panfrost OPP on this SoC; the clock is not touched)
 *   2. vdd_g3d: S2MPS18 BUCK6 (reg 0x2b) raised to 950 mV (0x68) through
 *      ACPM, only from a value in 0.5..1.0 V, read back
 *   3. soft reset (GPU_COMMAND 1, wait RESET_COMPLETED), as Panfrost does
 *   4. L2, then all shader cores, then the tiler powered on (bounded polls)
 *   5. AS0 with Mali-LPAE tables (Panfrost runs this G72 in LPAE mode,
 *      TRANSCFG = 0 = legacy), MEMATTR 0x888d88, TRANSTAB | 7
 *   6. WRITE_VALUE "zero" on JS1 (the T880's first job), then WRITE_VALUE
 *      "immediate 64" writing "STARBITE", both on every shader core
 *   7. stage 3: fragment clears (sg_clear below), first of a private
 *      64x64 buffer, then of a 256x256 square in the middle of the panel
 *   8. stage 4: the first draw, a tiler job + fragment job built offline by
 *      tools/gpu/starlte-g72-tri.c with Mesa (starlte_gpu_tri.h below)
 *   9. stage 5: if every stage passed, the GPU stays powered at 950 mV and
 *      takes over SweetFramebuffer's full-frame presents (sweetfb_gpu=1,
 *      starlte_gpu_present_* below); otherwise cores off, BUCK6 back to the
 *      value S-Boot left
 * The GPU memory is 352 KiB at 0x8f0000000, in bank 2 above XNU's 1 GiB
 * (0x880000000, tools/mkadt_starlte.py --bank2), mapped uncached on the
 * CPU (COHERENCY_FEATURES = 0: the GPU is not IO-coherent): page tables at
 * +0x0000, the panel's level-3 tables at +0x4000, data pages from
 * +0x10000 at GPU VA 0x02000000. The panel scanout (mkadt_starlte.py
 * FB_BASE 0xcc000000, 1440x2960, stride 5760) is mapped at GPU VA
 * 0x04000000 (both 2 MiB aligned). Stage 4's tiler heap is 16 MiB more at
 * 0x8f1000000, GPU VA 0x10000000, its 8 level-3 tables at +0x40000 (no
 * growable heap: nothing here handles GPU page faults). Stage 5's surface
 * slots: 4 x 12 MiB at GPU VA 0x20000000.., their level-3 tables at +0x48000
 * (12 MiB: iOS's 1242x2208 canvas at 5120 bytes a row is 11.3 MB).
 */
#define SG_MEM_PA       0x8f0000000ull
#define SG_MEM_BYTES    0x60000u
#define SG_VA           0x02000000ull   /* the data pages, from +SG_DATA_OFF */
#define SG_DATA_OFF     0x10000u
#define SG_DATA_PAGES   48u
#define SG_PANEL_L3_OFF 0x4000u
#define SG_FB_PA        0xcc000000ull
#define SG_FB_W         1440u
#define SG_FB_H         2960u
#define SG_FB_STRIDE    (SG_FB_W * 4u)
#define SG_PANEL_VA     0x04000000ull
#define SG_HEAP_PA      0x8f1000000ull
#define SG_HEAP_L3_OFF  0x40000u

#include "starlte_gpu_tri.h"
#define SG_BUCK6        0x2bu
#define SG_BUCK6_950MV  0x68u           /* 300 mV + 0x68 * 6.25 mV */
#define SG_PERFMAP_LEVELS_MV 24u        /* the APM's G3D table read by stargpu_mv= (sg_vdd_vsel) */

#define GPU_IRQ_CLEAR           0x024
#define GPU_COMMAND             0x030
#define GPU_FAULTSTATUS         0x03c
#define GPU_FAULTADDR_LO        0x040
#define SHADER_PWRON_LO         0x180
#define TILER_PWRON_LO          0x190
#define L2_PWRON_LO             0x1a0
#define SHADER_PWROFF_LO        0x1c0
#define TILER_PWROFF_LO         0x1d0
#define L2_PWROFF_LO            0x1e0
#define JOB_IRQ_RAWSTAT         0x1000
#define JOB_IRQ_CLEAR           0x1004
#define JS_BASE(n)              (0x1800u + (n) * 0x80u)
#define MMU_IRQ_RAWSTAT         0x2000
#define MMU_IRQ_CLEAR           0x2004
#define AS0                     0x2400
#define ASN(n)                  (0x2400u + (n) * 0x40u)

static vm_offset_t sg_mem;
/*
 * Stages 3 and 4 are self-tests: a green square and a magenta triangle drawn by the GPU. On a
 * normal boot they must not show: the panel holds the loader's splash. So the panel's GPU
 * mapping (SG_PANEL_VA) points at a scratch window (the last SG_SCRATCH_PAGES pages of stage 4's
 * tiler heap, which one triangle never reaches) while they run, and the result is logged to the
 * console as before. The real panel is mapped for them only with the boot-arg -v or
 * stargpu_selftest=1 (a developer looking at the picture). Cleared before stage 5 (the present).
 */
#define SG_SCRATCH_PAGES 256u
static bool sg_selftest_offscreen;
static bool
sg_selftest_visible(void)
{
	uint32_t v = 0;
	return PE_parse_boot_argn("-v", &v, sizeof(v)) || (PE_parse_boot_argn("stargpu_selftest", &v, sizeof(v)) && v);
}

static void
sg_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static bool
sg_power(uint32_t on, uint32_t ready, uint32_t mask, const char *name)
{
	sg_wr(sg_gpu, on, mask);
	uint32_t r = 0;
	unsigned us;
	for (us = 0; us < 20000; us += 10) {
		r = sg_rd(sg_gpu, ready);
		if ((r & mask) == mask) {
			break;
		}
		delay(10);
	}
	printf("STARLTE GPU: power %s mask=%#x ready=%#x after %u us\n", name, mask, r, us);
	return (r & mask) == mask;
}

static void
sg_cores_off(void)
{
	sg_wr(sg_gpu, TILER_PWROFF_LO, sg_rd(sg_gpu, TILER_READY_LO));
	sg_wr(sg_gpu, SHADER_PWROFF_LO, sg_rd(sg_gpu, SHADER_READY_LO));
	delay(100);
	sg_wr(sg_gpu, L2_PWROFF_LO, sg_rd(sg_gpu, L2_READY_LO));
	delay(100);
	printf("STARLTE GPU: cores off: ready shader=%#x tiler=%#x l2=%#x\n",
	    sg_rd(sg_gpu, SHADER_READY_LO), sg_rd(sg_gpu, TILER_READY_LO), sg_rd(sg_gpu, L2_READY_LO));
}

static bool
sg_soft_reset(void)
{
	sg_wr(sg_gpu, GPU_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, GPU_COMMAND, 1);                  /* SOFT_RESET */
	uint32_t raw = 0;
	unsigned us;
	for (us = 0; us < 10000; us += 10) {
		raw = sg_rd(sg_gpu, GPU_IRQ_RAWSTAT);
		if (raw & 0x100) {                      /* RESET_COMPLETED */
			break;
		}
		delay(10);
	}
	sg_wr(sg_gpu, GPU_IRQ_CLEAR, 0xffffffffu);
	printf("STARLTE GPU: soft reset %s after %u us (rawstat %#x), GPU_STATUS=%#x\n",
	    (raw & 0x100) ? "done" : "TIMEOUT", us, raw, sg_rd(sg_gpu, GPU_STATUS));
	return raw & 0x100;
}

/* Page tables: SG_DATA_PAGES pages from +SG_DATA_OFF at GPU VA SG_VA, the
 * panel at SG_PANEL_VA (9 level-3 tables of 2 MiB). */
static void
sg_tables(void)
{
	volatile uint64_t *q = (volatile uint64_t *)sg_mem;
	for (unsigned i = 0; i < SG_MEM_BYTES / 8; i++) {
		q[i] = 0;
	}
	volatile uint64_t *l0 = (volatile uint64_t *)sg_mem;
	volatile uint64_t *l1 = (volatile uint64_t *)(sg_mem + 0x1000);
	volatile uint64_t *l2 = (volatile uint64_t *)(sg_mem + 0x2000);
	volatile uint64_t *l3 = (volatile uint64_t *)(sg_mem + 0x3000);
	l0[0] = (SG_MEM_PA + 0x1000) | 3;
	l1[0] = (SG_MEM_PA + 0x2000) | 3;
	l2[(SG_VA >> 21) & 0x1ff] = (SG_MEM_PA + 0x3000) | 3;
	for (unsigned i = 0; i < SG_DATA_PAGES; i++) {
		/* Mali-LPAE leaf: read/write, outer shareable, MEMATTR index 0. */
		l3[i] = (SG_MEM_PA + SG_DATA_OFF + i * 0x1000) | 0x2c1;
	}
	unsigned pages = (SG_FB_STRIDE * SG_FB_H + 0xfff) / 0x1000;
	for (unsigned t = 0; t * 512 < pages; t++) {
		uint32_t table = SG_PANEL_L3_OFF + t * 0x1000;
		volatile uint64_t *pl3 = (volatile uint64_t *)(sg_mem + table);
		l2[((SG_PANEL_VA >> 21) & 0x1ff) + t] = (SG_MEM_PA + table) | 3;
		for (unsigned i = 0; i < 512 && t * 512 + i < pages; i++) {
			uint64_t pn = (uint64_t)(t * 512 + i);
			pl3[i] = (sg_selftest_offscreen ?
			    SG_HEAP_PA + SG_TRI_HEAP_BYTES - SG_SCRATCH_PAGES * 0x1000ull + (pn % SG_SCRATCH_PAGES) * 0x1000ull :
			    SG_FB_PA + pn * 0x1000) | 0x2c1;
		}
	}
	for (unsigned t = 0; t * 512 < SG_TRI_HEAP_BYTES / 0x1000; t++) {
		uint32_t table = SG_HEAP_L3_OFF + t * 0x1000;
		volatile uint64_t *hl3 = (volatile uint64_t *)(sg_mem + table);
		l2[((SG_TRI_HEAP_VA >> 21) & 0x1ff) + t] = (SG_MEM_PA + table) | 3;
		for (unsigned i = 0; i < 512; i++) {
			hl3[i] = (SG_HEAP_PA + (uint64_t)(t * 512 + i) * 0x1000) | 0x2c1;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
sg_mmu_setup(void)
{
	uint64_t transtab = SG_MEM_PA | 0x7;            /* ADRMODE_TABLE | READ_INNER */
	printf("STARLTE GPU: AS0 before: TRANSCFG=%#x STATUS=%#x\n",
	    sg_rd(sg_gpu, AS0 + 0x30), sg_rd(sg_gpu, AS0 + 0x28));
	sg_wr(sg_gpu, AS0 + 0x00, (uint32_t)transtab);
	sg_wr(sg_gpu, AS0 + 0x04, (uint32_t)(transtab >> 32));
	sg_wr(sg_gpu, AS0 + 0x08, 0x888d88);            /* MEMATTR */
	sg_wr(sg_gpu, AS0 + 0x0c, 0);
	sg_wr(sg_gpu, AS0 + 0x30, 0);                   /* TRANSCFG: legacy (LPAE) */
	sg_wr(sg_gpu, AS0 + 0x34, 0);
	sg_wr(sg_gpu, AS0 + 0x18, 1);                   /* AS_COMMAND_UPDATE */
	for (unsigned i = 0; i < 10000 && (sg_rd(sg_gpu, AS0 + 0x28) & 1); i++) {
		delay(10);
	}
	if (sg_rd(sg_gpu, AS0 + 0x28) & 1) {
		printf("STARLTE GPU: AS0 update timeout\n");
		return false;
	}
	return true;
}

/* Log only failed jobs (the per-frame GPU present). */
static bool sg_run_quiet;
/* Address space and poll bound (x 10 us) of the jobs sg_run() starts: AS0
 * and 200 ms for the kernel's own jobs, AS1 and longer for apps' (stage 6). */
static unsigned sg_run_as;
static unsigned sg_run_polls = 20000;

/* an app chain may still be on the GPU (async submits, stage 6): finish it first. */
static bool sgu_busy;
static int sgu_retire_locked(bool block);

/* Start the chain at GPU VA job_va on slot js, wait (bounded), log. */
static bool
sg_run(unsigned js, uint64_t job_va, uint32_t affinity, const char *what)
{
	if (sgu_busy) {
		(void)sgu_retire_locked(true);
	}
	uint32_t slot = JS_BASE(js);
	sg_wr(sg_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, slot + 0x40, (uint32_t)job_va);           /* HEAD_NEXT */
	sg_wr(sg_gpu, slot + 0x44, (uint32_t)(job_va >> 32));
	sg_wr(sg_gpu, slot + 0x50, affinity);                   /* AFFINITY_NEXT */
	sg_wr(sg_gpu, slot + 0x54, 0);
	/* AS sg_run_as, flush clean+invalidate at start and end, priority 8 */
	sg_wr(sg_gpu, slot + 0x58, (8u << 16) | (3u << 8) | (3u << 12) | sg_run_as);
	uint64_t t0 = mach_absolute_time();
	sg_wr(sg_gpu, slot + 0x60, 1);                          /* COMMAND_NEXT START */

	uint32_t jirq = 0, mirq = 0, girq = 0;
	for (unsigned i = 0; i < sg_run_polls; i++) {
		jirq = sg_rd(sg_gpu, JOB_IRQ_RAWSTAT);
		mirq = sg_rd(sg_gpu, MMU_IRQ_RAWSTAT);
		girq = sg_rd(sg_gpu, GPU_IRQ_RAWSTAT);
		if ((jirq & ((1u << js) | (1u << (js + 16)))) || mirq || (girq & 0x81)) {
			break;
		}
		delay(10);
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	/* The job header, for the log: only the kernel's own jobs (AS0) are
	 * mapped here; an app's job header is read back by the app. */
	static const uint32_t no_hdr[4];
	volatile const uint32_t *hdr = sg_run_as == 0 ?
	    (volatile const uint32_t *)(sg_mem + SG_DATA_OFF + (job_va - SG_VA)) : no_hdr;
	bool ok = (jirq & (1u << js)) && !(jirq & (1u << (js + 16))) && !mirq && !(girq & 0x81);
	if (!ok || !sg_run_quiet) {
		printf("STARLTE GPU: %s: %s in %llu us: irq=%#x mmu=%#x gpu=%#x js_status=%#x "
		    "as_fault=%#x@%#x exception=%#x fault=%#x:%#x gpu_fault=%#x@%#x\n", what,
		    ok ? "done" : "FAILED", ns / 1000, jirq, mirq, girq,
		    sg_rd(sg_gpu, slot + 0x24), sg_rd(sg_gpu, ASN(sg_run_as) + 0x1c),
		    sg_rd(sg_gpu, ASN(sg_run_as) + 0x20),
		    hdr[0], hdr[3], hdr[2], sg_rd(sg_gpu, GPU_FAULTSTATUS), sg_rd(sg_gpu, GPU_FAULTADDR_LO));
	}
	sg_wr(sg_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	return ok;
}

/*
 * One WRITE_VALUE job at data offset job_off (Job Header, 32 bytes, then
 * the payload: address, type, immediate; Mesa genxml v6), writing to
 * out_off. Types: 3 = zero, 7 = immediate 64.
 */
static bool
sg_write_value(uint32_t job_off, uint32_t out_off, uint32_t type, uint64_t value,
    uint64_t expect, uint32_t affinity, const char *what)
{
	vm_offset_t d = sg_mem + SG_DATA_OFF;
	volatile uint8_t *job = (volatile uint8_t *)(d + job_off);
	for (unsigned i = 0; i < 64; i++) {
		job[i] = 0;
	}
	job[16] = 1 | (2 << 1);                         /* 64-bit, WRITE_VALUE */
	*(volatile uint16_t *)(job + 18) = 1;           /* index */
	*(volatile uint64_t *)(job + 32) = SG_VA + out_off;
	*(volatile uint32_t *)(job + 40) = type;
	*(volatile uint64_t *)(job + 48) = value;
	volatile uint64_t *out = (volatile uint64_t *)(d + out_off);
	*out = 0xa5a5a5a55a5a5a5aull;
	__asm__ volatile ("dsb sy" ::: "memory");
	bool ok = sg_run(1, SG_VA + job_off, affinity, what) && *out == expect;
	printf("STARLTE GPU: %s: output=%#llx (want %#llx) -> %s\n", what, *out, expect,
	    ok ? "THE MALI-G72 RAN A JOB" : "failed");
	return ok;
}

/*
 * Stage 3: a fragment job that only clears (Mesa genxml v6.xml and
 * pan_desc.c, GENX(pan_emit_fbd) for PAN_ARCH 6). No draws, so no tiler job:
 * Mesa then leaves the framebuffer's tiler pointer 0; with_tiler instead
 * points it at a Tiler Context + Tiler Heap as Mesa's jm_emit_tiler_desc()
 * builds for batches with draws (the fallback if a null tiler faults).
 * Data offsets: fragment job +0x400, Framebuffer +0x1000 (Parameters 64 B,
 * Padding 64 B) with one Render Target at +0x1080, sample positions
 * +0x1200, Tiler Heap +0x1400, Tiler Context +0x1440, heap +0x10000.
 * One 16x16 tile (256 px, the v6 maximum) of RGBA8 = 1 KiB of tile buffer.
 */
#define SG_FRAG_OFF     0x0400u
#define SG_FBD_OFF      0x1000u
#define SG_SAMPLES_OFF  0x1200u
#define SG_HEAPD_OFF    0x1400u
#define SG_TILER_OFF    0x1440u
#define SG_PIX_OFF      0x2000u         /* private 64x64 RGBA8, 16 KiB */
#define SG_HEAP_OFF     0x10000u
#define SG_HEAP_BYTES   0x20000u

static void
sg_put32(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(sg_mem + SG_DATA_OFF + off) = v;
}

static void
sg_put64(uint32_t off, uint64_t v)
{
	*(volatile uint64_t *)(sg_mem + SG_DATA_OFF + off) = v;
}

static bool
sg_clear(uint64_t pixels_va, uint32_t w, uint32_t h, uint32_t stride, uint32_t color,
    bool with_tiler, uint32_t affinity, const char *what)
{
	for (uint32_t off = SG_FRAG_OFF; off < SG_FRAG_OFF + 64; off += 4) {
		sg_put32(off, 0);
	}
	for (uint32_t off = SG_FBD_OFF; off < SG_PIX_OFF; off += 4) {
		sg_put32(off, 0);
	}
	/* Sample positions, single-sampled (pan_samples.c): sample 0 and the
	 * origin at the pixel centre, (0 + 8) * 16 = 128 in 1/256 pixel. */
	sg_put32(SG_SAMPLES_OFF + 0 * 4, 128u | 128u << 16);
	sg_put32(SG_SAMPLES_OFF + 32 * 4, 128u | 128u << 16);

	uint64_t tiler = 0;
	if (with_tiler) {
		/* Tiler Heap: size, base, bottom, top. */
		sg_put32(SG_HEAPD_OFF + 4, SG_HEAP_BYTES);
		sg_put64(SG_HEAPD_OFF + 8, SG_VA + SG_HEAP_OFF);
		sg_put64(SG_HEAPD_OFF + 16, SG_VA + SG_HEAP_OFF);
		sg_put64(SG_HEAPD_OFF + 24, SG_VA + SG_HEAP_OFF + SG_HEAP_BYTES);
		/* Tiler Context: hierarchy mask 0xff (8 levels, TILER_FEATURES
		 * 0x809; pan_select_tiler_hierarchy_mask), single-sampled, FB size,
		 * heap. */
		sg_put32(SG_TILER_OFF + 8, 0xff);
		sg_put32(SG_TILER_OFF + 12, (w - 1) | (h - 1) << 16);
		sg_put64(SG_TILER_OFF + 24, SG_VA + SG_HEAPD_OFF);
		tiler = SG_VA + SG_TILER_OFF;
	}

	/* Framebuffer Parameters. Pre/post frame shaders never (word 0). */
	sg_put64(SG_FBD_OFF + 16, SG_VA + SG_SAMPLES_OFF);
	sg_put32(SG_FBD_OFF + 32, (w - 1) | (h - 1) << 16);    /* width, height */
	sg_put32(SG_FBD_OFF + 36, 0);                           /* bound min */
	sg_put32(SG_FBD_OFF + 40, (w - 1) | (h - 1) << 16);    /* bound max */
	/* 1 sample, single pattern, tie-break MINUS_180_IN_0_OUT (2), tile
	 * 256 px (log2 8), 1 render target, colour buffer 1 KiB (>> 10). */
	sg_put32(SG_FBD_OFF + 44, 2u << 6 | 8u << 9 | 1u << 24);
	sg_put32(SG_FBD_OFF + 48, 1u << 16);                    /* Z internal D24 */
	sg_put64(SG_FBD_OFF + 56, tiler);

	/* Render Target: internal R8G8B8A8; write enable, writeback R8G8B8A8
	 * (19), linear (2), dithering, swizzle RGBA (0x688), clean pixel
	 * write; base, row stride; clear colour 0. */
	uint32_t rt = SG_FBD_OFF + 128;
	sg_put32(rt + 0, 1u << 26);
	sg_put32(rt + 4, 1u | 19u << 3 | 2u << 10 | 1u << 15 | 0x688u << 16 | 1u << 31);
	sg_put64(rt + 32, pixels_va);
	sg_put32(rt + 40, stride);
	sg_put32(rt + 48, color);

	/* Fragment job: header (64-bit, type 9, index 1), bounds in 16x16
	 * tiles, framebuffer pointer tagged MFBD (bit 0), 1 render target. */
	sg_put32(SG_FRAG_OFF + 16, 1u | 9u << 1 | 1u << 16);
	sg_put32(SG_FRAG_OFF + 32, 0);
	sg_put32(SG_FRAG_OFF + 36, ((w - 1) >> 4) | ((h - 1) >> 4) << 16);
	sg_put64(SG_FRAG_OFF + 40, (SG_VA + SG_FBD_OFF) | 1);
	__asm__ volatile ("dsb sy" ::: "memory");
	return sg_run(0, SG_VA + SG_FRAG_OFF, affinity, what);
}

/* Reset, power everything on, fresh page tables, AS0. */
static bool
sg_gpu_up(uint32_t shaders)
{
	if (!sg_soft_reset()) {
		return false;
	}
	bool on = sg_power(L2_PWRON_LO, L2_READY_LO, sg_rd(sg_gpu, L2_PRESENT_LO), "L2") &&
	    sg_power(SHADER_PWRON_LO, SHADER_READY_LO, shaders, "shader cores") &&
	    sg_power(TILER_PWRON_LO, TILER_READY_LO, sg_rd(sg_gpu, TILER_PRESENT_LO), "tiler");
	printf("STARLTE GPU: GPU_STATUS=%#x rawstat=%#x after power-up\n",
	    sg_rd(sg_gpu, GPU_STATUS), sg_rd(sg_gpu, GPU_IRQ_RAWSTAT));
	if (!on) {
		return false;
	}
	sg_tables();
	return sg_mmu_setup();
}

#define SG_GREEN        0xff00ff00u     /* RGBA8 and BGRA8 alike */
#define SG_SQ           256u
#define SG_SQ_X         592u            /* (1440 - 256) / 2, 16-pixel aligned */
#define SG_SQ_Y         1344u           /* about (2960 - 256) / 2, 16-aligned */

static void
sg_stage3(uint32_t shaders)
{
	/* Private 64x64 buffer, filled with a marker first. */
	volatile uint32_t *pix = (volatile uint32_t *)(sg_mem + SG_DATA_OFF + SG_PIX_OFF);
	bool with_tiler = false, ok = false;
	for (unsigned attempt = 0; attempt < 2 && !ok; attempt++) {
		with_tiler = attempt == 1;
		if (attempt && !sg_gpu_up(shaders)) {
			return;
		}
		for (unsigned i = 0; i < 64 * 64; i++) {
			pix[i] = 0x12345678u;
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		bool ran = sg_clear(SG_VA + SG_PIX_OFF, 64, 64, 64 * 4, SG_GREEN, with_tiler, shaders,
		    with_tiler ? "FRAGMENT clear 64x64 (tiler context)" : "FRAGMENT clear 64x64 (no tiler)");
		unsigned good = 0;
		for (unsigned i = 0; i < 64 * 64; i++) {
			good += pix[i] == SG_GREEN;
		}
		ok = ran && good == 64 * 64;
		printf("STARLTE GPU: private clear: %u of 4096 pixels green, first %#x last %#x -> %s\n",
		    good, pix[0], pix[64 * 64 - 1], ok ? "THE MALI-G72 CLEARED A BUFFER" : "failed");
	}
	if (!ok) {
		printf("STARLTE GPU: stage 3 private clear did not pass; panel left alone\n");
		return;
	}
	/* The panel: a 256x256 green square in the middle, judged by the job
	 * alone. The CPU no longer reads it back: iOS draws there too by now (8
	 * cores), and every mapping of it cost the small I/O mapping space for
	 * good (ml_io_map entries are permanent; ml_io_unmap panics). */
	uint64_t va = SG_PANEL_VA + (uint64_t)SG_SQ_Y * SG_FB_STRIDE + SG_SQ_X * 4u;
	bool ok3 = sg_clear(va, SG_SQ, SG_SQ, SG_FB_STRIDE, SG_GREEN, with_tiler, shaders,
	    "FRAGMENT clear panel 256x256");
	printf("STARLTE GPU: stage 3 %s\n", ok3 ? "PASSED" : "did not pass");
}

/*
 * Stage 4: one magenta triangle on a dark grey 512x512 square in the middle
 * of the panel. The blob (tiler job, fragment job, framebuffer, tiler
 * context/heap descriptors, renderer state + blend, viewport, positions,
 * and the fragment shader from Mesa's Bifrost compiler) is position
 * dependent: it goes to data offset 0x8000 = GPU VA SG_TRI_BLOB_VA. The
 * tiler job bins the triangle (JS1), then the fragment job clears and
 * shades the tiles (JS0), as Panfrost submits them.
 */
static bool
sg_stage4(uint32_t shaders)
{
	uint32_t base = (uint32_t)(SG_TRI_BLOB_VA - SG_VA);
	for (unsigned i = 0; i < SG_TRI_BLOB_WORDS; i++) {
		sg_put32(base + i * 4, sg_tri_blob[i]);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	bool tiled = sg_run(1, SG_TRI_BLOB_VA + SG_TRI_TILER_JOB, shaders, "TILER triangle");
	bool shaded = tiled && sg_run(0, SG_TRI_BLOB_VA + SG_TRI_FRAG_JOB, shaders,
	    "FRAGMENT triangle 512x512");

	/* Judged by the jobs alone, like stage 3's panel square (no CPU
	 * mapping of the panel, see there). */
	bool ok = shaded;
	printf("STARLTE GPU: stage 4 %s\n", ok ? "PASSED" : "did not pass");
	return ok;
}

/*
 * Stage 5: the GPU present, as the S7's herolte_gpu_present_* (patch 0303
 * points SweetFramebuffer's gpuPresent() here on STARLTE). iOS's canvas
 * (SG_PRES_CANVAS_W x _H, the ADT canvas / sweetfb_lw,lh) is a texture on
 * a quad at full panel height between black bars, bilinear, on all 18
 * cores; the blob (tools/gpu/starlte-g72-tri.c) is copied fresh for every
 * frame (the GPU writes back job headers and tiler state) and only the
 * texture's surface pointer and strides are patched. iOS surfaces get GPU
 * VAs in 12 MiB slots (6 level-3 tables each); a slot is keyed by surface
 * id and first page, a remapped slot takes a fresh VA and the MMU's page
 * table caches are flushed. Called only from SweetFramebuffer's present(),
 * which its vsync timer serializes, and only after sgp_ready is set.
 */
#define SGP_SLOTS       4u
#define SGP_SLOT_TABLES 6u
#define SGP_SLOT_PAGES  (SGP_SLOT_TABLES * 512u)
#define SGP_L3_OFF      0x48000u
#define SGP_VA_BASE     0x20000000ull
#define SGP_VA_END      0x40000000ull   /* the one level-2 table covers 1 GiB */

struct sgp_slot {
	uint32_t        id;
	uint64_t        first_pa;
	uint64_t        va;
};
static struct sgp_slot sgp_slots[SGP_SLOTS];
static unsigned sgp_victim;
/* the slots surfaces may take: SGP_SLOTS, or 2 once the DPP's buffers have the last two slots' tables (sweetfb_dpp) */
static unsigned sgp_usable = SGP_SLOTS;
static uint64_t sgp_next_va = SGP_VA_BASE;
static uint32_t sgp_shaders;
static volatile bool sgp_ready;
static uint64_t sgp_frames, sgp_ns_sum, sgp_ns_max;
/* One user of the job slots at a time: the present (vsync work loop) and
 * apps' submits (stage 6, StarbiteMali.cpp). */
static LCK_GRP_DECLARE(sg_lck_grp, "starlte_gpu");
static LCK_MTX_DECLARE(sg_lock, &sg_lck_grp);

static bool
sgp_as_idle(void)
{
	for (unsigned i = 0; i < 10000 && (sg_rd(sg_gpu, AS0 + 0x28) & 1); i++) {
		delay(1);
	}
	return !(sg_rd(sg_gpu, AS0 + 0x28) & 1);
}

/* Lock a VA range and flush the MMU's page table caches for it (kbase's
 * mmu_hw_do_operation(): LOCKADDR, LOCK, FLUSH_PT, which also unlocks). */
static bool
sgp_mmu_flush(uint64_t va, unsigned log2_size)
{
	uint64_t lock = (va & ~((1ull << log2_size) - 1)) | (log2_size - 1);
	if (!sgp_as_idle()) {
		return false;
	}
	sg_wr(sg_gpu, AS0 + 0x10, (uint32_t)lock);              /* AS_LOCKADDR */
	sg_wr(sg_gpu, AS0 + 0x14, (uint32_t)(lock >> 32));
	sg_wr(sg_gpu, AS0 + 0x18, 2);                           /* LOCK */
	if (!sgp_as_idle()) {
		return false;
	}
	sg_wr(sg_gpu, AS0 + 0x18, 4);                           /* FLUSH_PT */
	return sgp_as_idle();
}

int
starlte_gpu_present_ready(void)
{
	return sgp_ready;
}

/* Is the surface (id, first page) mapped? Returns its slot or -1. */
int
starlte_gpu_present_slot(uint32_t id, uint64_t first_pa)
{
	if (!sgp_ready) {
		return -1;
	}
	for (unsigned i = 0; i < sgp_usable; i++) {
		if (sgp_slots[i].id == id && sgp_slots[i].first_pa == first_pa && id != 0) {
			return (int)i;
		}
	}
	return -1;
}

/* Map n 4 KiB pages of a surface into a slot (round robin); slot or -1. */
int
starlte_gpu_present_map(uint32_t id, const uint64_t *pages, unsigned n)
{
	if (!sgp_ready || n == 0 || n > SGP_SLOT_PAGES) {
		return -1;
	}
	if (sgp_victim >= sgp_usable) {
		sgp_victim = 0;
	}
	unsigned s = sgp_victim;
	sgp_victim = (sgp_victim + 1) % sgp_usable;
	if (sgp_next_va + SGP_SLOT_PAGES * 0x1000ull > SGP_VA_END) {
		sgp_next_va = SGP_VA_BASE;
	}
	uint64_t old_va = sgp_slots[s].va, va = sgp_next_va;
	sgp_next_va += SGP_SLOT_PAGES * 0x1000ull;
	volatile uint64_t *l2 = (volatile uint64_t *)(sg_mem + 0x2000);
	if (old_va) {
		for (unsigned t = 0; t < SGP_SLOT_TABLES; t++) {
			l2[((old_va >> 21) & 0x1ff) + t] = 0;
		}
	}
	for (unsigned t = 0; t < SGP_SLOT_TABLES; t++) {
		uint32_t table = SGP_L3_OFF + (s * SGP_SLOT_TABLES + t) * 0x1000;
		volatile uint64_t *l3 = (volatile uint64_t *)(sg_mem + table);
		for (unsigned i = 0; i < 512; i++) {
			unsigned p = t * 512 + i;
			l3[i] = p < n ? (pages[p] | 0x2c1) : 0;
		}
		l2[((va >> 21) & 0x1ff) + t] = (SG_MEM_PA + table) | 3;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!sgp_mmu_flush(SGP_VA_BASE, 30)) {
		printf("STARLTE GPU PRESENT: MMU flush timeout\n");
	}
	sgp_slots[s].id = id;
	sgp_slots[s].first_pa = pages[0];
	sgp_slots[s].va = va;
	printf("STARLTE GPU PRESENT: surface %u (%u pages, pa %#llx) in slot %u at VA %#llx\n",
	    id, n, pages[0], s, va);
	return (int)s;
}

/*
 * Draw the w x h canvas at byte offset off (row stride bytes) of the
 * surface in slot s to the panel. The caller has cleaned it to the point of
 * coherency. False: the caller falls back to the CPU copy; after a GPU
 * fault the present path switches itself off.
 */
/* The bits of a float that holds a whole number below 2^24 (no floating point in here). */
static uint32_t
sgp_float_bits(uint32_t v)
{
	if (v == 0) {
		return 0;
	}
	unsigned top = 31 - (unsigned)__builtin_clz(v);
	return ((127u + top) << 23) | ((v << (23 - top)) & 0x7fffffu);
}

/*
 * The blob (tools/ios27/gpu/starlte-g72-tri.c) was generated for one canvas, SG_PRES_CANVAS_W x _H (828 x 1792). Three of
 * its parts say so and nothing else does: the quad's four corners on the panel (0x500: x y 0 1 each, panel pixels), the
 * texel coordinates at those corners (0x540: 0 or the canvas' width, 0 or its height), and the texture descriptor's second
 * word (0x644: width - 1, height - 1 << 16). For another canvas (boot-args sweetfb_lw, sweetfb_lh: a display in the
 * panel's own shape, 828 x 1702, fills it) they are written here, laid out as the generator does it: the canvas keeps its
 * shape, at the panel's full height between bars at the sides, or at its full width between bars above and below.
 */
#define SGP_BLOB_POS    0x500u
#define SGP_BLOB_TC     0x540u
#define SGP_BLOB_TEX_WH 0x644u
#define SGP_PANEL_W     1440u
#define SGP_PANEL_H     2960u

static void
sgp_canvas_locked(uint32_t base, uint32_t w, uint32_t h)
{
	uint32_t x0 = 0, x1 = SGP_PANEL_W, y0 = 0, y1 = SGP_PANEL_H;
	if ((uint64_t)w * SGP_PANEL_H <= (uint64_t)SGP_PANEL_W * h) {
		uint32_t out_w = (uint32_t)((uint64_t)w * SGP_PANEL_H / h);
		x0 = (SGP_PANEL_W - out_w) / 2;
		x1 = x0 + out_w;
	} else {
		uint32_t out_h = (uint32_t)((uint64_t)h * SGP_PANEL_W / w);
		y0 = (SGP_PANEL_H - out_h) / 2;
		y1 = y0 + out_h;
	}
	const uint32_t px[4] = { x0, x1, x0, x1 }, py[4] = { y0, y0, y1, y1 };
	const uint32_t tx[4] = { 0, w, 0, w }, ty[4] = { 0, 0, h, h };
	for (unsigned i = 0; i < 4; i++) {
		sg_put32(base + SGP_BLOB_POS + i * 16 + 0, sgp_float_bits(px[i]));
		sg_put32(base + SGP_BLOB_POS + i * 16 + 4, sgp_float_bits(py[i]));
		sg_put32(base + SGP_BLOB_TC + i * 16 + 0, sgp_float_bits(tx[i]));
		sg_put32(base + SGP_BLOB_TC + i * 16 + 4, sgp_float_bits(ty[i]));
	}
	sg_put32(base + SGP_BLOB_TEX_WH, ((h - 1) << 16) | (w - 1));
}

bool
starlte_gpu_present_draw(int s, uint32_t off, uint32_t stride, uint32_t w, uint32_t h)
{
	if (!sgp_ready || s < 0 || s >= (int)sgp_usable || w == 0 || h == 0 || w > 4096 || h > 4096 || stride < w * 4 ||
	    (uint64_t)stride * h > (uint64_t)SGP_SLOT_PAGES * 4096) {
		return false;
	}
	lck_mtx_lock(&sg_lock);
	uint32_t base = (uint32_t)(SG_PRES_BLOB_VA - SG_VA);
	for (unsigned i = 0; i < SG_PRES_BLOB_WORDS; i++) {
		sg_put32(base + i * 4, sg_pres_blob[i]);
	}
	if (w != SG_PRES_CANVAS_W || h != SG_PRES_CANVAS_H) {
		sgp_canvas_locked(base, w, h);
	}
	sg_put64(base + SG_PRES_SURFACE + 0, sgp_slots[s].va + off);
	sg_put32(base + SG_PRES_SURFACE + 8, stride);
	sg_put32(base + SG_PRES_SURFACE + 12, stride * h);
	__asm__ volatile ("dsb sy" ::: "memory");

	uint64_t t0 = mach_absolute_time();
	sg_run_quiet = true;
	bool ok = sg_run(1, SG_PRES_BLOB_VA + SG_PRES_TILER_JOB, sgp_shaders, "PRESENT tiler") &&
	    sg_run(0, SG_PRES_BLOB_VA + SG_PRES_FRAG_JOB, sgp_shaders, "PRESENT fragment");
	sg_run_quiet = false;
	lck_mtx_unlock(&sg_lock);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	sgp_frames++;
	sgp_ns_sum += ns;
	if (ns > sgp_ns_max) {
		sgp_ns_max = ns;
	}
	if (sgp_frames <= 3 || !ok) {
		printf("STARLTE GPU PRESENT: frame %llu %ux%u stride %u slot %d: %llu us -> %s\n",
		    sgp_frames, w, h, stride, s, ns / 1000, ok ? "ok" : "FAILED, back to the CPU copy");
	} else if (sgp_frames % 600 == 0) {
		printf("STARLTE GPU PRESENT: %llu frames, average %llu us, max %llu us\n",
		    sgp_frames, sgp_ns_sum / 600 / 1000, sgp_ns_max / 1000);
		sgp_ns_sum = sgp_ns_max = 0;
	}
	if (!ok) {
		sgp_ready = false;
	}
	return ok;
}

/*
 * sweetfb_dpp (iokit/Kernel/arm/SweetFramebuffer.cpp; ON by default on the S9 since 18 Dec 2026, sweetfb_dpp=0 the
 * way back): the present without the
 * scaling. The frame is copied one pixel for one into a buffer of the display's carve-out (bsd/dev/hakios.exynos_dpu.c,
 * hakios_scanout_memory()) and the DPU's VGF0 scales that buffer to the panel. The copy is the present blob of
 * starlte_gpu_tri.h retargeted: the same tiler and fragment jobs, the same shader (one bilinear texel fetch at the
 * pixel's centre, which at one texel a pixel is that texel), with nine words of it rewritten for a render target of
 * the frame's own size. The words, read from the blob as built (tools/ios27/gpu/starlte-g72-tri.c, Mesa's v6 genxml
 * packs; offsets from the blob's start):
 *   0x124  the fragment job's bounds, in 16-pixel tiles: (h - 1) >> 4 << 16 | (w - 1) >> 4    (the panel's: 0x00b80059)
 *   0x220  the framebuffer's width - 1 and height - 1, (h - 1) << 16 | (w - 1)                 (0x0b8f059f)
 *   0x228  its bound max x and y, the same                                                      (0x0b8f059f)
 *   0x2a0  the render target's base (64 bits)                                                   (0x04000000, the panel)
 *   0x2a8  the render target's row stride in bytes                                              (5760)
 *   0x30c  the tiler context's framebuffer width - 1 and height - 1                             (0x0b8f059f)
 *   0x49c  the viewport's scissor max x and y                                                   (0x0b8f059f)
 * and the quad (0x500) and its texel coordinates (0x540) at the frame's own corners, the texture's size (0x644) as
 * sgp_canvas_locked() writes it. The tiler's hierarchy mask (0x308, 0xff) is what Mesa's
 * pan_select_tiler_hierarchy_mask() gives for both sizes (the larger side in 16-pixel bins: 185 and 107, eight levels
 * either way). Each word is checked to hold the panel's value before it is rewritten: a blob of another layout is
 * refused, and the caller falls back to the scaled present.
 *
 * The buffers are mapped once into AS0 at SGP_SCAN_VA with the level-3 tables of the last two surface slots (24 MiB;
 * the surfaces keep the first two slots from then on).
 */
#define SGP_SCAN_VA             0x18000000ull   /* AS0: free between the tiler heap (0x10000000, 16 MiB) and the slots */
#define SGP_SCAN_TABLES         (2u * SGP_SLOT_TABLES)
#define SGP_BLOB_FRAG_BOUNDS    0x124u
#define SGP_BLOB_FB_SIZE        0x220u
#define SGP_BLOB_FB_BOUND       0x228u
#define SGP_BLOB_RT_BASE        0x2a0u
#define SGP_BLOB_RT_STRIDE      0x2a8u
#define SGP_BLOB_TILER_SIZE     0x30cu
#define SGP_BLOB_SCISSOR_MAX    0x49cu
static uint64_t sgp_scan_bytes;                 /* mapped at SGP_SCAN_VA, 0 none */
static uint64_t sgp_copy_frames, sgp_copy_ns_sum, sgp_copy_ns_max, sgp_copy_window;

/* The DPP's buffers [pa, pa + bytes) at SGP_SCAN_VA, once. 0, or -1 (nothing changed). The vsync thread only. */
int
starlte_gpu_present_scan_map(uint64_t pa, uint64_t bytes)
{
	unsigned pages = (unsigned)((bytes + 0xfff) / 0x1000);

	if (!sgp_ready || (pa & 0xfff) || bytes == 0 || pages > SGP_SCAN_TABLES * 512u || sgp_scan_bytes != 0) {
		return sgp_scan_bytes != 0 && sgp_scan_bytes >= bytes ? 0 : -1;
	}
	volatile uint64_t *l2 = (volatile uint64_t *)(sg_mem + 0x2000);
	/* the last two slots given up: their surfaces' entries out of the level-2 table, their tables ours */
	for (unsigned s = 2; s < SGP_SLOTS; s++) {
		if (sgp_slots[s].va) {
			for (unsigned t = 0; t < SGP_SLOT_TABLES; t++) {
				l2[((sgp_slots[s].va >> 21) & 0x1ff) + t] = 0;
			}
		}
		sgp_slots[s].id = 0;
		sgp_slots[s].first_pa = 0;
		sgp_slots[s].va = 0;
	}
	sgp_usable = 2;
	for (unsigned t = 0; t * 512 < pages; t++) {
		uint32_t table = SGP_L3_OFF + (2 * SGP_SLOT_TABLES + t) * 0x1000;
		volatile uint64_t *l3 = (volatile uint64_t *)(sg_mem + table);
		for (unsigned i = 0; i < 512; i++) {
			unsigned p = t * 512 + i;
			l3[i] = p < pages ? ((pa + (uint64_t)p * 0x1000) | 0x2c1) : 0;
		}
		l2[((SGP_SCAN_VA >> 21) & 0x1ff) + t] = (SG_MEM_PA + table) | 3;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!sgp_mmu_flush(0, 30)) {
		printf("STARLTE GPU PRESENT: MMU flush timeout (the DPP's buffers)\n");
	}
	sgp_scan_bytes = bytes;
	printf("STARLTE GPU PRESENT: dpp: %u pages at %#llx mapped at VA %#llx; surfaces keep slots 0 and 1\n", pages, pa,
	    SGP_SCAN_VA);
	return 0;
}

/* The fresh blob with its texture at `src_va` (stride, w x h), and run. sg_lock held by the caller. */
static bool
sgp_run_locked(uint32_t base, uint64_t src_va, uint32_t stride, uint32_t h, uint64_t *ns_out)
{
	sg_put64(base + SG_PRES_SURFACE + 0, src_va);
	sg_put32(base + SG_PRES_SURFACE + 8, stride);
	sg_put32(base + SG_PRES_SURFACE + 12, stride * h);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint64_t t0 = mach_absolute_time();
	sg_run_quiet = true;
	bool ok = sg_run(1, SG_PRES_BLOB_VA + SG_PRES_TILER_JOB, sgp_shaders, "PRESENT tiler") &&
	    sg_run(0, SG_PRES_BLOB_VA + SG_PRES_FRAG_JOB, sgp_shaders, "PRESENT fragment");
	sg_run_quiet = false;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, ns_out);
	return ok;
}

static uint32_t
sgp_get32(uint32_t base, uint32_t off)
{
	return *(volatile uint32_t *)(sg_mem + SG_DATA_OFF + base + off);
}

/*
 * The frame (slot s, byte offset off, stride, w x h) copied one for one into the DPP's buffer at dst_off of the mapped
 * buffers (dst_stride a row). The time is measured as starlte_gpu_present_draw() measures its own (the two jobs).
 * False: not copied (the caller falls back to the scaled present); a GPU fault here does not switch the GPU present off.
 */
bool
starlte_gpu_present_copy(int s, uint32_t off, uint32_t stride, uint32_t w, uint32_t h, uint64_t dst_off,
    uint32_t dst_stride)
{
	static bool said_layout;

	if (!sgp_ready || s < 0 || s >= (int)sgp_usable || w < 16 || h < 16 || w > SGP_PANEL_W || h > SGP_PANEL_H ||
	    stride < w * 4 || (uint64_t)stride * h > (uint64_t)SGP_SLOT_PAGES * 4096 || dst_stride < w * 4 ||
	    (dst_stride & 63) || (dst_off & 63) || dst_off + (uint64_t)dst_stride * h > sgp_scan_bytes) {
		return false;
	}
	lck_mtx_lock(&sg_lock);
	uint32_t base = (uint32_t)(SG_PRES_BLOB_VA - SG_VA);
	for (unsigned i = 0; i < SG_PRES_BLOB_WORDS; i++) {
		sg_put32(base + i * 4, sg_pres_blob[i]);
	}
	/* the blob as expected: the panel's values where they are rewritten */
	const uint32_t panel_wh = (SGP_PANEL_H - 1) << 16 | (SGP_PANEL_W - 1);
	const uint32_t panel_tiles = ((SGP_PANEL_H - 1) >> 4) << 16 | ((SGP_PANEL_W - 1) >> 4);
	if (sgp_get32(base, SGP_BLOB_FRAG_BOUNDS) != panel_tiles || sgp_get32(base, SGP_BLOB_FB_SIZE) != panel_wh ||
	    sgp_get32(base, SGP_BLOB_FB_BOUND) != panel_wh || sgp_get32(base, SGP_BLOB_TILER_SIZE) != panel_wh ||
	    sgp_get32(base, SGP_BLOB_SCISSOR_MAX) != panel_wh || sgp_get32(base, SGP_BLOB_RT_BASE) != (uint32_t)SG_PANEL_VA ||
	    sgp_get32(base, SGP_BLOB_RT_BASE + 4) != 0 || sgp_get32(base, SGP_BLOB_RT_STRIDE) != SG_FB_STRIDE) {
		lck_mtx_unlock(&sg_lock);
		if (!said_layout) {
			said_layout = true;
			printf("STARLTE GPU PRESENT: dpp: the present blob is not laid out as expected: no copy\n");
		}
		return false;
	}
	const uint32_t wh = (h - 1) << 16 | (w - 1);
	sg_put32(base + SGP_BLOB_FRAG_BOUNDS, ((h - 1) >> 4) << 16 | ((w - 1) >> 4));
	sg_put32(base + SGP_BLOB_FB_SIZE, wh);
	sg_put32(base + SGP_BLOB_FB_BOUND, wh);
	sg_put64(base + SGP_BLOB_RT_BASE, SGP_SCAN_VA + dst_off);
	sg_put32(base + SGP_BLOB_RT_STRIDE, dst_stride);
	sg_put32(base + SGP_BLOB_TILER_SIZE, wh);
	sg_put32(base + SGP_BLOB_SCISSOR_MAX, wh);
	/* the quad over the whole target, the texel coordinates the same: one texel a pixel */
	const uint32_t px[4] = { 0, w, 0, w }, py[4] = { 0, 0, h, h };
	for (unsigned i = 0; i < 4; i++) {
		sg_put32(base + SGP_BLOB_POS + i * 16 + 0, sgp_float_bits(px[i]));
		sg_put32(base + SGP_BLOB_POS + i * 16 + 4, sgp_float_bits(py[i]));
		sg_put32(base + SGP_BLOB_TC + i * 16 + 0, sgp_float_bits(px[i]));
		sg_put32(base + SGP_BLOB_TC + i * 16 + 4, sgp_float_bits(py[i]));
	}
	sg_put32(base + SGP_BLOB_TEX_WH, ((h - 1) << 16) | (w - 1));
	uint64_t ns = 0;
	bool ok = sgp_run_locked(base, sgp_slots[s].va + off, stride, h, &ns);
	lck_mtx_unlock(&sg_lock);
	sgp_copy_frames++;
	sgp_copy_window++;
	sgp_copy_ns_sum += ns;
	if (ns > sgp_copy_ns_max) {
		sgp_copy_ns_max = ns;
	}
	if (sgp_copy_frames <= 3 || !ok) {
		printf("STARLTE GPU PRESENT: dpp copy %llu %ux%u stride %u slot %d -> %u bytes a row at +%#llx: %llu us -> %s\n",
		    sgp_copy_frames, w, h, stride, s, dst_stride, dst_off, ns / 1000, ok ? "ok" : "FAILED");
	} else if (sgp_copy_window == 600) {
		printf("STARLTE GPU PRESENT: dpp copy: %llu frames, average %llu us, max %llu us\n",
		    sgp_copy_frames, sgp_copy_ns_sum / 600 / 1000, sgp_copy_ns_max / 1000);
		sgp_copy_window = sgp_copy_ns_sum = sgp_copy_ns_max = 0;
	}
	return ok;
}

/*
 * The DPP's buffer at src_off (stride, w x h) scaled to the panel as the present draws a frame: when the DPP is left
 * (sweetfb_dpp switched off, the display off, a frame it cannot take) the boot framebuffer gets the picture the panel
 * showed, before the DECON goes back to reading it. False: not drawn.
 */
bool
starlte_gpu_present_from_scan(uint64_t src_off, uint32_t stride, uint32_t w, uint32_t h)
{
	if (!sgp_ready || w == 0 || h == 0 || w > 4096 || h > 4096 || stride < w * 4 ||
	    src_off + (uint64_t)stride * h > sgp_scan_bytes) {
		return false;
	}
	lck_mtx_lock(&sg_lock);
	uint32_t base = (uint32_t)(SG_PRES_BLOB_VA - SG_VA);
	for (unsigned i = 0; i < SG_PRES_BLOB_WORDS; i++) {
		sg_put32(base + i * 4, sg_pres_blob[i]);
	}
	if (w != SG_PRES_CANVAS_W || h != SG_PRES_CANVAS_H) {
		sgp_canvas_locked(base, w, h);
	}
	uint64_t ns = 0;
	bool ok = sgp_run_locked(base, SGP_SCAN_VA + src_off, stride, h, &ns);
	lck_mtx_unlock(&sg_lock);
	printf("STARLTE GPU PRESENT: dpp: the shown buffer drawn to the panel's own in %llu us -> %s\n", ns / 1000,
	    ok ? "ok" : "FAILED");
	return ok;
}

/*
 * kern.hakios.sweetfb_dpp: sweetfb_dpp's switch while the system runs (the USB console's "sysctl kern.hakios.sweetfb_dpp=0"
 * puts the present back on today's path at the next refresh tick; "=1" asks for the DPP again, also after it gave itself
 * up). SweetFramebuffer.cpp reads both words at every tick; the boot-arg sweetfb_dpp sets the first at start.
 */
uint32_t sweet_fb_dpp_want;             /* 1: the present by the DPP asked for */
uint32_t sweet_fb_dpp_rearm;            /* one more for every write of 1: a DPP that gave itself up may try again */
#include <sys/sysctl.h>
SYSCTL_DECL(_kern_hakios);
static int
sweet_fb_dpp_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_dpp_want, __ATOMIC_RELAXED), error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	__atomic_store_n(&sweet_fb_dpp_want, (uint32_t)value, __ATOMIC_RELEASE);
	if (value == 1) {
		__atomic_fetch_add(&sweet_fb_dpp_rearm, 1, __ATOMIC_RELEASE);
	}
	printf("A5XELTE FB dpp: kern.hakios.sweetfb_dpp=%d: %s from the next refresh tick\n", value,
	    value ? "the present by the DPP asked for" : "today's present (the scaled copy into the panel's buffer)");
	return 0;
}
/*
 * kern.hakios.sweetfb_hold=US (20000 by default; 0 = the old replace): the window server's swap waits, at most US
 * microseconds, while the frame it swapped last has not been taken by a refresh tick yet, instead of replacing it (scion
 * notes pacing-1212: with backboardd's render timer free-running beside the tick, two swaps in one tick interval are 3.7-4.5
 * a second on open/close and the first of each pair was never shown). Phone 2, same boot, 9 rounds a mode: 20000 against 0
 * shows 4-8% of frames that were dropped (0.1-0.5% left), motion fps +4.9% open/close, +5.9% flicks, +3.6% Settings, +2.4%
 * switcher (p <= 0.006 each), for +4-6 ms median from swap to shown. Writing it prints what the holds did since the last write.
 */
uint32_t sweet_fb_hold_us = 20000;
uint64_t sweet_fb_hold_n, sweet_fb_hold_timeouts, sweet_fb_hold_ns, sweet_fb_hold_max_ns;
static int
sweet_fb_hold_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_hold_us, __ATOMIC_RELAXED), error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > 50000) {
		return EINVAL;
	}
	uint64_t n = __atomic_exchange_n(&sweet_fb_hold_n, 0, __ATOMIC_RELAXED);
	uint64_t to = __atomic_exchange_n(&sweet_fb_hold_timeouts, 0, __ATOMIC_RELAXED);
	uint64_t ns = __atomic_exchange_n(&sweet_fb_hold_ns, 0, __ATOMIC_RELAXED);
	uint64_t mx = __atomic_exchange_n(&sweet_fb_hold_max_ns, 0, __ATOMIC_RELAXED);
	printf("A5XELTE FB hold: kern.hakios.sweetfb_hold=%d (was %u): since then %llu swaps held (avg %llu us, max %llu us), "
	    "%llu gave up and replaced the frame\n", value, sweet_fb_hold_us, n, n ? ns / n / 1000 : 0, mx / 1000, to);
	__atomic_store_n(&sweet_fb_hold_us, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_hold_sysctl, "I", "a swap waits up to US microseconds for the tick to take the frame before it (0: replaces it)");

/*
 * kern.hakios.sweetfb_lock=US (boot-arg sweetfb_lock): while VGF0 shows the frames, the vsync tick US microseconds after the
 * moment the DECON takes a flip, on the panel's own period; 0: the tick on a free 60 Hz grid, whose place in the panel's
 * refresh drifts (iokit/Kernel/arm/SweetFramebuffer.cpp, scion-kernel drivers/display/sweetfb/hakios.sweetfb_phaselock.h).
 */
uint32_t sweet_fb_lock_us = 1500;
static int
sweet_fb_lock_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_lock_us, __ATOMIC_RELAXED), error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > 16000) {
		return EINVAL;
	}
	printf("A5XELTE FB lock: kern.hakios.sweetfb_lock=%d (was %u)\n", value, sweet_fb_lock_us);
	__atomic_store_n(&sweet_fb_lock_us, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_lock, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_lock_sysctl, "I", "the vsync tick US microseconds after the DECON takes a flip, on the panel's period (0: free grid)");

/* kern.hakios.sweetfb_trace_go=S: the framebuffer's event ring (sweetfb_trace) started now and printed S seconds later */
static void sgu_pc_go(void);
static int
sweet_fb_trace_go_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > 60) {
		return EINVAL;
	}
	sgu_pc_go();             /* sgu_pc=S: the hardware counters for S seconds from now */
	sweet_fb_trace_go((uint32_t)value);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_trace_go, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_trace_go_sysctl, "I", "start the framebuffer's event ring now and print it S seconds later (0: stop)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_dpp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_dpp_sysctl, "I", "the present by the DPU's scaler (1) or the GPU's scaled copy as before (0) (sweetfb_dpp=)");

/*
 * kern.hakios.sweetfb_frameinfo=N (1 by default on STARLTE; also boot-arg sweetfb_frameinfo, SweetFramebuffer.cpp):
 * the frame-info keys offered (1 Presentation_time, 2 Last_Fence_or_Event_Time). The window server asks for the list once,
 * at its launch, so a change reaches it when it is restarted; 0 stops the notifications at once.
 * kern.hakios.sweetfb_fi_when: Presentation_time is 0 when the present finished, 1 the due time of the tick that took the
 * swap (default 1). CoreAnimation aligns its render timer's phase with these times (vsync-1212, render-late-1218).
 */
uint32_t sweet_fb_fi = 1, sweet_fb_fi_when = 1;
static int
sweet_fb_fi_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_fi, __ATOMIC_RELAXED), error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	printf("SWEET FB: kern.hakios.sweetfb_frameinfo=%d (was %u): frame info %s (the window server reads the key list at "
	    "its launch)\n", value, sweet_fb_fi, value ? "offered" : "off, nothing sent");
	__atomic_store_n(&sweet_fb_fi, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_frameinfo, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_fi_sysctl, "I", "frame-info keys offered to the window server (bits: 1 Presentation_time, 2 fence time)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sweetfb_fi_when, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &sweet_fb_fi_when, 0,
    "Presentation_time: 0 the present's end, 1 the due time of the tick that took the swap");

/*
 * kern.hakios.sweetfb_fi_shift=US (0 by default, -15000..15000): with sweetfb_fi_when=1, each Presentation_time is moved by US
 * microseconds. CoreAnimation starts each render at the presentation grid it was given, so -N makes its swaps come back N us
 * earlier against our ticks. Later than now is refused by the window server, so positive values only make sense small.
 */
int32_t sweet_fb_fi_shift_us;
static int
sweet_fb_fi_shift_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_fi_shift_us, __ATOMIC_RELAXED), error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < -15000 || value > 15000) {
		return EINVAL;
	}
	printf("SWEET FB: kern.hakios.sweetfb_fi_shift=%d us (was %d)\n", value, sweet_fb_fi_shift_us);
	__atomic_store_n(&sweet_fb_fi_shift_us, (int32_t)value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_fi_shift, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_fi_shift_sysctl, "I", "Presentation_time moved by this many microseconds (with sweetfb_fi_when=1)");

/*
 * kern.hakios.sweetfb_phase=1: count every swap by where in the tick interval it came back (16 bins of 1/16 of a refresh,
 * from the due time of the last tick), plus swaps that replaced a frame no tick had taken, frame infos sent and ticks.
 * Any write prints the counts since the write before and starts again; 0 stops counting.
 */
uint32_t sweet_fb_phase_on;
uint64_t sweet_fb_phase_bins[16], sweet_fb_phase_replaced, sweet_fb_phase_fi, sweet_fb_phase_ticks;
static int
sweet_fb_phase_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&sweet_fb_phase_on, __ATOMIC_RELAXED), error;
	uint64_t b[16], n = 0;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	for (int i = 0; i < 16; i++) {
		b[i] = __atomic_exchange_n(&sweet_fb_phase_bins[i], 0, __ATOMIC_RELAXED);
		n += b[i];
	}
	uint64_t rp = __atomic_exchange_n(&sweet_fb_phase_replaced, 0, __ATOMIC_RELAXED);
	uint64_t fi = __atomic_exchange_n(&sweet_fb_phase_fi, 0, __ATOMIC_RELAXED);
	uint64_t tk = __atomic_exchange_n(&sweet_fb_phase_ticks, 0, __ATOMIC_RELAXED);
	printf("A5XELTE FB phase: %llu swaps, by 1/16 refresh after the tick: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu "
	    "%llu %llu %llu %llu %llu %llu; replaced %llu; frame infos %llu; ticks %llu (fi %u when %u shift %d hold %u)\n", n,
	    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15], rp, fi, tk,
	    sweet_fb_fi, sweet_fb_fi_when, sweet_fb_fi_shift_us, sweet_fb_hold_us);
	__atomic_store_n(&sweet_fb_phase_on, value != 0, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetfb_phase, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_fb_phase_sysctl, "I", "count swaps by their phase against the refresh tick; a write prints the counts");

/*
 * Stage 6: the GPU for apps (iokit/Kernel/arm/StarbiteMali.cpp, the
 * Panfrost-style user client Mesa will talk to). Apps share address space 1
 * (the kernel's own jobs and the present keep AS0); its Mali-LPAE tables
 * live in 4 MiB at 0x8f2000000 (bank 2, above the stage 4 heap), mapped
 * uncached: L0 at +0, L1 at +0x1000, the four L2 tables for VA 0..4 GiB at
 * +0x2000, level-3 tables handed out from +0x6000 (1018 of them, 2 GiB
 * of mappings at a time) and given back when empty. Mapped as four 1 MiB pieces: a 4 MiB
 * ml_io_map() panicked in kmem_alloc (the kernel's I/O mapping space is small), and 1 MiB
 * (250 tables, 500 MiB) ran out once CoreAnimation drew with Metal (metal2: "out of level-3
 * tables" x12260, SpringBoard's device and backboardd's command buffers OutOfMemory). Buffers are 4 KiB pages of XNU memory that the
 * user client maps uncached on the CPU side (the GPU is not IO-coherent).
 * Jobs run synchronously under sg_lock, polled (no interrupts yet); a
 * faulting or hung job gets the GPU reset and both address spaces back.
 */
#define SGU_PT_PA       0x8f2000000ull
#define SGU_PT_BYTES    0x400000u
#define SGU_PT_PIECE    0x100000u
#define SGU_L3_FIRST    0x6000u

static vm_offset_t sgu_pt_piece[SGU_PT_BYTES / SGU_PT_PIECE];
/* The kernel address of byte `off` of the tables. */
#define SGU_PT(off)     (sgu_pt_piece[(uint32_t)(off) / SGU_PT_PIECE] + (uint32_t)(off) % SGU_PT_PIECE)
static uint32_t sgu_next_table = SGU_L3_FIRST;
/*
 * Level-3 tables are counted and given back: a table whose last page is unmapped leaves its level-2
 * entry and goes to sgu_l3_free, and the next map takes it again. They used to be handed out from
 * sgu_next_table and never freed: 500 MiB of mappings in all, gone within minutes once
 * CoreAnimation drew with the GPU ("out of level-3 tables" x1282 in one session).
 */
#define SGU_L3_TABLES   ((SGU_PT_BYTES - SGU_L3_FIRST) / 0x1000)
static uint16_t sgu_l3_count[SGU_L3_TABLES];    /* pages mapped through each table */
static uint16_t sgu_l3_free[SGU_L3_TABLES];
static unsigned sgu_l3_nfree, sgu_l3_live, sgu_l3_said;
static bool sgu_ready;
static uint64_t sgu_jobs, sgu_faults;

static bool
sgu_as_wait(unsigned as)
{
	for (unsigned i = 0; i < 10000 && (sg_rd(sg_gpu, ASN(as) + 0x28) & 1); i++) {
		delay(1);
	}
	return !(sg_rd(sg_gpu, ASN(as) + 0x28) & 1);
}

/* Program address space as (TRANSTAB, MEMATTR, TRANSCFG legacy) and UPDATE. */
static bool
sgu_as_enable(unsigned as, uint64_t table_pa)
{
	uint64_t transtab = table_pa | 0x7;
	if (!sgu_as_wait(as)) {
		return false;
	}
	sg_wr(sg_gpu, ASN(as) + 0x00, (uint32_t)transtab);
	sg_wr(sg_gpu, ASN(as) + 0x04, (uint32_t)(transtab >> 32));
	/* slots 0-2 as always (every entry so far uses 0); 3 = 0x48 and 4 = 0x4d are Arm's kbase LPAE slots 0 and 2
	 * (implementation-defined / inner write-alloc, no outer caching), for sgu_wc_attr */
	sg_wr(sg_gpu, ASN(as) + 0x08, 0x48888d88);
	sg_wr(sg_gpu, ASN(as) + 0x0c, 0x4d);
	sg_wr(sg_gpu, ASN(as) + 0x30, 0);
	sg_wr(sg_gpu, ASN(as) + 0x34, 0);
	sg_wr(sg_gpu, ASN(as) + 0x18, 1);               /* UPDATE */
	return sgu_as_wait(as);
}

/* LOCK + FLUSH_PT (cmd 4) or FLUSH_MEM (cmd 5) over all 4 GiB of address space as. */
static bool
sgu_flush_cmd(unsigned as, uint32_t cmd)
{
	if (!sgu_as_wait(as)) {
		return false;
	}
	sg_wr(sg_gpu, ASN(as) + 0x10, 31);              /* LOCKADDR: base 0, 2^32 */
	sg_wr(sg_gpu, ASN(as) + 0x14, 0);
	sg_wr(sg_gpu, ASN(as) + 0x18, 2);               /* LOCK */
	if (!sgu_as_wait(as)) {
		return false;
	}
	sg_wr(sg_gpu, ASN(as) + 0x18, cmd);             /* FLUSH_PT / FLUSH_MEM (each ends the lock) */
	return sgu_as_wait(as);
}

/*
 * GPU fault hunt (10 December: data invalid faults at the first job of a pass slab, phones 1 and 2). What the AS1
 * flushes did, printed with every failed chain and by "sysctl kern.hakios.sgu_stats=1":
 *   flush ok/failed: LOCK + FLUSH over AS1 after a map or an unmap; a failed one used to be ignored after an unmap
 *     (and only said after a map), leaving the GPU's TLB with translations of pages already given back;
 *   retried: worked at the second or third try; replayed: AS1 flushed before a chain because the last flush failed.
 * boot-arg sgu_flushmem=0: unmaps flush with FLUSH_PT as before; default FLUSH_MEM (cmd 5), as Arm's own kbase does
 * for an unmap: the GPU's memory accesses still in flight through the old translations finish first.
 */
static uint64_t sgu_fl_ok, sgu_fl_fail, sgu_fl_retried, sgu_fl_replayed, sgu_fl_replay_failed, sgu_fl_mem;
static bool sgu_as1_stale;                      /* the last AS1 flush gave up: flush again before the next chain */
static uint32_t sgu_flushmem = 1;

/*
 * StarbiteMali's side of the hunt, counted there (iokit/Kernel/arm/StarbiteMali.cpp), printed here:
 *   va soon: a buffer made at a GPU VA that a buffer freed less than starlte_gpu_va_soon_ms ago had (64 KiB granules);
 *   va soonest: the shortest such gap, in microseconds;
 *   kept: buffers not freed because a wait for the chains that may still use them timed out (they used to be freed);
 *   leaked: of those, the ones no list had room for (never freed: better than pages given back under a chain).
 */
uint64_t starlte_gpu_va_soon, starlte_gpu_va_soonest_us = UINT64_MAX, starlte_gpu_kept, starlte_gpu_leaked;
uint32_t starlte_gpu_va_soon_ms = 100;

/*
 * boot-arg sgu_dsball=1 or "sysctl kern.hakios.sgu_dsball=1" (default 0): before each chain starts, every processor
 * executes DSB SY. A user driver that writes its job descriptors through a write-combined mapping on one thread and
 * submits on another (mali-metal: the encoder, then the queue's submit thread) has its descriptors ordered for the
 * other processors only (a mutex: DMB ISH), and the GPU is not in that domain. The kernel's own barriers run on the
 * submitting processor. With this the descriptors are out of every processor's write buffers before the GPU reads
 * them, whatever the user driver does: a test of that cause without a new user driver (about 10-30 us a chain).
 */
static uint32_t sgu_dsball;
static uint64_t sgu_dsball_n;
extern unsigned int cpu_broadcast_xcall_simple(boolean_t, void (*)(void *), void *);

static void
sgu_dsb_here(__unused void *arg)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
sgu_stats_say(const char *why)
{
	printf("STARLTE GPU USER: stats (%s): flush ok %llu failed %llu retried %llu replayed %llu (failed %llu) mem %llu; "
	    "va soon (<%u ms) %llu soonest %llu us; kept after a wait timeout %llu (leaked %llu); dsball %u (%llu)\n", why,
	    sgu_fl_ok, sgu_fl_fail, sgu_fl_retried, sgu_fl_replayed, sgu_fl_replay_failed, sgu_fl_mem,
	    starlte_gpu_va_soon_ms, starlte_gpu_va_soon, starlte_gpu_va_soon ? starlte_gpu_va_soonest_us : 0,
	    starlte_gpu_kept, starlte_gpu_leaked, sgu_dsball, sgu_dsball_n);
}

static int
sgu_stats_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)sgu_fl_fail, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error == 0 && req->newptr != 0) {
		sgu_stats_say("asked");
	}
	return error;
}
static int
sgu_dsball_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)sgu_dsball, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	sgu_dsball = (uint32_t)value;
	printf("STARLTE GPU USER: kern.hakios.sgu_dsball=%d\n", value);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_stats, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sgu_stats_sysctl, "I", "AS1 flush failures; writing anything prints the GPU fault hunt's counters");
/*
 * Shareability of the GPU's entries for buffers of ours (createBO: write-combined pages), bits 9:8 of the entry.
 * GPU fault hunt 2 (10 December): xnu without the PPL keeps the physical aperture as cacheable block mappings, and
 * pmap_set_cache_attributes() changes a page's other mappings but not the aperture's (that needs
 * __ARM_PTE_PHYSMAP__, which only XNU_MONITOR builds define). So every write-combined page of ours also has a
 * write-back cacheable alias, and the processors may hold lines of it (prefetches through the aperture) from
 * before the client's write-combined writes. Entries with 2 (outer shareable, what Panfrost writes) let the GPU's
 * reads be answered from such a stale line; Arm's own driver (Samsung's kbase for this phone) maps memory that is
 * not system-coherent with the inner bits only (KBASE_REG_SHARE_IN, "coherent within the GPU") or none.
 * 3 (the default): inner shareable, the GPU's reads are not answered by the processors' caches; 2: outer
 * shareable, as before; 0: non-shareable. Imported surfaces and host memory keep 2 (cacheable for the processors).
 * Boot-arg sgu_wc_sh=, sysctl kern.hakios.sgu_wc_sh: buffers made after it (every client's; with
 * kern.hakios.sgu_wc_all=0 only mmtest's, to try a value without touching backboardd).
 * Phone 1, 10 December, mmtest stress 256 256 20000 600 2000 8 3 (about 3.5 failed passes a run with 2):
 * 3 gave 0; 2 with mali-metal's MM_PASS_CIVAC=2 (DC CIVAC of the pass's pages before the submit) gave 0 and 0;
 * 0 as every client's default (G2sh) failed every chain from boot (js_status 0x58/0x8, faults at address 0).
 *
 * sgu_wc_attr: the MEMATTR slot of those entries (bits 4:2). 0 (default, as before): 0x88, implementation-defined
 * and outer cacheable (what Panfrost programs); 3: 0x48, implementation-defined without outer caching, and 4: 0x4d,
 * inner write-alloc without outer caching: the two Arm's kbase uses in LPAE mode for memory that is not
 * system-coherent. Boot-arg sgu_wc_attr=, sysctl kern.hakios.sgu_wc_attr: buffers made after it.
 */
static uint32_t sgu_wc_sh = 3;
static uint32_t sgu_wc_attr = 0;
static int
sgu_wc_attr_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)sgu_wc_attr, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value != 0 && value != 3 && value != 4) {
		return EINVAL;
	}
	sgu_wc_attr = (uint32_t)value;
	printf("STARLTE GPU USER: kern.hakios.sgu_wc_attr=%d (buffers made from now on)\n", value);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_wc_attr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sgu_wc_attr_sysctl, "I", "MEMATTR slot of the GPU entries for write-combined buffers: 0 (0x88), 3 (0x48), 4 (0x4d)");
static int
sgu_wc_sh_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = (int)sgu_wc_sh, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > 3 || value == 1) {
		return EINVAL;
	}
	sgu_wc_sh = (uint32_t)value;
	printf("STARLTE GPU USER: kern.hakios.sgu_wc_sh=%d (buffers made from now on)\n", value);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_wc_sh, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sgu_wc_sh_sysctl, "I", "share bits of the GPU entries for write-combined buffers: 3 inner (default), 2 outer, 0 none");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_dsball, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sgu_dsball_sysctl, "I", "every processor executes DSB SY before each app chain starts (sgu_dsball=)");

/* sg_lock held: AS1's flush, up to three tries; false, and AS1 marked stale, when none worked */
static bool
sgu_flush_as1(const char *why, bool unmap)
{
	uint32_t cmd = (unmap && sgu_flushmem) ? 5u : 4u;
	for (unsigned t = 0; t < 3; t++) {
		if (sgu_flush_cmd(1, cmd)) {
			sgu_fl_ok++;
			sgu_fl_mem += cmd == 5;
			sgu_fl_retried += t != 0;
			sgu_as1_stale = false;
			return true;
		}
	}
	sgu_fl_fail++;
	sgu_as1_stale = true;
	if (sgu_fl_fail <= 20 || (sgu_fl_fail % 100) == 0) {
		printf("STARLTE GPU USER: AS1 flush timeout (%s, 3 tries), %llu so far: the next chain waits for a flush\n",
		    why, sgu_fl_fail);
	}
	return false;
}

/* Called with the GPU powered and AS0 set up (end of stage 5). */
static bool
sgu_setup(void)
{
	for (unsigned i = 0; i < SGU_PT_BYTES / SGU_PT_PIECE; i++) {
		sgu_pt_piece[i] = ml_io_map((vm_offset_t)(SGU_PT_PA + i * SGU_PT_PIECE), SGU_PT_PIECE);
		if (!sgu_pt_piece[i]) {
			return false;
		}
	}
	volatile uint64_t *q = (volatile uint64_t *)SGU_PT(0);
	for (unsigned i = 0; i < SGU_L3_FIRST / 8; i++) {
		q[i] = 0;
	}
	volatile uint64_t *l0 = q, *l1 = (volatile uint64_t *)SGU_PT(0x1000);
	l0[0] = (SGU_PT_PA + 0x1000) | 3;
	for (unsigned i = 0; i < 4; i++) {
		l1[i] = (SGU_PT_PA + 0x2000 + i * 0x1000) | 3;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return sgu_as_enable(1, SGU_PT_PA);
}

int
starlte_gpu_user_ready(void)
{
	return sgu_ready;
}

/* DRM_PANFROST_PARAM_* values (enum drm_panfrost_param, tools/gpu/panfrost_drm.h,
 * MIT), from the GPU registers as Linux panfrost_gpu.c reads them. */
bool
starlte_gpu_user_param(uint32_t param, uint64_t *value)
{
	static const uint16_t reg[] = {
		[2] = SHADER_PRESENT_LO, [3] = TILER_PRESENT_LO, [4] = L2_PRESENT_LO,
		[6] = AS_PRESENT, [7] = JS_PRESENT, [8] = L2_FEATURES, [9] = CORE_FEATURES,
		[10] = TILER_FEATURES, [11] = MEM_FEATURES, [12] = MMU_FEATURES,
		[13] = 0x0ac /* THREAD_FEATURES */, [14] = THREAD_MAX_THREADS,
		[15] = 0x0a4 /* THREAD_MAX_WORKGROUP_SIZE */, [16] = 0x0a8 /* THREAD_MAX_BARRIER_SIZE */,
		[17] = COHERENCY_FEATURES, [39] = 0x310 /* THREAD_TLS_ALLOC */,
	};
	if (!sgu_ready) {
		return false;
	}
	uint32_t id = sg_rd(sg_gpu, GPU_ID);
	if (param == 0) {                               /* GPU_PROD_ID */
		*value = id >> 16;
	} else if (param == 1) {                        /* GPU_REVISION */
		*value = id & 0xffff;
	} else if (param == 5 || param == 40) {         /* STACK_PRESENT, AFBC_FEATURES */
		*value = 0;
	} else if (param == 44) {                       /* SELECTED_COHERENCY */
		*value = 31;                            /* DRM_PANFROST_GPU_COHERENCY_NONE */
	} else if (param >= 18 && param <= 21) {        /* TEXTURE_FEATURES0..3 */
		*value = sg_rd(sg_gpu, 0x0b0 + (param - 18) * 4);
	} else if (param >= 22 && param <= 37) {        /* JS_FEATURES0..15 */
		*value = sg_rd(sg_gpu, 0x0c0 + (param - 22) * 4);
	} else if (param == 38) {                       /* NR_CORE_GROUPS */
		*value = 1;
	} else if (param < sizeof(reg) / sizeof(reg[0]) && reg[param]) {
		*value = sg_rd(sg_gpu, reg[param]);
		if (param >= 2 && param <= 4) {
			*value |= (uint64_t)sg_rd(sg_gpu, reg[param] + 4) << 32;
		}
	} else {
		return false;
	}
	return true;
}

static unsigned
sgu_l3_index(uint64_t l2e)
{
	return (unsigned)(((l2e & ~0xfffull) - SGU_PT_PA - SGU_L3_FIRST) / 0x1000);
}

/* Unmap n pages at va; tables left empty go back to the pool. sg_lock held. */
static void
sgu_unmap_locked(uint64_t va, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		uint64_t v = va + (uint64_t)i * 0x1000;
		volatile uint64_t *l2 = (volatile uint64_t *)SGU_PT(0x2000 + (v >> 30) * 0x1000);
		unsigned l2i = (v >> 21) & 0x1ff;
		uint64_t l2e = l2[l2i];
		if (!l2e) {
			continue;
		}
		volatile uint64_t *l3 = (volatile uint64_t *)SGU_PT((l2e & ~0xfffull) - SGU_PT_PA);
		unsigned t = sgu_l3_index(l2e);
		if (l3[(v >> 12) & 0x1ff] != 0) {
			l3[(v >> 12) & 0x1ff] = 0;
			if (t < SGU_L3_TABLES && sgu_l3_count[t] > 0 && --sgu_l3_count[t] == 0) {
				l2[l2i] = 0;
				sgu_l3_free[sgu_l3_nfree++] = (uint16_t)t;
				sgu_l3_live--;
			}
		}
	}
}

/*
 * Map n 4 KiB pages at GPU VA va (4 KiB aligned, below 4 GiB) in AS1; all or nothing. gpu_writes false: the GPU may
 * only read them (pages its client may only read: a file's, a shared library's). An entry is the page's address and
 * 0xc1 (bit 0 an address entry, bit 6 the GPU may read, bit 7 it may write) with the share bits 9:8 and MEMATTR slot
 * bits 4:2 (sgu_wc_sh and sgu_wc_attr for buffers of ours, 2 and 0 for imports), or 0x41 without bit 7: a write through it is a fault, and the chain that made it fails.
 */
static bool sgu_map(uint64_t va, const uint64_t *pages, unsigned n, bool gpu_writes, uint32_t sh, uint32_t attr);

/*
 * Buffers of ours (createBO): write-combined pages. sgu_wc_sh and sgu_wc_attr apply to every client's buffers, or with
 * sgu_wc_all=0 to those of processes named "mmtest" only (a value tried live then cannot wedge backboardd), the
 * others then getting 3 and 0.
 */
extern void proc_selfname(char *buf, int size);
static uint32_t sgu_wc_all = 1;
SYSCTL_UINT(_kern_hakios, OID_AUTO, sgu_wc_all, CTLFLAG_RW | CTLFLAG_LOCKED, &sgu_wc_all, 0,
    "sgu_wc_sh/sgu_wc_attr for every client's buffers (1) or mmtest's only (0)");
bool
starlte_gpu_user_map(uint64_t va, const uint64_t *pages, unsigned n)
{
	char name[20] = "";
	proc_selfname(name, sizeof(name));
	const bool chosen = sgu_wc_all || strcmp(name, "mmtest") == 0;
	return sgu_map(va, pages, n, true, chosen ? sgu_wc_sh : 3, chosen ? sgu_wc_attr : 0);
}

/*
 * The ranges mapped read-only (gpu_writes false), with who mapped them, so that a chain that faults writing one is named
 * in the log (sgu_ro_fault()): a client's rendering that fails because a buffer of its own is read-only for the GPU is
 * then seen at once. A range past the table's 64 is mapped as well, only not named. sg_lock held.
 */
#define SGU_RO_RANGES   64
static struct {
	uint64_t va;
	unsigned n;
	int pid;
	bool said;
	char name[20];
} sgu_ro[SGU_RO_RANGES];
static uint32_t sgu_ro_faults;
extern int proc_selfpid(void);

static void
sgu_ro_note(uint64_t va, unsigned n, bool add)
{
	for (unsigned i = 0; i < SGU_RO_RANGES; i++) {
		if (add && sgu_ro[i].n == 0) {
			sgu_ro[i].va = va;
			sgu_ro[i].n = n;
			sgu_ro[i].pid = proc_selfpid();
			sgu_ro[i].said = false;
			proc_selfname(sgu_ro[i].name, sizeof(sgu_ro[i].name));
			return;
		}
		if (!add && sgu_ro[i].n != 0 && sgu_ro[i].va == va) {
			sgu_ro[i].n = 0;
			return;
		}
	}
}

/* After a chain failed, before the reset: was it a write to a range mapped read-only? Said once a range, and counted. */
static void
sgu_ro_fault(void)
{
	uint32_t status = sg_rd(sg_gpu, ASN(1) + 0x1c);
	uint64_t at = sg_rd(sg_gpu, ASN(1) + 0x20) | (uint64_t)sg_rd(sg_gpu, ASN(1) + 0x24) << 32;

	/* AS_FAULTSTATUS: exception type 0xC8-0xCF a permission fault, access type (bits 9:8) 3 a write */
	if ((status & 0xf8) != 0xc8 || ((status >> 8) & 3) != 3) {
		return;
	}
	for (unsigned i = 0; i < SGU_RO_RANGES; i++) {
		if (sgu_ro[i].n != 0 && at >= sgu_ro[i].va && at - sgu_ro[i].va < (uint64_t)sgu_ro[i].n * 0x1000) {
			sgu_ro_faults++;
			if (!sgu_ro[i].said) {
				sgu_ro[i].said = true;
				printf("STARLTE GPU USER: a chain wrote GPU address %#llx, in %u pages %s[%d] imported that it may only "
				    "read (a file's, a library's: mapped read-only for the GPU): the write faulted (%u such faults)\n",
				    at, sgu_ro[i].n, sgu_ro[i].name, sgu_ro[i].pid, sgu_ro_faults);
			}
			return;
		}
	}
}

/* Imported surfaces and host memory: outer shareable, as before. */
bool
starlte_gpu_user_map_prot(uint64_t va, const uint64_t *pages, unsigned n, bool gpu_writes)
{
	return sgu_map(va, pages, n, gpu_writes, 2, 0);
}

static bool
sgu_map(uint64_t va, const uint64_t *pages, unsigned n, bool gpu_writes, uint32_t sh, uint32_t attr)
{
	const uint64_t bits = (gpu_writes ? 0xc1ull : 0x41ull) | ((uint64_t)(sh & 3) << 8) | ((uint64_t)(attr & 7) << 2);
	if (!sgu_ready || (va & 0xfff) || va + (uint64_t)n * 0x1000 > (1ull << 32)) {
		return false;
	}
	lck_mtx_lock(&sg_lock);
	unsigned i;
	for (i = 0; i < n; i++) {
		uint64_t v = va + (uint64_t)i * 0x1000;
		volatile uint64_t *l2 = (volatile uint64_t *)SGU_PT(0x2000 + (v >> 30) * 0x1000);
		unsigned l2i = (v >> 21) & 0x1ff;
		if (!l2[l2i]) {
			uint32_t table;
			if (sgu_l3_nfree > 0) {
				table = SGU_L3_FIRST + (uint32_t)sgu_l3_free[--sgu_l3_nfree] * 0x1000;
			} else if (sgu_next_table + 0x1000 <= SGU_PT_BYTES) {
				table = sgu_next_table;
				sgu_next_table += 0x1000;
			} else {
				printf("STARLTE GPU USER: out of level-3 tables (%u in use)\n", sgu_l3_live);
				break;
			}
			volatile uint64_t *nt = (volatile uint64_t *)SGU_PT(table);
			for (unsigned j = 0; j < 512; j++) {
				nt[j] = 0;
			}
			l2[l2i] = (SGU_PT_PA + table) | 3;
			sgu_l3_count[(table - SGU_L3_FIRST) / 0x1000] = 0;
			sgu_l3_live++;
		}
		volatile uint64_t *l3 = (volatile uint64_t *)SGU_PT((l2[l2i] & ~0xfffull) - SGU_PT_PA);
		if (l3[(v >> 12) & 0x1ff] == 0) {
			sgu_l3_count[sgu_l3_index(l2[l2i])]++;
		}
		l3[(v >> 12) & 0x1ff] = (pages[i] & ~0xfffull) | bits;
	}
	bool ok = i == n;
	if (!ok) {
		sgu_unmap_locked(va, i);
	} else if (!gpu_writes) {
		sgu_ro_note(va, n, true);
	}
	/* how full the pool gets: a line at each quarter, on the way up */
	unsigned quarter = sgu_l3_live * 4 / SGU_L3_TABLES;
	if (quarter > sgu_l3_said) {
		sgu_l3_said = quarter;
		printf("STARLTE GPU USER: %u of %u level-3 tables in use\n", sgu_l3_live, (unsigned)SGU_L3_TABLES);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	(void)sgu_flush_as1("map", false);
	lck_mtx_unlock(&sg_lock);
	return ok;
}

void
starlte_gpu_user_unmap(uint64_t va, unsigned n)
{
	if (!sgu_ready) {
		return;
	}
	lck_mtx_lock(&sg_lock);
	sgu_unmap_locked(va, n);
	sgu_ro_note(va, n, false);
	__asm__ volatile ("dsb sy" ::: "memory");
	(void)sgu_flush_as1("unmap", true);
	lck_mtx_unlock(&sg_lock);
}

/* After a fault or a hung job: reset, power, AS0 and AS1 as they were. */
static void sgu_ro_fault(void);

static void
sgu_recover(void)
{
	sgu_ro_fault();
	(void)sg_soft_reset();
	(void)sg_power(L2_PWRON_LO, L2_READY_LO, sg_rd(sg_gpu, L2_PRESENT_LO), "L2");
	(void)sg_power(SHADER_PWRON_LO, SHADER_READY_LO, sgp_shaders, "shader cores");
	(void)sg_power(TILER_PWRON_LO, TILER_READY_LO, sg_rd(sg_gpu, TILER_PRESENT_LO), "tiler");
	bool as0 = sg_mmu_setup(), as1 = sgu_as_enable(1, SGU_PT_PA);
	printf("STARLTE GPU USER: GPU reset after a failed job, AS0 %s AS1 %s\n",
	    as0 ? "ok" : "FAILED", as1 ? "ok" : "FAILED");
}

/*
 * Run the job chain at jc (GPU VA in AS1) to completion: fragment chains
 * (PANFROST_JD_REQ_FS) on JS0, the rest on JS1, all shader cores, up to
 * 2 s. 0, or an errno (EIO: the job faulted, ETIMEDOUT).
 */
int
starlte_gpu_user_submit(uint64_t jc, uint32_t requirements)
{
	if (!sgu_ready) {
		return ENODEV;
	}
	lck_mtx_lock(&sg_lock);
	sg_run_as = 1;
	sg_run_polls = 200000;
	sg_run_quiet = true;
	uint64_t t0 = mach_absolute_time();
	bool ok = sg_run((requirements & 1) ? 0 : 1, jc, sgp_shaders,
	    (requirements & 1) ? "APP fragment chain" : "APP vertex/tiler chain");
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	sg_run_quiet = false;
	sg_run_polls = 20000;
	sg_run_as = 0;
	sgu_jobs++;
	if (!ok) {
		sgu_faults++;
		sgu_recover();
	}
	lck_mtx_unlock(&sg_lock);
	if (sgu_jobs <= 8 || !ok) {
		printf("STARLTE GPU USER: job %llu chain %#llx req %#x: %s in %llu us\n", sgu_jobs, jc,
		    requirements, ok ? "done" : "FAILED", ns / 1000);
	}
	return ok ? 0 : (ns >= 1900ull * NSEC_PER_MSEC ? ETIMEDOUT : EIO);
}

/*
 * Asynchronous submits. A client that asks for it (StarbiteMali SBM_ASYNC, boot-arg
 * sbmasync=1) gets its chain started and the call back at once; the chain is finished ("retired")
 * by whoever comes next: the next submit (one chain on the GPU at a time, in order), a wait (WAIT_BO,
 * a fence, GEM_CLOSE) or the kernel's own jobs (sg_run, the present). Polled, as before: no IRQ.
 */
static unsigned sgu_busy_js;
static uint64_t sgu_busy_t0, sgu_busy_jc;
static uint32_t sgu_busy_req;
/*
 * boot-arg sgu_pipe=1 (off by default): the two job slots at once. A render pass is two chains, vertex/tiler (slot 1) then
 * fragment (slot 0), and every pass of a client writes its polygon lists from the base of the client's one tiler heap, so
 * the next pass's vertex/tiler chain may not start before this pass's fragment chain has read its lists: one chain at a
 * time, the queue's rule. A client that puts its passes' lists into two halves of the heap in turn says so in the chain's
 * requirements (SGU_REQ_HALF_NAMED, SGU_REQ_HALF_SECOND: Mesa's PanVK with STARBITE_PANVK_PIPE=1). Then, while a
 * fragment chain that names a half runs, the queue's worker starts the chain behind it beside it on slot 1 if that one is a
 * vertex/tiler chain naming the other half. Nothing else changes order: the fragment chain behind that still waits for both
 * (its own lists, and slot 0), and by then the chain two passes back, which shares its half, is long done. `sgu_side` is
 * that second chain; when the first is done it becomes the one chain on the GPU (sgu_busy) and everything that waits for
 * "the busy chain" (the present, a client without the queue, the worker itself) waits for it as before.
 */
#define SGU_REQ_HALF_NAMED      0x100u
#define SGU_REQ_HALF_SECOND     0x200u
static uint32_t sgu_pipe;
/*
 * boot-arg sgu_slots=2 (default 1: one chain at a time; NOT run on a phone). sgu_pipe=1 above, run on a phone on 12 November
 * 2026, drew wrong 16-pixel tiles with no GPU fault (and clean pictures with the heap halves alone, one chain at a time): two
 * halves of the tiler heap are not all a vertex/tiler chain and the fragment chain before it can share, and the kernel cannot
 * see what else they share. A submit names only its chain's first job, whether it is a fragment chain, and buffers without
 * saying which are read or written (a chain also reaches buffers its submit does not list); the shim's fences carry nothing.
 * So with sgu_slots=2 a vertex/tiler chain starts beside the fragment chain before it only when its client says, chain by
 * chain, that it may: SGU_REQ_BESIDE_OK, beside the two halves, and from the same process as that fragment chain. The
 * promise is the client's (docs/ios27/LIQUID-GLASS.md of scion-kernel, "Both job slots", says what it must check before
 * it sets the bit); no client sets it yet, so today sgu_slots=2 runs everything one chain at a time, as before, and says so
 * in the ten-second line. sgu_pipe=1 stays as it was (the halves alone) to find the 12 November fault with its flush knobs.
 */
#define SGU_REQ_BESIDE_OK       0x400u
static uint32_t sgu_slots = 1;
static uint64_t sgu_both_abs;                           /* mach time both slots had a chain, as the worker saw it */
static uint64_t sgu_beside_refused;                     /* sgu_slots=2: vertex/tiler chains with the halves but without the bit */
/* diagnostics while sgu_pipe draws wrong tiles: the flushes of a chain started beside another (sgu_pipe_side) and of a
 * fragment chain that names its half (sgu_pipe_main), 0x1SE: S at the start, E at the end, each 0 none, 1 clean, 3 clean
 * and invalidate; 0 (default): as every chain. */
static uint32_t sgu_pipe_side, sgu_pipe_main;
static bool sgu_side;
static unsigned sgu_side_js;
static uint64_t sgu_side_t0, sgu_side_jc;
static uint32_t sgu_side_req;
static uint64_t sgu_pipe_n;                             /* chains started beside another, for the sgu_prof line */
static uint64_t sgu_seq_sub, sgu_seq_done;
static uint64_t sgu_as_n, sgu_as_prev_waits, sgu_as_prev_ns, sgu_as_gpu_ns, sgu_as_gpu_max, sgu_as_t0;

/*
 * The apps' chains in a queue, run by a thread of their own (boot-arg sweetspeed&262144, for clients with async
 * submits, sweetspeed&64). Without it an "asynchronous" submit returns at once only while the GPU is free: the next
 * submit spins (delay() under sg_lock) until the chain before it is done, and so does every wait. A frame is a dozen
 * or more chains (a pass is a vertex/tiler chain and a fragment chain; a blur is many passes), so the render thread
 * spent the GPU's time spinning on a core and the next frame's CPU work never overlapped this frame's GPU work.
 * With the queue a submit only appends (FIFO, one chain on the GPU at a time, in the order given, which Panfrost
 * needs), the worker starts each chain and, after sgu_spin_us of looking (a chain takes 0.3 to 0.5 ms), sleeps in
 * short naps until it is done, and waiters sleep until their
 * chain's number is done. sg_lock is not held while a chain runs (as before), so buffers can be mapped meanwhile.
 * This is what Scion's iOS 16.5 Mali driver does (drivers/gpu/mali/hakios.mali.c: mali_queue, mali_worker).
 */
#define SGU_QUEUE       256
static struct {
	uint64_t jc, seq, queued;
	uint32_t req, flush;
	int pid;
} sgu_q[SGU_QUEUE];
/*
 * boot-arg sgu_prof=1 (off by default): a second ten-second line, "STARLTE GPU QUEUE prof: ...": the chains by kind
 * (fragment chains run on job slot 0, vertex/tiler/compute chains on slot 1) with how long each took as the worker saw it
 * (counts under 100, 200, 400, 800, 1600 us and above), how long the GPU stood still between one chain's end being seen
 * and the next chain's start while chains were waiting, and the two processes that submitted most.
 */
static uint32_t sgu_prof;
/*
 * boot-arg sgu_dump=S (off by default): the chains run from S seconds after the scripted input began (sweetspeed&4096) or the
 * framebuffer's event ring was started (kern.hakios.sweetfb_trace_go), 480 of them in the order they ran: "f" a fragment chain,
 * "v" a vertex/tiler (or compute) chain, the microseconds it ran, and a "." in front when nothing was queued before it came (the
 * GPU stood idle); "+N" after it: it was waiting when the chain before ended and started N us later (the GPU idle between two
 * waiting chains). Printed once, 16 a line, as "STARLTE GPU DUMP".
 */
static uint32_t sgu_dump;
/*
 * Diagnostic, off by default: boot-arg sgu_pc=S: the Mali's hardware counters (manual mode, set 0, every counter of every
 * block) for S seconds from each kern.hakios.sweetfb_trace_go. After every app chain, with the GPU idle: sample, clean the
 * caches, clear; a fragment chain's sample is summed into a bin by its run time (>= 8 ms, 4-8 ms, 1-4 ms, < 1 ms). One dump
 * is 33 blocks of 64 counters: the job manager, the tiler, four L2 slices, then a block per shader core by its bit in
 * SHADER_PRESENT (absent cores' blocks are not written). Dump at data offset SGU_PC_OFF of the kernel's own pages (AS0).
 * The dump address register moves on after each dump, so it is set again before every sample (dumps past the area wrote
 * into the present's heap and hung chains, 28 Nov). Printed at the end ("STARLTE GPU PC ..."), decoded by scion-kernel's
 * tools/ios27/perf/gpu-counters.py with Arm's Mali-G72 counter layout.
 */
#define SGU_PC_OFF      0x6000u         /* (free: the self-test ends at 0x6000, the present blob is at 0xc000, the heap at 0x10000) */
#define SGU_PC_BLOCKS   33u             /* what one dump writes here (the base register moves on by 33 x 256 B) */
#define SGU_PC_BINS     4u
static uint32_t sgu_pc;
/* fps60 diagnostic (not for a merge): boot-arg sbpv=N exposed as kern.hakios.sbpv (read-only) for PanVK's compile-time knobs
 * (userland cannot read kern.bootargs on this build). */
static int
sweet_sbpv_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int v = 0;
	(void)PE_parse_boot_argn("sbpv", &v, sizeof(v));
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sbpv, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_sbpv_sysctl, "I", "PanVK compile knobs (boot-arg sbpv)");
static bool sgu_pc_on;
static uint64_t sgu_pc_until;
static uint64_t sgu_pc_sum[SGU_PC_BINS][4][64];
static uint32_t sgu_pc_n[SGU_PC_BINS];
static uint64_t sgu_pc_us[SGU_PC_BINS];
static uint32_t sgu_pc_fail, sgu_pc_cores_seen, sgu_pc_last_us, sgu_pc_fail_s, sgu_pc_fail_c;
#define PRFCNT_BASE_LO   0x060
#define PRFCNT_BASE_HI   0x064
#define PRFCNT_CONFIG    0x068
#define PRFCNT_JM_EN     0x06c
#define PRFCNT_SHADER_EN 0x070
#define PRFCNT_TILER_EN  0x074
#define PRFCNT_MMU_L2_EN 0x07c
static bool
sgu_pc_cmd(uint32_t cmd, uint32_t bit)
{
	if (bit == 0) {
		sg_wr(sg_gpu, 0x030, cmd);
		delay(5);
		return true;
	}
	if (cmd == 0x04) {      /* the dump address moves on after every dump: set it again each time */
		uint64_t va = SG_VA + SGU_PC_OFF;
		sg_wr(sg_gpu, 0x060, (uint32_t)va);
		sg_wr(sg_gpu, 0x064, (uint32_t)(va >> 32));
	}
	sg_wr(sg_gpu, 0x024, bit);                      /* GPU_IRQ_CLEAR */
	sg_wr(sg_gpu, 0x030, cmd);                      /* GPU_COMMAND */
	for (unsigned i = 0; i < 20000; i++) {
		if (sg_rd(sg_gpu, 0x020) & bit) {       /* GPU_IRQ_RAWSTAT */
			sg_wr(sg_gpu, 0x024, bit);
			sgu_pc_last_us = i;
			return true;
		}
		delay(1);
	}
	sgu_pc_last_us = 99999;
	return false;
}
static void
sgu_pc_arm(void)
{
	if (sgu_pc == 0) {
		return;
	}
	bzero(sgu_pc_sum, sizeof(sgu_pc_sum));
	bzero(sgu_pc_n, sizeof(sgu_pc_n));
	bzero(sgu_pc_us, sizeof(sgu_pc_us));
	sgu_pc_fail = sgu_pc_fail_s = sgu_pc_fail_c = 0;
	uint64_t va = SG_VA + SGU_PC_OFF;
	sg_wr(sg_gpu, PRFCNT_BASE_LO, (uint32_t)va);
	sg_wr(sg_gpu, PRFCNT_BASE_HI, (uint32_t)(va >> 32));
	sg_wr(sg_gpu, PRFCNT_JM_EN, 0xffffffffu);
	sg_wr(sg_gpu, PRFCNT_SHADER_EN, 0xffffffffu);
	sg_wr(sg_gpu, PRFCNT_TILER_EN, 0xffffffffu);
	sg_wr(sg_gpu, PRFCNT_MMU_L2_EN, 0xffffffffu);
	sg_wr(sg_gpu, PRFCNT_CONFIG, 0u);               /* off first, as kbase */
	sg_wr(sg_gpu, PRFCNT_BASE_LO, (uint32_t)va);
	sg_wr(sg_gpu, PRFCNT_BASE_HI, (uint32_t)(va >> 32));
	sg_wr(sg_gpu, PRFCNT_CONFIG, 1u | (0u << 4));   /* manual, AS0, set 0 */
	{       /* a test sample with nothing running: the registers read back, the time to each completion, the header words */
		volatile uint32_t *d = (volatile uint32_t *)(sg_mem + SG_DATA_OFF + SGU_PC_OFF);
		for (unsigned i = 0; i < SGU_PC_BLOCKS * 64; i++) {
			d[i] = 0xdeadbeefu;
		}
		uint32_t raw0 = sg_rd(sg_gpu, 0x020);
		bool c0 = sgu_pc_cmd(0x03, 0);
		bool c1 = sgu_pc_cmd(0x04, 1u << 16);
		uint32_t t1 = sgu_pc_last_us;
		bool c2 = sgu_pc_cmd(0x07, 1u << 17);
		uint32_t t2 = sgu_pc_last_us;
		printf("STARLTE GPU PC: test: cfg %#x base %#x:%#x en %#x/%#x/%#x/%#x raw before %#x after %#x; sample %d in %u us, clean %d in %u us (clear %d)\n",
		    sg_rd(sg_gpu, PRFCNT_CONFIG), sg_rd(sg_gpu, PRFCNT_BASE_HI), sg_rd(sg_gpu, PRFCNT_BASE_LO), sg_rd(sg_gpu, PRFCNT_JM_EN),
		    sg_rd(sg_gpu, PRFCNT_TILER_EN), sg_rd(sg_gpu, PRFCNT_MMU_L2_EN), sg_rd(sg_gpu, PRFCNT_SHADER_EN), raw0, sg_rd(sg_gpu, 0x020), c1, t1, c2, t2, c0);
		(void)sgu_pc_cmd(0x03, 0);
		printf("STARLTE GPU PC: test: base after %#x; headers:", sg_rd(sg_gpu, 0x060));
		for (unsigned blk = 0; blk < SGU_PC_BLOCKS; blk++) {
			printf(" %x", d[blk * 64 + 2]);
		}
		printf("\n");
		for (unsigned blk = 0; blk < 4; blk++) {
			printf("STARLTE GPU PC: test blk %u: %#x %#x %#x %#x %#x %#x %#x %#x\n", blk, d[blk * 64 + 0], d[blk * 64 + 1], d[blk * 64 + 2],
			    d[blk * 64 + 3], d[blk * 64 + 4], d[blk * 64 + 5], d[blk * 64 + 6], d[blk * 64 + 7]);
		}
	}
	uint64_t span = 0;
	nanoseconds_to_absolutetime((uint64_t)sgu_pc * NSEC_PER_SEC, &span);
	sgu_pc_until = mach_absolute_time() + span;
	sgu_pc_on = true;
	printf("STARLTE GPU PC: armed for %u s (dump at %#llx)\n", sgu_pc, va);
}
static void
sgu_pc_print(void)
{
	static const char *const bn[SGU_PC_BINS] = { "long>=8ms", "mid4-8ms", "short1-4ms", "tiny<1ms" };
	static const char *const kn[4] = { "JM", "TILER", "L2", "SC" };
	printf("STARLTE GPU PC: fails: sample %u clean %u\n", sgu_pc_fail_s, sgu_pc_fail_c);
	printf("STARLTE GPU PC: done: chains %u/%u/%u/%u us %llu/%llu/%llu/%llu fail %u cores %u\n",
	    sgu_pc_n[0], sgu_pc_n[1], sgu_pc_n[2], sgu_pc_n[3], sgu_pc_us[0], sgu_pc_us[1], sgu_pc_us[2], sgu_pc_us[3],
	    sgu_pc_fail, sgu_pc_cores_seen);
	for (unsigned b = 0; b < SGU_PC_BINS; b++) {
		for (unsigned k = 0; k < 4; k++) {
			for (unsigned q = 0; q < 4; q++) {
				char line[400];
				int at = scnprintf(line, sizeof(line), "STARLTE GPU PC %s %s %u:", bn[b], kn[k], q * 16);
				for (unsigned i = q * 16; i < q * 16 + 16; i++) {
					at += scnprintf(line + at, sizeof(line) - at, " %llu", sgu_pc_sum[b][k][i]);
				}
				printf("%s\n", line);
			}
		}
	}
}
static void
sgu_pc_go(void)
{
	lck_mtx_lock(&sg_lock);
	sgu_pc_arm();
	lck_mtx_unlock(&sg_lock);
}
/* sg_lock held, the chain just retired (ok) */
static void
sgu_pc_take(uint32_t req, uint64_t ns)
{
	if (!sgu_pc_on) {
		return;
	}
	if (!(req & 1)) {       /* a vertex/tiler chain: its counts dropped (sampled and cleared with the GPU idle) */
		(void)sgu_pc_cmd(0x04, 1u << 16);
		(void)sgu_pc_cmd(0x07, 1u << 17);
		(void)sgu_pc_cmd(0x03, 0);
		return;
	}
	volatile uint32_t *d = (volatile uint32_t *)(sg_mem + SG_DATA_OFF + SGU_PC_OFF);
	for (unsigned i = 0; i < SGU_PC_BLOCKS * 64; i++) {
		d[i] = 0;
	}
	bool sampled = sgu_pc_cmd(0x04, 1u << 16);                         /* PRFCNT_SAMPLE */
	bool cleaned = sampled && sgu_pc_cmd(0x07, 1u << 17);               /* CLEAN_CACHES */
	if (!sampled || !cleaned) {
		sgu_pc_fail++;
		if (!sampled) sgu_pc_fail_s++; else sgu_pc_fail_c++;
	} else {
		unsigned b = ns >= 8000000 ? 0 : ns >= 4000000 ? 1 : ns >= 1000000 ? 2 : 3;
		sgu_pc_n[b]++;
		sgu_pc_us[b] += ns / 1000;
		unsigned cores = 0;
		for (unsigned blk = 0; blk < SGU_PC_BLOCKS; blk++) {
			unsigned k = blk < 2 ? blk : blk < 6 ? 2 : 3;       /* JM, tiler, four L2 slices, shader cores from block 6 */
			if (blk >= 6 && d[blk * 64 + 4] == 0 && d[blk * 64 + 26] == 0) {
				continue;       /* (a core that is not there, or idle: nothing counted) */
			}
			if (blk >= 6) {
				cores++;
			}
			for (unsigned i = 0; i < 64; i++) {
				sgu_pc_sum[b][k][i] += d[blk * 64 + i];
			}
		}
		sgu_pc_cores_seen = cores;
	}
	sg_wr(sg_gpu, 0x030, 0x03);                     /* PRFCNT_CLEAR, the GPU idle */
	delay(5);
	if (mach_absolute_time() >= sgu_pc_until) {
		sgu_pc_on = false;
		sg_wr(sg_gpu, PRFCNT_CONFIG, 0);
		sgu_pc_print();
	}
}
#define SGU_DUMP_ROWS 480
static struct { uint32_t us, gap; uint8_t fragment, idle; } sgu_dump_row[SGU_DUMP_ROWS];
static unsigned sgu_dump_n;
extern int proc_selfpid(void);
static uint32_t sg_clock_khz(void);
static uint32_t sgu_trace_run;                                  /* chains run since the queue was last empty */
static unsigned sgu_q_head, sgu_q_count, sgu_q_deepest;
static uint64_t sgu_q_seq, sgu_q_done;                  /* last number given, last number done */
static bool sgu_q_on, sgu_q_started;
static int sgu_q_checked;
static int sgu_q_nap_event;
static uint32_t sgu_q_nap_us = 50;                      /* boot-arg sgu_nap_us (10 to 1000) */
static uint32_t sgu_q_spin_us = 200;                    /* boot-arg sgu_spin_us (0 to 2000): looks 10 us apart before the first nap */
/*
 * boot-arg sgu_depth (16 to 256; default 256, the whole queue): how many chains may wait. A submit beyond it sleeps until
 * the queue is half that long. A frame is 20 to 40 chains; with the whole queue free the window server ran three frames
 * ahead of the GPU on average and up to ten (queued 55 ms on average in a 57 fps scroll: frames on time, each one late).
 */
static uint32_t sgu_q_depth = SGU_QUEUE;
/*
 * boot-arg sgu_flushred=0 turns it off (on by default; cooblg's Note9 port runs it, Scion's mali_flushred=): the Mali's flush reduction, as Linux's Panfrost driver uses it on this GPU.
 * Every chain is configured to clean and invalidate the GPU's caches when it starts and when it ends. With flush
 * reduction the chain also carries the GPU's flush count as it was when the chain was submitted (LATEST_FLUSH,
 * register 0x38, into the slot's FLUSH_ID_NEXT, 0x70), and the GPU leaves out the flush at the start when a flush
 * has happened since then: for a chain that waited in the queue behind another one, always. 1,100 small chains a
 * second each pay that flush today.
 */
static uint32_t sgu_flushred = 1;
/*
 * boot-arg sgu_irq=1 (off by default; NOT run on a phone): the queue's worker sleeps until the GPU's job interrupt says a
 * chain has ended instead of napping sgu_nap_us at a time and looking. The Mali's three lines, from Samsung's device tree
 * for this phone (mali@17500000, interrupts <0 282 0  0 281 0  0 283 0>, names JOB MMU GPU): SPI 282 (INTID 314) for the
 * job slots, 281 (313) for the MMU, 283 (315) for the GPU, all level-triggered; taken through the GIC-400 by
 * starlte_gic_spi_attach() (pexpert/arm/pe_fiq.c). Nothing about deciding that a chain is done changes: the worker still
 * reads the raw status registers and clears them in sgu_retire_locked(), the same code, the same faults, the same reset.
 * The interrupt only wakes it: the masks are set for the busy chain's slot (its done and failed bits), any MMU fault of AS0
 * or AS1 and the GPU's fault bits only while the worker sleeps, and the handler clears the masks (which lowers the line)
 * and wakes it. A sleep lasts sgu_irq_us at most (default 1000, 100 to 20000): then the worker looks as before. When the
 * chain is found done after such a timeout 16 times running, the interrupt is taken for lost and the worker naps and looks
 * as without sgu_irq for the rest of the boot, with a line on the console: a lost interrupt is today's behaviour, and the
 * queue cannot hang on one. With the queue only (sweetspeed&262144).
 */
#define GPU_IRQ_MASK            0x028
#define JOB_IRQ_MASK            0x1008
#define JOB_IRQ_STATUS          0x100c
#define MMU_IRQ_MASK            0x2008
#define SGU_INTID_JOB           314             /* SPI 282 */
#define SGU_INTID_MMU           313             /* SPI 281 */
#define SGU_INTID_GPU           315             /* SPI 283 */
#define SGU_MMU_BITS            0x00030003u     /* AS0 and AS1: page fault (n) and bus error (n + 16) */
#define SGU_GPU_BITS            0x81u           /* GPU_FAULT and MULTIPLE_GPU_FAULTS, what the polled path looks at */
static uint32_t sgu_irq_want;
static uint32_t sgu_irq_us = 1000;
static volatile bool sgu_irq_live;
static int sgu_irq_event;
static uint64_t sgu_irq_at, sgu_irq_n;                  /* the last interrupt's mach time; how many */
static struct sgu_irq_state sgu_irq_st;
/* How the worker saw a chain end (the ten-second "irq" line): by a look while it spun, after a nap, woken by the interrupt,
 * already when it set the masks, after a timed-out sleep (the interrupt late or lost). */
enum { SGU_SEEN_LOOK, SGU_SEEN_NAP, SGU_SEEN_IRQ, SGU_SEEN_ARMED, SGU_SEEN_LATE, SGU_SEEN_KINDS };
static uint64_t sgu_seen[SGU_SEEN_KINDS];
static uint64_t sgu_iw_lat, sgu_iw_lat_max, sgu_iw_wakes, sgu_iw_running;
/*
 * What one app chain's time is made of, switched at run time from the USB console, so one boot can A/B it. Off by
 * default: the queue runs exactly as before.
 *   kern.hakios.sgu_tm=1: every app chain is timed in parts: its wait in the queue; the worker's start (its locks, the
 *     barriers, the slot's registers); the GPU, from the start command to the job interrupt (armed for this at the start,
 *     sgu_irq's handler stamps it: needs the boot-arg sgu_irq=1, else the GPU part is what the worker saw); the worker's
 *     lag after that interrupt; and the GPU standing idle between one chain's end and the start of the next chain that
 *     was already waiting. A ten-second "STARLTE GPU QUEUE time" line: per kind (fragment chains on slot 0,
 *     vertex/tiler/compute on slot 1) the GPU part as counts and milliseconds in eight bins, then the idle gaps, the
 *     cores the worker saw chains end on (A55s 0-3, M3s 4-7), whether sgu_flushred is on, and the GPU clock.
 *   kern.hakios.sgu_spin_us, sgu_nap_us: the boot-args of those names, at run time.
 */
static uint32_t sgu_tm;
/*
 * kern.hakios.sgu_busyspin N (0 off, 1 to 50): the worker's looks are N us apart and spun, not slept. delay() blocks on a
 * timer on this port unless preemption or interrupts are off: no CPU registers a power-gate latency, so cpu_idle_latency is
 * 0 and ml_delay_should_spin() is always false; delay(10) then wakes 40 to 50 us later, which is most of a small chain's
 * time. The look's wait (sgu_tm: "looks waited") says what a look really cost.
 */
static uint32_t sgu_busyspin;
static uint64_t sgu_tm_lookw, sgu_tm_lookn;
#define SGU_TM_BINS 8u                                  /* GPU part under 25, 50, 100, 200, 400, 800, 1600 us and above */
static struct {
	uint64_t n, gpu, irq_n, lag, lag_max, pre, qwait;
	uint64_t bin_n[SGU_TM_BINS], bin_gpu[SGU_TM_BINS];
} sgu_tm_k[2];
static uint64_t sgu_tm_gap, sgu_tm_gaps, sgu_tm_gap_max, sgu_tm_cpu_big, sgu_tm_cpu_lit;

/* `us` microseconds, spun (see sgu_busyspin) */
static void
sgu_spin(uint32_t us)
{
	uint64_t span = 0;
	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &span);
	uint64_t end = mach_absolute_time() + span;
	while (mach_absolute_time() < end) {
		__asm__ volatile ("yield");
	}
}

/* Interrupt context, interrupts off: the GPU's lines down (their masks cleared), the worker woken. Nothing is cleared. */
static void
sgu_irq_handler(__unused void *context, __unused uint32_t intid)
{
	sg_wr(sg_gpu, JOB_IRQ_MASK, 0);
	sg_wr(sg_gpu, MMU_IRQ_MASK, 0);
	sg_wr(sg_gpu, GPU_IRQ_MASK, 0);
	(void)sg_rd(sg_gpu, JOB_IRQ_STATUS);            /* (the writes have landed before the interrupt is ended) */
	__atomic_store_n(&sgu_irq_at, mach_absolute_time(), __ATOMIC_RELAXED);
	__atomic_fetch_add(&sgu_irq_n, 1, __ATOMIC_RELAXED);
	thread_wakeup((event_t)&sgu_irq_event);
}

/* The masks: job bits `job` (0: all three lines quiet). */
static void
sgu_irq_arm(uint32_t job)
{
	if (job == 0) {
		sg_wr(sg_gpu, JOB_IRQ_MASK, 0);
		sg_wr(sg_gpu, MMU_IRQ_MASK, 0);
		sg_wr(sg_gpu, GPU_IRQ_MASK, 0);
		return;
	}
	sg_wr(sg_gpu, GPU_IRQ_MASK, SGU_GPU_BITS);
	sg_wr(sg_gpu, MMU_IRQ_MASK, SGU_MMU_BITS);
	sg_wr(sg_gpu, JOB_IRQ_MASK, job);
}

/* What sgu_retire_locked() stops looking at: the slot's done or failed bit, any MMU fault, a GPU fault. */
static bool
sgu_irq_pending(uint32_t job)
{
	return (sg_rd(sg_gpu, JOB_IRQ_RAWSTAT) & job) || sg_rd(sg_gpu, MMU_IRQ_RAWSTAT) || (sg_rd(sg_gpu, GPU_IRQ_RAWSTAT) & SGU_GPU_BITS);
}

/* The worker, its chain on slot js still running: asleep until the interrupt or sgu_irq_us. How it ended (SGU_SEEN_*). */
static unsigned
sgu_irq_wait(unsigned js)
{
	uint32_t job = (1u << js) | (1u << (js + 16));
	uint64_t armed = mach_absolute_time(), deadline;
	uint64_t irq_before = __atomic_load_n(&sgu_irq_n, __ATOMIC_ACQUIRE);
	clock_interval_to_deadline(sgu_irq_us, NSEC_PER_USEC, &deadline);
	/* (the wait is in place before the masks are set: an interrupt at once still wakes it) */
	assert_wait_deadline((event_t)&sgu_irq_event, THREAD_UNINT, deadline);
	sgu_irq_arm(job);
	if (sgu_irq_pending(job)) {
		sgu_irq_arm(0);
		clear_wait(current_thread(), THREAD_AWAKENED);
		sgu_irq_record_armed(&sgu_irq_st);
		return SGU_SEEN_ARMED;
	}
	wait_result_t woke = thread_block(THREAD_CONTINUE_NULL);
	if (woke == THREAD_AWAKENED) {
		sgu_irq_arm(0);
		uint64_t at = __atomic_load_n(&sgu_irq_at, __ATOMIC_RELAXED), now = mach_absolute_time();
		uint64_t now_ns = 0;
		absolutetime_to_nanoseconds(now, &now_ns);
		if (at >= armed && now >= at) {
			sgu_iw_lat += now - at;
			if (now - at > sgu_iw_lat_max) {
				sgu_iw_lat_max = now - at;
			}
			sgu_iw_wakes++;
		}
		(void)sgu_irq_on_wait(&sgu_irq_st, 1, 1, 1, now_ns);
		return SGU_SEEN_IRQ;
	}
	/* The sleep timed out: read the chain's state before the masks go, then count interrupts again (one that came
	 * as the sleep ran out is a race, not a lost interrupt). */
	bool pending = sgu_irq_pending(job);
	sgu_irq_arm(0);
	(void)sg_rd(sg_gpu, JOB_IRQ_STATUS);
	uint64_t irq_after = __atomic_load_n(&sgu_irq_n, __ATOMIC_ACQUIRE);
	uint64_t now = mach_absolute_time(), now_ns = 0;
	absolutetime_to_nanoseconds(now, &now_ns);
	int out = sgu_irq_on_wait(&sgu_irq_st, 0, irq_after != irq_before, pending ? 1 : 0, now_ns);
	if (out == SGU_WAIT_IRQ) {
		uint64_t at = __atomic_load_n(&sgu_irq_at, __ATOMIC_RELAXED);
		if (at >= armed && now >= at) {
			sgu_iw_lat += now - at;
			if (now - at > sgu_iw_lat_max) {
				sgu_iw_lat_max = now - at;
			}
			sgu_iw_wakes++;
		}
		return SGU_SEEN_IRQ;
	}
	if (out == SGU_WAIT_NAP) {
		sgu_iw_running++;                       /* (a long chain: asleep again after a look) */
		return SGU_SEEN_NAP;
	}
	if (out == SGU_WAIT_LOST) {
		sgu_irq_live = false;
		printf("STARLTE GPU QUEUE: the job interrupt did not come for %u chains running (%llu taken in all): %s\n",
		    SGU_IRQ_MISS_LIMIT, irq_after,
		    sgu_irq_st.given_up ? "naps and looks from now on (recovery limit)" : "naps and looks with backoff recovery");
	}
	return SGU_SEEN_LATE;
}

/* sgu_q_enabled(), once, with the queue on and sgu_irq=1: the masks cleared, the three lines taken. */
static void
sgu_irq_attach(void)
{
	sgu_irq_arm(0);                                 /* (no sleeper yet; and the handler takes no lock either) */
	kern_return_t job = starlte_gic_spi_attach(SGU_INTID_JOB, false, sgu_irq_handler, NULL);
	kern_return_t mmu = KERN_FAILURE, gpu = KERN_FAILURE;
	if (job == KERN_SUCCESS) {
		/* (without these an MMU or GPU fault is seen at the end of the sleep instead, by the same look as now) */
		mmu = starlte_gic_spi_attach(SGU_INTID_MMU, false, sgu_irq_handler, NULL);
		gpu = starlte_gic_spi_attach(SGU_INTID_GPU, false, sgu_irq_handler, NULL);
		sgu_irq_live = true;
	}
	sgu_irq_state_init(&sgu_irq_st, job == KERN_SUCCESS ? 1 : 0);
	printf("STARLTE GPU QUEUE: the job interrupt (INTID %u) %s (%d), MMU's (%u) %d, GPU's (%u) %d; a sleep lasts %u us at most\n",
	    SGU_INTID_JOB, job == KERN_SUCCESS ? "attached" : "NOT attached: naps and looks as before", job, SGU_INTID_MMU, mmu,
	    SGU_INTID_GPU, gpu, sgu_irq_us);
}

/* sgu_pri: kern/sched.h's BASEPRI_KERNEL (81) and MAXPRI_KERNEL (95), which a BSD file does not see */
#define SGU_PRI_KERNEL  81
#define SGU_PRI_MOST    95
static LCK_MTX_DECLARE(sgu_q_lock, &sg_lck_grp);
static LCK_MTX_DECLARE(sgu_q_nap_lock, &sg_lck_grp);

/* sg_lock held. 0: nothing on the GPU any more; EBUSY: still running (block false); EIO: failed. */
static int
sgu_retire_locked(bool block)
{
	if (!sgu_busy) {
		return 0;
	}
	unsigned js = sgu_busy_js;
	uint64_t deadline = 0;
	nanoseconds_to_absolutetime(2000ull * NSEC_PER_MSEC, &deadline);
	deadline += sgu_busy_t0;
	uint32_t jirq = 0, mirq = 0, girq = 0;
	for (unsigned spins = 0;; spins++) {
		jirq = sg_rd(sg_gpu, JOB_IRQ_RAWSTAT);
		mirq = sg_rd(sg_gpu, MMU_IRQ_RAWSTAT);
		girq = sg_rd(sg_gpu, GPU_IRQ_RAWSTAT);
		if ((jirq & ((1u << js) | (1u << (js + 16)))) || mirq || (girq & 0x81)) {
			break;
		}
		/* (the queue's worker only ever looks: its looks must end a hung chain too) */
		if (mach_absolute_time() >= deadline && (block || sgu_q_on)) {
			break;
		}
		if (!block) {
			return EBUSY;
		}
		delay(spins < 1500 ? 1 : 20);
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - sgu_busy_t0, &ns);
	bool ok = (jirq & (1u << js)) && !(jirq & (1u << (js + 16))) && !mirq && !(girq & 0x81);
	if (!ok) {
		/*
		 * Where the slot stopped, read before the reset clears it: JS_HEAD (0x00/0x04) is the job the
		 * slot is on, JS_TAIL (0x08/0x0c) the job it ran last; with the chain's first job they say
		 * which job of the chain never finished (N9's hangs said only js_status=0x8, active).
		 */
		const uint32_t jsb = JS_BASE(js);
		const uint64_t head = ((uint64_t)sg_rd(sg_gpu, jsb + 0x04) << 32) | sg_rd(sg_gpu, jsb + 0x00);
		const uint64_t tail = ((uint64_t)sg_rd(sg_gpu, jsb + 0x0c) << 32) | sg_rd(sg_gpu, jsb + 0x08);
		printf("STARLTE GPU USER: async chain %#llx req %#x FAILED after %llu us: irq=%#x mmu=%#x gpu=%#x "
		    "js_status=%#x as_fault=%#x@%#x js%u head=%#llx tail=%#llx\n", sgu_busy_jc, sgu_busy_req,
		    ns / 1000, jirq, mirq, girq, sg_rd(sg_gpu, jsb + 0x24), sg_rd(sg_gpu, ASN(1) + 0x1c),
		    sg_rd(sg_gpu, ASN(1) + 0x20), js, head, tail);
		sgu_stats_say("a failed chain");
	}
	if (sgu_side && ok) {
		/* (the chain beside it is still running: its bits and any fault of its stay for its own look) */
		sg_wr(sg_gpu, JOB_IRQ_CLEAR, (1u << js) | (1u << (js + 16)));
		sgu_both_abs += mach_absolute_time() - sgu_side_t0;
	} else {
		sg_wr(sg_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
		sg_wr(sg_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	}
	if (ok && !sgu_side) {
		sgu_pc_take(sgu_busy_req, ns);
	}
	sgu_busy = false;
	sgu_seq_done = sgu_seq_sub - (sgu_side ? 1 : 0);
	sgu_jobs++;
	sgu_as_gpu_ns += ns;
	if (ns > sgu_as_gpu_max) {
		sgu_as_gpu_max = ns;
	}
	if (!ok) {
		sgu_faults++;
		if (sgu_side) {
			/* (a fault names no slot, and the reset ends both) */
			printf("STARLTE GPU USER: the chain beside it, %#llx req %#x, is lost with it\n", sgu_side_jc, sgu_side_req);
			sgu_side = false;
			sgu_seq_done = sgu_seq_sub;
			sgu_jobs++;
		}
		sgu_recover();
	}
	if (sgu_side) {
		sgu_busy_js = sgu_side_js;
		sgu_busy_jc = sgu_side_jc;
		sgu_busy_req = sgu_side_req;
		sgu_busy_t0 = sgu_side_t0;
		sgu_side = false;
		sgu_busy = true;
		if (block) {
			int beside = sgu_retire_locked(true);
			return ok ? beside : EIO;
		}
	}
	return ok ? 0 : EIO;
}

/* A slot's next chain: where it starts, every shader core, AS1 with its cache flushes. */
static void
sgu_slot_next(uint32_t slot, uint64_t jc, uint32_t flush, uint32_t flushes)
{
	sg_wr(sg_gpu, slot + 0x40, (uint32_t)jc);                       /* HEAD_NEXT */
	sg_wr(sg_gpu, slot + 0x44, (uint32_t)(jc >> 32));
	sg_wr(sg_gpu, slot + 0x50, sgp_shaders);                        /* AFFINITY_NEXT */
	sg_wr(sg_gpu, slot + 0x54, 0);
	/* AS1, flushes at start and end, priority 8; with sgu_flushred the start's is left out when one happened since `flush` */
	uint32_t at_start = 3, at_end = 3;
	if (flushes & 0x100) {
		at_start = (flushes >> 4) & 3;
		at_end = flushes & 3;
	}
	sg_wr(sg_gpu, slot + 0x58, (8u << 16) | (at_start << 8) | (at_end << 12) | (sgu_flushred ? (1u << 14) : 0) | 1u);
	if (sgu_flushred) {
		sg_wr(sg_gpu, slot + 0x70, flush);                      /* FLUSH_ID_NEXT */
	}
}

/* sg_lock held, just before a chain starts: AS1 flushed if the last flush failed; descriptors out of write buffers */
static void
sgu_pre_start(void)
{
	if (sgu_as1_stale) {
		sgu_fl_replayed++;
		if (!sgu_flush_as1("before a chain", false)) {
			sgu_fl_replay_failed++;
		}
	}
	if (sgu_dsball) {
		(void)cpu_broadcast_xcall_simple(TRUE, sgu_dsb_here, NULL);
		sgu_dsball_n++;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* sg_lock held, nothing on the GPU: start the chain (`flush`: the GPU's flush count when it was submitted). */
static void
sgu_start_locked(uint64_t jc, uint32_t requirements, uint32_t flush)
{
	unsigned js = (requirements & 1) ? 0 : 1;
	uint32_t slot = JS_BASE(js);
	sgu_pre_start();
	sg_wr(sg_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	sgu_slot_next(slot, jc, flush, (sgu_pipe && (requirements & 1) && (requirements & SGU_REQ_HALF_NAMED)) ? sgu_pipe_main : 0);
	if (sgu_tm && sgu_irq_live) {
		sgu_irq_arm((1u << js) | (1u << (js + 16)));   /* (sgu_tm: the handler stamps the chain's end; it clears the masks) */
	}
	sgu_busy_js = js;
	sgu_busy_jc = jc;
	sgu_busy_req = requirements;
	sgu_busy_t0 = mach_absolute_time();
	sg_wr(sg_gpu, slot + 0x60, 1);                                  /* COMMAND_NEXT START */
	sgu_busy = true;
}

/* sg_lock held, a chain busy on the other slot and none beside it yet: start this one beside it (sgu_pipe). */
static void
sgu_start_side_locked(uint64_t jc, uint32_t requirements, uint32_t flush)
{
	unsigned js = (requirements & 1) ? 0 : 1;
	uint32_t slot = JS_BASE(js);
	sgu_pre_start();
	sg_wr(sg_gpu, JOB_IRQ_CLEAR, (1u << js) | (1u << (js + 16)));   /* (this slot's only: the busy chain's stay) */
	sgu_slot_next(slot, jc, flush, sgu_pipe_side);
	sgu_side_js = js;
	sgu_side_jc = jc;
	sgu_side_req = requirements;
	sgu_side_t0 = mach_absolute_time();
	sg_wr(sg_gpu, slot + 0x60, 1);                                  /* COMMAND_NEXT START */
	sgu_side = true;
	sgu_pipe_n++;
}

/* The queue's thread: one chain at a time, in order; naps (not a spin) while the GPU works. */
static void
sgu_q_worker(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t win_t0 = 0, win_gpu = 0, win_gpu_max = 0, win_wait = 0, win_n = 0, win_naps = 0;
	uint64_t pk_n[2] = { 0, 0 }, pk_gpu[2] = { 0, 0 }, pk_hist[2][6], pk_gap = 0, pk_gaps = 0, pk_prev_end = 0;
	struct { int pid; uint64_t n; } pk_pid[4];
	bzero(pk_hist, sizeof(pk_hist));
	bzero(pk_pid, sizeof(pk_pid));
	uint64_t side_seq = 0, side_began = 0;          /* sgu_pipe: the queued chain started beside the one before it, and when */
	for (;;) {
		lck_mtx_lock(&sgu_q_lock);
		while (sgu_q_count == 0) {
			lck_mtx_sleep(&sgu_q_lock, LCK_SLEEP_DEFAULT, (event_t)&sgu_q_count, THREAD_UNINT);
		}
		uint64_t jc = sgu_q[sgu_q_head].jc, seq = sgu_q[sgu_q_head].seq, queued = sgu_q[sgu_q_head].queued;
		uint32_t req = sgu_q[sgu_q_head].req, flush = sgu_q[sgu_q_head].flush;
		int pk_owner = sgu_q[sgu_q_head].pid;
		unsigned seen = SGU_SEEN_LOOK;
		lck_mtx_unlock(&sgu_q_lock);

		lck_mtx_lock(&sg_lock);
		uint64_t began, cmd_at;
		if (side_seq == seq) {
			began = side_began;                     /* (it has been running beside the chain before it) */
			cmd_at = began;
		} else {
			if (sgu_busy) {
				(void)sgu_retire_locked(true);  /* (a chain of a client without the queue) */
			}
			began = mach_absolute_time();
			sgu_start_locked(jc, req, flush);
			cmd_at = sgu_busy_t0;
			sgu_seq_sub++;
		}
		lck_mtx_unlock(&sg_lock);
		/* sgu_pipe, sgu_slots=2: a fragment chain that names its half of the tiler heap may have the next chain beside it */
		bool pipe = (sgu_pipe || sgu_slots == 2) && (req & 1) && (req & SGU_REQ_HALF_NAMED) && side_seq < seq;
		for (unsigned looks = 0;; looks++) {
			uint64_t njc = 0, nseq = 0;
			uint32_t nreq = 0, nflush = 0;
			if (pipe) {
				lck_mtx_lock(&sgu_q_lock);
				if (sgu_q_count >= 2) {
					unsigned at = (sgu_q_head + 1) % SGU_QUEUE;
					nreq = sgu_q[at].req;
					bool halves = !(nreq & 1) && (nreq & SGU_REQ_HALF_NAMED) && ((nreq ^ req) & SGU_REQ_HALF_SECOND);
					/* (sgu_slots=2: and its client's word that it may, given for this chain, by the same process) */
					bool may = sgu_pipe || ((nreq & SGU_REQ_BESIDE_OK) && sgu_q[at].pid == pk_owner);
					if (halves && !may) {
						sgu_beside_refused++;
					}
					if (halves && may) {
						njc = sgu_q[at].jc;
						nseq = sgu_q[at].seq;
						nflush = sgu_q[at].flush;
					}
					pipe = false;           /* (the chain behind this one is what it is: looked at once) */
				}
				lck_mtx_unlock(&sgu_q_lock);
			}
			lck_mtx_lock(&sg_lock);
			/* (the present or a client without the queue may have retired it for us: then it is not the busy chain) */
			int state = (sgu_busy && sgu_busy_jc == jc) ? sgu_retire_locked(false) : 0;
			unsigned busy_js = sgu_busy_js;
			if (state == EBUSY && nseq != 0 && !sgu_side) {
				sgu_start_side_locked(njc, nreq, nflush);
				sgu_seq_sub++;
				side_seq = nseq;
				side_began = sgu_side_t0;
			}
			lck_mtx_unlock(&sg_lock);
			if (state != EBUSY) {
				sgu_seen[seen]++;
				break;
			}
			uint32_t step = sgu_busyspin ? sgu_busyspin : 10;
			if (looks < sgu_q_spin_us / step) {
				uint64_t lw = sgu_tm ? mach_absolute_time() : 0;
				if (sgu_busyspin) {
					sgu_spin(step);
				} else {
					delay(10);
				}
				if (sgu_tm) {
					sgu_tm_lookw += mach_absolute_time() - lw;
					sgu_tm_lookn++;
				}
				continue;
			}
			if (!sgu_irq_live && sgu_irq_st.attached && !sgu_irq_st.given_up) {
				uint64_t now_ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
				if (sgu_irq_should_recover(&sgu_irq_st, now_ns)) {
					starlte_gic_spi_rearm(SGU_INTID_JOB);
					starlte_gic_spi_rearm(SGU_INTID_MMU);
					starlte_gic_spi_rearm(SGU_INTID_GPU);
					sgu_irq_live = true;
					printf("STARLTE GPU QUEUE: re-trying job interrupt after polling (recovery %u, backoff %llu ms)\n",
					    sgu_irq_st.recovers, sgu_irq_st.backoff_ns / 1000000ULL);
				}
			}
			if (sgu_irq_live) {
				seen = sgu_irq_wait(busy_js);
				continue;
			}
			seen = SGU_SEEN_NAP;
			uint64_t nap;
			clock_interval_to_deadline(sgu_q_nap_us, NSEC_PER_USEC, &nap);
			lck_mtx_lock(&sgu_q_nap_lock);
			(void)lck_mtx_sleep_deadline(&sgu_q_nap_lock, LCK_SLEEP_DEFAULT, (event_t)&sgu_q_nap_event, THREAD_UNINT, nap);
			lck_mtx_unlock(&sgu_q_nap_lock);
			win_naps++;
		}
		uint64_t ended = mach_absolute_time();
		if (sgu_tm) {
			static uint64_t tm_prev_end;
			unsigned k = (req & 1) ? 0 : 1;
			uint64_t irq_at = __atomic_load_n(&sgu_irq_at, __ATOMIC_RELAXED), hw_end = ended, ns = 0;
			bool by_irq = sgu_irq_live && irq_at >= cmd_at && irq_at <= ended;
			if (by_irq) {
				hw_end = irq_at;
				absolutetime_to_nanoseconds(ended - irq_at, &ns);
				sgu_tm_k[k].irq_n++;
				sgu_tm_k[k].lag += ns;
				if (ns > sgu_tm_k[k].lag_max) {
					sgu_tm_k[k].lag_max = ns;
				}
			}
			absolutetime_to_nanoseconds(hw_end - cmd_at, &ns);
			unsigned bin = 0;
			for (uint64_t lim = 25000; bin < SGU_TM_BINS - 1 && ns >= lim; lim *= 2) {
				bin++;
			}
			sgu_tm_k[k].n++;
			sgu_tm_k[k].gpu += ns;
			sgu_tm_k[k].bin_n[bin]++;
			sgu_tm_k[k].bin_gpu[bin] += ns;
			absolutetime_to_nanoseconds(cmd_at - began, &ns);
			sgu_tm_k[k].pre += ns;
			absolutetime_to_nanoseconds(began - queued, &ns);
			sgu_tm_k[k].qwait += ns;
			if (tm_prev_end != 0 && queued < tm_prev_end && cmd_at > tm_prev_end) {
				absolutetime_to_nanoseconds(cmd_at - tm_prev_end, &ns);   /* the GPU idle with this chain waiting */
				sgu_tm_gap += ns;
				sgu_tm_gaps++;
				if (ns > sgu_tm_gap_max) {
					sgu_tm_gap_max = ns;
				}
			}
			tm_prev_end = hw_end;
			if (cpu_number() >= 4) {
				sgu_tm_cpu_big++;
			} else {
				sgu_tm_cpu_lit++;
			}
		}

		lck_mtx_lock(&sgu_q_lock);
		sgu_q_head = (sgu_q_head + 1) % SGU_QUEUE;
		sgu_q_count--;
		__atomic_store_n(&sgu_q_done, seq, __ATOMIC_RELEASE);  /* (read without the lock by starlte_gpu_user_done) */
		sgu_trace_run++;
		if (sgu_q_count == 0) {
			sweet_fb_trace_event('E', sgu_trace_run);
			sgu_trace_run = 0;
		}
		unsigned deepest = sgu_q_deepest;
		lck_mtx_unlock(&sgu_q_lock);
		wakeup((caddr_t)&sgu_q_done);
		wakeup((caddr_t)&sgu_q_head);                   /* (room in the queue) */

		if (sgu_dump != 0 && sgu_dump_n < SGU_DUMP_ROWS && starlte_touch_script_t0 != 0 && began > starlte_touch_script_t0) {
			static uint64_t dump_prev_end;
			uint64_t since = 0, ran = 0;
			absolutetime_to_nanoseconds(began - starlte_touch_script_t0, &since);
			absolutetime_to_nanoseconds(ended - began, &ran);
			if (since >= (uint64_t)sgu_dump * NSEC_PER_SEC + 200 * NSEC_PER_MSEC) {
				sgu_dump_row[sgu_dump_n].us = (uint32_t)(ran / 1000);
				sgu_dump_row[sgu_dump_n].fragment = (req & 1) != 0;
				sgu_dump_row[sgu_dump_n].idle = queued > dump_prev_end;
				uint64_t gap_ns = 0;
				if (dump_prev_end != 0 && queued <= dump_prev_end && began > dump_prev_end) {
					absolutetime_to_nanoseconds(began - dump_prev_end, &gap_ns);
				}
				sgu_dump_row[sgu_dump_n].gap = (uint32_t)(gap_ns / 1000);
				if (++sgu_dump_n == SGU_DUMP_ROWS) {
					for (unsigned i = 0; i < SGU_DUMP_ROWS; i += 16) {
						char line[320];
						unsigned at = 0;
						for (unsigned k = i; k < i + 16 && k < SGU_DUMP_ROWS; k++) {
							at += scnprintf(line + at, sizeof(line) - at, " %s%c%u+%u", sgu_dump_row[k].idle ? "." : "",
							    sgu_dump_row[k].fragment ? 'f' : 'v', sgu_dump_row[k].us, sgu_dump_row[k].gap);
						}
						printf("STARLTE GPU DUMP %3u:%s\n", i, line);
					}
				}
			}
			dump_prev_end = ended;
		}
		if (sgu_prof) {
			unsigned kind = (req & 1) ? 0 : 1;
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(ended - began, &ns);
			pk_n[kind]++;
			pk_gpu[kind] += ended - began;
			pk_hist[kind][ns < 100000 ? 0 : ns < 200000 ? 1 : ns < 400000 ? 2 : ns < 800000 ? 3 : ns < 1600000 ? 4 : 5]++;
			if (pk_prev_end != 0 && queued < pk_prev_end && began > pk_prev_end) {
				pk_gap += began - pk_prev_end;          /* it was waiting when the chain before it ended */
				pk_gaps++;
			}
			pk_prev_end = ended;
			unsigned slot = 4;
			for (unsigned i = 0; i < 4; i++) {
				if (pk_pid[i].pid == pk_owner || pk_pid[i].n == 0) {
					slot = i;
					break;
				}
			}
			if (slot < 4) {
				pk_pid[slot].pid = pk_owner;
				pk_pid[slot].n++;
			}
		}
		/* every 10 s: how many chains, how long the GPU ran them, how long they waited for their turn */
		win_n++;
		win_gpu += ended - began;
		win_wait += began - queued;
		if (ended - began > win_gpu_max) {
			win_gpu_max = ended - began;
		}
		if (win_t0 == 0) {
			win_t0 = queued;
		}
		uint64_t window = 0;
		absolutetime_to_nanoseconds(ended - win_t0, &window);
		if (window >= 10ull * NSEC_PER_SEC && win_n >= 50) {
			uint64_t gpu = 0, gmax = 0, wait = 0;
			absolutetime_to_nanoseconds(win_gpu, &gpu);
			absolutetime_to_nanoseconds(win_gpu_max, &gmax);
			absolutetime_to_nanoseconds(win_wait, &wait);
			printf("STARLTE GPU QUEUE (%llu s): %llu chains, gpu busy %llu%% avg %llu us (max %llu), queued avg %llu us, "
			    "deepest %u, %llu naps\n", window / NSEC_PER_SEC, win_n, gpu * 100 / window, gpu / win_n / 1000,
			    gmax / 1000, wait / win_n / 1000, deepest, win_naps);
			/* the fault hunt's counters, in the ten-second line whenever one of the rare ones moved */
			static uint64_t said_rare = 0;
			uint64_t rare = sgu_fl_fail + sgu_fl_retried + starlte_gpu_va_soon + starlte_gpu_kept;
			if (rare != said_rare) {
				said_rare = rare;
				sgu_stats_say("ten seconds");
			}
			if (sgu_prof) {
				uint64_t g[2] = { 0, 0 }, gap = 0;
				absolutetime_to_nanoseconds(pk_gpu[0], &g[0]);
				absolutetime_to_nanoseconds(pk_gpu[1], &g[1]);
				absolutetime_to_nanoseconds(pk_gap, &gap);
				printf("STARLTE GPU QUEUE prof: fragment %llu avg %llu us [%llu %llu %llu %llu %llu %llu], vertex/tiler %llu avg %llu us "
				    "[%llu %llu %llu %llu %llu %llu], idle between waiting chains avg %llu us (%llu), by pid %d:%llu %d:%llu %d:%llu, "
				    "beside another %llu\n",
				    pk_n[0], pk_n[0] ? g[0] / pk_n[0] / 1000 : 0, pk_hist[0][0], pk_hist[0][1], pk_hist[0][2], pk_hist[0][3],
				    pk_hist[0][4], pk_hist[0][5], pk_n[1], pk_n[1] ? g[1] / pk_n[1] / 1000 : 0, pk_hist[1][0], pk_hist[1][1],
				    pk_hist[1][2], pk_hist[1][3], pk_hist[1][4], pk_hist[1][5], pk_gaps ? gap / pk_gaps / 1000 : 0, pk_gaps,
				    pk_pid[0].pid, pk_pid[0].n, pk_pid[1].pid, pk_pid[1].n, pk_pid[2].pid, pk_pid[2].n, sgu_pipe_n);
				pk_n[0] = pk_n[1] = pk_gpu[0] = pk_gpu[1] = pk_gap = pk_gaps = 0;
				bzero(pk_hist, sizeof(pk_hist));
				bzero(pk_pid, sizeof(pk_pid));
			}
			if (sgu_irq_want || sgu_slots == 2 || sgu_pipe) {
				uint64_t lat = 0, lat_max = 0, both = 0;
				absolutetime_to_nanoseconds(sgu_iw_lat, &lat);
				absolutetime_to_nanoseconds(sgu_iw_lat_max, &lat_max);
				absolutetime_to_nanoseconds(sgu_both_abs, &both);
				printf("STARLTE GPU QUEUE irq: %s; chains seen done by a look %llu, after a nap %llu, by the interrupt %llu, "
				    "on arming %llu, after a timed-out sleep %llu; interrupt to wake avg %llu us max %llu (%llu), sleeps timed "
				    "out with the chain running %llu, interrupts %llu, raced %u, recoveries %u; slots: %u, beside another %llu, "
				    "both busy %llu us (%llu%%), refused without the client's word %llu\n",
				    !sgu_irq_want ? "off" : sgu_irq_live ? "on" : "LOST, polling", sgu_seen[SGU_SEEN_LOOK],
				    sgu_seen[SGU_SEEN_NAP], sgu_seen[SGU_SEEN_IRQ], sgu_seen[SGU_SEEN_ARMED], sgu_seen[SGU_SEEN_LATE],
				    sgu_iw_wakes ? lat / sgu_iw_wakes / 1000 : 0, lat_max / 1000, sgu_iw_wakes, sgu_iw_running,
				    __atomic_load_n(&sgu_irq_n, __ATOMIC_RELAXED), sgu_irq_st.raced_total, sgu_irq_st.recovers,
				    sgu_slots == 2 || sgu_pipe ? 2u : 1u, sgu_pipe_n, both / 1000,
				    window ? both * 100 / window : 0, sgu_beside_refused);
			}
			if (sgu_tm) {
				char kinds[2][300];
				for (unsigned k = 0; k < 2; k++) {
					unsigned at = 0;
					uint64_t n = sgu_tm_k[k].n ? sgu_tm_k[k].n : 1;
					at += scnprintf(kinds[k] + at, sizeof(kinds[k]) - at, "%s %llu: gpu avg %llu us, %llu ms [", k ? "vertex/tiler" :
					    "fragment", sgu_tm_k[k].n, sgu_tm_k[k].gpu / n / 1000, sgu_tm_k[k].gpu / 1000000);
					for (unsigned b = 0; b < SGU_TM_BINS; b++) {
						at += scnprintf(kinds[k] + at, sizeof(kinds[k]) - at, "%s%llu/%llu", b ? " " : "", sgu_tm_k[k].bin_n[b],
						    sgu_tm_k[k].bin_gpu[b] / 1000000);
					}
					at += scnprintf(kinds[k] + at, sizeof(kinds[k]) - at, "], seen %llu us after the interrupt (max %llu, %llu by it), "
					    "start %llu us, queued %llu us", sgu_tm_k[k].irq_n ? sgu_tm_k[k].lag / sgu_tm_k[k].irq_n / 1000 : 0,
					    sgu_tm_k[k].lag_max / 1000, sgu_tm_k[k].irq_n, sgu_tm_k[k].pre / n / 1000, sgu_tm_k[k].qwait / n / 1000);
				}
				/* (three lines: one this long was cut short on the console) */
				uint64_t lookw = 0;
				absolutetime_to_nanoseconds(sgu_tm_lookw, &lookw);
				printf("STARLTE GPU QUEUE time: %s\n", kinds[0]);
				printf("STARLTE GPU QUEUE time: %s\n", kinds[1]);
				printf("STARLTE GPU QUEUE time: GPU idle between waiting chains avg %llu us (%llu, max %llu); looks waited avg "
				    "%llu ns (%llu, %s); worker on A55 %llu M3 %llu; flushred %u; GPU clock %u kHz\n",
				    sgu_tm_gaps ? sgu_tm_gap / sgu_tm_gaps / 1000 : 0, sgu_tm_gaps, sgu_tm_gap_max / 1000,
				    sgu_tm_lookn ? lookw / sgu_tm_lookn : 0, sgu_tm_lookn, sgu_busyspin ? "spun" : "delay", sgu_tm_cpu_lit,
				    sgu_tm_cpu_big, sgu_flushred, sg_clock_khz());
				sgu_tm_lookw = sgu_tm_lookn = 0;
				bzero(sgu_tm_k, sizeof(sgu_tm_k));
				sgu_tm_gap = sgu_tm_gaps = sgu_tm_gap_max = sgu_tm_cpu_big = sgu_tm_cpu_lit = 0;
			}
			bzero(sgu_seen, sizeof(sgu_seen));
			sgu_iw_lat = sgu_iw_lat_max = sgu_iw_wakes = sgu_iw_running = 0;
			sgu_pipe_n = sgu_both_abs = sgu_beside_refused = 0;
			win_t0 = ended;
			win_gpu = win_gpu_max = win_wait = win_n = win_naps = 0;
			lck_mtx_lock(&sgu_q_lock);
			sgu_q_deepest = 0;
			lck_mtx_unlock(&sgu_q_lock);
		}
	}
}

/* Is the queue on (sweetspeed&262144)? Read once; the worker starts with the first chain. */
static bool
sgu_q_enabled(void)
{
	if (!sgu_q_checked) {
		lck_mtx_lock(&sgu_q_lock);
		if (!sgu_q_checked) {
			uint32_t nap = 0;
			if (PE_parse_boot_argn("sgu_nap_us", &nap, sizeof(nap)) && nap >= 10 && nap <= 1000) {
				sgu_q_nap_us = nap;
			}
			uint32_t spin = 0;
			if (PE_parse_boot_argn("sgu_spin_us", &spin, sizeof(spin)) && spin <= 2000) {
				sgu_q_spin_us = spin;
			}
			uint32_t depth = 0;
			if (PE_parse_boot_argn("sgu_depth", &depth, sizeof(depth)) && depth >= 16 && depth <= SGU_QUEUE) {
				sgu_q_depth = depth;
			}
			(void)PE_parse_boot_argn("sgu_flushmem", &sgu_flushmem, sizeof(sgu_flushmem));
			(void)PE_parse_boot_argn("sgu_dsball", &sgu_dsball, sizeof(sgu_dsball));
			uint32_t wc_sh = 0;
			if (PE_parse_boot_argn("sgu_wc_sh", &wc_sh, sizeof(wc_sh)) && (wc_sh == 0 || wc_sh == 2 || wc_sh == 3)) {
				sgu_wc_sh = wc_sh;
			}
			uint32_t wc_attr = 0;
			if (PE_parse_boot_argn("sgu_wc_attr", &wc_attr, sizeof(wc_attr)) && (wc_attr == 0 || wc_attr == 3 || wc_attr == 4)) {
				sgu_wc_attr = wc_attr;
			}
			(void)PE_parse_boot_argn("sgu_va_soon_ms", &starlte_gpu_va_soon_ms, sizeof(starlte_gpu_va_soon_ms));
			uint32_t flushred = 0;
			if (PE_parse_boot_argn("sgu_flushred", &flushred, sizeof(flushred))) {
				sgu_flushred = flushred != 0;
			}
			(void)PE_parse_boot_argn("sgu_prof", &sgu_prof, sizeof(sgu_prof));
			(void)PE_parse_boot_argn("sgu_pipe", &sgu_pipe, sizeof(sgu_pipe));
			(void)PE_parse_boot_argn("sgu_dump", &sgu_dump, sizeof(sgu_dump));
			(void)PE_parse_boot_argn("sgu_pc", &sgu_pc, sizeof(sgu_pc));
			(void)PE_parse_boot_argn("sgu_pipe_side", &sgu_pipe_side, sizeof(sgu_pipe_side));
			(void)PE_parse_boot_argn("sgu_pipe_main", &sgu_pipe_main, sizeof(sgu_pipe_main));
			uint32_t slots = 1;
			if (PE_parse_boot_argn("sgu_slots", &slots, sizeof(slots)) && slots == 2) {
				sgu_slots = 2;
			}
			(void)PE_parse_boot_argn("sgu_irq", &sgu_irq_want, sizeof(sgu_irq_want));
			uint32_t irq_us = 0;
			if (PE_parse_boot_argn("sgu_irq_us", &irq_us, sizeof(irq_us)) && irq_us >= 100 && irq_us <= 20000) {
				sgu_irq_us = irq_us;
			}
			sgu_q_on = (sweet_speed_flags() & 262144) != 0;
			sgu_q_checked = 1;
			printf("STARLTE GPU QUEUE: %s (sweetspeed&262144), spin %u us, nap %u us, depth %u, flush reduction %s, "
			    "two slots at once %s (flushes: side %#x main %#x)\n", sgu_q_on ? "on" : "off", sgu_q_spin_us, sgu_q_nap_us,
			    sgu_q_depth, sgu_flushred ? "on" : "off", sgu_pipe ? "on" : "off", sgu_pipe_side, sgu_pipe_main);
			if (sgu_q_on && sgu_irq_want) {
				sgu_irq_attach();
			}
			if (sgu_slots == 2) {
				printf("STARLTE GPU QUEUE: two slots (sgu_slots=2) for chains whose client says they may go beside "
				    "(requirement %#x, with the heap halves %#x/%#x)%s\n", SGU_REQ_BESIDE_OK, SGU_REQ_HALF_NAMED,
				    SGU_REQ_HALF_SECOND, sgu_q_on ? "" : ": NOT used, the queue is off");
			}
		}
		lck_mtx_unlock(&sgu_q_lock);
	}
	return sgu_q_on;
}

/*
 * The queue's run-time switches (see sgu_tm and sgu_busyspin above): kern.hakios.sgu_tm, sgu_busyspin, sgu_spin_us,
 * sgu_nap_us. arg2 is the largest value taken, and sgu_nap_us takes 10 at least. A change is said on the console.
 */
static int
sgu_knob_sysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	uint32_t *knob = arg1;
	int value = (int)*knob, error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0 || value > arg2) {
		return EINVAL;
	}
	if (knob == &sgu_q_nap_us && value < 10) {
		return EINVAL;
	}
	*knob = (uint32_t)value;
	printf("STARLTE GPU QUEUE: kern.hakios.%s=%#x (from the next chain)%s\n", oidp->oid_name, value,
	    knob == &sgu_tm && value && !sgu_irq_live ? ": the job interrupt is not attached (sgu_irq=1), so the GPU part is as the "
	    "worker saw it" : "");
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_tm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &sgu_tm, 1,
    sgu_knob_sysctl, "I", "time each app chain's parts, a ten-second line (0 off)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_busyspin, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &sgu_busyspin, 50,
    sgu_knob_sysctl, "I", "the worker's looks N us apart, spun rather than slept (0: delay(10), which sleeps on this port)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_spin_us, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &sgu_q_spin_us, 2000,
    sgu_knob_sysctl, "I", "the worker's looks before its first nap (boot-arg sgu_spin_us)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sgu_nap_us, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &sgu_q_nap_us, 1000,
    sgu_knob_sysctl, "I", "the worker's nap (boot-arg sgu_nap_us)");

/* A chain into the queue: its number. */
static uint64_t
sgu_q_enqueue(uint64_t jc, uint32_t requirements)
{
	lck_mtx_lock(&sgu_q_lock);
	if (!sgu_q_started) {
		thread_t thread;
		/*
		 * boot-arg sgu_pri=N (81 to 95; absent: 81, kernel_thread_start's BASEPRI_KERNEL, as before; NOT run on a phone): the
		 * worker's priority. Between two chains the GPU stands still until this thread runs again (after its nap or the
		 * job interrupt); a user thread with a time constraint (97 and up) or a kernel thread above 81 on its core delays
		 * that. 92 is BASEPRI_PREEMPT, what the touch screen's thread can be given (startouch=).
		 */
		uint32_t pri = 0;
		kern_return_t started = PE_parse_boot_argn("sgu_pri", &pri, sizeof(pri)) && pri > SGU_PRI_KERNEL && pri <= SGU_PRI_MOST ?
		    kernel_thread_start_priority(sgu_q_worker, NULL, (integer_t)pri, &thread) :
		    kernel_thread_start(sgu_q_worker, NULL, &thread);
		if (started == KERN_SUCCESS) {
			thread_set_thread_name(thread, "the Mali's app chains");
			thread_deallocate(thread);
			sgu_q_started = true;
		}
	}
	if (sgu_q_count >= sgu_q_depth) {
		/* (down to half: a submitter that woke for every chain done would ride the limit, one wake per chain) */
		while (sgu_q_count > sgu_q_depth / 2) {
			lck_mtx_sleep(&sgu_q_lock, LCK_SLEEP_DEFAULT, (event_t)&sgu_q_head, THREAD_UNINT);
		}
	}
	uint64_t seq = ++sgu_q_seq;
	unsigned at = (sgu_q_head + sgu_q_count) % SGU_QUEUE;
	sgu_q[at].jc = jc;
	sgu_q[at].req = requirements;
	sgu_q[at].flush = sgu_flushred ? sg_rd(sg_gpu, 0x38) : 0;       /* LATEST_FLUSH, as of this submit */
	sgu_q[at].seq = seq;
	sgu_q[at].pid = (sgu_prof || sgu_slots == 2) ? proc_selfpid() : 0;
	sgu_q[at].queued = mach_absolute_time();
	if (++sgu_q_count > sgu_q_deepest) {
		sgu_q_deepest = sgu_q_count;
	}
	if (sgu_q_count == 1) {
		sweet_fb_trace_event('B', 0);
	}
	lck_mtx_unlock(&sgu_q_lock);
	wakeup((caddr_t)&sgu_q_count);
	return seq;
}

/* How many app chains are queued or running (the framebuffer's sweetfb_prof asks at a tick that has no new frame). */
unsigned
starlte_gpu_user_pending(void)
{
	return sgu_q_count;
}

/*
 * The number of the last app chain the queue's worker has retired (0 also without the queue, where frames record no chain):
 * read without a lock by the framebuffer's vsync tick (sweetfb_nowait), which never sleeps for the GPU. The worker writes it
 * as it retires each chain, woken by the GPU's job interrupt with sgu_irq=1, so the tick sees a frame done by a load.
 */
uint64_t
starlte_gpu_user_done(void)
{
	return __atomic_load_n(&sgu_q_done, __ATOMIC_ACQUIRE);
}

/* The number of the last chain an app has submitted (0: none, or no queue): what a frame shown now must wait for. */
uint64_t
starlte_gpu_user_seq(void)
{
	if (!sgu_ready || !sgu_q_enabled()) {
		return 0;
	}
	lck_mtx_lock(&sgu_q_lock);
	uint64_t seq = sgu_q_seq;
	lck_mtx_unlock(&sgu_q_lock);
	return seq;
}

/* Start the chain (after the one before it); async false: and wait for it, as starlte_gpu_user_submit. */
int
starlte_gpu_user_submit2(uint64_t jc, uint32_t requirements, bool async, uint64_t *seq)
{
	if (!sgu_ready) {
		return ENODEV;
	}
	if (async && sgu_q_enabled()) {
		*seq = sgu_q_enqueue(jc, requirements);
		return 0;
	}
	lck_mtx_lock(&sg_lock);
	uint64_t t0 = mach_absolute_time(), ns = 0;
	if (sgu_busy) {
		(void)sgu_retire_locked(true);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		sgu_as_prev_waits++;
		sgu_as_prev_ns += ns;
	}
	sgu_start_locked(jc, requirements, sgu_flushred ? sg_rd(sg_gpu, 0x38) : 0);
	*seq = ++sgu_seq_sub;
	int ret = 0;
	if (!async) {
		ret = sgu_retire_locked(true);
	}
	sgu_as_n++;
	if (sgu_as_t0 == 0) {
		sgu_as_t0 = t0;
	}
	uint64_t window = 0;
	absolutetime_to_nanoseconds(t0 - sgu_as_t0, &window);
	if (window >= 10ull * NSEC_PER_SEC && sgu_as_n >= 50) {
		printf("STARLTE GPU ASYNC (%llu s): %llu chains, gpu avg %llu us (max %llu), next submit waited %llu x avg %llu us\n",
		    window / NSEC_PER_SEC, sgu_as_n, sgu_as_gpu_ns / sgu_as_n / 1000, sgu_as_gpu_max / 1000, sgu_as_prev_waits,
		    sgu_as_prev_waits ? sgu_as_prev_ns / sgu_as_prev_waits / 1000 : 0);
		sgu_as_n = sgu_as_prev_waits = sgu_as_prev_ns = sgu_as_gpu_ns = sgu_as_gpu_max = 0;
		sgu_as_t0 = t0;
	}
	lck_mtx_unlock(&sg_lock);
	return ret;
}

/* Wait until chain `seq` (0: every chain submitted so far) is done. 0, or ETIMEDOUT (block false and still running). */
int
starlte_gpu_user_wait_seq(uint64_t seq, bool block)
{
	if (!sgu_ready) {
		return 0;
	}
	if (sgu_q_enabled()) {
		/* asleep until the worker says so; 3 s at most (a hung chain is ended by the worker after 2 s) */
		uint64_t deadline;
		clock_interval_to_deadline(3000, NSEC_PER_MSEC, &deadline);
		lck_mtx_lock(&sgu_q_lock);
		if (seq == 0) {
			seq = sgu_q_seq;
		}
		while (block && sgu_q_done < seq && mach_absolute_time() < deadline) {
			(void)lck_mtx_sleep_deadline(&sgu_q_lock, LCK_SLEEP_DEFAULT, (event_t)&sgu_q_done, THREAD_UNINT, deadline);
		}
		int done = sgu_q_done >= seq ? 0 : ETIMEDOUT;
		lck_mtx_unlock(&sgu_q_lock);
		return done;
	}
	lck_mtx_lock(&sg_lock);
	if (seq == 0) {
		seq = sgu_seq_sub;
	}
	if (seq > sgu_seq_done) {
		(void)sgu_retire_locked(block);
	}
	int ret = seq <= sgu_seq_done ? 0 : ETIMEDOUT;
	lck_mtx_unlock(&sg_lock);
	return ret;
}

/*
 * Wait for one chain by its number, for at most timeout_ns (0: only look), and say how far the GPU has come (*done: the
 * number of the last chain finished). 0: that chain is done. For a client whose fences each stand for a chain of its own
 * (StarbiteMali's WAIT_SEQ): a wait for the whole queue holds a thread for work that is not its own.
 */
int
starlte_gpu_user_wait_seq_for(uint64_t seq, uint64_t timeout_ns, uint64_t *done)
{
	*done = seq;
	if (!sgu_ready) {
		return 0;
	}
	if (timeout_ns > 3000ull * NSEC_PER_MSEC) {
		timeout_ns = 3000ull * NSEC_PER_MSEC;   /* (as the other waits: a hung chain is ended by the worker after 2 s) */
	}
	if (sgu_q_enabled()) {
		uint64_t deadline;
		clock_interval_to_deadline((uint32_t)(timeout_ns / NSEC_PER_USEC), NSEC_PER_USEC, &deadline);
		lck_mtx_lock(&sgu_q_lock);
		if (seq > sgu_q_seq) {
			seq = sgu_q_seq;                /* (a number never given: nothing to wait for beyond what is queued) */
		}
		while (timeout_ns != 0 && sgu_q_done < seq && mach_absolute_time() < deadline) {
			(void)lck_mtx_sleep_deadline(&sgu_q_lock, LCK_SLEEP_DEFAULT, (event_t)&sgu_q_done, THREAD_UNINT, deadline);
		}
		*done = sgu_q_done;
		int ret = sgu_q_done >= seq ? 0 : ETIMEDOUT;
		lck_mtx_unlock(&sgu_q_lock);
		return ret;
	}
	lck_mtx_lock(&sg_lock);
	if (seq > sgu_seq_done) {
		(void)sgu_retire_locked(timeout_ns != 0);
	}
	*done = sgu_seq_done;
	int ret = seq <= sgu_seq_done ? 0 : ETIMEDOUT;
	lck_mtx_unlock(&sg_lock);
	return ret;
}

static void
sg_jobs(vm_offset_t pmu)
{
	if ((sg_rd(pmu, SG_PMU_G3D_STAT) & 0xf) != 0xf || !sg_gpu ||
	    (sg_rd(sg_gpu, GPU_ID) >> 16) != 0x6221) {
		printf("STARLTE GPU: stage 2: domain off or not a G72; no jobs\n");
		return;
	}
	vm_offset_t cmu = ml_io_map(SG_CMU_PA, 0x1000);
	if (!cmu || !(sg_rd(cmu, 0x140) & (1u << 29))) {
		printf("STARLTE GPU: stage 2: PLL_G3D not locked; no jobs\n");
		return;
	}
	uint8_t was = 0, now = 0;
	if (!starlte_pmic_read(1, SG_BUCK6, &was)) {
		printf("STARLTE GPU: stage 2: BUCK6 unreadable; no jobs\n");
		return;
	}
	/* 0x20 = 500 mV .. 0x70 = 1000 mV; anything else is not vdd_g3d as known. */
	if (was < 0x20 || was > 0x70) {
		printf("STARLTE GPU: stage 2: BUCK6 vsel %#x unexpected; no jobs\n", was);
		return;
	}
	bool volt = starlte_pmic_write(1, SG_BUCK6, SG_BUCK6_950MV);
	delay(1000);                                    /* ramp: well under 1 ms */
	(void)starlte_pmic_read(1, SG_BUCK6, &now);
	printf("STARLTE GPU: vdd_g3d BUCK6 %#x (%u uV) -> %#x (%u uV) %s\n", was,
	    300000u + was * 6250u, now, 300000u + now * 6250u,
	    volt && now == SG_BUCK6_950MV ? "ok" : "FAILED");
	if (!volt || now != SG_BUCK6_950MV) {
		goto restore;
	}
	sg_mem = ml_io_map((vm_offset_t)SG_MEM_PA, SG_MEM_BYTES);
	if (!sg_mem) {
		printf("STARLTE GPU: GPU memory mapping failed\n");
		goto restore;
	}
	uint32_t shaders = sg_rd(sg_gpu, SHADER_PRESENT_LO);
	sg_selftest_offscreen = !sg_selftest_visible();
	printf("STARLTE GPU: self-test draws %s\n", sg_selftest_offscreen ? "offscreen (the panel keeps the splash)" : "on the panel");
	if (sg_gpu_up(shaders)) {
		bool a = sg_write_value(0x000, 0x100, 3, 0, 0, shaders, "WRITE_VALUE zero");
		bool b = sg_write_value(0x200, 0x300, 7, 0x4554494252415453ull,
		    0x4554494252415453ull, shaders, "WRITE_VALUE STARBITE");
		printf("STARLTE GPU: stage 2 %s\n", a && b ? "PASSED" : "did not pass");
		if (a && b) {
			/* Stages 3 and 4 draw on the panel and read it back: hold
			 * SweetFramebuffer's CPU copies meanwhile (with 8 cores iOS
			 * is already presenting by now; one landed in the triangle
			 * check), and let a copy in flight finish first. */
			uint64_t hold;
			clock_interval_to_deadline(3, NSEC_PER_SEC, &hold);
			sweet_fb_hold_until = hold;
			sg_msleep(100);
			sg_stage3(shaders);
			/* Fresh reset, tables and AS0 for the draw, then again for
			 * the present (stage 5), which keeps the GPU powered. */
			bool drawn = sg_gpu_up(shaders) && sg_stage4(shaders);
			sweet_fb_hold_until = 0;
			sg_selftest_offscreen = false;      /* the present maps the real panel */
			if (drawn && sg_gpu_up(shaders)) {
				sg_clock_up();
				sgp_shaders = shaders;
				__atomic_thread_fence(__ATOMIC_RELEASE);
				sgp_ready = true;
				sgu_ready = sgu_setup();
				printf("STARLTE GPU: stage 6: GPU for apps %s (AS1, tables at %#llx)\n",
				    sgu_ready ? "ready" : "NOT ready", SGU_PT_PA);
				if (sgu_ready) {
					starbite_mali_publish();
				}
				printf("STARLTE GPU: stage 5: GPU present ready (%u x %u canvas), cores on, "
				    "vdd_g3d stays at 950 mV\n", SG_PRES_CANVAS_W, SG_PRES_CANVAS_H);
				return;
			}
		}
	}
	sg_selftest_offscreen = false;
	sg_cores_off();
restore:
	if (starlte_pmic_write(1, SG_BUCK6, was) && starlte_pmic_read(1, SG_BUCK6, &now)) {
		printf("STARLTE GPU: vdd_g3d BUCK6 back to %#x (%u uV)\n", now, 300000u + now * 6250u);
	}
}

/*
 * The GPU's clock: S-Boot leaves PLL_G3D at 260 MHz, the lowest level of the DT's gpu_dvfs_table
 * (572000 546000 455000 338000 299000 260000 kHz). Apps' frames wait for their jobs synchronously
 * (~340 us each, ~50 a frame while scrolling: half of every second, boot67), so the clock goes up
 * through ACPM DVFS (domain g3d = 4) before the present and apps start, and vdd_g3d is put back to
 * 950 mV in case ACPM's own table set it lower (the top of what this GPU is run at). Not locked
 * afterwards: back to 260 MHz. Boot-arg stargpu=0: S-Boot's clock; stargpu=KHZ: a level above.
 */
static uint32_t
sg_clock_khz(void)
{
	static vm_offset_t cmu;
	if (!cmu) {
		cmu = ml_io_map(SG_CMU_PA, 0x2000);
	}
	uint32_t con0 = cmu ? sg_rd(cmu, 0x140) : 0;
	uint64_t m = (con0 >> 16) & 0x3ff, p = (con0 >> 8) & 0x3f, s = con0 & 7;
	if (!(con0 & (1u << 29)) || !p) {
		return 0;                       /* not locked */
	}
	return (con0 & 0x10) ? (uint32_t)(26000ull * m / (p << s)) : 26000;
}

/*
 * boot-arg stargpu_mv=N (off by default; NOT run on a phone when written, 9 Dec 2026; scion-kernel docs/ios27/SMOOTH.md): the
 * supply vdd_g3d after the clock is raised, in mV, instead of the 950 mV every boot has run the GPU at since the first jobs
 * (stage 2 above). The APM's own table for this chip asks 737.5 mV at 572 MHz (perfmap=1 on phone 1: "G3D (DVFS 4):
 * ... 572000/737500"), which is what Samsung's kernel runs; 950 mV is (950 / 737.5)^2 = 1.66 x the GPU's dynamic power at the
 * same clock, i.e. heat, and the heat is what stops runs (85 C: the clock down to 455 MHz). N is taken only if the APM's table
 * can be read and has the asked level; it is raised to that level's voltage + 25 mV if below, and at most 950. Anything else:
 * 950 mV as before, said once. The thermal steps below only lower the clock, so the voltage stays enough for every rate.
 */
#define SG_MV_MARGIN_UV 25000u
#define SG_DVS_FLOOR_UV 800000u         /* mali_dvs: never below (Samsung's gpu_default_voltage) */

/*
 * The APM's G3D table (its fvmap, DVFS 4) as mali_dvs= takes it: read only, and refused unless it looks right -- 3 to 24
 * levels, the fastest first, every rate 100-1000 MHz and below the one before, every voltage 500-950 mV and not above the one
 * before (a slower level never needs more). The level of `khz`, or -1.
 */
static int
sg_dvs_table(uint32_t khz, uint32_t *lk, uint32_t *luv, uint32_t *n)
{
	int at = -1;

	*n = hakios_acpm_dvfs_table(4, lk, luv, SG_PERFMAP_LEVELS_MV, printf);
	if (*n < 3 || *n > SG_PERFMAP_LEVELS_MV) {
		printf("STARLTE GPU: mali_dvs: the APM's G3D table has %u levels: not used\n", *n);
		return -1;
	}
	for (uint32_t i = 0; i < *n; i++) {
		if (lk[i] < 100000u || lk[i] > 1000000u || luv[i] < 500000u || luv[i] > 950000u ||
		    (i > 0 && (lk[i] >= lk[i - 1] || luv[i] > luv[i - 1]))) {
			printf("STARLTE GPU: mali_dvs: the APM's G3D table looks wrong at level %u (%u kHz, %u uV): not used\n", i,
			    lk[i], luv[i]);
			return -1;
		}
		if (lk[i] == khz) {
			at = (int)i;
		}
	}
	if (at < 0) {
		printf("STARLTE GPU: mali_dvs: the APM's G3D table has no %u kHz level: not used\n", khz);
	}
	return at;
}

/*
 * vdd_g3d (the S2MPS18's BUCK6; no other rail) for the GPU's clock `khz`, as a B6OUT vsel:
 *   mali_dvs=1 (on by default; the Note9's from cooblg's port on Scion's ios-16.5 kernel, hakios.mali.c, his rule): the APM's
 *     own voltage for that level in its G3D table + 25 mV (SG_MV_MARGIN_UV), never below 800 mV, rounded up; the table refused
 *     (unreadable, or not as sg_dvs_table() wants it), the level not in it, or the result above 950 mV: 950 mV, the boot's
 *     voltage since the first jobs, said once. The level asked is never above the table's top (it is one of its rates), and the
 *     voltage never below its table value + the margin. The heat only ever lowers the clock (starlte_gpu_thermal()), and a
 *     slower level never needs more (the table's order is checked), so the voltage stays enough for every rate it takes.
 *     With 572 MHz and this chip's table (737500 uV at 572000 kHz, perfmap=1 on phone 1): 800 mV, not 950: (950/800)^2 = 1.41 x
 *     the GPU's dynamic power at the same clock, i.e. heat.
 *   mali_dvs=0: 950 mV as before.
 *   stargpu_mv=N (an explicit voltage, test only; NOT run on a phone): N mV if the table has the level, raised to its voltage +
 *     25 mV if below, at most 950, as before mali_dvs.
 */
static uint8_t
sg_vdd_vsel(uint32_t khz)
{
	uint32_t mv = 0, dvs = 1, lk[SG_PERFMAP_LEVELS_MV], luv[SG_PERFMAP_LEVELS_MV], n = 0, uv, vsel;
	int at;

	(void)PE_parse_boot_argn("stargpu_mv", &mv, sizeof(mv));
	(void)PE_parse_boot_argn("mali_dvs", &dvs, sizeof(dvs));
	if ((mv == 0 || mv >= 950) && dvs == 0) {
		printf("STARLTE GPU: mali_dvs=0: vdd_g3d 950 mV\n");
		return SG_BUCK6_950MV;
	}
	if ((at = sg_dvs_table(khz, lk, luv, &n)) < 0) {
		printf("STARLTE GPU: vdd_g3d 950 mV as before\n");
		return SG_BUCK6_950MV;
	}
	uv = luv[at] + SG_MV_MARGIN_UV;
	if (mv != 0 && mv < 950 && mv * 1000u > uv) {
		uv = mv * 1000u;                /* (stargpu_mv=: never below the table + the margin) */
	} else if (mv == 0 || mv >= 950) {
		uv = uv < SG_DVS_FLOOR_UV ? SG_DVS_FLOOR_UV : uv;
	}
	if (uv > 950000u) {
		printf("STARLTE GPU: mali_dvs: %u uV for %u kHz is above 950 mV: vdd_g3d 950 mV as before\n", uv, khz);
		return SG_BUCK6_950MV;
	}
	vsel = (uv - 300000u + 6249u) / 6250u;   /* rounded up: never below what was asked */
	printf("STARLTE GPU: %s: vdd_g3d %u uV at %u kHz (the APM's table %u uV + %u, at least %u), not 950 mV (mali_dvs=0 for "
	    "950)\n", mv != 0 && mv < 950 ? "stargpu_mv" : "mali_dvs", 300000u + vsel * 6250u, khz, luv[at], SG_MV_MARGIN_UV,
	    SG_DVS_FLOOR_UV);
	return (uint8_t)vsel;
}

static void
sg_clock_up(void)
{
	static const uint32_t levels[] = { 572000, 546000, 455000, 338000, 299000, 260000 };
	uint32_t want = 572000;
	PE_parse_boot_argn("stargpu", &want, sizeof(want));
	bool listed = false;
	for (unsigned i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
		listed |= levels[i] == want;
	}
	if (want == 0 || !listed) {
		printf("STARLTE GPU: clock left at %u kHz (stargpu=%u)\n", sg_clock_khz(), want);
		return;
	}
	uint32_t before = sg_clock_khz();
	bool sent = starlte_acpm_dvfs(4, want);
	delay(1000);
	uint8_t volt = 0, vsel = sg_vdd_vsel(want);
	bool v = starlte_pmic_write(1, SG_BUCK6, vsel) && starlte_pmic_read(1, SG_BUCK6, &volt);
	if (vsel != SG_BUCK6_950MV && (!v || volt != vsel)) {
		/* (the lower voltage not read back as asked: the boot's 950 mV again) */
		v = starlte_pmic_write(1, SG_BUCK6, SG_BUCK6_950MV) && starlte_pmic_read(1, SG_BUCK6, &volt);
		printf("STARLTE GPU: mali_dvs: BUCK6 read %#x, not %#x: 950 mV again (%s)\n", volt, vsel, v ? "ok" : "NOT SET");
	}
	uint32_t after = sg_clock_khz();
	printf("STARLTE GPU: clock %u -> %u kHz (asked %u, %s), vdd_g3d %s %u uV\n", before, after, want,
	    sent ? "sent" : "no reply", v ? "at" : "NOT SET,", 300000u + volt * 6250u);
	if (sent && after == 0) {
		(void)starlte_acpm_dvfs(4, 260000);
		printf("STARLTE GPU: PLL not locked at %u kHz: back to 260000 (%u kHz)\n", want, sg_clock_khz());
		return;
	}
	if (sent) {
		sg_boot_khz = want;             /* what the heat may take down and gives back (starlte_gpu_thermal) */
	}
}

/*
 * The GPU's clock and the heat. The clock above is raised once and stays, and until 17 November 2026 nothing in this
 * tree looked at the G3D's temperature: Android cools the GPU from 88 C, Scion's 16.5 governor from 85 (hakios.mali.c,
 * GOV_CAP1_MC and GOV_CAP2_MC). The same two limits here, with the same 5 degrees between going down and coming back:
 * 455 MHz at most from 85 C, 260 MHz (S-Boot's own) from 95 C, the boot's rate again below 80 C. Called by the TMU
 * driver with each reading of the G3D's sensor (bsd/dev/hakios.exynos_tmu.c, tmu=2 or 3); nothing if the clock was never
 * raised. stargpu_cool=0 turns this sensor's own limits off. The request is the one sg_clock_up() makes
 * (ACPM DVFS, domain 4), sent with no job chain running (sg_lock). The supply stays at the boot's 950 mV, which is
 * enough for every rate. A request the APM does not answer is tried again at the next reading.
 * at_least (9 Dec 2026): the thermal governor's level for the GPU (the hottest zone or the battery, hakios.thermal_gov.h:
 * 1 is 455 MHz at most, 2 is 260 MHz), which only ever adds to the sensor's own; it applies with stargpu_cool=0 too
 * (thermgov=0 turns it off) and without a G3D reading (its fail-safe).
 */
#define SG_COOL1_MC     85000
#define SG_COOL2_MC     95000
#define SG_COOL_HYST_MC 5000
#define SG_NOT_READ_MC  (-273000)

void
starlte_gpu_thermal(int32_t g3d_mc, unsigned at_least)
{
	static int cool_on = -1;
	static unsigned own;            /* the G3D sensor's own level, with its hysteresis */
	unsigned level = 0;
	uint32_t khz;
	bool sent;

	if (cool_on < 0) {
		uint32_t v = 1;

		PE_parse_boot_argn("stargpu_cool", &v, sizeof(v));
		cool_on = v != 0;
	}
	if (sg_boot_khz == 0) {
		return;
	}
	if (!cool_on) {
		own = 0;
	} else if (g3d_mc != SG_NOT_READ_MC) {
		if (g3d_mc >= SG_COOL1_MC || (own >= 1 && g3d_mc >= SG_COOL1_MC - SG_COOL_HYST_MC)) {
			level = 1;
		}
		if (g3d_mc >= SG_COOL2_MC || (own >= 2 && g3d_mc >= SG_COOL2_MC - SG_COOL_HYST_MC)) {
			level = 2;
		}
		own = level;
	}
	at_least = at_least > 2 ? 2 : at_least;
	level = own > at_least ? own : at_least;
	if (level == sg_cool_level) {
		return;
	}
	khz = level == 2 ? 260000 : level == 1 ? 455000 : sg_boot_khz;
	if (khz > sg_boot_khz) {
		khz = sg_boot_khz;              /* (a boot that asked for less than a limit: never above what it asked) */
	}
	lck_mtx_lock(&sg_lock);
	sent = starlte_acpm_dvfs(4, khz);
	lck_mtx_unlock(&sg_lock);
	if (g3d_mc == SG_NOT_READ_MC) {
		printf("STARLTE GPU: the G3D not read: %u kHz %s, thermgov level %u (%s; the clock reads %u kHz)\n", khz,
		    level > sg_cool_level ? "at most now" : "again", at_least, sent ? "sent" : "NO REPLY, tried again at the next "
		    "reading", sg_clock_khz());
	} else {
		printf("STARLTE GPU: the G3D at %d.%d C: %u kHz %s%s (%s; the clock reads %u kHz)\n", g3d_mc / 1000,
		    (g3d_mc < 0 ? -g3d_mc : g3d_mc) % 1000 / 100, khz, level > sg_cool_level ? "at most now" : "again",
		    at_least > own ? " (thermgov)" : "", sent ? "sent" : "NO REPLY, tried again at the next reading", sg_clock_khz());
	}
	if (sent) {
		sg_cool_level = level;
	}
}

/*
 * perfmap=1 (off by default; NOT run on a phone): once, with the 60 s probe below, the clocks that bound how long the GPU
 * takes over a frame, read only, for scion-kernel docs/ios27/PERFORMANCE.md. Nothing on this tree asks for a memory-bus
 * (MIF) or INT rate, so those are what the boot loader left; nobody had looked.
 *   - PLL_MIF's CON0 (CMU_MIF 0x1B800000 + 0x120: Samsung's cal-if for the 9810, cmucal-sfr.c, PLL_CON0_PLL_MIF; the same
 *     layout as PLL_G3D's: P [13:8], M [25:16], S [2:0], bit 29 stable, 26 MHz in), and PLL_G3D's as now.
 *   - The APM's own level tables (its "fvmap", read from its SRAM: hakios_acpm_dvfs_table()) for MIF (DVFS 0), INT (1) and
 *     G3D (4), and its answer to a rate query for each (it answers 0 for both CPU domains: hakios.exynos_cpufreq.c).
 * What to compare it with, from Samsung's tree for this phone (exynos9810-starlte_eur_open_26.dts): devfreq_mif's
 * freq_info <2093000 208000 1014000 208000 2093000 2093000> (initial, default QoS, suspend, min, max, reboot, in the order
 * exynos-devfreq.c reads them) and boot_info <40 1794000> (held at 1794 MHz for the first 40 s); gpu_dvfs_table asks for
 * MIF at 1794000 or more while the G3D runs at 546 or 572 MHz, and gpu_max_clock_limit is 572000. So: a MIF below 1794 MHz
 * would starve the GPU of bandwidth Samsung gives it at that clock; a G3D level above 572 MHz in the APM's table is what
 * 16.5's mali_max would add.
 * The registers read are ones Samsung's own kernel reads from the same exception level (its cal-if computes every PLL's
 * rate from CON0); the ACPM requests are the governor's (bsd/dev/hakios.exynos_acpm_dvfs.c: one get per domain).
 */
#define SG_CMU_MIF_PA           0x1B800000u
#define SG_PLL_CON0_MIF         0x120u
#define SG_PERFMAP_LEVELS       24

static uint32_t
sg_pll_khz(uint32_t con0)
{
	uint64_t m = (con0 >> 16) & 0x3ff, p = (con0 >> 8) & 0x3f, s = con0 & 7;
	if (!(con0 & (1u << 29)) || p == 0) {
		return 0;                       /* not stable: no rate */
	}
	return (con0 & 0x10) ? (uint32_t)(26000ull * m / (p << s)) : 26000;
}

static void
sg_perfmap_domain(uint32_t index, const char *name)
{
	uint32_t khz[SG_PERFMAP_LEVELS], uv[SG_PERFMAP_LEVELS], got = 0;
	char line[480];
	unsigned len = 0;

	uint32_t n = hakios_acpm_dvfs_table(index, khz, uv, SG_PERFMAP_LEVELS, printf);
	line[0] = 0;
	for (uint32_t l = 0; l < n && len < sizeof(line) - 24; l++) {
		len += (unsigned)snprintf(line + len, sizeof(line) - len, " %u/%u", khz[l], uv[l]);
	}
	int err = hakios_acpm_dvfs_get(index, &got);
	printf("STARLTE PERFMAP: %s (DVFS %u): the APM's levels, kHz/uV:%s; its answer to a rate query: %u kHz (%d)\n", name,
	    index, n ? line : " (not read)", got, err);
}

static void
sg_perfmap(void)
{
	uint32_t on = 0;

	if (!PE_parse_boot_argn("perfmap", &on, sizeof(on)) || on == 0) {
		return;
	}
	vm_offset_t mif = ml_io_map(SG_CMU_MIF_PA, 0x1000);
	vm_offset_t g3d = ml_io_map(SG_CMU_PA, 0x1000);
	uint32_t mif0 = mif ? sg_rd(mif, SG_PLL_CON0_MIF) : 0, g3d0 = g3d ? sg_rd(g3d, 0x140) : 0;
	printf("STARLTE PERFMAP: PLL_MIF CON0=%#x (%u kHz%s); PLL_G3D CON0=%#x (%u kHz); the G3D's rate asked at start %u kHz, "
	    "heat level %u (perfmap=1, read only)\n", mif0, sg_pll_khz(mif0), mif ? "" : ", NOT mapped", g3d0, sg_pll_khz(g3d0),
	    sg_boot_khz, sg_cool_level);
	sg_perfmap_domain(0, "MIF");
	sg_perfmap_domain(1, "INT");
	sg_perfmap_domain(4, "G3D");
}

static void
sg_thread(void *arg, __unused wait_result_t wr)
{
	int mode = (int)(uintptr_t)arg;
	vm_offset_t pmu = ml_io_map(SG_PMU_G3D_PA, 0x1000);
	if (!pmu) {
		printf("STARLTE GPU: PMU mapping failed\n");
		return;
	}
	/* Once early, once after the UI is up (in case something changed it). */
	sg_msleep(5000);
	sg_probe(pmu, "5s");
	if (mode >= 2) {
		/* After the touch thread's ACPM traffic (2 s) and before the UI. */
		sg_msleep(3000);
		sg_jobs(pmu);
	}
	sg_msleep(52000);
	sg_probe(pmu, "60s");
	sg_perfmap();
}

void
starlte_gpu_probe(void)
{
	int enabled = 2;
	thread_t thread;

	PE_parse_boot_argn("stargpu", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("STARLTE GPU: probe disabled\n");
		return;
	}
	if (kernel_thread_start(sg_thread, (void *)(uintptr_t)enabled, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * bsd/dev/starlte_warm.c (sweetwarm=, NOT run on a phone): before a warm restart hands the memory to the next kernel,
 * the GPU stops reading and writing it (its page tables and buffers are in this kernel's RAM): a soft reset, which ends
 * every job and the MMU's state, then its cores off. Called with interrupts off, after the warm restart's point of no
 * return, so it prints nothing (XNU panics on console output with interrupts off: the phone, 18 Nov): what it did is
 * written into `out` instead. The same registers and order as sg_soft_reset() and sg_cores_off(). Nothing when this
 * driver never mapped the GPU.
 */
void
starlte_gpu_quiesce(char *out, size_t outlen)
{
	uint32_t raw = 0;
	unsigned us;

	if (!sg_gpu) {
		snprintf(out, outlen, "no GPU mapped");
		return;
	}
	sg_wr(sg_gpu, GPU_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, GPU_COMMAND, 1);                  /* SOFT_RESET */
	for (us = 0; us < 10000; us += 10) {
		raw = sg_rd(sg_gpu, GPU_IRQ_RAWSTAT);
		if (raw & 0x100) {                      /* RESET_COMPLETED */
			break;
		}
		delay(10);
	}
	sg_wr(sg_gpu, GPU_IRQ_CLEAR, 0xffffffffu);
	sg_wr(sg_gpu, TILER_PWROFF_LO, sg_rd(sg_gpu, TILER_READY_LO));
	sg_wr(sg_gpu, SHADER_PWROFF_LO, sg_rd(sg_gpu, SHADER_READY_LO));
	delay(100);
	sg_wr(sg_gpu, L2_PWROFF_LO, sg_rd(sg_gpu, L2_READY_LO));
	delay(100);
	snprintf(out, outlen, "soft reset %s after %u us (rawstat %#x), cores off: ready shader=%#x tiler=%#x l2=%#x",
	    (raw & 0x100) ? "done" : "TIMEOUT", us, raw, sg_rd(sg_gpu, SHADER_READY_LO), sg_rd(sg_gpu, TILER_READY_LO),
	    sg_rd(sg_gpu, L2_READY_LO));
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
