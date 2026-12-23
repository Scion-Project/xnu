/*
 * The Pixel 10's frames shown without a copy: a swap that is one surface as large as the display, in one piece of memory
 * (SweetSurfaceScanout.h), is handed to the display core, whose controller reads it itself (scion-kernel
 * drivers/display/core/hakios.disp_core.h, hakios_disp_scan(); docs/pixel10-scanout.md). boot-arg disp_scanout=2; 1 is the
 * core's dry run (surfaces are looked at and copied), 0 or nothing leaves all of this out.
 *
 * A surface is the display's from then until the core says it is gone, and CoreAnimation must not draw into it meanwhile. It
 * draws into two in turn, so the swap returns once the display holds no other than the one shown: then the other is free.
 *
 * Every other frame (several layers, a part of the display), and every one after the core gave up, is copied into the
 * display's own buffers as before. Those hold older pictures than the glass then, so if the new frame does not cover the
 * display the surface on the glass is copied into them first.
 *
 * fLock: the display service's, held where it says so.
 */
#ifndef _SWEET_FRAMEBUFFER_SCANOUT_H_
#define _SWEET_FRAMEBUFFER_SCANOUT_H_

#include <IOKit/IOLib.h>
#include "SweetFramebufferDamage.h"
#include "SweetFramebufferFlip.h"
#include "SweetFramebufferGpu.h"
#include "SweetSurface.h"
#include "hakios.disp_core.h"           /* scion-kernel, profiles/ios-27.copy */
#include "hakios.sweetfb_scan.h"

extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);

#define SWEET_SCAN_SLOTS        8u      /* handed in and not yet told gone: the core holds four at most, and tells late */
#define SWEET_SCAN_HOLD_MS      250u
#define SWEET_SCAN_REPORT       600u

struct sweet_scan_slot {
	SweetSurface *surface;          /* a reference; NULL: free */
	uint32_t swap;
};

static struct {
	uint32_t mode;                  /* HAKIOS_DISP_SCAN_* */
	bool on;                        /* fLock: the glass shows a surface, or is about to: ours are older */
	bool copying;                   /* fLock: the tick has taken a frame and copies it */
	SweetSurface *last;             /* fLock: the newest surface handed in; a reference */
	IOLock *lock;                   /* fLock */
	struct sweet_scan_slot slot[SWEET_SCAN_SLOTS];  /* fLock; the core's cookie is the index and 1 */
	void (*told)(uint32_t what, uint32_t swap, SweetSurface *surface);
	uint64_t clean_ns, clean_max, held_ns, held_max;
	uint32_t frames;
} sweet_scan;

/* the core's, with its lock held: has the GPU drawn it? The slot is filled until the core says it is gone */
static bool
sweet_scan_drawn(uint64_t cookie)
{
	return hakios_pvr_drawn(NULL, sweet_scan.slot[cookie - 1].surface->id, 0);
}

/* the core's, from its thread */
static void
sweet_scan_told(uint64_t cookie, uint32_t what)
{
	struct sweet_scan_slot was;

	IOLockLock(sweet_scan.lock);
	was = sweet_scan.slot[cookie - 1];
	if (what != HAKIOS_DISP_SCAN_SHOWN) {
		sweet_scan.slot[cookie - 1].surface = NULL;
	}
	IOLockUnlock(sweet_scan.lock);
	sweet_scan.told(what, was.swap, was.surface);
	if (what != HAKIOS_DISP_SCAN_SHOWN) {
		was.surface->release();
	}
}

static const struct hakios_disp_scan_ops sweet_scan_ops = { sweet_scan_drawn, sweet_scan_told };

/* at start, before the default surface is made. `whole`: the picture is as large as the panel */
static inline void
sweet_scan_start(uint32_t width, uint32_t height, bool whole)
{
	sweet_scan.mode = hakios_disp_scan_mode();
	if (sweet_scan.mode != HAKIOS_DISP_SCAN_OFF && !whole) {
		IOLog("SWEET FB: scan-out: iOS's picture is not the panel's size: frames are copied\n");
		sweet_scan.mode = HAKIOS_DISP_SCAN_OFF;
	}
	if (sweet_scan.mode != HAKIOS_DISP_SCAN_OFF) {
		sweet_surface_scan_start(width, height);
	}
}

/* at start, once there is a lock and a second buffer to go back to */
static inline void
sweet_scan_ready(IOLock *lock, void (*told)(uint32_t what, uint32_t swap, SweetSurface *surface))
{
	int err;

	if (sweet_scan.mode == HAKIOS_DISP_SCAN_OFF) {
		return;
	}
	sweet_scan.lock = lock;
	sweet_scan.told = told;
	err = !sweet_flip.on ? ENOTSUP : hakios_disp_scan_client(&sweet_scan_ops);
	if (err != 0) {
		sweet_scan.mode = HAKIOS_DISP_SCAN_OFF;
	}
	IOLog("SWEET FB: scan-out: %s (%d)\n", err != 0 ? "frames are copied" : sweet_scan.mode == HAKIOS_DISP_SCAN_DRY ?
	    "surfaces are looked at, and copied" : "whole surfaces are shown as they are", err);
}

/* does the frame cover the display when it is copied? Then nothing of what was shown before is left under it */
static inline bool
sweet_scan_covers(const uint8_t *rec, uint32_t width, uint32_t height)
{
	uint32_t id = sfs_whole(rec, width, height);
	SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
	bool covers = s != NULL && s->width >= width && s->height >= height && s->planeCount <= 1 && s->bytesPerElement == 4 &&
	    s->kernelAddress() != 0;

	OSSafeReleaseNULL(s);
	return covers;
}

/* every so many surfaces looked at: what the write-back and the waiting cost */
static inline void
sweet_scan_report(void)
{
	if (++sweet_scan.frames < SWEET_SCAN_REPORT) {
		return;
	}
	IOLog("SWEET FB: scan-out: %u surfaces: written back from the caches in %llu us (at most %llu), a swap waited %llu us (at most %llu)\n",
	    sweet_scan.frames, sweet_scan.clean_ns / sweet_scan.frames / 1000, sweet_scan.clean_max / 1000,
	    sweet_scan.held_ns / sweet_scan.frames / 1000, sweet_scan.held_max / 1000);
	sweet_scan.frames = 0;
	sweet_scan.clean_ns = sweet_scan.clean_max = sweet_scan.held_ns = sweet_scan.held_max = 0;
}

/*
 * A swap: the surface to hand in, or NULL (copy it). A reference. What the CPU drew is written to memory here, where the
 * controller reads; clean lines of what the GPU drew stay as they are, and nobody reads them. No lock is held
 */
static inline SweetSurface *
sweet_scan_pick(const uint8_t *rec, uint32_t width, uint32_t height)
{
	uint32_t id = sweet_scan.mode != HAKIOS_DISP_SCAN_OFF ? sfs_whole(rec, width, height) : 0;
	SweetSurface *s = id != 0 ? sweet_surface_copy(id) : NULL;
	uint64_t from, ns;

	if (s == NULL) {
		return NULL;
	}
	if (s->scanPhys == 0 || s->width != width || s->height != height) {
		s->release();
		return NULL;
	}
	from = mach_absolute_time();
	CleanPoC_DcacheRegion((vm_offset_t)s->kernelAddress(), (size_t)s->bytesPerRow * height);
	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	sweet_scan.clean_ns += ns;
	sweet_scan.clean_max = ns > sweet_scan.clean_max ? ns : sweet_scan.clean_max;
	sweet_scan_report();
	return s;
}

/* fLock held: the tick copies a frame, which is older than this one. Until it is through, a quarter of a second at most */
static inline void
sweet_scan_after_copy(IOLock *lock)
{
	uint64_t deadline;

	clock_interval_to_deadline(SWEET_SCAN_HOLD_MS, NSEC_PER_MSEC, &deadline);
	while (sweet_scan.copying && IOLockSleepDeadline(lock, &sweet_scan.copying, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
	}
}

/* fLock held: `s` to the display. True: it is the display's, and the frame is not to be copied */
static inline bool
sweet_scan_offer(SweetSurface *s, uint32_t swap)
{
	uint32_t i = 0;

	while (i < SWEET_SCAN_SLOTS && sweet_scan.slot[i].surface != NULL) {
		i++;
	}
	if (i == SWEET_SCAN_SLOTS || sweet_scan.copying) {
		return false;
	}
	s->retain();
	sweet_scan.slot[i].surface = s;
	sweet_scan.slot[i].swap = swap;
	if (hakios_disp_scan(s->scanPhys, s->bytesPerRow, i + 1) != 0) {
		sweet_scan.slot[i].surface = NULL;
		s->release();
		return false;
	}
	s->retain();
	OSSafeReleaseNULL(sweet_scan.last);
	sweet_scan.last = s;
	sweet_scan.on = true;
	return true;
}

/* the swap's surface was handed in: until CoreAnimation may draw into the other. No lock is held */
static inline void
sweet_scan_settle(void)
{
	uint64_t from = mach_absolute_time(), ns;

	(void)hakios_disp_scan_settle(SWEET_SCAN_HOLD_MS);
	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	sweet_scan.held_ns += ns;
	sweet_scan.held_max = ns > sweet_scan.held_max ? ns : sweet_scan.held_max;
}

/*
 * The tick, before it draws into the display's own buffers: if the glass shows a surface, from here on it does not. `base`:
 * what is drawn needs that picture under it (it does not cover the display, or it is the fade to black). The buffer that is
 * shown from then on, or 0: as it was. Only the tick calls this
 */
static inline uintptr_t
sweet_scan_leave(IOLock *lock, bool base, uint32_t width, uint32_t height, uint32_t rowbytes)
{
	SweetSurface *s;
	uintptr_t to, from;

	IOLockLock(lock);
	s = sweet_scan.on ? sweet_scan.last : NULL;
	if (s != NULL) {
		sweet_scan.last = NULL;
	}
	sweet_scan.on = false;
	IOLockUnlock(lock);
	if (s == NULL) {
		return 0;
	}
	to = sweet_flip_back(0);
	from = s->kernelAddress();
	if (!base || to == 0 || from == 0) {
		s->release();
		return 0;
	}
	sweet_gpu_fresh(from, (uint64_t)width * 4, s->bytesPerRow, (int32_t)height);
	for (uint32_t y = 0; y < height; y++) {
		memcpy((void *)(to + (uint64_t)y * rowbytes), (const void *)(from + (uint64_t)y * s->bytesPerRow), (size_t)width * 4);
	}
	s->release();
	sweet_damage_forget(to);
	return sweet_flip_show(sweet_flip.whole);
}

#endif /* _SWEET_FRAMEBUFFER_SCANOUT_H_ */
