/*
 * iOS 27 on STARLTE (12 Dec 2026): the Galaxy S9's vibration motor, for iOS's haptics.
 *
 * The motor is an LRA driven by the MAX77705's haptic block (I2C 0x66, the chip's "top"), its strength the duty of a PWM
 * of the SoC (channel 1 of pwm@10510000, its pin gpp3-1, the motor's boost gpg1-7). The facts, and the rules this driver
 * follows, are in scion-kernel's drivers/haptic/max77705/hakios.max77705_haptic.h (copied here as
 * bsd/dev/hakios.max77705_haptic.h by profiles/ios-27.copy), checked on a computer by tools/max77705-haptic-test.sh; they
 * are those of the iOS 16.5 kernel's motor block (hakios.max77705.c, max77705_haptic=1), felt on a phone there.
 *
 * THE MAX77705 IS ALSO THE PHONE'S CHARGER, FUEL GAUGE AND USB-C SWITCH. This file changes two registers of the top
 * block, MAINCTRL1 (0x02) bit 7 and MCONFIG (0x10) bits 7, 6, 1, and nothing else of the chip: every change goes through
 * max77705_haptic_set_bits(), which refuses any other address, register or bit before the bus is touched, and the one
 * function here that writes to the bus (bus_write) refuses any register but those two as well. The bus is the switch's
 * and the gauge's (starlte_muic.c), taken with starlte_muic_bus_take() for each change. No charger, gauge or switch
 * register is read or written.
 *
 * What iOS plays on the motor: the audio plug-in's "Actuator" device (scion-kernel userland/src/audio_plugin.c, in
 * audiomxd) writes the haptic waveform, 16-bit samples of one channel, to /dev/hakios-haptic. A write that is not silence
 * keeps the motor going for 30 ms, at a strength from the waveform's loudest sample (a floor a tap is felt at, a cap,
 * haptics_max=); a run without a pause is cut at haptics_ms= (500 ms; never more than 1000) and the motor then rests as
 * long. write() never waits: it notes the time and the loudness and wakes the motor's thread.
 *
 * Boot arguments:
 *   haptics=1           the motor (off without it: nothing made, mapped or written)
 *   haptics=2           a dry run: /dev/hakios-haptic made and what iOS plays counted and logged ("would buzz"), nothing
 *                       mapped, nothing on the bus, the motor never driven
 *   haptics_max=N       the strength cap, 1-10000 (10000 = 70 % duty, Samsung's maximum; default 6000)
 *   haptics_ms=N        a run's cut, 20-1000 ms (default 500)
 *   haptics_boost_hold=1  the motor's boost (gpg1-7) held high from start, as the 16.5 driver did; without it the boost is
 *                       high only while the motor runs (a reset or a panic leaves it low)
 *
 * The reset to recovery (starlte_reboot_recovery) calls starlte_haptic_quiesce(): the PWM stopped, the boost low.
 */
#include <stdbool.h>
#include <stdint.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <sys/hakios.charger.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos9810_soc.h>
#include <sys/hakios.starlte_haptic.h>
#include <sys/hakios.xnu.h>
#include "hakios.dev_strict.h"
#include "hakios.exynos_gpio.h"
#include "hakios.max77705_haptic.h"

#define PWM_TCFG0               0x00
#define PWM_TCFG1               0x04
#define PWM_TCON                0x08
#define PWM_TCNTB1              0x18
#define PWM_TCMPB1              0x1C
#define TCON1_START             (1u << 8)
#define TCON1_UPDATE            (1u << 9)
#define TCON1_INVERT            (1u << 10)
#define TCON1_RELOAD            (1u << 11)
#define OSC_HZ                  26000000u
#define CMU_GATE                0x2044          /* bits 20, 21: the PWM's clocks */
#define CMU_QCH                 0x3010          /* the PWM's Q-channel */
#define GPP3                    0x060           /* pin 1: the PWM's output (function 2, TOUT1) */
#define GPG1                    0x0A0           /* pin 7: the motor's boost, an output */
#define BOOST_PIN               7
#define TOUT1_PIN               1
#define TICK_US                 2000u           /* the thread's step while the motor may run */

static int mode;                                /* 0 off, 1 the motor, 2 a dry run */
static bool boost_hold;
static vm_offset_t pwm, peric0_cmu;
static bool boost_ready;                        /* the boost's pin set up through the SoC's pin helper */
static uint32_t pwm_count;
static bool motor_ready, motor_broken, motor_on;
static volatile uint64_t heard_us;
static volatile uint32_t heard_peak;
static volatile uint32_t writes;
static struct max77705_haptic_state st;
static int wake_event;

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* ---- the bus: the top block's two registers, nothing else ---------------------------------------------------- */

static int
bus_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *value)
{
	if (addr != MAX77705_HAPTIC_TOP || (reg != MAX77705_HAPTIC_MAINCTRL1 && reg != MAX77705_HAPTIC_MCONFIG)) {
		return -1;
	}
	return hakios_hsi2c_read_reg(ctx, addr, reg, value, 1) == 0 ? 0 : -1;
}

static int
bus_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t value)
{
	uint8_t buf[2] = { reg, value };

	/* (max77705_haptic_set_bits() has already refused anything off the list; this is the second lock on the door) */
	if (addr != MAX77705_HAPTIC_TOP || (reg != MAX77705_HAPTIC_MAINCTRL1 && reg != MAX77705_HAPTIC_MCONFIG)) {
		printf("STARLTE HAPTIC: a write of %#x reg %#x refused\n", addr, reg);
		return -1;
	}
	return hakios_hsi2c_message(ctx, addr, false, buf, 2, true) == 0 ? 0 : -1;
}

/* the bits of `mask` of a top-block register set to `value`, read back; false (and the motor stops for the run) if not */
static bool
motor_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	struct max77705_haptic_bus b = { .read = bus_read, .write = bus_write };
	uint8_t was = 0, now = 0;
	int r;

	if (motor_broken) {
		return false;
	}
	b.ctx = starlte_muic_bus_take();
	if (b.ctx == NULL) {
		printf("STARLTE HAPTIC: the MAX77705's bus could not be brought up: no motor\n");
		motor_broken = true;
		return false;
	}
	r = max77705_haptic_set_bits(&b, MAX77705_HAPTIC_TOP, reg, mask, value, &was, &now);
	starlte_muic_bus_give();
	if (r != MAX77705_HAPTIC_OK) {
		printf("STARLTE HAPTIC: register %#x bits %#x to %#x: %s (read %#x, then %#x): no motor for this run\n", reg,
		    mask, value & mask, r == MAX77705_HAPTIC_REFUSED ? "refused" : r == MAX77705_HAPTIC_BUS ? "bus error" :
		    "did not read back", was, now);
		motor_broken = true;
		return false;
	}
	return true;
}

/* ---- the PWM and the boost ------------------------------------------------------------------------------------ */

static void
pwm_duty(uint32_t strength)
{
	uint32_t tcntb, tcmpb;

	if (max77705_haptic_pwm(strength, pwm_count, &tcntb, &tcmpb)) {
		*(volatile uint32_t *)(pwm + PWM_TCNTB1) = tcntb;
		*(volatile uint32_t *)(pwm + PWM_TCMPB1) = tcmpb;
	}
}

/*
 * The boost's pin shares GPG1's data register with other pins, and a bank has no set or clear register: every change is a
 * read and a write of the whole register. So it goes through hakios.exynos_gpio.h (scion-kernel drivers/soc/exynos), which
 * holds the bank's lock across the two; a private read and write here could undo another driver's pin, or have this one
 * undone (the motor's boost left high).
 */
static void
boost(bool high)
{
	if (high) {
		(void)hakios_exynos_gpio_set(EXYNOS_GPIO_PERIC0_PA + GPG1, BOOST_PIN, true);
	} else if (!boost_hold) {
		(void)hakios_exynos_gpio_set(EXYNOS_GPIO_PERIC0_PA + GPG1, BOOST_PIN, false);
	}
}

static void
motor_go(uint32_t strength)
{
	volatile uint32_t *tcon = (volatile uint32_t *)(pwm + PWM_TCON);

	pwm_duty(strength);
	if (motor_on) {
		return;
	}
	boost(true);
	*tcon = (*tcon & ~TCON1_START) | TCON1_UPDATE | TCON1_INVERT;
	*tcon = (*tcon & ~TCON1_UPDATE) | TCON1_START | TCON1_RELOAD;
	if (!motor_bits(MAX77705_HAPTIC_MCONFIG, MAX77705_HAPTIC_LRA | MAX77705_HAPTIC_ENABLE,
	    MAX77705_HAPTIC_LRA | MAX77705_HAPTIC_ENABLE)) {
		*tcon &= ~(TCON1_START | TCON1_RELOAD);
		pwm_duty(0);
		boost(false);
		return;
	}
	motor_on = true;
}

static void
motor_still(void)
{
	volatile uint32_t *tcon = (volatile uint32_t *)(pwm + PWM_TCON);

	if (!motor_on) {
		return;
	}
	/* the PWM first (to 50 %, stopped): the motor is still even if the bus then fails */
	pwm_duty(0);
	*tcon &= ~(TCON1_START | TCON1_RELOAD);
	boost(false);
	(void)motor_bits(MAX77705_HAPTIC_MCONFIG, MAX77705_HAPTIC_ENABLE, 0);
	motor_on = false;
}

/* ---- the thread: sleeps while nothing is played, steps every 2 ms while the motor may run ------------------- */

static void
haptic_thread(__unused void *arg, __unused wait_result_t result)
{
	uint64_t minute_at = now_us() + 60000000ull;
	uint32_t runs_said = 0, cuts_said = 0, writes_said = 0;

	for (;;) {
		uint64_t heard = heard_us, now = now_us();      /* in this order: a write after it is seen at the wait below */
		uint32_t strength = 0;
		int a = max77705_haptic_step(&st, now, heard, heard_peak, &strength);
		bool busy;

		if (mode == 1) {
			if (a == MAX77705_HAPTIC_GO && motor_ready && !motor_broken) {
				motor_go(strength);
			} else {
				motor_still();
			}
		}
		if (now >= minute_at) {
			if (st.runs != runs_said || st.cuts != cuts_said || writes != writes_said) {
				printf("STARLTE HAPTIC: a minute: %u writes from iOS, %u runs %s, %u cut at %u ms\n",
				    writes - writes_said, st.runs - runs_said, mode == 1 ? "buzzed" : "would buzz (haptics=2)",
				    st.cuts - cuts_said, max77705_haptic_run_ms(st.run_ms));
				runs_said = st.runs;
				cuts_said = st.cuts;
				writes_said = writes;
			}
			minute_at = now + 60000000ull;
		}
		/* busy while the motor runs, or iOS played within the last 30 ms (a run may start or go on) */
		busy = st.on || (heard != 0 && heard <= now && now - heard < MAX77705_HAPTIC_ACTIVE_US);
		if (busy) {
			delay_for_interval(TICK_US, NSEC_PER_USEC);
			continue;
		}
		assert_wait_timeout((event_t)&wake_event, THREAD_UNINT, 60, NSEC_PER_SEC);
		if (heard_us != heard) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

/* ---- /dev/hakios-haptic ----------------------------------------------------------------------------------------- */

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak;

		bytes = bytes > (user_ssize_t)sizeof(samples) ? (user_ssize_t)sizeof(samples) : bytes & ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		writes++;
		peak = max77705_haptic_peak(samples, (uint32_t)(bytes / 2));
		if (peak > MAX77705_HAPTIC_SILENT_BELOW) {
			heard_peak = peak;
			heard_us = now_us();
			thread_wakeup((event_t)&wake_event);
		}
	}
	return error;
}

static int
haptic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

/*
 * hakios_dev_strict=1: /dev/hakios-haptic is opened only by root and by HakiosAudio.driver in the audio server
 * (audio_plugin.c, loaded by audiomxd on iOS 27)
 */
static const char *const haptic_open_programs[] = { "/usr/sbin/mediaserverd", "/usr/libexec/audiomxd", NULL };

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return hakios_dev_open_check("/dev/hakios-haptic", haptic_open_programs) != 0 ? EPERM : 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_close, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- start --------------------------------------------------------------------------------------------------- */

/* the PWM, its pins and the haptic block set up; false (said) if any of it fails: the motor is then never driven */
static bool
motor_setup(void)
{
	uint32_t tcfg0, tcfg1, prescale, divider, tick_hz;

	pwm = ml_io_map(EXYNOS_PWM_PA, 0x1000);
	peric0_cmu = ml_io_map(EXYNOS_CMU_PERIC0_PA, 0x4000);
	if (!pwm || !peric0_cmu) {
		printf("STARLTE HAPTIC: the PWM could not be mapped: no motor\n");
		return false;
	}
	*(volatile uint32_t *)(peric0_cmu + CMU_GATE) |= (1u << 20) | (1u << 21);
	*(volatile uint32_t *)(peric0_cmu + CMU_QCH) |= 3u;
	/* gpp3-1: TOUT1; gpg1-7: an output at its level (the data first, then the function), under the bank's lock */
	if (!hakios_exynos_gpio_function(EXYNOS_GPIO_PERIC0_PA + GPP3, TOUT1_PIN, 2) ||
	    !hakios_exynos_gpio_out(EXYNOS_GPIO_PERIC0_PA + GPG1, BOOST_PIN, boost_hold)) {
		printf("STARLTE HAPTIC: the PWM's pins could not be set: no motor\n");
		return false;
	}
	boost_ready = true;
	/* channel 1's clock as it is set (timers 0 and 1 share the prescaler: left alone), its own divider 1 */
	tcfg0 = *(volatile uint32_t *)(pwm + PWM_TCFG0);
	*(volatile uint32_t *)(pwm + PWM_TCFG1) &= ~(0xfu << 4);
	tcfg1 = *(volatile uint32_t *)(pwm + PWM_TCFG1);
	prescale = (tcfg0 & 0xff) + 1;
	divider = 1u << ((tcfg1 >> 4) & 0x7);
	tick_hz = OSC_HZ / prescale / divider;
	pwm_count = max77705_haptic_count(tick_hz);
	if (pwm_count < MAX77705_HAPTIC_MIN_COUNT) {
		printf("STARLTE HAPTIC: the PWM's tick (%u Hz) is too slow for its period: no motor\n", tick_hz);
		return false;
	}
	pwm_duty(0);
	*(volatile uint32_t *)(pwm + PWM_TCON) = (*(volatile uint32_t *)(pwm + PWM_TCON) &
	    ~(TCON1_START | TCON1_RELOAD)) | TCON1_UPDATE | TCON1_INVERT;
	*(volatile uint32_t *)(pwm + PWM_TCON) &= ~TCON1_UPDATE;
	/* the bias on; MCONFIG: an LRA, PWM divided by 128, not enabled (bit 5, the internal PWM, is not ours to touch) */
	if (!motor_bits(MAX77705_HAPTIC_MAINCTRL1, MAX77705_HAPTIC_BIAS, MAX77705_HAPTIC_BIAS) ||
	    !motor_bits(MAX77705_HAPTIC_MCONFIG, MAX77705_HAPTIC_LRA | MAX77705_HAPTIC_ENABLE | MAX77705_HAPTIC_DIV128,
	    MAX77705_HAPTIC_LRA | MAX77705_HAPTIC_DIV128)) {
		return false;
	}
	printf("STARLTE HAPTIC: the motor for iOS: PWM %u ticks of %u Hz a period, strength up to %u of 10000, runs cut at "
	    "%u ms, boost %s\n", pwm_count, tick_hz, max77705_haptic_cap(st.cap), max77705_haptic_run_ms(st.run_ms),
	    boost_hold ? "held" : "with the motor");
	return true;
}

void
starlte_haptic_init(void)
{
	uint32_t v = 0;
	thread_t thread;
	int major;

	if (!PE_parse_boot_argn("haptics", &v, sizeof(v)) || (v != 1 && v != 2)) {
		return;
	}
	mode = (int)v;
	v = 0;
	(void)PE_parse_boot_argn("haptics_max", &v, sizeof(v));
	st.cap = max77705_haptic_cap(v);
	v = 0;
	(void)PE_parse_boot_argn("haptics_ms", &v, sizeof(v));
	st.run_ms = max77705_haptic_run_ms(v);
	v = 0;
	(void)PE_parse_boot_argn("haptics_boost_hold", &v, sizeof(v));
	boost_hold = v != 0;

	/* made before user space: the audio plug-in opens it once, at the actuator's first sound, and never again */
	major = cdevsw_add(-1, &haptic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		printf("STARLTE HAPTIC: /dev/hakios-haptic could not be made\n");
		return;
	}
	if (mode == 1) {
		motor_ready = motor_setup();
	} else {
		printf("STARLTE HAPTIC: haptics=2, a dry run: /dev/hakios-haptic counts what iOS plays; nothing mapped, nothing "
		    "on the bus, the motor never driven\n");
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("STARLTE HAPTIC: no thread: what iOS plays is dropped\n");
		motor_ready = false;
		return;
	}
	thread_deallocate(thread);
	printf("STARLTE HAPTIC: /dev/hakios-haptic made (%s)\n", mode == 1 ? (motor_ready ? "the motor" : "no motor") : "dry run");
}

void
starlte_haptic_quiesce(void)
{
	if (pwm != 0) {
		*(volatile uint32_t *)(pwm + PWM_TCON) &= ~(TCON1_START | TCON1_RELOAD);
	}
	if (boost_ready) {
		(void)hakios_exynos_gpio_set(EXYNOS_GPIO_PERIC0_PA + GPG1, BOOST_PIN, false);
	}
	motor_ready = false;
}
