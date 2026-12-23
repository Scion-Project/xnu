/*
 * The Pixel 10's copied frames, without the rows a buffer already holds (scion-kernel
 * drivers/display/sweetfb/hakios.sweetfb_scan.h). For frames the display can't read by itself (SweetFramebufferScanout.h).
 * boot-arg sweetfb_damage=1. And how long the copy of a frame takes, with that, sweetfb_prof=1 or disp_scanout=.
 *
 * What is drawn into a buffer behind this one's back stays there until the row under it changes: the kernel's own text, once
 * iOS is up.
 */
#ifndef _SWEET_FRAMEBUFFER_DAMAGE_H_
#define _SWEET_FRAMEBUFFER_DAMAGE_H_

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "SweetFramebufferFlip.h"
#include "hakios.sweetfb_scan.h"

static struct {
	struct sfs_rows *rows;          /* one for each of sweet_flip's buffers; NULL: off. The tick's alone */
	uint64_t seen, written, same;
	uint32_t frames;
} sweet_damage;

/* at start, after sweet_flip_start() */
static inline void
sweet_damage_start(uint32_t height)
{
	uint32_t want = 0;

	PE_parse_boot_argn("sweetfb_damage", &want, sizeof(want));
	if (want == 0 || !sweet_flip.on || height > SFS_ROWS_MAX) {
		return;
	}
	sweet_damage.rows = (struct sfs_rows *)IOMallocData(2 * sizeof(struct sfs_rows));
	if (sweet_damage.rows != NULL) {
		bzero(sweet_damage.rows, 2 * sizeof(struct sfs_rows));
		IOLog("SWEET FB: sweetfb_damage=1: rows a buffer already holds are not written again\n");
	}
}

static inline struct sfs_rows *
sweet_damage_of(uintptr_t pixels)
{
	return sweet_damage.rows == NULL ? NULL : pixels == sweet_flip.pixels[0] ? &sweet_damage.rows[0] :
	       pixels == sweet_flip.pixels[1] ? &sweet_damage.rows[1] : NULL;
}

/* `rows` of a layer into the buffer at `pixels`, the first at `to` and in row `y`; `whole`: they are as wide as the display */
static inline void
sweet_damage_copy(uintptr_t pixels, uintptr_t to, uint32_t rowbytes, uintptr_t from, uint32_t stride, uint32_t y, uint32_t rows,
    uint32_t bytes, bool whole)
{
	struct sfs_rows *held = sweet_damage_of(pixels);
	uint32_t written = 0;

	if (held == NULL || !whole) {
		for (uint32_t i = 0; i < rows; i++) {
			memcpy((void *)(to + (uint64_t)i * rowbytes), (const void *)(from + (uint64_t)i * stride), bytes);
		}
		if (held != NULL) {
			sfs_forget(held, y, rows);
		}
		return;
	}
	for (uint32_t i = 0; i < rows; i++) {
		written += sfs_row_copy(held, y + i, (void *)(to + (uint64_t)i * rowbytes), (const void *)(from + (uint64_t)i * stride), bytes);
	}
	sweet_damage.seen += rows;
	sweet_damage.written += written;
}

/* the buffer was drawn into by something else (the fade, a surface copied back) */
static inline void
sweet_damage_forget(uintptr_t pixels)
{
	struct sfs_rows *held = sweet_damage_of(pixels);

	if (held != NULL) {
		sfs_forget(held, 0, SFS_ROWS_MAX);
	}
}

/* a frame was drawn into the buffer that is not shown: is it the picture the glass has? Then nothing need be sent */
static inline bool
sweet_damage_same(uint32_t height)
{
	bool same;

	if (sweet_damage.rows == NULL) {
		return false;
	}
	same = sfs_same(&sweet_damage.rows[0], &sweet_damage.rows[1], height);
	sweet_damage.same += same;
	if (++sweet_damage.frames == 1200) {
		IOLog("SWEET FB: %u frames copied: %llu of %llu rows written, %llu frames the same as the one shown and not sent\n",
		    sweet_damage.frames, sweet_damage.written, sweet_damage.seen, sweet_damage.same);
		sweet_damage.frames = 0;
		sweet_damage.seen = sweet_damage.written = sweet_damage.same = 0;
	}
	return same;
}

#define SWEET_COPY_REPORT       600u    /* frames */

/* a frame that covers the display was copied since `from` (mach_absolute_time) */
static inline void
sweet_copy_took(uint64_t from)
{
	static uint64_t total, most;
	static uint32_t frames;
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	total += ns;
	most = ns > most ? ns : most;
	if (++frames == SWEET_COPY_REPORT) {
		IOLog("SWEET FB: %u frames copied, each in %llu us (at most %llu)\n", frames, total / frames / 1000, most / 1000);
		total = most = 0;
		frames = 0;
	}
}

#endif /* _SWEET_FRAMEBUFFER_DAMAGE_H_ */
