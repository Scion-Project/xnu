/*
 * SWEET BACKLIGHT: an "AppleARMBacklight" service for the Galaxy S9 and the Pixel 10 on iOS 27, so that CoreBrightness finds a backlight
 * for the built-in display. Boot-argument backlight=1; without it the service does not start and nothing changes.
 * scion-kernel docs/ios27/SLEEP.md (stage 1, row 1e).
 *
 * Why. On iOS 27 the lock button and auto-lock no longer blank the panel through backboardd directly. SpringBoard's
 * backlight code first asks CoreBrightness for a display-mode transition and only when that completes asks
 * CoreAnimation for the display state, which is what reaches our framebuffer as RequestPowerChange (selector 12). On
 * this phone CoreBrightness has no container for the display ("No container for handle Display(id: 1)" in SpringBoard's
 * log from the first second), the transition never completes (watchdogs at 14 s and 18 s say so) and selector 12 is
 * never called after boot: the screen never goes off. CoreBrightness builds that container around a backlight service
 * it looks up in the registry (a service with the property "backlight-control", of the class named here). The iOS 27
 * tree published none.
 *
 * What it does. It exists, says so, and writes down what is asked of it: every key set on it and every key asked for
 * that it does not have (the first 48 of each), and every attempt to open it. It gives CoreBrightness what it reads to
 * build the display's container (scion-kernel drivers/display/sweetfb/hakios.sweetbl_policy.h says what and why): the
 * backlight's calibration ("backlight-calibration-parameters") and the nits of each brightness step
 * ("backlight-marketing-table"); without them the container's display has no nits table and backboardd crashes on it
 * (14 December). If backboardd's framebuffer client still goes away twice in a row early (a crash loop; launchd reboots
 * the phone at the third), the service withdraws itself for the rest of the boot and the next backboardd finds no
 * backlight, as without backlight=1 (sweet_bl_backboardd_gone, from SweetFramebuffer.cpp). It takes no brightness: the panel's
 * brightness keeps coming with each swap (SweetFramebuffer.cpp, sweetspeed&512), so nothing here can fight it. What the
 * log shows on the phone decides what, if anything, it has to answer next.
 *
 * On the Pixel 10 it does take the brightness: "brightness-nits", which CoreBrightness sets at every step, goes to the
 * panel's driver (its swaps carry none).
 *
 * It is honest about the hardware: the S9's AMOLED panel has no backlight, and the service reports no device it does
 * not have; it is the name CoreBrightness looks for, and the brightness range the panel's driver takes.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.s6e3ha8.h>          /* hakios_panel_brightness_nits: whichever panel registered */
#include <sys/hakios.sweet_bl.h>
#include "hakios.sweetbl_policy.h"      /* scion-kernel drivers/display/sweetfb, profiles/ios-27.copy */

#define SWEET_BL_SAID   48      /* lines of each kind */

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	virtual OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;

private:
	mutable uint32_t fSets, fAsks;
	uint32_t fOpens;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static IOLock            *sweet_bl_lock;        /* sweet_bl_self and sweet_bl_rev */
static AppleARMBacklight *sweet_bl_self;        /* published and not withdrawn */
static struct sbl_revert  sweet_bl_rev;

static uint32_t
sweet_bl_mode(void)
{
	uint32_t mode = 0;

	(void)PE_parse_boot_argn("backlight", &mode, sizeof(mode));
	return mode;
}

IOService *
AppleARMBacklight::probe(IOService *provider, SInt32 *score)
{
	if (sweet_bl_mode() == 0) {
		return NULL;            /* (the default: no such service, as before) */
	}
	return IOService::probe(provider, score);
}

bool
AppleARMBacklight::start(IOService *provider)
{
	OSDictionary *params, *range;
	OSNumber *n;

	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("backlight-control", kOSBooleanTrue);
	/* the range the panel's driver takes, in the usual display-parameter form: 0 to 65536, the value unknown here (it
	 * comes with the swaps) and so given as the top */
	params = OSDictionary::withCapacity(1);
	range = OSDictionary::withCapacity(3);
	if (params != NULL && range != NULL) {
		static const struct { const char *key; uint32_t v; } vals[] = { { "min", 0 }, { "max", 65536 }, { "value", 65536 } };

		for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
			n = OSNumber::withNumber(vals[i].v, 32);
			if (n != NULL) {
				range->setObject(vals[i].key, n);
				n->release();
			}
		}
		params->setObject("brightness", range);
		setProperty("IODisplayParameters", params);
	}
	OSSafeReleaseNULL(range);
	OSSafeReleaseNULL(params);
	/* CoreBrightness's calibration, 16.16 nits */
	OSDictionary *calib = OSDictionary::withCapacity(SBL_CAL_N);
	if (calib != NULL) {
		for (unsigned i = 0; i < SBL_CAL_N; i++) {
			n = OSNumber::withNumber(sbl_calibration[i].fixed, 32);
			if (n != NULL) {
				calib->setObject(sbl_calibration[i].key, n);
				n->release();
			}
		}
		setProperty("backlight-calibration-parameters", calib);
		calib->release();
	}
	/* the nits table: little-endian 32-bit 16.16 values, as this (little-endian) kernel holds them */
	setProperty("backlight-marketing-table", (void *)sbl_marketing_table, (unsigned)sizeof(sbl_marketing_table));
	if (sweet_bl_lock == NULL) {
		sweet_bl_lock = IOLockAlloc();
	}
	if (sweet_bl_lock != NULL) {
		IOLockLock(sweet_bl_lock);
		sweet_bl_self = this;
		IOLockUnlock(sweet_bl_lock);
	}
	registerService();
	IOLog("SWEET BACKLIGHT: backlight=%u: AppleARMBacklight published (backlight-control, brightness 0 to 65536, "
	    "calibration %u to %u nits, %u-step nits table); it writes down what is asked of it; "
	    "%u early backboardd deaths in a row withdraw it\n", sweet_bl_mode(), SBL_NITS_MIN, SBL_NITS_MAX, SBL_TABLE_N,
	    SBL_REVERT_DEATHS);
	return true;
}

/* a property that is not a number, as it is: its class, and the first bytes or the keys inside */
static void
sweet_bl_say(const char *key, OSObject *value)
{
	OSData *data = OSDynamicCast(OSData, value);
	OSDictionary *inside = OSDynamicCast(OSDictionary, value);

	if (data != NULL) {
		const uint32_t *w = (const uint32_t *)data->getBytesNoCopy();
		unsigned n = data->getLength() / 4;

		IOLog("SWEET BACKLIGHT: set %s, %u bytes: %#x %#x %#x %#x %#x %#x (not taken)\n", key, data->getLength(),
		    n > 0 ? w[0] : 0, n > 1 ? w[1] : 0, n > 2 ? w[2] : 0, n > 3 ? w[3] : 0, n > 4 ? w[4] : 0, n > 5 ? w[5] : 0);
	} else if (inside != NULL) {
		OSCollectionIterator *keys = OSCollectionIterator::withCollection(inside);
		OSObject *next;

		while (keys != NULL && (next = keys->getNextObject()) != NULL) {
			const OSSymbol *k = OSDynamicCast(OSSymbol, next);
			OSNumber *n = k != NULL ? OSDynamicCast(OSNumber, inside->getObject(k)) : NULL;

			if (k != NULL) {
				IOLog("SWEET BACKLIGHT: set %s, a dictionary: %s = %llu%s (not taken)\n", key, k->getCStringNoCopy(),
				    n != NULL ? n->unsigned64BitValue() : 0ULL, n != NULL ? "" : " (not a number)");
			}
		}
		OSSafeReleaseNULL(keys);
	} else {
		IOLog("SWEET BACKLIGHT: set %s (%s; not taken)\n", key, value != NULL ? value->getMetaClass()->getClassName() : "nothing");
	}
}

#if defined(ARM64_BOARD_CONFIG_FRANKEL)
/* CoreBrightness's own steps (the slider, a dim, a lock's), to the panel's driver */
static void
sweet_bl_nits(uint64_t fixed)
{
	static uint32_t last, said;
	uint32_t nits = sbl_nits_of(fixed);

	if (nits == 0 || nits == last) {
		return;
	}
	last = nits;
	int level = hakios_panel_brightness_nits(nits);
	if (said < SWEET_BL_SAID) {
		said++;
		IOLog("SWEET BACKLIGHT: %u nits: panel level %d%s\n", nits, level, level < 0 ? " (no panel took it)" : "");
	}
}
#endif

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator *iter;
	OSObject *o;

	if (dict == NULL || (iter = OSCollectionIterator::withCollection(dict)) == NULL) {
		return kIOReturnBadArgument;
	}
	while ((o = iter->getNextObject()) != NULL) {
		const OSSymbol *key = OSDynamicCast(OSSymbol, o);
		OSNumber *num = key != NULL ? OSDynamicCast(OSNumber, dict->getObject(key)) : NULL;

#if defined(ARM64_BOARD_CONFIG_FRANKEL)
		if (num != NULL && strcmp(key->getCStringNoCopy(), "brightness-nits") == 0) {
			sweet_bl_nits(num->unsigned64BitValue());
			continue;
		}
#endif
		if (key != NULL && fSets < SWEET_BL_SAID) {
			fSets++;
			if (num != NULL) {
				IOLog("SWEET BACKLIGHT: set %s = %llu (not taken)\n", key->getCStringNoCopy(), num->unsigned64BitValue());
			} else {
				sweet_bl_say(key->getCStringNoCopy(), dict->getObject(key));
			}
		}
	}
	iter->release();
	return kIOReturnSuccess;
}

OSObject *
AppleARMBacklight::copyProperty(const char *aKey) const
{
	OSObject *o = IOService::copyProperty(aKey);

	if (o == NULL && aKey != NULL && fAsks < SWEET_BL_SAID) {
		fAsks++;
		IOLog("SWEET BACKLIGHT: asked for %s: not there\n", aKey);
	}
	return o;
}

IOReturn
AppleARMBacklight::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
    IOUserClient **handler)
{
	IOReturn ret = IOService::newUserClient(owningTask, securityID, type, properties, handler);

	if (fOpens < SWEET_BL_SAID) {
		fOpens++;
		IOLog("SWEET BACKLIGHT: open with type %u: %#x (no user client here)\n", (unsigned)type, ret);
	}
	return ret;
}

/* SweetFramebuffer.cpp: a framebuffer client of backboardd (pid) went away after lived_ns; it holds three, each process
 * counts once */
void
sweet_bl_backboardd_gone(int pid, uint64_t lived_ns)
{
	AppleARMBacklight *bl = NULL;
	int withdraw;

	if (sweet_bl_lock == NULL) {
		return;
	}
	IOLockLock(sweet_bl_lock);
	int counted = sweet_bl_self != NULL && pid != sweet_bl_rev.last_pid;
	withdraw = sbl_client_gone(&sweet_bl_rev, pid, lived_ns, sweet_bl_self != NULL);
	if (counted) {
		IOLog("SWEET BACKLIGHT: backboardd[%d] gone after %llu s (%u early in a row)%s\n", pid,
		    lived_ns / 1000000000ULL, sweet_bl_rev.short_deaths, withdraw ? ": withdrawn for this boot" : "");
	}
	if (withdraw) {
		bl = sweet_bl_self;
		sweet_bl_self = NULL;
		bl->retain();
	}
	IOLockUnlock(sweet_bl_lock);
	if (bl != NULL) {
		IOLog("SWEET BACKLIGHT: CoreBrightness took backboardd down %u times in a row: AppleARMBacklight withdrawn, "
		    "the next backboardd has no backlight (as backlight=0) until the next boot\n", SBL_REVERT_DEATHS);
		bl->terminate();
		bl->release();
	}
}
#endif /* STARLTE || FRANKEL */
