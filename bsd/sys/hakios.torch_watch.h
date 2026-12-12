/*
 * The flashlight's pins, watched (bsd/dev/starlte_torch.c): plain C with nothing of the kernel's in it, so that the rules
 * are run on a computer (scion-kernel tools/torch-watch-test.sh).
 *
 * The LED is lit by a pin of the SoC and by nothing else, and the pin's bank has no set or clear register: a level is
 * changed by reading the bank's data register and writing the whole of it back. The torch driver makes its own changes
 * through hakios.exynos_gpio.h, under the bank's lock, and so does every driver that has been converted to it. This file
 * is for what that cannot promise: a writer that does not take the lock (a driver not yet converted, a register saved
 * early and put back late) can write back a value it read before the torch went dark, and the LED is lit again with the
 * driver believing it dark. An LED left lit is heat in a pocket, so the driver does not trust its own write:
 *
 *   torch_watch_dark()     the off-write: both pins low, then both read back; written again if either still reads high
 *   torch_watch_look()     at every wake of the driver's thread: dark, both pins must read low; lit, the flash pin must
 *                          (the flash is never used). A pin found high is written low again and read back
 *   torch_watch_sleep_s()  how long the thread may sleep: a second while lit; a second for the first looks after an
 *                          off-write (a writer caught between its read and its write lands within that); after that the
 *                          torch's own limit, never the hour it slept before. So no light, whoever lit it, outlasts the
 *                          time the torch itself is allowed
 *
 * The torch pin found low while the driver holds it lit is left low: that is the safe direction, and the driver's own
 * timer then ends the request as before.
 */
#ifndef _SYS_HAKIOS_TORCH_WATCH_H_
#define _SYS_HAKIOS_TORCH_WATCH_H_

#include <stdbool.h>
#include <stdint.h>

#define TORCH_WATCH_TORCH       0u              /* the pin that lights the LED as a torch */
#define TORCH_WATCH_FLASH       1u              /* the pin that fires it as a flash: never raised */
#define TORCH_WATCH_PINS        2u

#define TORCH_WATCH_TRIES       3u              /* a write and a read back, at most this many times */
#define TORCH_WATCH_SETTLE      3u              /* looks a second apart after an off-write, before the long sleep */

#define TORCH_WATCH_OK          0               /* the pins as they should be */
#define TORCH_WATCH_FIXED       1               /* a pin was high that must be low: written low, and it reads low now */
#define TORCH_WATCH_STUCK       2               /* a pin still reads high (or cannot be read) after TORCH_WATCH_TRIES */

struct torch_watch_pins {
	void *ctx;
	void (*low)(void *ctx, unsigned which);         /* the pin an output and low */
	int (*read)(void *ctx, unsigned which);         /* the pin's level in the data register: 0, 1, or -1 if not read */
};

/* the pins of `mask` low and seen low: written and read back until they are, TORCH_WATCH_TRIES times at most */
static inline bool
torch_watch_lower(const struct torch_watch_pins *p, unsigned mask)
{
	for (unsigned i = 0; i < TORCH_WATCH_TRIES; i++) {
		bool low = true;

		for (unsigned pin = 0; pin < TORCH_WATCH_PINS; pin++) {
			if (mask & (1u << pin)) {
				p->low(p->ctx, pin);
			}
		}
		for (unsigned pin = 0; pin < TORCH_WATCH_PINS; pin++) {
			if ((mask & (1u << pin)) && p->read(p->ctx, pin) != 0) {
				low = false;
			}
		}
		if (low) {
			return true;
		}
	}
	return false;
}

/* the off-write: both pins low, and seen low. false if a pin still reads high (or cannot be read) at the end */
static inline bool
torch_watch_dark(const struct torch_watch_pins *p)
{
	return torch_watch_lower(p, (1u << TORCH_WATCH_TORCH) | (1u << TORCH_WATCH_FLASH));
}

/*
 * A look at the pins, at a wake of the thread with nothing to change: `lit` is what the driver holds. *found gets the
 * pins found high that must be low (a mask of 1 << TORCH_WATCH_TORCH, 1 << TORCH_WATCH_FLASH); they are written low.
 */
static inline int
torch_watch_look(const struct torch_watch_pins *p, bool lit, unsigned *found)
{
	unsigned must = lit ? 1u << TORCH_WATCH_FLASH : (1u << TORCH_WATCH_TORCH) | (1u << TORCH_WATCH_FLASH);
	unsigned high = 0;

	for (unsigned pin = 0; pin < TORCH_WATCH_PINS; pin++) {
		if ((must & (1u << pin)) && p->read(p->ctx, pin) != 0) {
			high |= 1u << pin;
		}
	}
	*found = high;
	if (high == 0) {
		return TORCH_WATCH_OK;
	}
	return torch_watch_lower(p, high) ? TORCH_WATCH_FIXED : TORCH_WATCH_STUCK;
}

/*
 * The thread's sleep in seconds. `looks` is the number of looks since the last off-write (or since start) that found the
 * pins as they should be; limit_s is the torch's own limit (the shorter of torch_max_s and the limit with no battery
 * temperature). Never 0, never more than limit_s while dark.
 */
static inline uint32_t
torch_watch_sleep_s(bool lit, uint32_t looks, uint32_t limit_s)
{
	if (lit || looks < TORCH_WATCH_SETTLE || limit_s == 0) {
		return 1;
	}
	return limit_s;
}

#endif /* _SYS_HAKIOS_TORCH_WATCH_H_ */
