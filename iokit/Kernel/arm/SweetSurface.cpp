/*
 * Built-in IOSurface for SWEET.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id) in two steps
 *           (hakios.sweetsurf_ref.h), iOS 27: 8 take away all
 *           attachments (id, a pointer nobody reads), 9 those of a mask (id, mask)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc, use counts at +0x18), +0x10 timestamps, then id, sizes and geometry (layout in
 * sweet_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * A surface's attachments (colour, HDR and alpha tags; sel 27, traps 8 and 9) are stored
 * in its state page at +0x34, where IOSurface.framework reads them
 * (sweetsurfattach=N; scion-kernel drivers/display/sweetsurf/hakios.sweetsurf_attach.h).
 * Use counts are in the page too, and a plane carries its extended pixels
 * (sweetsurfbook=N; hakios.sweetsurf_use.h, hakios.sweetsurf_extend.h).
 * Values, notifications, accelerators and shared events are accepted and
 * ignored (logged once per selector). Wrapping client memory (sel 6/7)
 * wires the caller's pages (IOMemoryDescriptor::withAddressRange).
 * Apple's compressed pixel-format spellings ('&BGA', '&RhA', ...) are
 * refused at create with kIOReturnUnsupported, so the caller retries linear
 * (sweetsurfcomp=N; scion-kernel drivers/display/sweetsurf/hakios.sweetsurf_format.h).
 */
#include "SweetSurface.h"

#if defined(SWEET)
#include "hakios.sweetsurf_format.h"
#include "hakios.sweetsurf_attach.h"
#include "hakios.sweetsurf_extend.h"
#include "hakios.sweetsurf_ref.h"
#include "hakios.sweetsurf_use.h"
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/hakios.starlte_mfc.h>
#include <arm64/sweet_speed.h>

enum {
	kSweetSurfaceCreate             = 0,
	kSweetSurfaceLookup             = 4,
	kSweetSurfaceLimits             = 13,
	kSweetSurfaceLookupFromPort     = 34,
	kSweetSurfaceCreatePort         = 35,
	kSweetSurfaceWrapClientImage    = 6,    /* iPadOS 18: struct in {addr, w, h, fmt, bpe, bpr, size} */
	kSweetSurfaceWrapClientMemory   = 7,    /* iPadOS 18: scalars [addr, size] */
	kSweetSurfaceSetAttachments     = 27,   /* iOS 27: struct in 0xa0 {attachments[0x84], size @0x88, mask @0x90, id @0x98} */
};

enum {
	kSweetSurfaceTrapIncrementUse   = 0,
	kSweetSurfaceTrapDecrementUse   = 1,
	kSweetSurfaceTrapLock           = 2,
	kSweetSurfaceTrapUnlock         = 3,
	kSweetSurfaceTrapRelease        = 4,
	kSweetSurfaceTrapReleaseFailed  = 5,
	kSweetSurfaceTrapClearAll       = 8,    /* iOS 27: IOSurfaceClientRemoveCoreVideoBridgedValues */
	kSweetSurfaceTrapClear          = 9,    /* iOS 27: IOSurfaceClientRemoveValue and its kin */
};

#define SWEET_SURFACE_RESULT_SIZE       0xa68   /* iOS 16 lock result */
#define SWEET_SURFACE_RESULT_SIZE_18    0xc68   /* iPadOS 18: 64-bit geometry, 0x98-byte planes */
#define SWEET_SURFACE_MAX_ID            4096
#define SWEET_SURFACE_MAX_DIM           16384
#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)
#define SWEET_SURFACE_MAX_PROPS         (64u << 10)
#define SWEET_SURFACE_ROW_ALIGN         64
#define SWEET_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define SWEET_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *sweet_surface_lock;
static SweetSurface *sweet_surface_table[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_users[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_next_id = 1;
static uint32_t      sweet_surface_creates_logged;
static volatile SInt32 sweet_surface_refusals;  /* creates refused for a compressed spelling */
static uint64_t      sweet_surface_wired;       /* bytes of buffer surfaces */
#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)
static uint64_t      sweet_surface_low;         /* of those, bytes of the video codec block's frames (mfcFrame) */
#define SWEET_SURFACE_LOW_MAX           (192ull << 20)
static volatile SInt32 sweet_surface_objects;   /* SweetSurface objects alive, in the table or not (kern.hakios.sweetsurf) */

OSDefineMetaClassAndStructors(SweetSurface, OSObject);

static void sweet_mfc_pool_back(IOMemoryDescriptor *memory);

void
SweetSurface::free()
{
	if (state != NULL) {            /* (counted once it had its state page: sweet_surface_alloc) */
		OSDecrementAtomic(&sweet_surface_objects);
	}
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&sweet_surface_wired);
	}
	if (mfcFrame) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&sweet_surface_low);
	}
	OSSafeReleaseNULL(kernelMap);
	if (prepared && memory != NULL) {
		memory->complete();
	}
	if (mfcFrame && memory != NULL) {
		sweet_mfc_pool_back(memory);
	}
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	OSObject::free();
}

uintptr_t
SweetSurface::kernelAddress()
{
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(sweet_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		/*
		 * The surface's own cache mode: the attribute is the physical pages', for every
		 * mapping of them, and client memory or a wrapped image is part of a task's heap,
		 * which must stay cacheable (atomics on Normal-NC take external aborts).
		 * Copy-back rather than kIOMapDefaultCache (see StarbiteMali's mmapBO).
		 */
		IOOptionBits cache = mapCache & kIOMapCacheMask;
		kernelMap = memory->map(cache != kIOMapDefaultCache ? cache : kIOMapCopybackCache);
	}
	IOLockUnlock(sweet_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

static uint32_t *
sweet_surface_seed(SweetSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_SEED);
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
sweet_surface_insert_locked(SweetSurface *s)
{
	for (uint32_t n = 0; n < SWEET_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = sweet_surface_next_id;
		sweet_surface_next_id = id + 1 < SWEET_SURFACE_MAX_ID ? id + 1 : 1;
		if (sweet_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			sweet_surface_table[id] = s;
			sweet_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
sweet_surface_get(SweetSurface *s)
{
	bool ok = true;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s) {
		sweet_surface_users[s->id]++;
	} else if (sweet_surface_table[s->id] == NULL) {
		s->retain();
		sweet_surface_table[s->id] = s;
		sweet_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
sweet_surface_put(SweetSurface *s)
{
	bool drop = false;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s && --sweet_surface_users[s->id] == 0) {
		sweet_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(sweet_surface_lock);
	if (drop) {
		s->release();
	}
}

/*
 * Frames for the Galaxy S9's video codec block (bsd/dev/starlte_mfc.c; nothing of this happens unless its one switch
 * is on: hakios_mfc_wanted(), osfmk/vm/vm_resident.c). The block's addresses are 32 bits wide and physical, and it writes a decoded picture straight into
 * the frame it was given, so a frame is one piece of memory below 4 GB. A client asks for one with the IOSurface
 * property HAKIOS_MFC_FRAME_KEY on a two-plane surface (the decoder library's pixel-buffer pool does). When no such
 * piece is to be had the surface is an ordinary one, which the driver will not take: that video is decoded in
 * software. At most SWEET_SURFACE_LOW_MAX bytes of them at once, whoever asks.
 *
 * Where such memory comes from. All of this phone's RAM below 4 GB is beside XNU's page array (the low bank, given to
 * the VM as extra RAM), and the VM hands out a piece of it only with lowmem on (osfmk/vm/vm_resident.c,
 * vm_page_find_contiguous), which the block's switch brings with it unless the line says lowmem=0. With lowmem=0 IOKit
 * gives nothing below 4 GB, and says so: the block's self-test then reports no memory, no frame is to be had, and video
 * stays in software.
 *
 * When. The VM has a piece of a frame's size below 4 GB only early in boot: minutes later the low bank is too broken up
 * by wired pages (phone 2, 13 Dec 2026: four minutes after boot 1 MB in one piece was had, 2 MB and 4 MB were not). So
 * with the switch on this driver takes the frames' pool when it starts (hakios.mfc_session.h: MFC_POOL_PIECES pieces of
 * MFC_POOL_PIECE bytes, 56 MB, the price of the switch) and a frame that fits a piece gets one of them, zeroed; any other
 * frame is asked of the VM there and then, as before. A piece is the pool's for good: a frame's surface holds one more
 * reference, and a piece that comes back with a reference besides those two (somebody still maps it) leaves the pool.
 * (The other ways were weighed in docs/ios27/VIDEO.md of scion-kernel: a carve-out in the device tree costs its RAM
 * with the switch off too, copying out of the 32 MB window costs the CPU time the block is there to save and cannot hold
 * 1080p's frames, and the block's SysMMUs, which would lift the limit and give the pool's RAM back, are the next step.)
 */
static bool
sweet_mfc_frames_wanted(void)
{
	return hakios_mfc_wanted();
}

#define SWEET_MFC_POOL_MAX      32
static IOBufferMemoryDescriptor *sweet_mfc_pool[SWEET_MFC_POOL_MAX];
static IOLock *sweet_mfc_pool_lock;
static uint32_t sweet_mfc_pool_told;

/* at the root's start, with the video codec block's switch on only: the pieces, each one piece below 4 GB (IOKit gives no other, or none) */
static void
sweet_mfc_pool_start(void)
{
	uint32_t want = 0, had = 0;
	const uint32_t each = starlte_mfc_pool_piece(&want);
	uint64_t first = 0;

	if (sweet_mfc_pool_lock != NULL || (sweet_mfc_pool_lock = IOLockAlloc()) == NULL) {
		return;
	}
	for (; had < want && had < SWEET_MFC_POOL_MAX; had++) {
		IOByteCount piece = 0;
		IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous, each, 0x00000000FFFFF000ull);
		const uint64_t at = mem != NULL ? mem->getPhysicalSegment(0, &piece, kIOMemoryMapperNone) : 0;
		if (mem == NULL || at == 0 || piece < each || at + each > 0x100000000ull) {
			OSSafeReleaseNULL(mem);
			break;
		}
		sweet_mfc_pool[had] = mem;
		first = had == 0 ? at : first;
	}
	IOLockLock(sweet_mfc_pool_lock);
	starlte_mfc_pool_set(had);
	IOLockUnlock(sweet_mfc_pool_lock);
	IOLog("SWEET SURF: video codec: the frames' pool: %u of %u pieces of %u KB below 4 GB (the first at %#llx)%s\n", had, want,
	    each >> 10, first, had < want ? ": the VM had no more (lowmem=0 on the line?); larger video stays in software" : "");
}

static IOBufferMemoryDescriptor *
sweet_mfc_pool_take(uint32_t bytes)
{
	IOBufferMemoryDescriptor *mem = NULL;
	int piece = -1;

	if (sweet_mfc_pool_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_mfc_pool_lock);
	piece = starlte_mfc_pool_take(bytes);
	if (piece >= 0 && piece < SWEET_MFC_POOL_MAX && sweet_mfc_pool[piece] != NULL) {
		mem = sweet_mfc_pool[piece];
		mem->retain();          /* the surface's; the pool keeps its own */
	}
	IOLockUnlock(sweet_mfc_pool_lock);
	if (mem != NULL) {
		mem->setLength(round_page(bytes));
		bzero(mem->getBytesNoCopy(), round_page(bytes));        /* the last frame in it was somebody else's */
	}
	return mem;
}

/* a frame's memory as its surface goes (the surface's own release follows): a pool's piece goes back to the pool */
static void
sweet_mfc_pool_back(IOMemoryDescriptor *memory)
{
	if (sweet_mfc_pool_lock == NULL) {
		return;
	}
	IOLockLock(sweet_mfc_pool_lock);
	for (uint32_t i = 0; i < SWEET_MFC_POOL_MAX; i++) {
		if (sweet_mfc_pool[i] != NULL && sweet_mfc_pool[i] == memory) {
			/* the pool's reference and the surface's; one more is a mapping somebody still has */
			const bool mapped = memory->getRetainCount() > 2;
			if (starlte_mfc_pool_give(i, mapped) && mapped) {
				sweet_mfc_pool[i] = NULL;
				memory->release();              /* the pool's: the piece is freed when the last mapping goes */
				if (sweet_mfc_pool_told++ < 8) {
					IOLog("SWEET SURF: video codec: piece %u of the frames' pool came back still mapped: out of the pool "
					    "(%u are left free)\n", i, starlte_mfc_pool_free());
				}
			}
			break;
		}
	}
	IOLockUnlock(sweet_mfc_pool_lock);
}

static IOBufferMemoryDescriptor *
sweet_surface_low_memory(uint32_t bytes)
{
	IOBufferMemoryDescriptor *mem = NULL;
	if ((uint64_t)OSAddAtomic64(bytes, (volatile SInt64 *)&sweet_surface_low) + bytes <= SWEET_SURFACE_LOW_MAX) {
		mem = sweet_mfc_pool_take(bytes);
		if (mem == NULL) {
			mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut |
			    kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous, bytes, 0x00000000FFFFF000ull);
		}
	}
	if (mem == NULL) {
		OSAddAtomic64(-(SInt64)bytes, (volatile SInt64 *)&sweet_surface_low);
	}
	return mem;
}

SweetSurface *
sweet_surface_copy(uint32_t id)
{
	SweetSurface *s = NULL;
	if (id == 0 || id >= SWEET_SURFACE_MAX_ID || sweet_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_surface_lock);
	s = sweet_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(sweet_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
sweet_surface_init_lock(void)
{
	if (sweet_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &sweet_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static SweetSurface *
sweet_surface_alloc(void)
{
	sweet_surface_init_lock();
	SweetSurface *s = OSTypeAlloc(SweetSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	OSIncrementAtomic(&sweet_surface_objects);
	return s;
}

static bool
sweet_surface_publish(SweetSurface *s)
{
	bool ok;
	IOLockLock(sweet_surface_lock);
	ok = sweet_surface_insert_locked(s);
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

SweetSurface *
sweet_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !sweet_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

/*
 * Tasks map memory in 16 KiB pages on this kernel (4 KiB pages): a surface mapped into one
 * must fill its last user page, or what is past its end in that page has no memory behind it
 * and touching it is a bus error.
 */
#define SWEET_SURFACE_PAGE      16384ULL
#define sweet_surface_round(x)  (((uint64_t)(x) + SWEET_SURFACE_PAGE - 1) & ~(SWEET_SURFACE_PAGE - 1))

SweetSurface *
sweet_surface_create_buffer(uint32_t width, uint32_t height, uint32_t pixelFormat)
{
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = (width * 4 + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint32_t)(SWEET_SURFACE_ROW_ALIGN - 1);
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)sweet_surface_round((uint64_t)s->bytesPerRow * height);
	IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
	if (mem == NULL) {
		s->release();
		return NULL;
	}
	OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
	bzero(mem->getBytesNoCopy(), s->allocSize);
	s->memory = mem;
	s->mapCache = kIOMapDefaultCache;
	if (!sweet_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

mach_port_name_t
sweet_surface_port_in_task(SweetSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
sweet_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
sweet_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

/*
 * sweetsurfdim=N: the largest side create accepts (hakios.sweetsurf_format.h; 16384 unless given). Read once. What the
 * limits call publishes and what wrap accepts stay SWEET_SURFACE_MAX_DIM.
 */
static uint32_t
sweet_surface_create_dim(void)
{
	static uint32_t most;
	uint32_t m = most;
	if (m == 0) {
		uint32_t v = 0;
		boolean_t found = PE_parse_boot_argn("sweetsurfdim", &v, sizeof(v));
		m = ssf_create_dim(found ? 1 : 0, v);
		most = m;
		if (m != SSF_DIM_DEFAULT) {
			IOLog("SWEET SURF: sweetsurfdim: a side may be up to %u (16384 is published)\n", m);
		}
	}
	return m;
}

/* sweetsurfbook=N: use counts, attachments taken away, extended pixels, release in two steps (hakios.sweetsurf_use.h); read once */
static uint32_t
sweet_surface_book(void)
{
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	const int board_on = 1;
#else
	const int board_on = 0;
#endif
	static uint32_t book = ~0u;
	if (book == ~0u) {
		uint32_t v = 0;
		boolean_t found = PE_parse_boot_argn("sweetsurfbook", &v, sizeof(v));
		book = ssu_book(found ? 1 : 0, v, board_on);
	}
	return book;
}

static uint32_t
sweet_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)sweet_div_up(width, ew) * bpe;
	return (uint32_t)((row + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(SWEET_SURFACE_ROW_ALIGN - 1));
}

/*
 * A plane's extended pixels as its maker's description `pd` asks for them, kept when they lie inside the surface's memory
 * (hakios.sweetsurf_extend.h); none otherwise.
 */
static void
sweet_surface_extend_plane(SweetSurface *s, struct sweet_surface_plane *p, OSDictionary *pd)
{
	const struct sse_plane at = { p->offset, p->bytesPerRow, p->width, p->height, p->bytesPerElement, p->elementWidth,
		                      p->elementHeight };

	bzero(p->extended, sizeof(p->extended));
	if ((sweet_surface_book() & SSU_BOOK_EXTEND) == 0) {
		return;
	}
	p->extended[SSE_RIGHT] = sweet_dict_u32(pd, "IOSurfacePlaneExtendedPixelsOnRight", 0);
	p->extended[SSE_BOTTOM] = sweet_dict_u32(pd, "IOSurfacePlaneExtendedPixelsOnBottom", 0);
	p->extended[SSE_LEFT] = sweet_dict_u32(pd, "IOSurfacePlaneExtendedPixelsOnLeft", 0);
	p->extended[SSE_TOP] = sweet_dict_u32(pd, "IOSurfacePlaneExtendedPixelsOnTop", 0);
	if (!sse_fits(&at, p->extended, s->allocSize)) {
		bzero(p->extended, sizeof(p->extended));
	}
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
sweet_surface_layout(SweetSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = sweet_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = sweet_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)sweet_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = sweet_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->cacheMode = sweet_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = sweet_dict_u32(props, "IOSurfaceOffset", 0);
	uint32_t most = sweet_surface_create_dim();
	if (!ssf_dims_ok(s->width, s->height, most) ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = sweet_dict_u32(props, "IOSurfaceBytesPerRow",
	    sweet_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)sweet_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * sweet_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > SWEET_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct sweet_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = sweet_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = sweet_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)sweet_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (!ssf_dims_ok(p->width, p->height, most) ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = sweet_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    sweet_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = sweet_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			/*
			 * (the rows' bytes in 64 bits: in 32 the product wraps and the plane says it is smaller than it
			 * is. A plane that gives its own size is taken at its word, as before.)
			 */
			uint32_t span = 0;
			if (!ssf_span(p->bytesPerRow, sweet_div_up(p->height, p->elementHeight), SWEET_SURFACE_MAX_ALLOC, &span) &&
			    pd->getObject("IOSurfacePlaneSize") == NULL) {
				return kIOReturnNoMemory;
			}
			p->size = sweet_dict_u32(pd, "IOSurfacePlaneSize", span);
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
	}

	uint64_t alloc = sweet_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = sweet_surface_round(alloc);
	if (alloc == 0 || alloc > SWEET_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	for (uint32_t i = 0; i < s->planeCount; i++) {
		sweet_surface_extend_plane(s, &s->planes[i], (OSDictionary *)planes->getObject(i));     /* (checked above) */
	}
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class SweetSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(SweetSurfaceRef);

public:
	SweetSurface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	struct ssr_ref clients;                 /* the task's clients of it (hakios.sweetsurf_ref.h) */
	uint32_t      uses[SSU_CATEGORIES];     /* the client's use counts, part of those in the state page */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetSurfaceRef, OSObject);

/* the use counts in a surface's state page (hakios.sweetsurf_use.h) */
static uint32_t *
sweet_surface_uses(SweetSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + SSU_STATE_OFFSET);
}

void
SweetSurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		ssu_drop(uses, sweet_surface_uses(surface));
		sweet_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	sweet_surface_init_lock();
	if (sweet_mfc_frames_wanted()) {
		sweet_mfc_pool_start();
	}
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("SWEET SURF: %s registered\n", getName());
	return true;
}

/*
 * macOS IOSurface.framework (26.x; read in macOS 27.2's ____ioSurfaceConnectInternal_block_invoke)
 * finds the root with IOServiceNameMatching("IOSurfaceRoot"); iOS 16-26 use "IOCoreSurfaceRoot". The
 * same root under the macOS name: a second personality of the same code (one surface table, one lock,
 * the same IOSurfaceRootUserClient). iOS never asks for this name.
 */
class IOSurfaceRoot : public IOCoreSurfaceRoot {
	OSDeclareDefaultStructors(IOSurfaceRoot);
};

OSDefineMetaClassAndStructors(IOSurfaceRoot, IOCoreSurfaceRoot);

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;
	int      fPid;                  /* who opened it, for kern.hakios.sweetsurf */
	char     fName[20];

	SweetSurfaceRef *findRef(uint32_t id, unsigned int *index);
	SweetSurfaceRef *findGoing(uint32_t id, unsigned int *index);
	bool limitGoing(void);
	void undoRef(SweetSurfaceRef *ref);
	IOReturn addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(SweetSurface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);
	IOReturn setAttachments(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn wrap(uint32_t selector, IOExternalMethodArguments *args);
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethodInner(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference);
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn useCount(uint32_t id, uint64_t category, bool up);
	IOReturn trapUse(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapUnuse(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapDetach(void *id, void *, void *, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
	IOReturn clearAttachments(uint32_t id, uint64_t mask);
	IOReturn trapClearAll(void *id, void *, void *, void *, void *, void *);
	IOReturn trapClear(void *id, void *mask, void *, void *, void *, void *);
	void census(uint32_t counts[4]);
	int pid() const { return fPid; }
	const char *name() const { return fName; }
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t sweet_surf_logged;      /* selectors / traps already logged (< 64) */

static void
sweet_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (sweet_surf_logged & (1ULL << bit))) {
		return;
	}
	sweet_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SURF: %s %s %u\n", name, what, n);
}

/*
 * kern.hakios.sweetsurf: who holds which surfaces, read when asked (no cost otherwise: a client joins a list when it opens
 * and leaves it when it closes). The list holds no reference; a client is retained while the census looks at it. Its own
 * lock (never held with another): the census takes a client's fLock after letting go of it, and fLock is taken before the
 * table's lock elsewhere (trapRelease -> SweetSurfaceRef::free -> sweet_surface_put).
 */
#define SWEET_SURFACE_CLIENTS_MAX       256
static IOLock *sweet_surface_clients_lock;
static IOSurfaceRootUserClient *sweet_surface_clients[SWEET_SURFACE_CLIENTS_MAX];

static void
sweet_surface_client_add(IOSurfaceRootUserClient *c)
{
	if (sweet_surface_clients_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (lock != NULL && !OSCompareAndSwapPtr(NULL, lock, &sweet_surface_clients_lock)) {
			IOLockFree(lock);
		}
		if (sweet_surface_clients_lock == NULL) {
			return;
		}
	}
	IOLockLock(sweet_surface_clients_lock);
	for (uint32_t i = 0; i < SWEET_SURFACE_CLIENTS_MAX; i++) {
		if (sweet_surface_clients[i] == NULL) {
			sweet_surface_clients[i] = c;
			break;
		}
	}
	IOLockUnlock(sweet_surface_clients_lock);
}

static void
sweet_surface_client_remove(IOSurfaceRootUserClient *c)
{
	if (sweet_surface_clients_lock == NULL) {
		return;
	}
	IOLockLock(sweet_surface_clients_lock);
	for (uint32_t i = 0; i < SWEET_SURFACE_CLIENTS_MAX; i++) {
		if (sweet_surface_clients[i] == c) {
			sweet_surface_clients[i] = NULL;
		}
	}
	IOLockUnlock(sweet_surface_clients_lock);
}

/* this client's surfaces: [0] how many, [1] their KB, [2] of them video codec frames, [3] mapped more than once */
void
IOSurfaceRootUserClient::census(uint32_t counts[4])
{
	counts[0] = counts[1] = counts[2] = counts[3] = 0;
	IOLockLock(fLock);
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		counts[0]++;
		counts[1] += ref->surface->allocSize >> 10;
		counts[2] += ref->surface->mfcFrame ? 1 : 0;
		counts[3] += ref->clients.count > 1 ? 1 : 0;
	}
	IOLockUnlock(fLock);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	fPid = proc_selfpid();
	proc_selfname(fName, sizeof(fName));
	if (fLock == NULL || fRefs == NULL) {
		return false;
	}
	sweet_surface_client_add(this);
	return true;
}

void
IOSurfaceRootUserClient::free()
{
	sweet_surface_client_remove(this);
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	sweet_surface_client_remove(this);
	terminate();
	return kIOReturnSuccess;
}

/* This task's mapping of the surface, one that is not on its way out. Lock held. */
SweetSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id && ssr_live(&ref->clients)) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/* The mapping a trap 5 is about: one on its way out before any other, the oldest first. Lock held. */
SweetSurfaceRef *
IOSurfaceRootUserClient::findGoing(uint32_t id, unsigned int *index)
{
	SweetSurfaceRef *best = NULL;
	int suits = 0;

	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id && ssr_suits_finish(&ref->clients) > suits) {
			suits = ssr_suits_finish(&ref->clients);
			best = ref;
			*index = i;
		}
	}
	return best;
}

/* More than SSR_GOING_MAX clients wait for their trap 5: the oldest one goes now. Lock held. */
bool
IOSurfaceRootUserClient::limitGoing(void)
{
	unsigned int oldest = 0;
	uint32_t going = 0;

	for (unsigned int i = fRefs->getCount(); i-- > 0;) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->clients.going != 0) {
			going += ref->clients.going;
			oldest = i;
		}
	}
	if (going <= SSR_GOING_MAX) {
		return false;
	}
	if (ssr_finish(&((SweetSurfaceRef *)fRefs->getObject(oldest))->clients)) {
		fRefs->removeObject(oldest);
	}
	return true;
}

/* The task never learns of the client addRef counted for it. */
void
IOSurfaceRootUserClient::undoRef(SweetSurfaceRef *ref)
{
	IOLockLock(fLock);
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		if (fRefs->getObject(i) == ref) {
			if (ssr_drop(&ref->clients)) {
				fRefs->removeObject(i);
			}
			break;
		}
	}
	IOLockUnlock(fLock);
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s. *refOut is
 * retained: another thread may let the surface go before the caller is done.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		ref->retain();
		IOLockUnlock(fLock);
		sweet_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(SweetSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		sweet_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->clients = (struct ssr_ref){ 1, 0 };
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	SweetSurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours. */
		raced->clients.count++;
		raced->retain();
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	*refOut = ref;          /* fRefs holds it too */
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/*
 * iPadOS 18's lock result (copied to IOSurfaceClient + 0x70; offsets from the
 * IOSurfaceClientGet* accessors): the geometry is 64-bit now, the header is
 * 0x88 bytes and each of the 20 plane records 0x98 bytes.
 */
static void
sweet_surface_fill_result_18(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE_18);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put64(out, 0x20, s->allocSize);
	put64(out, 0x28, s->width);
	put64(out, 0x30, s->height);
	put64(out, 0x38, s->bytesPerRow);
	put64(out, 0x40, s->offset);
	put32(out, 0x48, s->pixelFormat);
	put64(out, 0x50, s->allocSize);
	put32(out, 0x58, s->planeCount);
	memcpy(out + 0x60, &s->bytesPerElement, 2);
	out[0x62] = s->elementWidth;
	out[0x63] = s->elementHeight;
	put32(out, 0x64, s->cacheMode);
	put32(out, 0x70, s->parentID);
	put32(out, 0x74, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x88 + i * 0x98;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put64(p, 0x00, pl->width);
		put64(p, 0x08, pl->height);
		put64(p, 0x18, pl->offset);
		put64(p, 0x20, pl->bytesPerRow);
		put64(p, 0x28, pl->size);
		memcpy(p + 0x30, &pl->bytesPerElement, 2);
		p[0x32] = pl->elementWidth;
		p[0x33] = pl->elementHeight;
		memcpy(p + SSE_RECORD_OFFSET, pl->extended, sizeof(pl->extended));
	}
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x68). */
static void
sweet_surface_fill_result(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x08, pl->bytesPerRow);
		put32(p, 0x0c, pl->offset);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

/* How many bytes the caller can take back (picks the iOS 16 or 18 layout). */
static uint32_t
sweet_struct_out_capacity(IOExternalMethodArguments *args)
{
	if (args->structureOutputDescriptor != NULL) {
		return (uint32_t)args->structureOutputDescriptor->getLength();
	}
	return args->structureOutput != NULL ? args->structureOutputSize : 0;
}

static IOReturn
sweet_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		args->structureOutputDescriptor->writeBytes(0, buf, len);
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(SweetSurface *s, IOExternalMethodArguments *args)
{
	SweetSurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	bool v18 = sweet_struct_out_capacity(args) >= SWEET_SURFACE_RESULT_SIZE_18;
	uint32_t size = v18 ? SWEET_SURFACE_RESULT_SIZE_18 : SWEET_SURFACE_RESULT_SIZE;
	uint8_t *out = (uint8_t *)IOMallocZeroData(size);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		if (v18) {
			sweet_surface_fill_result_18(s, ref, out);
		} else {
			sweet_surface_fill_result(s, ref, out);
		}
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = sweet_struct_out(args, out, size);
		IOFreeData(out, size);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		undoRef(ref);
	}
	ref->release();
	return ret;
}

/*
 * Back s with `size` bytes of task's own memory at `address` (any alignment): the pages are wired
 * for the surface's lifetime, and s->offset grows by where the address falls in its page. Writable
 * if the pages are (an image's pixels in malloc'd memory); else read-only (an image mapped from
 * a file: boot51's "cannot wire").
 */
static IOReturn
sweet_surface_wrap_memory(SweetSurface *s, task_t task, uint64_t address, uint64_t size)
{
	/* (the task owns the whole 16 KiB page the address is in) */
	uint64_t lead = address & (SWEET_SURFACE_PAGE - 1);
	uint64_t length = sweet_surface_round(lead + size);
	bool readOnly = false;

	if (size == 0 || length > SWEET_SURFACE_MAX_ALLOC) {
		return kIOReturnBadArgument;
	}
	IOReturn rw = kIOReturnSuccess, ro = kIOReturnSuccess;
	IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(address - lead, length, kIODirectionInOut, task);
	if (mem != NULL && (rw = mem->prepare()) != kIOReturnSuccess) {
		mem->release();
		mem = IOMemoryDescriptor::withAddressRange(address - lead, length, kIODirectionOut, task);
		readOnly = true;
		if (mem != NULL && (ro = mem->prepare()) != kIOReturnSuccess) {
			OSSafeReleaseNULL(mem);
		}
	}
	if (mem == NULL) {
		/*
		 * iOS 27 on STARLTE (iOS-target kernel): prepare() refuses some of backboardd's image memory
		 * (CA wrap_buffer, Settings' 80x80 icons). The caller is the task itself (IOSurface create /
		 * wrap from backboardd), so take a snapshot instead: a kernel buffer filled by copyin. Images
		 * do not change after they are wrapped; the surface simply no longer aliases the task's pages.
		 */
		static uint32_t failed, copied;
		IOBufferMemoryDescriptor *buf = NULL;
		bool ok = false;
		if (task == current_task() && (uint64_t)OSAddAtomic64((SInt64)length, (volatile SInt64 *)&sweet_surface_wired) +
		    length <= SWEET_SURFACE_WIRED_MAX) {
			buf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
			    length, page_size);
			if (buf != NULL) {
				bzero(buf->getBytesNoCopy(), length);
				ok = copyin((user_addr_t)address, (char *)buf->getBytesNoCopy() + lead, (vm_size_t)size) == 0;
			}
			if (!ok) {
				OSSafeReleaseNULL(buf);
				OSAddAtomic64(-(SInt64)length, (volatile SInt64 *)&sweet_surface_wired);
			}
		}
		if (ok) {
			if (++copied <= 5 || (copied % 500) == 0) {
				IOLog("SWEET SURF: %#llx+%#llx not wireable (prepare %#x/%#x): copied instead (%u so far)\n",
				    address, size, rw, ro, copied);
			}
			s->memory = buf;
			s->prepared = false;
			s->offset += (uint32_t)lead;
			s->allocSize = (uint32_t)length;
			s->mapCache = kIOMapDefaultCache;
			s->snapTask = task;
			s->snapAddress = address;
			s->snapSize = size;
			s->snapLead = (uint32_t)lead;
			return kIOReturnSuccess;
		}
		if (++failed <= 10 || (failed % 500) == 0) {
			IOLog("SWEET SURF: cannot wire %#llx+%#llx (prepare %#x/%#x; %u failures)\n", address, size, rw, ro, failed);
		}
		return kIOReturnVMError;
	}
	s->memory = mem;
	s->prepared = true;
	s->offset += (uint32_t)lead;
	s->allocSize = (uint32_t)length;
	s->mapCache = kIOMapDefaultCache | (readOnly ? kIOMapReadOnly : 0);
	return kIOReturnSuccess;
}

/* sweetsurfcomp=N: which of Apple's compressed spellings create refuses (hakios.sweetsurf_format.h); read once */
static uint32_t
sweet_surface_comp_mode(void)
{
	static int mode = -1;
	if (mode < 0) {
		uint32_t v = 0;
		boolean_t found = PE_parse_boot_argn("sweetsurfcomp", &v, sizeof(v));
		mode = (int)ssf_mode(found ? 1 : 0, v);
	}
	return (uint32_t)mode;
}

/* sweetsurfattach=0: selector 27 and traps 8 and 9 store nothing, the old behaviour (hakios.sweetsurf_attach.h); read once */
static bool
sweet_surface_attach_enabled(void)
{
	static int on = -1;
	if (on < 0) {
		uint32_t v = 0;
		boolean_t found = PE_parse_boot_argn("sweetsurfattach", &v, sizeof(v));
		on = ssa_enabled(found ? 1 : 0, v);
	}
	return on != 0;
}

static volatile SInt32 sweet_surface_attach_logged;

/*
 * Selector 27 (IOSurfaceSetBulkAttachments2): store the fields the mask names into the surface's state page at +0x34,
 * where every process that has the surface reads them (IOSurfaceGetBulkAttachments makes no call). The caller must
 * have the surface (created or looked up). Before this the stand-in dropped them, every reader saw zeros, and the
 * render server drew straight-alpha surfaces (the lock screen's depth-effect poster) as premultiplied.
 */
IOReturn
IOSurfaceRootUserClient::setAttachments(IOExternalMethodArguments *args)
{
	uint8_t in[SSA_IN_BYTES];
	struct ssa_request req;
	uint64_t stored = 0;
	uint8_t alpha = 0;

	if (args->structureInputDescriptor != NULL) {
		if (args->structureInputDescriptor->getLength() != SSA_IN_BYTES ||
		    args->structureInputDescriptor->readBytes(0, in, SSA_IN_BYTES) != SSA_IN_BYTES) {
			return kIOReturnBadArgument;
		}
	} else if (args->structureInput != NULL && args->structureInputSize == SSA_IN_BYTES) {
		memcpy(in, args->structureInput, SSA_IN_BYTES);
	} else {
		return kIOReturnBadArgument;
	}
	if (!ssa_parse(in, SSA_IN_BYTES, &req)) {
		return kIOReturnBadArgument;
	}
	if (!sweet_surface_attach_enabled()) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(req.id, NULL);
	if (ref != NULL) {
		uint8_t *page = (uint8_t *)ref->surface->state->getBytesNoCopy() + SSA_STATE_OFFSET;
		stored = ssa_apply(page, &req);
		ref->surface->attached |= stored;
		alpha = page[SSA_PREMULTIPLIED_ALPHA];
	}
	IOLockUnlock(fLock);
	if (ref == NULL) {
		return kIOReturnNotFound;
	}
	if (OSIncrementAtomic(&sweet_surface_attach_logged) < 48) {     /* the first 48 */
		IOLog("SWEET SURF: %s attachments of surface %u: mask %#llx size %llu stored %#llx alpha tag %u\n", fName,
		    req.id, req.mask, req.size, stored, alpha);
	}
	return kIOReturnSuccess;
}

/*
 * Traps 8 and 9: take attachments away again, all of them or those of a mask. Only fields that selector 27 stored are
 * cleared: iOS 16's state page is laid out differently, and nothing is stored in it. Without this a picture decoder that
 * sets a buffer's clean aperture tile by tile kept the first tile's for ever, and no HEIC of more than one tile was drawn.
 */
IOReturn
IOSurfaceRootUserClient::clearAttachments(uint32_t id, uint64_t mask)
{
	if (!sweet_surface_attach_enabled() || (sweet_surface_book() & SSU_BOOK_REMOVE) == 0) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(id, NULL);
	if (ref != NULL) {
		SweetSurface *s = ref->surface;
		s->attached &= ~ssa_clear((uint8_t *)s->state->getBytesNoCopy() + SSA_STATE_OFFSET, mask & s->attached);
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOSurfaceRootUserClient::trapClearAll(void *id, void *, void *, void *, void *, void *)
{
	return clearAttachments((uint32_t)(uintptr_t)id, SSA_ALL_FIELDS);
}

IOReturn
IOSurfaceRootUserClient::trapClear(void *id, void *mask, void *, void *, void *, void *)
{
	return clearAttachments((uint32_t)(uintptr_t)id, (uint64_t)(uintptr_t)mask);
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > SWEET_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		args->structureInputDescriptor->readBytes(0, copy, len);
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("SWEET SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = sweet_surface_layout(s, props);
	bool refused = false;
	if (ret == kIOReturnSuccess && ssf_refused(sweet_surface_comp_mode(), s->pixelFormat)) {
		/*
		 * A GPU-compressed layout: nothing here compresses or decompresses its tiles, so a linear
		 * surface under that name reads back blank. Unsupported makes the caller retry linear.
		 */
		ret = kIOReturnUnsupported;
		refused = true;
		uint32_t n = (uint32_t)OSIncrementAtomic(&sweet_surface_refusals) + 1;
		if (ssf_log_refusal(n)) {
			char name[32], cc[5];
			proc_selfname(name, sizeof(name));
			ssf_fourcc(s->pixelFormat, cc);
			IOLog("SWEET SURF: %s create %ux%u fmt '%s' (0x%x): a compressed spelling, refused -> 0x%x "
			    "(refusal %u; sweetsurfcomp=0 accepts)\n", name, s->width, s->height, cc, s->pixelFormat, ret, n);
		}
	}
	OSNumber *client = OSDynamicCast(OSNumber, props->getObject("IOSurfaceAddress"));
	if (ret == kIOReturnSuccess && client != NULL) {
		/*
		 * kIOSurfaceClientAddress ("IOSurfaceAddress"): a surface around the caller's memory
		 * (CA::Render::Image::retain_iosurface makes one of an image's pixels: icons; boot49-55
		 * had them all zeros from a fresh buffer).
		 */
		uint64_t need = sweet_dict_u32(props, "IOSurfaceAllocSize", 0);
		uint64_t end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * sweet_div_up(s->height, s->elementHeight);
		if (s->planeCount > 0 || need < end) {
			need = s->planeCount > 0 ? s->allocSize : end;
		}
		ret = sweet_surface_wrap_memory(s, fTask, client->unsigned64BitValue(), need);
		if (ret == kIOReturnSuccess && !sweet_surface_publish(s)) {
			ret = kIOReturnNoResources;
		}
		static unsigned told;
		if (told < 40) {
			/* (whether the memory holds a picture when the surface is made) */
			uintptr_t k = ret == kIOReturnSuccess ? s->kernelAddress() : 0;
			uint64_t set = 0, look = need < 65536 ? need : 65536;
			for (uint64_t i = 0; k != 0 && i < look; i++) {
				set += ((const uint8_t *)k)[s->offset + i] != 0;
			}
			char name[32];
			proc_selfname(name, sizeof(name));
			told++;
			IOLog("SWEET SURF: %s client memory id %u %ux%u fmt 0x%x at %#llx+%#llx (offset %u)%s: %llu of %llu bytes set -> 0x%x\n",
			    name, s->id, s->width, s->height, s->pixelFormat, client->unsigned64BitValue(), need, s->offset,
			    s->mapCache & kIOMapReadOnly ? " ro" : "", set, look, ret);
		}
	} else if (ret == kIOReturnSuccess) {
		IOBufferMemoryDescriptor *mem = NULL;
		if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired) +
		    s->allocSize <= SWEET_SURFACE_WIRED_MAX) {
			if (s->planeCount == 2 && props->getObject(HAKIOS_MFC_FRAME_KEY) != NULL && sweet_mfc_frames_wanted()) {
				mem = sweet_surface_low_memory(s->allocSize);
				s->mfcFrame = mem != NULL;      /* else an ordinary surface: the driver will not take it, software decodes */
			}
			if (mem == NULL) {
				mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
				    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
			}
		}
		if (mem == NULL) {
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
			ret = kIOReturnNoMemory;
		} else {
			bzero(mem->getBytesNoCopy(), s->allocSize);
			s->memory = mem;
			s->mapCache = kIOMapDefaultCache;
			if (!sweet_surface_publish(s)) {
				ret = kIOReturnNoResources;
			}
		}
	}
	if (!refused && (ret != kIOReturnSuccess || sweet_surface_creates_logged < 64)) {
		char name[32];
		proc_selfname(name, sizeof(name));
		sweet_surface_creates_logged++;
		IOLog("SWEET SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u%s -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(),
		    client != NULL ? (s->mapCache & kIOMapReadOnly ? " client memory (ro)" : " client memory") : "", ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

/*
 * sel 6: struct in { u64 address; u32 width, height, pixelFormat, bytesPerElement,
 * bytesPerRow, size } (0x20 bytes); sel 7: scalars [address, size], a bare range.
 * The pages are wired for the surface's lifetime (prepare/complete).
 */
IOReturn
IOSurfaceRootUserClient::wrap(uint32_t selector, IOExternalMethodArguments *args)
{
	uint64_t address, size;
	uint32_t width = 0, height = 0, pixelFormat = 0, bytesPerElement = 1, bytesPerRow = 0;

	if (selector == kSweetSurfaceWrapClientImage) {
		const uint8_t *in = (const uint8_t *)args->structureInput;
		if (in == NULL || args->structureInputSize < 0x20) {
			return kIOReturnBadArgument;
		}
		memcpy(&address, in, 8);
		memcpy(&width, in + 0x8, 4);
		memcpy(&height, in + 0xc, 4);
		memcpy(&pixelFormat, in + 0x10, 4);
		memcpy(&bytesPerElement, in + 0x14, 4);
		memcpy(&bytesPerRow, in + 0x18, 4);
		uint32_t size32;
		memcpy(&size32, in + 0x1c, 4);
		size = size32;
	} else {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		address = args->scalarInput[0];
		size = args->scalarInput[1];
	}
	/* (the address is rarely page aligned, and the size often ends with the last row's pixels) */
	uint64_t rows = (height > 0 ? (uint64_t)bytesPerRow * (height - 1) : 0) + (uint64_t)width * bytesPerElement;
	if (size == 0 || size > SWEET_SURFACE_MAX_ALLOC || width > SWEET_SURFACE_MAX_DIM ||
	    height > SWEET_SURFACE_MAX_DIM || bytesPerElement > 64 || rows > size) {
		IOLog("SWEET SURF: wrap: bad range %#llx+%#llx %ux%u bpr %u\n", address, size, width, height, bytesPerRow);
		return kIOReturnBadArgument;
	}
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return kIOReturnNoMemory;
	}
	s->width = width;
	s->height = height;
	s->pixelFormat = pixelFormat;
	s->bytesPerElement = (uint16_t)bytesPerElement;
	s->elementWidth = s->elementHeight = 1;
	s->bytesPerRow = bytesPerRow;
	IOReturn wired = sweet_surface_wrap_memory(s, fTask, address, size);
	if (wired != kIOReturnSuccess) {
		s->release();
		return wired;
	}
	if (!sweet_surface_publish(s)) {
		s->release();
		return kIOReturnNoResources;
	}
	if (sweet_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		sweet_surface_creates_logged++;
		IOLog("SWEET SURF: %s wrap id %u %ux%u fmt 0x%x bpe %u bpr %u at %#llx size %u%s\n", name, s->id,
		    width, height, pixelFormat, bytesPerElement, bytesPerRow, address, s->allocSize,
		    s->mapCache & kIOMapReadOnly ? " (ro)" : "");
	}
	IOReturn ret = returnSurface(s, args);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	/* sweetsurfdbg=1: every call (first 60) with its sizes and result, for new userlands */
	static int dbg = -1, left = 60;
	if (dbg < 0) {
		dbg = 0;
		PE_parse_boot_argn("sweetsurfdbg", &dbg, sizeof(dbg));
	}
	if (dbg && left > 0) {
		left--;
		IOReturn r = externalMethodInner(selector, args, dispatch, target, reference);
		IOLog("SWEET SURF dbg: sel %u sin %u [%#llx %#llx] in %u%s out %u%s osc %u -> %#x\n", selector,
		    args->scalarInputCount, args->scalarInputCount > 0 ? args->scalarInput[0] : 0,
		    args->scalarInputCount > 1 ? args->scalarInput[1] : 0, args->structureInputSize,
		    args->structureInputDescriptor ? "(desc)" : "", args->structureOutputSize,
		    args->structureOutputDescriptor ? "(desc)" : "", args->scalarOutputCount, r);
		return r;
	}
	return externalMethodInner(selector, args, dispatch, target, reference);
}

IOReturn
IOSurfaceRootUserClient::externalMethodInner(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kSweetSurfaceLimits: {
		/* iOS 16: 0x18 bytes, ABI version u16 at +0x16. iPadOS 18: 0x28
		 * bytes (middle fields widened to u64), version at +0x22. The
		 * framework closes the connection unless the version is 1. */
		uint8_t limits[0x28] = { 0 };
		uint32_t len = sweet_struct_out_capacity(args) >= 0x28 ? 0x28 : 0x18;
		put32(limits, 0x0, SWEET_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, SWEET_SURFACE_ROW_ALIGN - 1);
		limits[len == 0x28 ? 0x22 : 0x16] = 1;
		/*
		 * macOS 26.5 IOSurface.framework (IOSurfaceClientGetPropertyMaximum) reads
		 * the 0x28 form's maxima: +0x08 bytes per row, +0x10 width, +0x18 height
		 * (u64; with zeros every maximum is 0). +0x0 / +0x4 are the offset and
		 * row alignment masks (IOSurfaceClientAlignProperty). Filled for macOS
		 * callers (PLATFORM_MACOS = 1); iOS callers keep the zeros they boot with
		 * unless sweetspeed&268435456 is set.
		 *
		 * iOS 27's framework reads the same three fields (IOSurfaceGetPropertyMaximum
		 * of width, height and bytes per row is 0 for every iOS process without the
		 * bit). One known reader: Core Image's software context takes its largest
		 * texture from them.
		 */
		if (len == 0x28 && (proc_platform(current_proc()) == 1 || (sweet_speed_flags() & SWEET_SPEED_SURFACE_LIMITS) != 0)) {
			put64(limits, 0x08, (uint64_t)SWEET_SURFACE_MAX_DIM * 64);
			put64(limits, 0x10, SWEET_SURFACE_MAX_DIM);
			put64(limits, 0x18, SWEET_SURFACE_MAX_DIM);
		}
		sweet_surf_log_once("sel", selector);
		return sweet_struct_out(args, limits, len);
	}
	case kSweetSurfaceCreate:
		return create(args);
	case kSweetSurfaceLookup: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = sweet_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSurface *s = OSDynamicCast(SweetSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && sweet_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceCreatePort: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = sweet_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceWrapClientImage:
	case kSweetSurfaceWrapClientMemory:
		/*
		 * A surface over the caller's own memory (CA::Render::Image::retain_iosurface wraps
		 * page-aligned image data so the GPU can read it in place: icons, glyphs). The
		 * framework builds a client from whatever lock result comes back, so this must
		 * either succeed properly or fail: refused, CoreAnimation's fallback copy came out
		 * all zeros on this kernel (boot49), so it is done properly.
		 */
		sweet_surf_log_once("sel", selector);
		return wrap(selector, args);
	case kSweetSurfaceSetAttachments:
		sweet_surf_log_once("sel", selector);
		return setAttachments(args);
	default:
		/* Values, notifications, ownership, timestamps...: accept and ignore. */
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

/*
 * Boot-arg sweetspeed&8388608: a surface that is a snapshot of its maker's memory (the "copied instead" fallback of
 * sweet_surface_wrap_memory) is compared with that memory again whenever its maker locks it, changes its use count or
 * lets go of it, and the pieces that differ are copied in (and the seed moves, so readers that watch the seed take the
 * picture again). The snapshot assumed that "images do not change after they are wrapped"; a client that wraps first
 * and draws after (a bitmap context's backing) would be shown empty for good. "SWEET SURF: snapshot of surface N
 * changed after it was made" says when that happened (the first 20 times, then every 500th).
 */
static SweetSurface *sweet_surface_held(IOLock *lock, OSArray *refs, uint32_t id);
static void
sweet_surface_resnap(SweetSurface *s, const char *when)
{
	if (s->snapSize == 0 || s->snapTask != current_task() || (sweet_speed_flags() & SWEET_SPEED_SURFACE_RESNAP) == 0 || s->snapLooks >= 256) {
		return;
	}
	IOBufferMemoryDescriptor *buf = OSDynamicCast(IOBufferMemoryDescriptor, s->memory);
	if (buf == NULL || s->snapLead + s->snapSize > buf->getLength()) {
		return;
	}
	s->snapLooks++;
	uint8_t *dst = (uint8_t *)buf->getBytesNoCopy() + s->snapLead;
	uint8_t piece[512];
	uint64_t changed = 0;
	for (uint64_t off = 0; off < s->snapSize; off += sizeof(piece)) {
		size_t n = (size_t)(s->snapSize - off < sizeof(piece) ? s->snapSize - off : sizeof(piece));
		if (copyin((user_addr_t)(s->snapAddress + off), piece, n) != 0) {
			return;                         /* the memory is gone: the snapshot stays */
		}
		if (bcmp(dst + off, piece, n) != 0) {
			bcopy(piece, dst + off, n);
			changed += n;
		}
	}
	if (changed != 0) {
		static uint32_t said;
		OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed(s));
		s->snapChanges++;
		if (++said <= 20 || (said % 500) == 0) {
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET SURF: %s snapshot of surface %u (%ux%u, %llu bytes) changed after it was made: %llu bytes in "
			    "changed pieces copied again at %s (look %u, %u so far)\n", name, s->id, s->width, s->height,
			    s->snapSize, changed, when, s->snapLooks, said);
		}
	}
}

/* traps 0 and 1: the client's first use of the surface in a category, and its last (hakios.sweetsurf_use.h) */
IOReturn
IOSurfaceRootUserClient::useCount(uint32_t id, uint64_t category, bool up)
{
	IOReturn ret = kIOReturnNotFound;

	if ((sweet_speed_flags() & SWEET_SPEED_SURFACE_RESNAP) != 0) {
		SweetSurface *s = sweet_surface_held(fLock, fRefs, id);
		if (s != NULL) {
			sweet_surface_resnap(s, "use count");
			s->release();
		}
	}
	if ((sweet_surface_book() & SSU_BOOK_USE) == 0) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(id, NULL);
	if (ref != NULL) {
		ret = ssu_change(ref->uses, sweet_surface_uses(ref->surface), category, up) ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	IOLockUnlock(fLock);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUse(void *id, void *category, void *, void *, void *, void *)
{
	return useCount((uint32_t)(uintptr_t)id, (uint64_t)(uintptr_t)category, true);
}

IOReturn
IOSurfaceRootUserClient::trapUnuse(void *id, void *category, void *, void *, void *, void *)
{
	return useCount((uint32_t)(uintptr_t)id, (uint64_t)(uintptr_t)category, false);
}

static IOReturn
sweet_surface_seed_out(SweetSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed(s)) + 1 :
	    *sweet_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static SweetSurface *
sweet_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	SweetSurface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, __unused void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	sweet_surface_resnap(s, "lock");
	IOReturn ret = sweet_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = sweet_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

/*
 * iOS 27.2 lets a surface go with trap 4 as its client leaves the framework's table, under the framework's lock, and trap 5 as the
 * client goes, outside it (hakios.sweetsurf_ref.h). Without SSU_BOOK_RELEASE each takes a count.
 */
IOReturn
IOSurfaceRootUserClient::trapDetach(void *id, void *, void *, void *, void *, void *)
{
	if ((sweet_surface_book() & SSU_BOOK_RELEASE) == 0) {
		return trapRelease(id, NULL, NULL, NULL, NULL, NULL);
	}
	bool limited = false;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, NULL);
	if (ref != NULL) {
		ssr_detach(&ref->clients);
		limited = limitGoing();
	}
	IOLockUnlock(fLock);
	if (limited) {
		sweet_surf_log_once("trap 4 without its trap 5:", kSweetSurfaceTrapRelease);
	}
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	if ((sweet_speed_flags() & SWEET_SPEED_SURFACE_RESNAP) != 0) {
		/* (the last look: says whether the maker changed the memory after the snapshot, even if nothing looked before) */
		SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
		if (s != NULL) {
			sweet_surface_resnap(s, "release");
			s->release();
		}
	}
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findGoing((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL && ssr_finish(&ref->clients)) {
		fRefs->removeObject(index);     /* unmaps and drops the user count */
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

/*
 * The video codec block's driver's view of a frame (sys/hakios.starlte_mfc.h). sweet_mfc_frame: surface `id` as a frame,
 * held (the surface and its memory stay until sweet_mfc_frame_done, whatever its clients do), with where its two planes
 * are in physical memory and how much room each has. 0; ENOENT no such surface; EINVAL not a frame (not made with the
 * property, or made with the block's switch off, or no two planes inside it); ENOMEM its memory is not one piece below 4 GB (it
 * cannot be: checked all the same, since the block would write wherever it is told).
 */
int
sweet_mfc_frame(uint32_t id, struct sweet_mfc_frame *f)
{
	SweetSurface *s = sweet_surface_copy(id);
	IOBufferMemoryDescriptor *mem;
	IOByteCount piece = 0;
	addr64_t at;

	bzero(f, sizeof(*f));
	if (s == NULL) {
		return ENOENT;
	}
	mem = OSDynamicCast(IOBufferMemoryDescriptor, s->memory);
	if (!s->mfcFrame || mem == NULL || s->planeCount != 2 || s->planes[0].offset >= s->planes[1].offset ||
	    s->planes[1].offset >= s->allocSize || (uint64_t)s->planes[0].offset + s->planes[0].size > s->planes[1].offset ||
	    (uint64_t)s->planes[1].offset + s->planes[1].size > s->allocSize) {
		s->release();
		return EINVAL;
	}
	at = mem->getPhysicalSegment(0, &piece, kIOMemoryMapperNone);
	if (at == 0 || piece < s->allocSize || at + s->allocSize > 0x100000000ull) {
		s->release();
		return ENOMEM;
	}
	f->hold = s;
	f->memory = (uint8_t *)mem->getBytesNoCopy();
	f->bytes = s->allocSize;
	f->y = at + s->planes[0].offset;
	f->uv = at + s->planes[1].offset;
	f->y_offset = s->planes[0].offset;
	f->uv_offset = s->planes[1].offset;
	f->y_room = s->planes[1].offset - s->planes[0].offset;
	f->uv_room = s->allocSize - s->planes[1].offset;
	f->y_stride = s->planes[0].bytesPerRow;
	f->uv_stride = s->planes[1].bytesPerRow;
	f->width = s->width;
	f->height = s->height;
	f->format = s->pixelFormat;
	return 0;
}

/* the block wrote a picture into the frame: readers that keep what they made of a surface's pixels make it again */
void
sweet_mfc_frame_written(void *hold)
{
	OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed((SweetSurface *)hold));
}

void
sweet_mfc_frame_done(void *hold)
{
	((SweetSurface *)hold)->release();
}

/* the driver's self-test: memory of the kind a frame's is, with no surface around it */
void *
sweet_mfc_test_memory(uint32_t bytes, uint8_t **memory, uint64_t *at)
{
	IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous, round_page(bytes), 0x00000000FFFFF000ull);
	IOByteCount piece = 0;

	if (mem == NULL) {
		return NULL;
	}
	*at = mem->getPhysicalSegment(0, &piece, kIOMemoryMapperNone);
	*memory = (uint8_t *)mem->getBytesNoCopy();
	if (*at == 0 || piece < bytes || *at + bytes > 0x100000000ull) {
		mem->release();
		return NULL;
	}
	return mem;
}

void
sweet_mfc_test_memory_free(void *handle)
{
	((IOBufferMemoryDescriptor *)handle)->release();
}

static IOExternalTrap sweet_surface_traps[] = {
	[kSweetSurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUse },
	[kSweetSurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnuse },
	[kSweetSurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kSweetSurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kSweetSurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDetach },
	[kSweetSurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[kSweetSurfaceTrapClearAll]      = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapClearAll },
	[kSweetSurfaceTrapClear]         = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapClear },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	/* (6 and 7 lie between and are not known: no function) */
	if (index >= sizeof(sweet_surface_traps) / sizeof(sweet_surface_traps[0]) || sweet_surface_traps[index].func == NULL) {
		sweet_surf_log_once("trap", index);
		return NULL;
	}
	sweet_surf_log_once("trap", index);
	*targetP = this;
	return &sweet_surface_traps[index];
}

/*
 * kern.hakios.sweetsurf (read): every surface by who has it mapped. One line: the table (surfaces, their users), the
 * objects alive (a surface out of the table is held by the kernel alone: a port, the framebuffer, the codec driver), the
 * bytes of buffer surfaces and of codec frames, the frames' pool; then per client with surfaces, "name[pid] N (KB, mfc F,
 * multi M)", the largest first. Nothing is counted unless this is read.
 */
extern "C" {
SYSCTL_DECL(_kern_hakios);

static int
sweet_surface_census_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t size = 4096;
	char *text = (char *)IOMallocZeroData(size);
	IOSurfaceRootUserClient **held = (IOSurfaceRootUserClient **)IOMallocZeroData(sizeof(*held) * SWEET_SURFACE_CLIENTS_MAX);
	uint32_t (*counts)[4] = (uint32_t (*)[4])IOMallocZeroData(sizeof(*counts) * SWEET_SURFACE_CLIENTS_MAX);
	uint32_t inTable = 0, users = 0, frames = 0, clients = 0;
	size_t used = 0;
	int error;

	if (text == NULL || held == NULL || counts == NULL) {
		error = ENOMEM;
		goto out;
	}
	if (sweet_surface_lock != NULL) {
		IOLockLock(sweet_surface_lock);
		for (uint32_t id = 1; id < SWEET_SURFACE_MAX_ID; id++) {
			if (sweet_surface_table[id] != NULL) {
				inTable++;
				users += sweet_surface_users[id];
				frames += sweet_surface_table[id]->mfcFrame ? 1 : 0;
			}
		}
		IOLockUnlock(sweet_surface_lock);
	}
	if (sweet_surface_clients_lock != NULL) {
		IOLockLock(sweet_surface_clients_lock);
		for (uint32_t i = 0; i < SWEET_SURFACE_CLIENTS_MAX; i++) {
			if (sweet_surface_clients[i] != NULL) {
				sweet_surface_clients[i]->retain();
				held[clients++] = sweet_surface_clients[i];
			}
		}
		IOLockUnlock(sweet_surface_clients_lock);
	}
	for (uint32_t i = 0; i < clients; i++) {
		held[i]->census(counts[i]);
	}
	used += scnprintf(text + used, size - used, "table %u (users %u), objects %d, buffers %llu KB, mfc frames %u (%llu KB), "
	    "pool free %u, clients %u:", inTable, users, sweet_surface_objects, sweet_surface_wired >> 10, frames,
	    sweet_surface_low >> 10, sweet_mfc_pool_lock != NULL ? starlte_mfc_pool_free() : 0, clients);
	for (uint32_t n = 0; n < clients; n++) {
		uint32_t best = clients;
		for (uint32_t i = 0; i < clients; i++) {
			if (counts[i][0] != 0 && (best == clients || counts[i][1] > counts[best][1])) {
				best = i;
			}
		}
		if (best == clients) {
			break;
		}
		used += scnprintf(text + used, size - used, " %s[%d] %u (%u KB, mfc %u, multi %u);", held[best]->name(),
		    held[best]->pid(), counts[best][0], counts[best][1], counts[best][2], counts[best][3]);
		counts[best][0] = 0;
	}
	error = SYSCTL_OUT(req, text, strlen(text) + 1);
out:
	for (uint32_t i = 0; held != NULL && i < clients; i++) {
		held[i]->release();
	}
	if (counts != NULL) {
		IOFreeData(counts, sizeof(*counts) * SWEET_SURFACE_CLIENTS_MAX);
	}
	if (held != NULL) {
		IOFreeData(held, sizeof(*held) * SWEET_SURFACE_CLIENTS_MAX);
	}
	if (text != NULL) {
		IOFreeData(text, size);
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sweetsurf, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
    sweet_surface_census_sysctl, "A", "IOSurfaces: the table, objects alive, bytes, and who has them mapped");
}
#endif /* SWEET */
