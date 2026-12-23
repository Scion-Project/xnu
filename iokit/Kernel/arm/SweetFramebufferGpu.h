/*
 * A frame that the Pixel 10's GPU drew. The program that draws a surface hands it to the display before the GPU is
 * through with it, and says so to the GPU's driver (scion-kernel drivers/gpu/pvr/user, HakiosPVR). So before a frame is
 * taken, that driver is asked about each of its surfaces, and until all are drawn the frame before stays: this tick does
 * nothing and the next one asks again. The program's next swap waits meanwhile instead of taking that frame's place: with a
 * GPU that is always a little behind, no frame would live long enough to be shown.
 *
 * The answer comes: the driver takes a job off that lasts too long. But a program could draw into the same surface for
 * ever, so a frame waits a second at most. What is shown then may be half drawn, which is better than a display that
 * stands still.
 *
 * The frame is copied by the CPU, whose caches may have older lines of the surface than what the GPU wrote to memory:
 * they are dropped first. (The GPU's driver writes a cache line out before the GPU gets the memory, so none of them is
 * newer than memory.) No program with the GPU, no work here.
 */
#ifndef _SWEET_FRAMEBUFFER_GPU_H_
#define _SWEET_FRAMEBUFFER_GPU_H_

#include <IOKit/IOLib.h>
#include "SweetFramebufferPace.h"
#include "hakios.pvr_device.h"          /* scion-kernel, profiles/ios-27.copy */

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

#define SWEET_GPU_LAYERS        4u

/* a swap's surfaces: its layers' numbers and which of them count, 0x48 further on in the records that say so (present()) */
struct sweet_gpu_layers {
	uint32_t mask, id[SWEET_GPU_LAYERS];
};

static inline struct sweet_gpu_layers
sweet_gpu_layers(const uint8_t *rec)
{
	struct sweet_gpu_layers l;
	uint32_t first, second;

	memcpy(&first, rec + 0x50, sizeof(first));
	memcpy(&second, rec + 0x98, sizeof(second));
	rec += second != 0 && first == 0 ? 0x48 : 0;
	memcpy(&l.mask, rec + 0x104, sizeof(l.mask));
	memcpy(l.id, rec + 0x54, sizeof(l.id));
	return l;
}

/* is every surface of the frame drawn */
static inline bool
sweet_gpu_drawn(const uint8_t *rec)
{
	const struct sweet_gpu_layers l = sweet_gpu_layers(rec);
	static uint32_t waited;         /* ticks in a row, by the display's one thread */
	static uint32_t told;
	bool drawn = true;

	for (uint32_t i = 0; i < SWEET_GPU_LAYERS && drawn; i++) {
		drawn = !(l.mask & (1u << i)) || l.id[i] == 0 || hakios_pvr_drawn(NULL, l.id[i], 0);
	}
	if (!drawn && ++waited < sweet_pace.hz) {
		return false;
	}
	if (!drawn && told++ < 8) {
		IOLog("SWEET FB: a surface was still being drawn after a second: shown as it is\n");
	}
	waited = 0;
	return true;
}

/*
 * In a swap, before its frame becomes the next one: `waiting` is whether the one before is still to be shown, and wakes who
 * sleeps on it when that changes. A quarter of a second at most: then the new frame takes its place as it always did.
 */
static inline void
sweet_gpu_hold(IOLock *lock, bool *waiting, const bool *off)
{
	uint64_t deadline;

	if (!*waiting || *off || !hakios_pvr_used()) {
		return;
	}
	clock_interval_to_deadline(250, NSEC_PER_MSEC, &deadline);
	while (*waiting && !*off && IOLockSleepDeadline(lock, waiting, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
	}
}

/* before the CPU reads what the GPU may have written: `rows` of `row` bytes, `stride` apart */
static inline void
sweet_gpu_fresh(uintptr_t from, uint64_t row, uint64_t stride, int32_t rows)
{
	if (rows > 0 && hakios_pvr_used()) {
		FlushPoC_DcacheRegion((vm_offset_t)from, (size_t)((uint64_t)(rows - 1) * stride + row));
	}
}

#endif /* _SWEET_FRAMEBUFFER_GPU_H_ */
