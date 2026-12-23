/*
 * Surfaces the Pixel 10's display controller can read by itself (SweetFramebufferScanout.h): it takes one address and a row
 * length, so such a surface has to be one piece of memory. IOKit is not asked for a piece of 10 MB in the middle of things,
 * when there may be none; a few are taken when the display starts, and lent to backboardd's surfaces of the display's size.
 * When all are out, a surface is made as always, and is copied. Only with disp_scanout= on the line.
 *
 * Included by SweetSurface.cpp alone.
 */
#ifndef _SWEET_SURFACE_SCANOUT_H_
#define _SWEET_SURFACE_SCANOUT_H_

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/proc.h>

#define SWEET_SCAN_PIECES       4u              /* the two CoreAnimation draws into in turn, and as many while it replaces them */
#define SWEET_SCAN_DMA_MASK     0xFFFFFFF000ULL /* 40 bits: what a layer's address holds */

static struct {
	IOLock *lock;
	uint32_t width, height, bytes;
	uint32_t told;
	struct {
		IOBufferMemoryDescriptor *memory;
		uint64_t phys;
		bool out;
	} piece[SWEET_SCAN_PIECES];
} sweet_scan_pool;

void
sweet_surface_scan_start(uint32_t width, uint32_t height)
{
	const uint32_t rowbytes = (width * 4 + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint32_t)(SWEET_SURFACE_ROW_ALIGN - 1);
	const uint32_t bytes = (uint32_t)sweet_surface_round((uint64_t)rowbytes * height);
	uint32_t had = 0;

	if (sweet_scan_pool.lock != NULL || (sweet_scan_pool.lock = IOLockAlloc()) == NULL) {
		return;
	}
	for (; had < SWEET_SCAN_PIECES; had++) {
		IOByteCount length = 0;
		IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous, bytes, SWEET_SCAN_DMA_MASK);
		const uint64_t phys = mem != NULL ? mem->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;

		if (mem == NULL || phys == 0 || length < bytes) {
			OSSafeReleaseNULL(mem);
			break;
		}
		sweet_scan_pool.piece[had].memory = mem;
		sweet_scan_pool.piece[had].phys = phys;
	}
	IOLockLock(sweet_scan_pool.lock);
	sweet_scan_pool.width = width;
	sweet_scan_pool.height = height;
	sweet_scan_pool.bytes = had != 0 ? bytes : 0;
	IOLockUnlock(sweet_scan_pool.lock);
	IOLog("SWEET SURF: scan-out: %u of %u surfaces of %ux%u in one piece, %u KB each\n", had, SWEET_SCAN_PIECES, width, height,
	    bytes >> 10);
}

/* a surface laid out, without memory yet: a piece, zeroed, if it is one the display could show. NULL: make it as always */
static IOBufferMemoryDescriptor *
sweet_scan_pool_take(SweetSurface *s)
{
	IOBufferMemoryDescriptor *mem = NULL;
	bool wanted;

	if (sweet_scan_pool.lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_scan_pool.lock);
	wanted = s->width == sweet_scan_pool.width && s->height == sweet_scan_pool.height && s->allocSize <= sweet_scan_pool.bytes &&
	    s->planeCount == 0 && s->offset == 0 && s->bytesPerElement == 4 && s->elementWidth == 1 && s->elementHeight == 1 &&
	    s->pixelFormat == 'BGRA' && s->bytesPerRow % SWEET_SURFACE_ROW_ALIGN == 0;
	for (uint32_t i = 0; wanted && mem == NULL && i < SWEET_SCAN_PIECES; i++) {
		if (sweet_scan_pool.piece[i].memory != NULL && !sweet_scan_pool.piece[i].out) {
			sweet_scan_pool.piece[i].out = true;
			mem = sweet_scan_pool.piece[i].memory;
			mem->retain();          /* the surface's; the pool keeps its own */
			s->scanPhys = sweet_scan_pool.piece[i].phys;
		}
	}
	if (wanted && mem == NULL && sweet_scan_pool.told++ < 4) {
		IOLog("SWEET SURF: scan-out: no piece left for a surface of the display's size: it will be copied\n");
	}
	IOLockUnlock(sweet_scan_pool.lock);
	if (mem != NULL) {
		bzero(mem->getBytesNoCopy(), sweet_scan_pool.bytes);    /* the last picture in it was somebody else's */
	}
	return mem;
}

/*
 * The surface goes (its own release of the memory follows). A piece that somebody still has mapped can't be lent again: it
 * leaves the pool, and goes back to the kernel with the last mapping.
 */
static void
sweet_scan_pool_back(IOMemoryDescriptor *memory)
{
	IOLockLock(sweet_scan_pool.lock);
	for (uint32_t i = 0; i < SWEET_SCAN_PIECES; i++) {
		if (sweet_scan_pool.piece[i].memory != NULL && sweet_scan_pool.piece[i].memory == memory) {
			if (memory->getRetainCount() > 2) {     /* the pool's and the surface's */
				sweet_scan_pool.piece[i].memory = NULL;
				memory->release();
				IOLog("SWEET SURF: scan-out: piece %u came back still mapped: not lent again\n", i);
			}
			sweet_scan_pool.piece[i].out = false;
			break;
		}
	}
	IOLockUnlock(sweet_scan_pool.lock);
}

#endif /* _SWEET_SURFACE_SCANOUT_H_ */
