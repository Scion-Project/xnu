/*
 * iOS 27 on STARLTE (8 Nov 2026): what Scion/hakios's DWC3 gadget console
 * (hakios.dwc3.c + hakios.exynos_usb.c, usb_gadget=5) needs from its own kernel, provided on Starbite's
 * xnu-12377 STARLTE tree: the log tap (fed from a5xelte_log_append, the console ring every printf goes
 * through) and stubs for the hakios subsystems this tree does not have.
 */
#include <stdint.h>
#include <stdbool.h>
#include <os/atomic_private.h>
#include <arm64/proc_reg.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/hakios.cs47l93.h>
#include <sys/hakios.exynos_abox.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.max98512.h>
#include <sys/hakios.a5xelte_emmc.h>
#include <sys/hakios.herolte_ufs.h>
#include <sys/hakios.starlte_usbcon.h>
#include <sys/hakios.xnu.h>     /* cpu_number, panic_active */

static void (*volatile starlte_usb_tap)(char c);

/*
 * The tap's lock. Console text arrives from any context (interrupt handlers, the panic path), so it is a spin lock
 * taken with IRQ and FIQ masked, and it is a leaf: nothing under it takes another lock (the gadget's tap() and
 * history() fill a lock-free single-producer ring, hakios.dwc3.c; a5xelte_log_snapshot() reads one). It keeps
 * its holder's CPU (cpu_number() + 1, 0 when free), so that:
 *  - the same CPU coming back in (an exception inside the critical section, which is the panic path) goes on
 *    without waiting: the outer holder will not run again, and its text is what says why (TAP_NESTED);
 *  - text from another CPU that cannot have the lock within the bound (1,000,000 tries, a few ms) is dropped and
 *    counted in kern.hakios.usb_tap_dropped (TAP_SKIP): written beside the holder it would make two producers on
 *    the gadget's single-producer ring. (Before this, it was written unlocked.) While the kernel panics it still
 *    goes out without the lock, best effort, as before (TAP_FORCED).
 */
static uint32_t starlte_usb_tap_lock;
static uint32_t starlte_usb_tap_dropped;

typedef enum {
	TAP_LOCKED,     /* this CPU holds the lock */
	TAP_NESTED,     /* this CPU held it already: go on, do not release */
	TAP_FORCED,     /* panicking and the lock is still held elsewhere: go on without it */
	TAP_SKIP,       /* another CPU holds it: do not touch the ring */
} tap_hold_t;

static tap_hold_t
tap_lock(uint64_t *daif)
{
	*daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	uint32_t me = (uint32_t)cpu_number() + 1;       /* (interrupts are masked: no migration from here) */
	if (os_atomic_load(&starlte_usb_tap_lock, relaxed) == me) {
		return TAP_NESTED;
	}
	for (uint32_t tries = 0; tries < 1000000; tries++) {
		if (os_atomic_cmpxchg(&starlte_usb_tap_lock, 0, me, acquire)) {
			return TAP_LOCKED;
		}
	}
	return panic_active() ? TAP_FORCED : TAP_SKIP;
}

static void
tap_unlock(tap_hold_t hold, uint64_t daif)
{
	if (hold == TAP_LOCKED) {
		os_atomic_store(&starlte_usb_tap_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

/* Called by a5xelte_log_append (bsd/dev/a5xelte_emmc.c) with every piece of console text. */
void
starlte_usb_tap_text(const char *c, int size)
{
	void (*tap)(char) = starlte_usb_tap;
	uint64_t daif;
	if (tap == NULL || size <= 0) {
		return;
	}
	tap_hold_t hold = tap_lock(&daif);
	if (hold == TAP_SKIP) {
		os_atomic_add(&starlte_usb_tap_dropped, (uint32_t)size, relaxed);
	} else {
		for (int i = 0; i < size; i++) {
			if (c[i] != '\r') {
				tap(c[i]);
			}
		}
	}
	tap_unlock(hold, daif);
}

/* The gadget's poll thread (thread context): the tap set, and the log so far replayed into it first. */
uint32_t loader_log_tap_set(void (*tap)(char c), void (*history)(const char *text, uint32_t len));
uint32_t
loader_log_tap_set(void (*tap)(char c), void (*history)(const char *text, uint32_t len))
{
	const char *ring;
	uint32_t rsize;
	uint64_t total, daif;
	tap_hold_t hold;
	while ((hold = tap_lock(&daif)) == TAP_SKIP) {
		tap_unlock(hold, daif);         /* interrupts back on between the rounds; the holder is not stuck outside a panic */
	}
	a5xelte_log_snapshot(&ring, &rsize, &total);
	if (history != NULL && total > 0) {
		if (total <= rsize) {
			history(ring, (uint32_t)total);
		} else {
			uint32_t at = (uint32_t)(total % rsize);
			history(ring + at, rsize - at);
			history(ring, at);
		}
	}
	starlte_usb_tap = tap;
	tap_unlock(hold, daif);
	return (uint32_t)total;
}

void loader_log_line(const char *line);
void
loader_log_line(const char *line)
{
	printf("%s", line);
}

void loader_return(void);
void
loader_return(void)
{
	/* (Scion's order) the speaker amplifiers off while UAIF1's clocks still run, then the codec held in reset, then ABOX's UAIFs */
	hakios_max98512_quiesce();
	hakios_cs47l93_quiesce();
	hakios_exynos_abox_quiesce();
	starlte_return_to_recovery();
}
/* (the front camera is powered down on the way: starlte_reboot_recovery(), bsd/dev/starlte_reboot.c) */
/* hakios_wifi_stop/_report, hakios_sta_console_scan, hakios_net_console_*: the Wi-Fi drivers' own (bsd/dev/starlte_wifi.c) */
void hakios_var_save_on_return(void);
void hakios_var_save_on_return(void) {}
void hakios_ufs_summary(const char *when, int how);
void hakios_ufs_summary(__unused const char *when, __unused int how) {}
void hakios_adreno_stop(void);
void hakios_adreno_stop(void) {}
#define STUB_ARG(fn) void fn(const char *arg); void fn(__unused const char *arg) { printf("usb: " #fn ": not on this kernel\n"); }
/* hakios_bt_console(): bsd/dev/hakios.bcm4361_bt.c (the S9 Bluetooth, bt=7) */
/* hakios_net_console_*: the Wi-Fi drivers' own (bsd/dev/starlte_wifi.c) */
/* hakios_input_console_touch(), hakios_input_console_button(): bsd/dev/starlte_touch.c */
/* hakios_abox_console(): bsd/dev/hakios.exynos_abox.c (the S9 ABOX speaker path, abox=N) */
/* hakios_cs47l93_console(): bsd/dev/hakios.cs47l93.c (the S9 CS47L93 codec, cs47l93=N) */
/* hakios_ssp_console(): the sensor hub's driver, bsd/dev/hakios.ssp.c (the console's "sensors", boot-arg shub=N) */
STUB_ARG(hakios_max77705_usb_console)
void hakios_adsp_stop(void);
void hakios_adsp_stop(void) {}
void hakios_max77705_usb_close(void);
void hakios_max77705_usb_close(void) {}
/* the real hakios_panel_brightness() is bsd/dev/hakios.s6e3ha8.c now */
/* hakios_exynos_cpufreq_touch(): the CPU governor's, bsd/dev/hakios.exynos_cpufreq.c (a no-op without cpufreq_gov=1) */
/* hakios_fb_scanned(): iokit/Kernel/arm/SweetFramebuffer.cpp (the panel's memory, for the console's "shot") */
bool hakios_acpm_init(int (*say)(const char *, ...));
bool hakios_acpm_init(__unused int (*say)(const char *, ...)) { return false; }
/*
 * The PMIC calls of sys/hakios.exynos_acpm.h go to this tree's one ACPM client, bsd/dev/starlte_acpm.c (channel 2, its
 * lock and sequence numbers; starlte_pmic_read/write, the same block numbers): the S9's audio codec (hakios.cs47l93.c,
 * cs47l93=N) powers its LDO34 through them, and the sensor hub's driver (bsd/dev/hakios.ssp.c) its supply.
 * hakios_acpm_init() stays false above, so callers that ask it first (hakios.exynos_usb.c's LDO9-14) behave as before.
 */
int hakios_acpm_pmic_read(uint32_t type, uint32_t reg, uint8_t *value);
int
hakios_acpm_pmic_read(uint32_t type, uint32_t reg, uint8_t *value)
{
	return starlte_pmic_read(type, reg, value) ? 0 : EIO;
}
int hakios_acpm_pmic_update(uint32_t type, uint32_t reg, uint8_t value, uint8_t mask);
int
hakios_acpm_pmic_update(uint32_t type, uint32_t reg, uint8_t value, uint8_t mask)
{
	uint8_t now = 0;

	if (!starlte_pmic_read(type, reg, &now)) {
		return EIO;
	}
	return starlte_pmic_write(type, reg, (uint8_t)((now & ~mask) | (value & mask))) ? 0 : EIO;
}

#include <stdarg.h>
int hakios_say(const char *format, ...) __printflike(1, 2);
int
hakios_say(const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	return 0;
}

/* the console's irshot/swipe and the kern.hakios sysctl node, which this tree does not have (camshot: the front
 * camera's driver, bsd/dev/hakios.exynos_camera.c, boot-arg cam_s9=6 or 7) */
#include <sys/sysctl.h>
SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, NULL, "hakios (USB console only)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, usb_tap_dropped, CTLFLAG_RD | CTLFLAG_LOCKED, &starlte_usb_tap_dropped, 0,
    "console bytes not given to the USB console: another core held its tap past the bound (starlte_usbcon.c)");
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
void hakios_touch_post(__unused uint32_t type, __unused uint32_t finger, __unused uint32_t x, __unused uint32_t y) {}
const char *hakios_exynos_iris_shot(uint32_t n);
const char *hakios_exynos_iris_shot(__unused uint32_t n) { return "no iris driver on this kernel"; }
