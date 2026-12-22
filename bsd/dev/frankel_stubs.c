/*
 * Copyright (c) 2026 Scion Project. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * FRANKEL (Google Pixel 10, Tensor G5 "lga"): the S9's layer is built for this board too, and some of its files that
 * are compiled for every generic board call into the S9's own drivers (Exynos USB console, Mali-G72, PMIC over ACPM,
 * the S9's UFS root) or into SWEET's Qualcomm ones, which this tree does not carry. Each of those entry points is
 * answered here, on FRANKEL only (config option scion_frankel), by "not here": nothing below touches hardware.
 * In particular the PMIC calls refuse: no PMIC register of the Pixel is ever read or written by this kernel.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <pexpert/arm64/sweet_gic.h>
#include <sys/hakios.input.h>
#include <sys/hakios.starlte_gpu.h>

/* the kernel log ring the S9 keeps for its UFS/SD log (osfmk/console/serial_console.c, starlte_usbcon.c) */
void sweet_log_append(const char *c, int size);
void sweet_log_append(const char *c, int size) { (void)c; (void)size; }
void a5xelte_log_snapshot(const char **ring, uint32_t *size, uint64_t *total);
void
a5xelte_log_snapshot(const char **ring, uint32_t *size, uint64_t *total)
{
	*ring = NULL; *size = 0; *total = 0;
}

/* the S9's USB console verbs (hakios.dwc3.c) */
void hakios_input_console_button(const char *arg);
void hakios_input_console_button(const char *arg) { (void)arg; }
void hakios_input_console_touch(const char *arg);
void hakios_input_console_touch(const char *arg) { (void)arg; }
void hakios_exynos_cpufreq_touch(void);
void hakios_exynos_cpufreq_touch(void) { }

/*
 * Before the root is looked for (IOKitBSDInit.cpp), whatever it is on: Scion's own UFS driver (bsd/dev/hakios.ufs.c,
 * hakios.ufshc.c), the process sampler and QEMU's pointer and keyboard. Each does nothing without its boot argument:
 * ufs_native=4 ufs_native_soc=lga (lga-qemu in QEMU), sweetsample=NAME, virtio_input=1. So a run with its root in RAM can
 * look at the storage (ufs_native_step=1).
 */
#include <sys/hakios.frankel.h>
#include <sys/hakios.sweet_sample.h>

/*
 * gic_spi_test=INTID: whether an interrupt gets from the GIC to a driver, without its device: attached, raised by
 * software eight times, counted, given back. For a line whose device is off (the GPU's is 162).
 */
static void
gic_spi_test_arrived(void *context, uint32_t intid)
{
	*(volatile uint32_t *)context += intid;
}

static void
gic_spi_test(void)
{
	static volatile uint32_t sum;
	uint32_t intid = 0;

	if (!PE_parse_boot_argn("gic_spi_test", &intid, sizeof(intid)) || intid == 0) {
		return;
	}
	const kern_return_t kr = gic_v3_spi_attach(intid, false, gic_spi_test_arrived, (void *)(uintptr_t)&sum);
	if (kr != KERN_SUCCESS) {
		printf("gic: test of interrupt %u: not attached (%d)\n", intid, kr);
		return;
	}
	for (int i = 0; i < 8; i++) {
		gic_v3_spi_pend(intid);
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	const uint64_t count = gic_v3_spi_count(intid);
	gic_v3_spi_detach(intid);
	gic_v3_spi_pend(intid);
	delay_for_interval(1, NSEC_PER_MSEC);
	gic_v3_spi_unpend(intid);
	printf("gic: test of interrupt %u: 8 raised, %llu arrived, %s; one more after it was given back: %s\n", intid, count,
	    count == 8 ? "all of them" : "WRONG", sum == 8 * intid ? "held" : "ARRIVED");
}

void
frankel_before_root(void)
{
	gic_spi_test();
	hakios_ufs_init();
	sweet_sample_start();
	hakios_virtio_input_init();     /* virtio_input=1: QEMU's pointer and keyboard */
}

/* The root on a UFS partition (rd=ufsroot0): ufs_root=NAME (default "userdata"). */
int
sweet_ufs_rootdev(dev_t *dev)
{
	char name[36] = "userdata";

	(void)PE_parse_boot_argn("ufs_root", name, sizeof(name));
	int error = hakios_ufs_dev_by_name(name, dev);
	printf("FRANKEL: root on the UFS partition %s: %s (%d)\n", name, error == 0 ? "found" : "not there", error);
	return error;
}

/* the S9's Mali-G72 (StarbiteMali.cpp): no GPU on this board yet (the Pixel's is a PowerVR) */
int starlte_gpu_user_ready(void) { return 0; }
bool starlte_gpu_user_param(uint32_t param, uint64_t *value) { (void)param; (void)value; return false; }
bool starlte_gpu_user_map(uint64_t va, const uint64_t *pages, unsigned n) { (void)va; (void)pages; (void)n; return false; }
bool starlte_gpu_user_map_prot(uint64_t va, const uint64_t *pages, unsigned n, bool gpu_writes) { (void)va; (void)pages; (void)n; (void)gpu_writes; return false; }
void starlte_gpu_user_unmap(uint64_t va, unsigned n) { (void)va; (void)n; }
int starlte_gpu_user_submit(uint64_t jc, uint32_t requirements) { (void)jc; (void)requirements; return ENODEV; }
int
starlte_gpu_user_submit2(uint64_t jc, uint32_t requirements, bool async, uint64_t *seq)
{
	(void)jc; (void)requirements; (void)async;
	if (seq) {
		*seq = 0;
	}
	return ENODEV;
}
int starlte_gpu_user_wait_seq(uint64_t seq, bool block) { (void)seq; (void)block; return 0; }
int
starlte_gpu_user_wait_seq_for(uint64_t seq, uint64_t timeout_ns, uint64_t *done)
{
	(void)seq; (void)timeout_ns;
	if (done) {
		*done = 0;
	}
	return 0;
}
uint64_t starlte_gpu_user_seq(void) { return 0; }
uint64_t starlte_gpu_va_soon, starlte_gpu_va_soonest_us = UINT64_MAX, starlte_gpu_kept, starlte_gpu_leaked;
uint32_t starlte_gpu_va_soon_ms = 100;

/* the S9's PMIC over ACPM (starlte_usbcon.c): refused. No PMIC access on this board, read or write. */
bool starlte_pmic_read(uint32_t type, uint32_t reg, uint8_t *val);
bool starlte_pmic_read(uint32_t type, uint32_t reg, uint8_t *val) { (void)type; (void)reg; (void)val; return false; }
bool starlte_pmic_write(uint32_t type, uint32_t reg, uint8_t val);
bool starlte_pmic_write(uint32_t type, uint32_t reg, uint8_t val) { (void)type; (void)reg; (void)val; return false; }
/* the S9's return to TWRP through its PMU: nothing here (the Pixel restarts by its own watchdog or Power) */
void starlte_return_to_recovery(void);
void starlte_return_to_recovery(void) { printf("FRANKEL: no return-to-recovery path on this board\n"); }

/* SWEET's Qualcomm SPMI (SweetBattery.cpp): not on this board, so SweetBattery keeps its static fallback */
int sweet_spmi_init(void);
int sweet_spmi_init(void) { return ENODEV; }
int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out) { (void)sid; (void)addr; (void)out; return ENODEV; }

/* The loader's core taken over by the kernel (xnu-8796's core0=1, used by hakios.ufs.c's loader-served mode, ufs=3): not on
 * this board, where the kernel has the UFS host itself (ufs_native=4) or nothing */
void hakios_loader_core_take(void);
void hakios_loader_core_take(void) { }
int hakios_loader_core_taken(void);
int hakios_loader_core_taken(void) { return 0; }

/*
 * The S9's drivers are compiled into this board's kernel too (the layer is one tree), and a few of them start from a boot
 * argument alone. Each would program Exynos 9810 addresses, which on the Tensor G5 are other blocks' registers. So a FRANKEL
 * kernel refuses to boot with any of those arguments on its line, before the first of them could run (EARLY_BOOT, first):
 * a stop with this message is safe, a write to an unknown register is not.
 */
#include <kern/startup.h>
static const char *const frankel_s9_args[] = {
	"usb_gadget", "usb_muic", "cp", "wifi_pcie", "brcmfmac", "cam_s9", "cam_rear", "cam_af", "shub", "panel",
	"panel_brightness", "panel_sleep", "panel_gamma", "dpu_probe", "fb_psr", "tmu", "cpufreq_gov", "sweetreboot", "sweetwdog",
	"scionup", "sdroot", "sdprobe", "ufsprobe", "ufsrw", "abox", "max98512", "bt", "sbm_prof", "sweetfb_gpu", "starsmpprobe",
};
static void
frankel_refuse_s9_args(void)
{
	char value[16];

	for (unsigned i = 0; i < sizeof(frankel_s9_args) / sizeof(frankel_s9_args[0]); i++) {
		if (PE_parse_boot_argn(frankel_s9_args[i], value, sizeof(value))) {
			panic("FRANKEL: boot argument \"%s\" starts a Galaxy S9 driver (Exynos 9810 registers): refused on the Pixel 10",
			    frankel_s9_args[i]);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, frankel_refuse_s9_args);

/*
 * The S9's audio (bsd/dev/hakios.exynos_abox.c, compiled for every generic board, nothing without abox=N): its clock
 * domain's rate through the Exynos APM and its memory under 4 GB are the S9's own (hakios.exynos_acpm_dvfs.c, the S9's
 * DMA pool). On this board: no APM is asked, no memory is given, and the driver's steps stop there.
 */
#include <mach/vm_types.h>
int hakios_acpm_dvfs_get(uint32_t index, uint32_t *khz);
int hakios_acpm_dvfs_get(uint32_t index, uint32_t *khz) { (void)index; (void)khz; return ENODEV; }
int hakios_acpm_dvfs_set(uint32_t index, uint32_t khz);
int hakios_acpm_dvfs_set(uint32_t index, uint32_t khz) { (void)index; (void)khz; return ENODEV; }
vm_offset_t hakios_dma32_alloc(vm_size_t size, uint64_t *pa);
vm_offset_t hakios_dma32_alloc(vm_size_t size, uint64_t *pa) { (void)size; (void)pa; return 0; }
