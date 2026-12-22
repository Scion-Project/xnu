/*
 * SPDX-License-Identifier: MIT-0
 *
 * What the key store (NativeKeyStoreEvents.cpp, SweetKeyStore.cpp) needs of the kernel and of the phone: the number its
 * key is derived from, the keybag's file, a clock, a lock, memory, and the log.
 *
 * The number. It has to be the same at every boot of one phone, different on another phone, and readable by the kernel:
 *   starlte   the Exynos 9810's chip ID (bsd/dev/starlte_chipid.c);
 *   frankel   the serial number string of its UFS part (hakios.ufs_serial.c in scion-kernel);
 * Each registers the function that reads it (sweet_aks_register_hardware_number). On other boards none is known: the key
 * store then derives nothing, wraps as it did before the component, and says so once.
 * It is hashed with a label of ours before anything sees it, never logged and in no sysctl or registry property. It is not
 * the ECID, the serial number or any other identity of an Apple device: the ones this kernel shows user space are made up
 * and public, so a key made of them would protect nothing.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include "SweetKeyStoreBoard.h"
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybagFile.h"
#include "SweetKeyStoreSlots.h"

static TUNABLE(uint32_t, sweet_aks_arg_wrap, "aks", 1);                 /* 0: keys wrapped as before the component */
static TUNABLE(uint32_t, sweet_aks_arg_refkey, "aks-refkey", 1);        /* 0: no reference keys (selector 43) */
static TUNABLE(uint32_t, sweet_aks_arg_keybag, "aks-keybag", 0);        /* 1: a persistent keybag with a passcode */
static TUNABLE(uint32_t, sweet_aks_arg_reset, "passcode-reset", 0);     /* 1: empty that keybag at this boot */

uint32_t
sweet_aks_arg(enum sweet_aks_args which)
{
	switch (which) {
	case SWEET_AKS_ARG_WRAP:   return sweet_aks_arg_wrap;
	case SWEET_AKS_ARG_REFKEY: return sweet_aks_arg_refkey;
	case SWEET_AKS_ARG_KEYBAG: return sweet_aks_arg_keybag;
	case SWEET_AKS_ARG_RESET:  return sweet_aks_arg_reset;
	}
	return 0;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * the hardware number */

static size_t (*volatile sweet_aks_read_number)(uint8_t *out, size_t capacity);

void
sweet_aks_register_hardware_number(size_t (*read)(uint8_t *out, size_t capacity))
{
	__atomic_store_n(&sweet_aks_read_number, read, __ATOMIC_RELEASE);
}

/* 32 bytes, or 0 when this board has no number (or its driver has not brought it yet) */
size_t
native_aks_device_id(uint8_t *out, size_t capacity)
{
	static const char label[] = "Scion key store, hardware number v1";
	static volatile uint32_t said, known;
	static uint8_t hashed[32];
	size_t (*read)(uint8_t *, size_t) = __atomic_load_n(&sweet_aks_read_number, __ATOMIC_ACQUIRE);
	unixnu::aks_crypto::Sha256 hash;
	uint8_t number[128] = {};
	uint8_t any = 0, all = 0xff;
	size_t n = 0;

	if (capacity < 32) {
		return 0;
	}
	if (__atomic_load_n(&known, __ATOMIC_ACQUIRE) != 0) {
		memcpy(out, hashed, 32);        /* a driver is asked once */
		return 32;
	}
	if (read != NULL) {
		n = read(number, sizeof(number));
	}
	for (size_t i = 0; i < n && i < sizeof(number); i++) {
		any |= number[i];
		all &= number[i];
	}
	if (n < 4 || n > sizeof(number) || any == 0 || all == 0xff) {
		if (__atomic_exchange_n(&said, 1u, __ATOMIC_RELAXED) == 0) {
			IOLog("SWEET AKS: no hardware number on this board: keys are wrapped without one, as before\n");
		}
		n = 0;
	} else {
		hash.update(label, sizeof(label) - 1);
		hash.update(number, n);
		hash.final(out);
		memcpy(hashed, out, 32);        /* two threads here at once write the same */
		__atomic_store_n(&known, 1u, __ATOMIC_RELEASE);
		n = 32;
	}
	unixnu::aks_crypto::wipeMemory(number, sizeof(number));
	return n;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * the service */

static IOService *sweet_aks_service;

void
native_aks_board_service(IOService *service)
{
	sweet_aks_service = service;
	IOLog("SWEET AKS: AppleKeyStore registered (UniXNU's AppleKeyStoreState; software only%s%s)\n",
	    sweet_aks_arg_wrap ? "" : "; aks=0", sweet_aks_arg_keybag == 1 ? "; aks-keybag=1" : "; no passcode");
}

void
sweet_aks_message(uint32_t message)
{
	if (sweet_aks_service != NULL) {
		sweet_aks_service->messageClients(message);
	}
}

void
sweet_aks_log_call(uint32_t selector, uint32_t scalars, uint64_t scalar0, int32_t result)
{
	char name[32] = "?";

	proc_selfname(name, sizeof(name));
	IOLog("SWEET AKS: %s sel %u arg0 %llu in %u -> 0x%x\n", name, selector, scalar0, scalars, (uint32_t)result);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * the keybag (aks-keybag=1) */

static IOLock *volatile sweet_aks_keybag_mutex;
static uint64_t sweet_aks_clock_base;           /* SweetKeyStoreSlots.h */
static uint64_t sweet_aks_clock_from;           /* the kernel's second at which the keybag was read */

static IOLock *
sweet_aks_mutex(void)
{
	IOLock *lock = __atomic_load_n(&sweet_aks_keybag_mutex, __ATOMIC_ACQUIRE);

	if (lock == NULL) {
		IOLock *mine = IOLockAlloc();
		if (__atomic_compare_exchange_n(&sweet_aks_keybag_mutex, &lock, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = mine;
		} else {
			IOLockFree(mine);
		}
	}
	return lock;
}

static uint64_t
sweet_aks_uptime(void)
{
	clock_sec_t sec = 0;
	clock_nsec_t nsec = 0;

	clock_get_system_nanotime(&sec, &nsec);
	return (uint64_t)sec;
}

extern "C" {
void
native_aks_keybag_lock(void)
{
	IOLockLock(sweet_aks_mutex());
}

void
native_aks_keybag_unlock(void)
{
	IOLockUnlock(sweet_aks_mutex());
}

int
native_aks_keybag_copyin(uint64_t address, void *out, size_t length)
{
	return copyin((user_addr_t)address, out, length);
}

/* the seconds the waits after wrong passcodes are counted in (SweetKeyStoreSlots.h) */
uint64_t
native_aks_keybag_now_seconds(void)
{
	return sweet_aks_clock_base + (sweet_aks_uptime() - sweet_aks_clock_from);
}

void *
native_aks_keybag_alloc_scratch(size_t bytes)
{
	return bytes != 0 && bytes <= 32u * 1024 * 1024 ? IOMallocData(bytes) : NULL;
}

void
native_aks_keybag_free_scratch(void *p, size_t bytes)
{
	if (p != NULL) {
		unixnu::aks_crypto::wipeMemory(p, bytes);
		IOFreeData(p, bytes);
	}
}
}

/* the device /private/var is on, or NODEV: not mounted yet, or a file system without one */
static dev_t
sweet_aks_data_device(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULL, dev;
	dev_t device = NODEV;

	if (vnode_open("/private/var", FREAD | O_DIRECTORY | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx) != 0) {
		return NODEV;
	}
	dev = vfs_devvp(vnode_mount(vp));
	if (dev != NULL) {
		device = vnode_specrdev(dev);
		vnode_put(dev);
	}
	(void)vnode_close(vp, FREAD, ctx);
	return device;
}

/*
 * One slot to the file, on a thread of its own: the caller's kernel stack (16 KB) already holds the slot and the keybag's
 * frames, and the file system's path under a write is deep. The caller waits, with the keybag's lock held.
 */
struct sweet_aks_write {
	uint32_t index;
	const uint8_t *slot;
	int error;
	bool done;
	IOLock *lock;
};

static void
sweet_aks_write_thread(void *arg, __unused wait_result_t wait)
{
	struct sweet_aks_write *w = (struct sweet_aks_write *)arg;
	dev_t device = sweet_aks_data_device();
	int error = device == NODEV ? ENXIO : unixnu::aks_keybag_file::writeSlot(device, w->index, w->slot);

	IOLockLock(w->lock);
	w->error = error;
	w->done = true;
	IOLockWakeup(w->lock, w, true);
	IOLockUnlock(w->lock);
	thread_terminate(current_thread());
}

bool
native_aks_keybag_write_slot(uint32_t index, const uint8_t slot[4096])
{
	struct sweet_aks_write w = { index, slot, EIO, false, IOLockAlloc() };
	thread_t thread = THREAD_NULL;

	if (kernel_thread_start(sweet_aks_write_thread, &w, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		IOLockLock(w.lock);
		while (!w.done) {
			IOLockSleep(w.lock, &w, THREAD_UNINT);
		}
		IOLockUnlock(w.lock);
	}
	IOLockFree(w.lock);
	if (w.error != 0) {
		IOLog("SWEET AKS: the keybag's file cannot be written (%d)\n", w.error);
	}
	return w.error == 0;
}

/*
 * passcode-reset=1: a file the checks of NativeKeyStoreKeybagFile.h refuse only for its size (a creation cut short) is made
 * empty, which they take as new; the component's reset then writes both slots.
 */
static void
sweet_aks_empty_file(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	struct vnode_attr va;
	vnode_t vp = NULL;

	if (vnode_open(unixnu::aks_keybag_file::kDefaultKeybagPath, FREAD | FWRITE | O_NONBLOCK, 0,
	    VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx) != 0) {
		return;
	}
	if (vnode_isreg(vp)) {
		VATTR_INIT(&va);
		VATTR_SET(&va, va_data_size, 0);
		(void)vnode_setattr(vp, &va, ctx);
	}
	(void)vnode_close(vp, FREAD | FWRITE, ctx);
}

/*
 * The keybag of the volume /private/var is on, read once; tried again at the next open of a client while the volume is not
 * there. A file that is absent or empty is a phone without a passcode. One that cannot be read, or fails the checks, keeps
 * the keybag shut (it is handed over as damaged): passcode-reset=1 is the way out. One bound to something that is not here
 * (SweetKeyStoreBinding.h) is shut too, and read again at the next open: a driver may bring it later.
 */
void
sweet_aks_keybag_load(void)
{
	static uint32_t loaded;         /* 0 no, 1 being done, 2 yes */
	static int said = -1;
	uint32_t no = 0;
	size_t size = unixnu::aks_keybag::kDualSlotBytes;
	uint8_t *slots;
	dev_t device;
	int error, result;

	if (!__atomic_compare_exchange_n(&loaded, &no, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	device = sweet_aks_data_device();
	slots = device == NODEV ? NULL : (uint8_t *)IOMallocData(size);
	if (slots == NULL) {
		__atomic_store_n(&loaded, 0u, __ATOMIC_RELEASE);
		return;
	}
	if (native_aks_passcode_reset() > 0) {
		sweet_aks_empty_file();
	}
	memset(slots, 0, size);
	error = unixnu::aks_keybag_file::loadDualSlots(device, slots);
	if (error == ENOENT || error == ENODATA) {
		memset(slots, 0, size);
	} else if (error != 0) {
		memset(slots, 0xff, size);
	}
	sweet_aks_slots_mend(slots, slots + size / 2);
	sweet_aks_clock_base = sweet_aks_clock_base_of(slots, slots + size / 2);
	sweet_aks_clock_from = sweet_aks_uptime();
	result = native_aks_keybag_load_slots(slots, slots + size / 2);
	unixnu::aks_crypto::wipeMemory(slots, size);
	IOFreeData(slots, size);
	if (result != said) {
		said = result;
		IOLog("SWEET AKS: keybag: file %d, state 0x%x%s%s\n", error, (uint32_t)result,
		    native_aks_passcode_reset() > 0 ? " (passcode-reset=1)" : "",
		    result == unixnu::aks_keybag::kStatusUnsupported ? ": what it is bound to is not here; shut" : "");
	}
	__atomic_store_n(&loaded, result == unixnu::aks_keybag::kStatusUnsupported ? 0u : 2u, __ATOMIC_RELEASE);
}
#endif /* SWEET */
