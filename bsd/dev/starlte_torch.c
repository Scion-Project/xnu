/*
 * iOS 27 on STARLTE (12 Dec 2026): the Galaxy S9's flashlight, as a torch only (never a camera flash).
 *
 * The rear flash LED is driven by the flash block of the S2MPB02 (the camera's PMIC, I2C 0x59 on hsi2c@10920000, USI10 of
 * PERIC1) and lit by two pins of the SoC: torch1 (gpg2-4 of PERIC0's GPIO) high with flash1 (gpg3-5 of PERIC1's) low is
 * the torch; both low is dark. The flash pin is never raised here. The facts and the rules are scion-kernel's
 * drivers/camera/exynos/hakios.s2mpb02_flash.h (copied here as bsd/dev/hakios.s2mpb02_flash.h by profiles/ios-27.copy),
 * checked on a computer by tools/s2mpb02-flash-test.sh; they are those of the iOS 16.5 driver (hakios.s2mpb02_torch.c).
 *
 * THE S2MPB02 MAKES THE CAMERAS' SUPPLIES TOO, and its controller is the camera driver's (hakios.exynos_camera.c,
 * cam_s9=N), which takes no lock. So this driver talks to the chip once, at start, before the camera driver is started
 * (IOKitBSDInit calls this first, in the same thread): it reads the chip's ID and sets the flash block's torch bits, every
 * change through s2mpb02_flash_set_bits(), which refuses any register but FLED_CTRL1-FLED_TIME1, any bit but the torch's
 * (never the flash current or the flash timer) and any torch current but 20-60 mA, before the bus is touched. After
 * that it never uses the bus again: the light is the pins alone. The torch's current is fixed at start (torch_ma=,
 * default 40 mA, never above 60, Android's own flashlight); any level iOS asks above 0 lights it at that current.
 *
 * Limits: on for at most torch_max_s at a time (default 30 s, 5-120), then dark until iOS asks anew; dark at a battery
 * of 45 C or more (starlte_charger.c's reading, sweetchg=); with no battery temperature (the charger driver off) at most
 * 30 s at a time. The pins are the SoC's: a restart puts the LED out; the reset to recovery lowers both first.
 *
 * /dev/hakios-torch (0666; with hakios_dev_strict=1 only root, cameracaptured and mediaserverd): a write of a 32-bit
 * level 0-1000 (0 dark), what the camera device's TorchLevel gives (scion-kernel userland/src/camera_device.c, in
 * cameracaptured: Control Centre's Flashlight sets the back stream's TorchLevel); a read gives the level lit now.
 *
 * Boot arguments: torch=1 (off without it: nothing mapped, nothing on the bus, no node), torch_ma=N (20-60), torch_max_s=N.
 *
 * GPG2's data register holds the camera's sensor resets (gpg2-3, -5, -6) and Bluetooth's wake (gpg2-0) too, and a bank
 * has no set or clear register: each driver changes its own bit by a read and a write of the whole register. So the pins
 * are changed through hakios.exynos_gpio.h (scion-kernel drivers/soc/exynos), which holds the bank's lock across the two,
 * and only when the torch's bit must change (on, off, timeout, hot), never on a steady tick. And because a writer that
 * does not take that lock could still put back a value it read before the torch went dark, the driver does not trust its
 * own off-write (<sys/hakios.torch_watch.h>): it reads the pins back after it, looks at them again at every wake of its
 * thread, and never sleeps longer than the torch's own limit, so that no light outlasts that limit whoever lit it.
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
#include <sys/hakios.log.h>
#include <sys/hakios.starlte_torch.h>
#include <sys/hakios.torch_watch.h>
#include <sys/hakios.xnu.h>
#include "hakios.dev_strict.h"
#include "hakios.exynos_gpio.h"
#include "hakios.s2mpb02_flash.h"

#define GPG2                    0x0C0           /* in PERIC0's GPIO: torch1 is pin 4 */
#define GPG3                    0x0C0           /* in PERIC1's GPIO: flash1 is pin 5 */
#define TORCH_PIN               4
#define FLASH_PIN               5

/* the camera driver's description of the same bus (hakios.exynos_camera.c: pmic_bus), the one known to work on iOS 27 */
static struct hakios_hsi2c bus = {
	.name = "torch-s2mpb02",
	.regs_pa = EXYNOS_PERIC1_USI10_HSI2C0_PA,
	.usi_mode_pa = EXYNOS_PERIC1_USI10_MODE_PA,
	.cmu_pa = EXYNOS_CMU_PERIC1_PA, .cmu_size = 0x4000,
	.gates = { 0x2048, 0x20AC, 0x2114, 0x2118 }, .ngates = 4,
	.qch = 0x3050, .div = 0x1828, .mux = 0x0120,
	.pins_pa = EXYNOS_GPIO_PERIC1_PA + 0x40, .pins_mask = 0xffu, .pins_want = 0x22u,
	.ipclk_mhz = 400, .bus_hz = 100000,
};

static bool pins_ready;                         /* both pins set low once, through the SoC's pin helper */
static uint32_t code;
static volatile uint32_t asked_level, asked_seq;
static volatile uint32_t lit_level;
static struct s2mpb02_torch_state st;
static int wake_event;

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* ---- the bus, at start only ----------------------------------------------------------------------------------- */

static int
bus_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *value)
{
	return hakios_hsi2c_read_reg(ctx, addr, reg, value, 1) == 0 ? 0 : -1;
}

static int
bus_write(void *ctx, uint8_t addr, uint8_t reg, uint8_t value)
{
	uint8_t buf[2] = { reg, value };

	/* (s2mpb02_flash_set_bits() has refused anything else already; this is the second lock on the door) */
	if (addr != S2MPB02_CHIP || reg < S2MPB02_FLED_CTRL1 || reg > S2MPB02_FLED_TIME1) {
		printf("STARLTE TORCH: a write of %#x reg %#x refused\n", addr, reg);
		return -1;
	}
	return hakios_hsi2c_message(ctx, addr, false, buf, 2, true) == 0 ? 0 : -1;
}

/* ---- the pins ------------------------------------------------------------------------------------------------- */

/* the two pins by the watch's numbers: each bank by its physical address, for hakios.exynos_gpio.h */
static const struct { uint64_t bank; unsigned pin; const char *name; } pins[TORCH_WATCH_PINS] = {
	[TORCH_WATCH_TORCH] = { EXYNOS_GPIO_PERIC0_PA + GPG2, TORCH_PIN, "torch1 (gpg2-4)" },
	[TORCH_WATCH_FLASH] = { EXYNOS_GPIO_PERIC1_PA + GPG3, FLASH_PIN, "flash1 (gpg3-5)" },
};

/* a pin an output and low: the data first, then the function (no glitch), both under the bank's lock */
static void
pin_low(__unused void *ctx, unsigned which)
{
	(void)hakios_exynos_gpio_out(pins[which].bank, pins[which].pin, false);
}

static int
pin_read(__unused void *ctx, unsigned which)
{
	return hakios_exynos_gpio_get(pins[which].bank, pins[which].pin);
}

static const struct torch_watch_pins watch = { .ctx = NULL, .low = pin_low, .read = pin_read };

/* both pins low, read back, written again if not; said if a pin still reads high at the end. false then */
static bool
dark(void)
{
	if (torch_watch_dark(&watch)) {
		return true;
	}
	printf("STARLTE TORCH: THE LED'S PINS DO NOT READ LOW after %u writes (torch1 %d, flash1 %d)\n", TORCH_WATCH_TRIES,
	    pin_read(NULL, TORCH_WATCH_TORCH), pin_read(NULL, TORCH_WATCH_FLASH));
	return false;
}

static void
lit(void)
{
	pin_low(NULL, TORCH_WATCH_FLASH);               /* never the flash */
	(void)hakios_exynos_gpio_out(pins[TORCH_WATCH_TORCH].bank, pins[TORCH_WATCH_TORCH].pin, true);
}

/* a look at the pins with nothing to change; true if they were as they should be */
static bool
look(bool on)
{
	static uint32_t said;
	unsigned found = 0;
	int r = torch_watch_look(&watch, on, &found);

	if (r == TORCH_WATCH_OK) {
		return true;
	}
	if (said++ >= 8 && (said & 63u) != 0) {         /* a pin that will not go low is looked at every second: not said each time */
		return false;
	}
	for (unsigned i = 0; i < TORCH_WATCH_PINS; i++) {
		if (found & (1u << i)) {
			printf("STARLTE TORCH: %s FOUND HIGH while the torch is %s (not this driver's write): %s\n", pins[i].name,
			    on ? "lit" : "dark", r == TORCH_WATCH_FIXED ? "put low again" : "AND IT WILL NOT GO LOW");
		}
	}
	return false;
}

/* ---- the thread: sleeps while dark, looks every second while lit ---------------------------------------------- */

static void
torch_thread(__unused void *arg, __unused wait_result_t result)
{
	bool on = false;
	uint32_t lit_seq = 0, looks = 0;

	for (;;) {
		uint32_t seq = asked_seq, level = asked_level;
		int32_t batt = starlte_charger_battery_dc();
		int why = S2MPB02_WHY_ASKED;
		bool want = s2mpb02_torch_step(&st, now_us(), level, seq, batt, &why) == S2MPB02_TORCH_LIT;

		if (want && !on) {
			lit();
			lit_seq = seq;
			printf("STARLTE TORCH: lit (level %u of 1000, %u mA), at most %u s%s\n", level, code * S2MPB02_TORCH_MA_STEP,
			    batt > S2MPB02_TORCH_NO_TEMP_DC ? s2mpb02_torch_secs(st.max_s) :
			    MIN(s2mpb02_torch_secs(st.max_s), S2MPB02_TORCH_SECS_NO_TEMP),
			    batt > S2MPB02_TORCH_NO_TEMP_DC ? "" : " (no battery temperature: sweetchg= off)");
		} else if (!want && on) {
			(void)dark();
			looks = 0;
			if (why == S2MPB02_WHY_TIMEOUT) {
				printf("STARLTE TORCH: dark: on for its limit; dark until asked anew\n");
			} else if (why == S2MPB02_WHY_HOT) {
				printf("STARLTE TORCH: dark: the battery at %d.%d C; dark until asked anew\n", batt / 10, batt % 10);
			} else {
				printf("STARLTE TORCH: dark (asked)\n");
			}
		} else if (!want && why == S2MPB02_WHY_HOT && seq != lit_seq) {
			printf("STARLTE TORCH: not lit: the battery at %d.%d C\n", batt / 10, batt % 10);
			lit_seq = seq;
		}
		if (want == on) {
			/* nothing to change at this wake: are the pins still what this driver last wrote? */
			looks = look(on) ? looks + 1 : 0;
		}
		on = want;
		lit_level = on ? level : 0;
		assert_wait_timeout((event_t)&wake_event, THREAD_UNINT, torch_watch_sleep_s(on, looks,
		    MIN(s2mpb02_torch_secs(st.max_s), S2MPB02_TORCH_SECS_NO_TEMP)), NSEC_PER_SEC);
		if (asked_seq != seq) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

/* ---- /dev/hakios-torch ------------------------------------------------------------------------------------------ */

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level = 0;
	int error;

	if (uio_resid(uio) != sizeof(level)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&level, sizeof(level), uio)) != 0) {
		return error;
	}
	asked_level = level > 1000 ? 1000 : level;
	asked_seq = asked_seq + 1 == 0 ? 1 : asked_seq + 1;     /* from 1: 0 is "no request" */
	thread_wakeup((event_t)&wake_event);
	return 0;
}

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level = lit_level;

	if (uio_resid(uio) < (user_ssize_t)sizeof(level)) {
		return EINVAL;
	}
	return uiomove((caddr_t)&level, sizeof(level), uio);
}

static int
torch_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

/* hakios_dev_strict=1: /dev/hakios-torch is opened only by root and by the camera device's hosts */
static const char *const torch_open_programs[] = { "/usr/libexec/cameracaptured", "/usr/sbin/mediaserverd", NULL };

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return hakios_dev_open_check("/dev/hakios-torch", torch_open_programs) != 0 ? EPERM : 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_close, .d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- start ---------------------------------------------------------------------------------------------------- */

/* the chip's torch set up; false (said) if not: then no torch for the run */
static bool
chip_setup(void)
{
	struct s2mpb02_flash_bus b = { .ctx = &bus, .read = bus_read, .write = bus_write };
	uint8_t id = 0, r[4] = { 0 };
	unsigned step = 0;
	int e;

	if (!hakios_hsi2c_map(&bus, hakios_say)) {
		printf("STARLTE TORCH: the S2MPB02's bus could not be mapped: no torch\n");
		return false;
	}
	hakios_hsi2c_power(&bus);
	hakios_hsi2c_reset(&bus);
	if (bus_read(&bus, S2MPB02_CHIP, S2MPB02_REG_ID, &id) != 0) {
		printf("STARLTE TORCH: the S2MPB02 does not answer at %#x (%#x): no torch\n", S2MPB02_CHIP, bus.last_error);
		return false;
	}
	for (unsigned i = 0; i < 4; i++) {
		(void)bus_read(&bus, S2MPB02_CHIP, (uint8_t)(S2MPB02_FLED_CTRL1 + i), &r[i]);
	}
	printf("STARLTE TORCH: S2MPB02 id %#x; FLED_CTRL1-TIME1 as found %02x %02x %02x %02x\n", id, r[0], r[1], r[2], r[3]);
	e = s2mpb02_flash_setup(&b, code, &step);
	for (unsigned i = 0; i < 4; i++) {
		(void)bus_read(&bus, S2MPB02_CHIP, (uint8_t)(S2MPB02_FLED_CTRL1 + i), &r[i]);
	}
	if (e != S2MPB02_FLASH_OK) {
		printf("STARLTE TORCH: set-up step %u %s (now %02x %02x %02x %02x): no torch\n", step,
		    e == S2MPB02_FLASH_REFUSED ? "refused" : e == S2MPB02_FLASH_BUS ? "bus error" : "did not read back",
		    r[0], r[1], r[2], r[3]);
		return false;
	}
	printf("STARLTE TORCH: set up for a torch of %u mA (FLED_CTRL1-TIME1 now %02x %02x %02x %02x); the bus not used again\n",
	    code * S2MPB02_TORCH_MA_STEP, r[0], r[1], r[2], r[3]);
	return true;
}

void
starlte_torch_init(void)
{
	uint32_t v = 0;
	thread_t thread;
	int major;

	if (!PE_parse_boot_argn("torch", &v, sizeof(v)) || v != 1) {
		return;
	}
	v = 0;
	(void)PE_parse_boot_argn("torch_ma", &v, sizeof(v));
	code = s2mpb02_torch_code(v);
	v = 0;
	(void)PE_parse_boot_argn("torch_max_s", &v, sizeof(v));
	st.max_s = s2mpb02_torch_secs(v);

	if (!hakios_exynos_gpio_out(pins[TORCH_WATCH_TORCH].bank, pins[TORCH_WATCH_TORCH].pin, false) ||
	    !hakios_exynos_gpio_out(pins[TORCH_WATCH_FLASH].bank, pins[TORCH_WATCH_FLASH].pin, false)) {
		printf("STARLTE TORCH: the LED's pins could not be mapped: no torch\n");
		return;
	}
	pins_ready = true;
	if (!dark()) {
		printf("STARLTE TORCH: no torch\n");
		return;
	}
	if (!chip_setup()) {
		return;
	}
	major = cdevsw_add(-1, &torch_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
		printf("STARLTE TORCH: /dev/hakios-torch could not be made\n");
		return;
	}
	if (kernel_thread_start(torch_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("STARLTE TORCH: no thread: no torch\n");
		return;
	}
	thread_deallocate(thread);
	printf("STARLTE TORCH: /dev/hakios-torch: the flashlight for iOS, %u mA, at most %u s at a time, dark at 45 C; "
	    "its pins read back after every off and looked at every %u s while dark\n",
	    code * S2MPB02_TORCH_MA_STEP, st.max_s, MIN(s2mpb02_torch_secs(st.max_s), S2MPB02_TORCH_SECS_NO_TEMP));
}

void
starlte_torch_quiesce(void)
{
	if (pins_ready) {
		(void)dark();
	}
}
