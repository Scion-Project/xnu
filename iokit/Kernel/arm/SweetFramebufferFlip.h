/*
 * Two buffers for the Pixel 10's panel. A frame takes most of a refresh to be sent (7 of 8.3 ms at 120 Hz), and one drawn
 * into the buffer that is being sent shows as half old, half new. So there is a second one beside the boot loader's: the
 * next frame is drawn into whichever is not shown and then shown whole (hakios_disp_present), and nothing is drawn while
 * the one before is still waiting for its refresh.
 *
 * When the display core does not take the other buffer (no controller, or one that reads memory through its SMMU), frames
 * are drawn into the boot loader's buffer as they were before. boot-arg sweetfb_flip=0: that from the start.
 */
#ifndef _SWEET_FRAMEBUFFER_FLIP_H_
#define _SWEET_FRAMEBUFFER_FLIP_H_

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "hakios.disp_core.h"           /* scion-kernel, profiles/ios-27.copy */

#define SWEET_FLIP_DMA_MASK     0xFFFFFF000ULL  /* what a layer's address holds, page by page (hakios.lga_fb_regs.h) */

static struct {
	bool on;
	unsigned front;                 /* the one shown */
	uintptr_t pixels[2];            /* 0: the boot loader's */
	uint64_t phys[2];
	uint32_t rowbytes;
	uint64_t whole;                 /* bytes of a frame that covers the display */
} sweet_flip;

/* is there a display to flip, and does nobody mind? */
static inline bool
sweet_flip_wanted(void)
{
	uint32_t want = 1;

	PE_parse_boot_argn("sweetfb_flip", &want, sizeof(want));
	return want != 0 && hakios_disp_name() != NULL;
}

/* at start, with the boot loader's buffer: the second one, laid out the same */
static inline void
sweet_flip_start(uintptr_t pixels, uint64_t phys, uint32_t width, uint32_t height, uint32_t rowbytes)
{
	size_t size = round_page((size_t)rowbytes * height);
	IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, size, SWEET_FLIP_DMA_MASK);

	if (mem == NULL) {
		IOLog("SWEET FB: no memory for a second buffer: frames are drawn into the one shown\n");
		return;
	}
	bzero(mem->getBytesNoCopy(), size);
	sweet_flip.pixels[0] = pixels;
	sweet_flip.phys[0] = phys;
	sweet_flip.pixels[1] = (uintptr_t)mem->getBytesNoCopy();        /* never let go of: the display reads it */
	sweet_flip.phys[1] = mem->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
	sweet_flip.rowbytes = rowbytes;
	sweet_flip.whole = (uint64_t)width * height * 4;
	sweet_flip.on = sweet_flip.phys[1] != 0;
	IOLog("SWEET FB: two buffers, %#llx and %#llx\n", sweet_flip.phys[0], sweet_flip.phys[1]);
}

/* may a frame be drawn now? Not while the last one waits: the buffer it is to replace is still the one being sent */
static inline bool
sweet_flip_ready(void)
{
	return !sweet_flip.on || hakios_disp_latched() != 0;
}

/* where the next frame is drawn; `shown` without a second buffer */
static inline uintptr_t
sweet_flip_back(uintptr_t shown)
{
	return sweet_flip.on ? sweet_flip.pixels[sweet_flip.front ^ 1] : shown;
}

/*
 * `drawn` bytes of a frame went into sweet_flip_back(). The buffer that is shown from now on, or 0 when that frame has to
 * be drawn again, into the one that is: it covered a part of the display only, and the rest of that buffer is older, or
 * the core did not take it (then there is one buffer from now on).
 */
static inline uintptr_t
sweet_flip_show(uint64_t drawn)
{
	unsigned back = sweet_flip.front ^ 1;
	int err;

	if (drawn < sweet_flip.whole) {
		return 0;
	}
	err = hakios_disp_present(sweet_flip.phys[back], sweet_flip.rowbytes);
	if (err != 0) {
		sweet_flip.on = false;
		IOLog("SWEET FB: the display did not take the second buffer (%d): frames are drawn into the one shown\n", err);
		return 0;
	}
	sweet_flip.front = back;
	return sweet_flip.pixels[back];
}

#endif /* _SWEET_FRAMEBUFFER_FLIP_H_ */
