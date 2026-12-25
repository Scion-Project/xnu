/*
 * STARLTE (Galaxy S9): the motion and environment sensors as HID event services for the iOS userland.
 *
 * iOS reads its accelerometer and gyroscope as HID events from built-in services of Apple's vendor page (0xFF00:
 * usage 3 the accelerometer, usage 9 the gyroscope), which on an iPhone are the motion coprocessor's. Here the samples
 * come from the phone's sensor hub (bsd/dev/hakios.ssp.c, boot-arg shub=6: Scion's shared driver, which also hands
 * them out on /dev/hakios-sensors) and these two services turn each one into an event, as SweetHIDTouch does for the
 * touch screen (SweetHID.cpp has the service's base class and the user client backboardd opens).
 *
 * Boot-arg shub_hid=N, a mask; without it there are no such services and nothing here runs:
 *   1   the accelerometer's service (event type 13, in g; iOS's sign: at rest -1 g on the axis that points up)
 *   2   the gyroscope's service (event type 20, in rad/s)
 *   4   send every sample from the start, not only while a client has asked for reports (below)
 *   8   log every property the event system sets on the services (the first 40), to learn what it asks for
 *   0x10  the ambient light sensor's service (0xFF00/4, event type 12, lux in the Illuminance field): auto-brightness
 *   0x20  the proximity sensor's (0xFF00/8, "Placement" 1, type 14, the Receiver bit while something is near)
 *   0x40  the magnetometer's (0xFF00/0x0A, type 21, uT)
 *   0x80  the barometer's (HID sensor page 0x20, usage 0x31, type 37, hPa): which service iOS 27 reads the pressure
 *         from is not known; this one is a guess to be checked on a phone
 *   0x100 the light's service as it was before 25 December 2026: without the properties CoreBrightness reads, no answer
 *         to copyMatchingEvent and no reading given again (below)
 *
 * The environment sensors follow hakios.shub_hid.h (shared with scion-kernel, which tests it against what the hub
 * logged): a reading that is not one (out of the sensor's range, or a value the hub never gives) is sent as nothing, and
 * the last event, which a client's copyEvent gets, is dropped with it; nothing is sent before the first valid reading.
 * The light and the proximity are sent whether or not a client asked for reports (CoreBrightness and backboardd read
 * them so on an iPhone, iOS 16.5's userland/src/inject.c sent them so): the light on a change of more than 5 % or 2 lux
 * or once a second, the proximity on a change. The magnetometer and the barometer wait for "ReportInterval" (or 4), as
 * the motion sensors do. CoreBrightness takes the light sensor by its properties (SweetHIDAmbientLight::start), asks for
 * the last event by copyMatchingEvent, and settles on a level from readings that keep coming: when the hub has none for a
 * steady light, the last is given again once a second, for a minute at most (hakios.ssp_light.h). The hub reads light, proximity and pressure every 200 ms, the magnetometer every 20 ms.
 *
 * Units and axes. The hub gives Android's frame, which is iOS's (x to the right of the screen, y to its top, z out of
 * it) with the accelerometer's sign turned: lying face up Android reads +1 g on z, iOS -1 g. An accelerometer count is
 * range / 32768 g (range 8: 4096 counts a g). A gyroscope count is a thousandth of the chip's 35 mdps step at its
 * 1000 dps range, so 28571 counts are a degree a second (the hub's own log lines give both forms; hakios.ssp.c's
 * shub_say). Events carry 16.16 fixed point.
 *
 * Reports. As on an iPhone, a service sends nothing until a client sets "ReportInterval" (microseconds; 0 stops it):
 * the event system passes the shortest interval any client asked for. The hub's rate is its own (shub_ms, 20 ms by
 * default): every sample is sent while reports are on, whatever interval was asked. A driver that reads the chips itself (the
 * Pixel 10's) is told the interval instead: hakios_sensors_hid_rates().
 *
 * SPDX-License-Identifier: MIT-0
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/hakios.sensors.h>
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdocumentation"
#include "IOHIDEventTypes.h"
#pragma clang diagnostic pop
#include "IOHIDEvent.h"
#include "IOHIDEventService.h"
#include "IOHIDKeys.h"
#include "hakios.shub_hid.h"

#define SENSORS_ACCEL           1u
#define SENSORS_GYRO            2u
#define SENSORS_ALWAYS          4u
#define SENSORS_LOG             8u
#define SENSORS_LIGHT           0x10u
#define SENSORS_PROXIMITY       0x20u
#define SENSORS_COMPASS         0x40u
#define SENSORS_BAROMETER       0x80u
#define SENSORS_LIGHT_PLAIN     0x100u

#define PAGE_APPLE_VENDOR       0xFF00
#define USAGE_ACCELEROMETER     3
#define USAGE_GYRO              9

extern "C" {
/* the hub's driver calls `tap` with every sample it also queues for /dev/hakios-sensors (its thread; bsd/dev/hakios.ssp.c) */
void hakios_ssp_tap(void (*tap)(const struct hakios_sensor_sample *));
}

/* the HAKIOS_SENSOR_* behind a bit of the mask */
static uint32_t
sensor_of(uint32_t bit)
{
	switch (bit) {
	case SENSORS_ACCEL: return HAKIOS_SENSOR_ACCEL;
	case SENSORS_GYRO: return HAKIOS_SENSOR_GYRO;
	case SENSORS_LIGHT: return HAKIOS_SENSOR_LIGHT;
	case SENSORS_PROXIMITY: return HAKIOS_SENSOR_PROXIMITY;
	case SENSORS_COMPASS: return HAKIOS_SENSOR_MAG;
	default: return HAKIOS_SENSOR_PRESSURE;
	}
}

static uint32_t
sensors_mask(void)
{
	uint32_t mask = 0;

	PE_parse_boot_argn("shub_hid", &mask, sizeof(mask));
	return mask;
}

class SweetHIDMotion : public IOHIDEventService {
	OSDeclareDefaultStructors(SweetHIDMotion);
public:
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	void sample(const struct hakios_sensor_sample *s);
	void tellRate();                /* gRatesLock is held */
protected:
	bool startAs(IOService *provider, uint32_t bit, const char *what);
	virtual IOHIDEvent *make(const struct hakios_sensor_sample *s) = 0;
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return PAGE_APPLE_VENDOR; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 20000; }
	const char *fWhat;
	uint32_t fMask, fSensor;        /* shub_hid=; HAKIOS_SENSOR_* */
	volatile uint32_t fInterval;    /* what the event system last asked for, in microseconds; 0: no reports */
	uint64_t fSent, fSkipped;
	uint32_t fLogged;
};
OSDefineMetaClassAndAbstractStructors(SweetHIDMotion, IOHIDEventService);

/*
 * The services there are, by HAKIOS_SENSOR_*, and who is told how often each sensor is wanted, if the phone's driver asked to be.
 * The lock is held over the telling, so that an older interval never comes after a newer one.
 */
static LCK_GRP_DECLARE(gRatesGroup, "hakios.hid_rates");
static LCK_MTX_DECLARE(gRatesLock, &gRatesGroup);
static SweetHIDMotion *gRated[HAKIOS_SENSOR_PROXIMITY + 1];
static void (*gRates)(uint32_t type, uint32_t period_ms);

void
SweetHIDMotion::tellRate()
{
	uint32_t ms = fInterval / 1000;

	if (gRates != NULL) {
		gRates(fSensor, fInterval == 0 ? 0 : ms < 5 ? 5 : ms > 1000 ? 1000 : ms);
	}
}

void
hakios_sensors_hid_rates(void (*wants)(uint32_t type, uint32_t period_ms))
{
	lck_mtx_lock(&gRatesLock);
	gRates = wants;
	for (SweetHIDMotion *service : gRated) {
		if (service != NULL) {
			service->tellRate();
		}
	}
	lck_mtx_unlock(&gRatesLock);
}

class SweetHIDAccelerometer : public SweetHIDMotion {
	OSDeclareDefaultStructors(SweetHIDAccelerometer);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
protected:
	virtual IOHIDEvent *make(const struct hakios_sensor_sample *s) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return USAGE_ACCELEROMETER; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 3; }
};
OSDefineMetaClassAndStructors(SweetHIDAccelerometer, SweetHIDMotion);

class SweetHIDGyroscope : public SweetHIDMotion {
	OSDeclareDefaultStructors(SweetHIDGyroscope);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
protected:
	virtual IOHIDEvent *make(const struct hakios_sensor_sample *s) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return USAGE_GYRO; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 4; }
};
OSDefineMetaClassAndStructors(SweetHIDGyroscope, SweetHIDMotion);

/*
 * The environment sensors: what is common to the four. A sample is judged by the sensor's class (hakios.shub_hid.h):
 * an event to send, a valid reading not worth an event (the light's small changes, the proximity unchanged), or not a
 * reading at all.
 */
class SweetHIDEnvironment : public SweetHIDMotion {
	OSDeclareAbstractStructors(SweetHIDEnvironment);
public:
	void reading(const struct hakios_sensor_sample *s);
	virtual IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = NULL, IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
protected:
	enum { kSkip, kSend, kInvalid };
	bool startEnvironment(IOService *provider, uint32_t bit, const char *what, IOHIDEventType type, bool gated);
	virtual int judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event) = 0;
	virtual IOHIDEvent *make(const struct hakios_sensor_sample *s __unused) APPLE_KEXT_OVERRIDE { return NULL; }
	IOLock *fLock;
	IOHIDEvent *fLast;              /* the last event sent: what copyEvent gives; NULL before one, and after an invalid reading */
	IOHIDEventType fType;
	bool fGated;                    /* sent only while a client asked for reports (as the motion sensors) */
	uint64_t fInvalid;
};
OSDefineMetaClassAndAbstractStructors(SweetHIDEnvironment, SweetHIDMotion);

class SweetHIDAmbientLight : public SweetHIDEnvironment {
	OSDeclareDefaultStructors(SweetHIDAmbientLight);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOHIDEvent *copyMatchingEvent(OSDictionary *matching) APPLE_KEXT_OVERRIDE;
	void light(const struct hakios_sensor_sample *s);
	void quiet(uint64_t time);
protected:
	virtual int judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return SHUB_HID_USAGE_AMBIENT_LIGHT; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 5; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 200000; }
	struct shub_hid_als fAls;
	struct shub_hid_als_quiet fQuiet;       /* these two: the hub's thread only */
	struct hakios_sensor_sample fReading;
};
OSDefineMetaClassAndStructors(SweetHIDAmbientLight, SweetHIDEnvironment);

class SweetHIDProximity : public SweetHIDEnvironment {
	OSDeclareDefaultStructors(SweetHIDProximity);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
protected:
	virtual int judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return SHUB_HID_USAGE_PROXIMITY; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 6; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 200000; }
	struct shub_hid_prox fProx;
};
OSDefineMetaClassAndStructors(SweetHIDProximity, SweetHIDEnvironment);

class SweetHIDCompass : public SweetHIDEnvironment {
	OSDeclareDefaultStructors(SweetHIDCompass);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
protected:
	virtual int judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return SHUB_HID_USAGE_COMPASS; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 7; }
};
OSDefineMetaClassAndStructors(SweetHIDCompass, SweetHIDEnvironment);

class SweetHIDBarometer : public SweetHIDEnvironment {
	OSDeclareDefaultStructors(SweetHIDBarometer);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
protected:
	virtual int judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return SHUB_HID_PAGE_SENSOR; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return SHUB_HID_USAGE_PRESSURE; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 8; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 200000; }
	UInt32 fSequence;
};
OSDefineMetaClassAndStructors(SweetHIDBarometer, SweetHIDEnvironment);

static SweetHIDAccelerometer *gAccelerometer;
static SweetHIDGyroscope *gGyroscope;
static SweetHIDAmbientLight *gLight;
static SweetHIDProximity *gProximity;
static SweetHIDCompass *gCompass;
static SweetHIDBarometer *gBarometer;

/* the hub's thread: one sample, to the service of its kind */
static void
sensors_tap(const struct hakios_sensor_sample *s)
{
	if (s->type != HAKIOS_SENSOR_LIGHT && gLight != NULL) {
		gLight->quiet(s->time);
	}
	if (s->type == HAKIOS_SENSOR_ACCEL && gAccelerometer != NULL) {
		gAccelerometer->sample(s);
	} else if (s->type == HAKIOS_SENSOR_GYRO && gGyroscope != NULL) {
		gGyroscope->sample(s);
	} else if (s->type == HAKIOS_SENSOR_LIGHT && gLight != NULL) {
		gLight->light(s);
	} else if (s->type == HAKIOS_SENSOR_PROXIMITY && gProximity != NULL) {
		gProximity->reading(s);
	} else if (s->type == HAKIOS_SENSOR_MAG && gCompass != NULL) {
		gCompass->reading(s);
	} else if (s->type == HAKIOS_SENSOR_PRESSURE && gBarometer != NULL) {
		gBarometer->reading(s);
	}
}

bool
SweetHIDMotion::startAs(IOService *provider, uint32_t bit, const char *what)
{
	fMask = sensors_mask();
	fWhat = what;
	if (!(fMask & bit) || !IOHIDEventService::start(provider)) {
		return false;
	}
	if (fMask & SENSORS_ALWAYS) {
		fInterval = 20000;
	}
	lck_mtx_lock(&gRatesLock);
	fSensor = sensor_of(bit);
	gRated[fSensor] = this;
	tellRate();
	lck_mtx_unlock(&gRatesLock);
	return true;
}

/*
 * What the event system sets on the service. "ReportInterval" (and "BatchInterval", which is not used here) come when
 * a client starts or stops the sensor; everything else is taken and ignored.
 */
IOReturn
SweetHIDMotion::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	OSNumber *interval;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	if ((fMask & SENSORS_LOG) && fLogged < 40) {
		OSCollectionIterator *keys = OSCollectionIterator::withCollection(dict);
		OSObject *key;

		while (keys != NULL && (key = keys->getNextObject()) != NULL && fLogged < 40) {
			OSString *name = OSDynamicCast(OSString, key);
			OSNumber *number = name ? OSDynamicCast(OSNumber, dict->getObject(name)) : NULL;

			fLogged++;
			IOLog("SWEET HID: the %s is told \"%s\"%s%llu\n", fWhat, name ? name->getCStringNoCopy() : "?",
			    number ? " = " : " (not a number) ", number ? number->unsigned64BitValue() : 0ULL);
		}
		OSSafeReleaseNULL(keys);
	}
	interval = OSDynamicCast(OSNumber, dict->getObject(kIOHIDReportIntervalKey));
	if (interval != NULL) {
		uint32_t us = interval->unsigned32BitValue();

		if (fMask & SENSORS_ALWAYS) {
			us = 20000;
		}
		if ((us != 0) != (fInterval != 0)) {
			IOLog("SWEET HID: the %s's reports %s (interval asked %u us; %llu events sent so far)\n", fWhat,
			    us ? "on" : "off", interval->unsigned32BitValue(), fSent);
		}
		lck_mtx_lock(&gRatesLock);
		fInterval = us;
		tellRate();
		lck_mtx_unlock(&gRatesLock);
		setProperty(kIOHIDReportIntervalKey, interval);
	}
	return kIOReturnSuccess;
}

void
SweetHIDMotion::sample(const struct hakios_sensor_sample *s)
{
	IOHIDEvent *event;

	if (fInterval == 0) {
		fSkipped++;
		return;
	}
	event = make(s);
	if (event != NULL) {
		if (fSent++ == 0) {
			IOLog("SWEET HID: the %s's first event (%d %d %d from the hub; %u clients)\n", fWhat, s->v[0], s->v[1], s->v[2],
			    _clients ? _clients->getCount() : 0);
		}
		dispatchEvent(event);
		event->release();
	}
}

bool
SweetHIDAccelerometer::start(IOService *provider)
{
	if (!startAs(provider, SENSORS_ACCEL, "accelerometer")) {
		return false;
	}
	gAccelerometer = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: accelerometer registered (page 0xff00 usage 3; shub_hid=%#x)\n", fMask);
	return true;
}

IOHIDEvent *
SweetHIDAccelerometer::make(const struct hakios_sensor_sample *s)
{
	/* counts * range / 32768 g, the sign turned, in 16.16: counts * range * 2 */
	int32_t k = -2 * (s->scale > 0 ? s->scale : 8);

	return IOHIDEvent::accelerometerEvent(s->time, (IOFixed)(s->v[0] * k), (IOFixed)(s->v[1] * k), (IOFixed)(s->v[2] * k));
}

bool
SweetHIDGyroscope::start(IOService *provider)
{
	if (!startAs(provider, SENSORS_GYRO, "gyroscope")) {
		return false;
	}
	gGyroscope = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: gyroscope registered (page 0xff00 usage 9; shub_hid=%#x)\n", fMask);
	return true;
}

IOHIDEvent *
SweetHIDGyroscope::make(const struct hakios_sensor_sample *s)
{
	/* a count is 35e-6 degrees a second = 6.1087e-7 rad/s; in 16.16 that is counts * 0.040034 */
	IOFixed v[3];

	for (int i = 0; i < 3; i++) {
		v[i] = (IOFixed)((int64_t)s->v[i] * 40034 / 1000000);
	}
	return IOHIDEvent::gyroEvent(s->time, v[0], v[1], v[2]);
}

bool
SweetHIDEnvironment::startEnvironment(IOService *provider, uint32_t bit, const char *what, IOHIDEventType type, bool gated)
{
	fType = type;
	fGated = gated;
	fLock = IOLockAlloc();
	return fLock != NULL && startAs(provider, bit, what);
}

void
SweetHIDEnvironment::free()
{
	OSSafeReleaseNULL(fLast);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	SweetHIDMotion::free();
}

/* the hub's thread: one sample of this sensor */
void
SweetHIDEnvironment::reading(const struct hakios_sensor_sample *s)
{
	IOHIDEvent *event = NULL, *old;
	uint64_t ns;
	int verdict;

	absolutetime_to_nanoseconds(s->time, &ns);
	verdict = judge(s, ns / 1000, &event);
	if (verdict == kInvalid) {
		if (fInvalid++ < 3) {
			IOLog("SWEET HID: the %s's reading %d %d %d %d is not one: no event, and the last one dropped (%llu so far)\n",
			    fWhat, s->v[0], s->v[1], s->v[2], s->v[3], fInvalid);
		}
		IOLockLock(fLock);
		old = fLast;
		fLast = NULL;
		IOLockUnlock(fLock);
		OSSafeReleaseNULL(old);
		return;
	}
	if (event == NULL) {
		return;
	}
	event->retain();
	IOLockLock(fLock);
	old = fLast;
	fLast = event;
	IOLockUnlock(fLock);
	OSSafeReleaseNULL(old);
	if (fGated && fInterval == 0) {
		fSkipped++;
	} else {
		if (fSent++ == 0) {
			IOLog("SWEET HID: the %s's first event (%d %d %d %d from the hub; %u clients)\n", fWhat, s->v[0], s->v[1],
			    s->v[2], s->v[3], _clients ? _clients->getCount() : 0);
		}
		dispatchEvent(event);
	}
	event->release();
}

/* the last event sent, for a client that asks rather than listens (CoreBrightness); none when there is no reading */
IOHIDEvent *
SweetHIDEnvironment::copyEvent(IOHIDEventType type, IOHIDEvent *matching __unused, IOOptionBits options __unused)
{
	IOHIDEvent *event;

	if (type != fType || fLock == NULL) {
		return NULL;
	}
	IOLockLock(fLock);
	event = fLast;
	if (event != NULL) {
		event->retain();
	}
	IOLockUnlock(fLock);
	return event;
}

bool
SweetHIDAmbientLight::start(IOService *provider)
{
	if (!startEnvironment(provider, SENSORS_LIGHT, "ambient light sensor", kIOHIDEventTypeAmbientLightSensor, false)) {
		return false;
	}
	if (!(fMask & SENSORS_LIGHT_PLAIN)) {
		/*
		 * What CoreBrightness reads of a light sensor before it follows it; the names and values, and what each is for,
		 * from UniXNU's QcomQshSensors (QcomQshAlsHidCore.h, BSD-2-Clause-Patent; read for the facts): a front sensor at the
		 * top, of a type it asks for the last event when the display wakes and whose light has no colour channels, and the
		 * integration times it would take by itself (microseconds).
		 */
		static const struct {
			const char *key;
			uint32_t value;
		} properties[] = {
			{ "Placement", 1 }, { "Orientation", 1 }, { "SensorLocation", 0x101 }, { "ALSSensorType", 8 },
			{ "ALSFastIntegrationTime", 100000 }, { "ALSSuperFastIntegrationTime", 99000 },
			{ "ALSSlowIntegrationTime", 250000 }, { "SensorPropertySupported", 1 },
		};

		setProperty("HIDServiceSupport", kOSBooleanTrue);
		for (const auto &p : properties) {
			setProperty(p.key, (unsigned long long)p.value, 32);
		}
	}
	gLight = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: ambient light sensor registered (page 0xff00 usage 4; shub_hid=%#x)\n", fMask);
	return true;
}

/* the last event again, for a client that says which type it wants (CoreBrightness) */
IOHIDEvent *
SweetHIDAmbientLight::copyMatchingEvent(OSDictionary *matching)
{
	OSNumber *type = matching != NULL ? OSDynamicCast(OSNumber, matching->getObject("EventType")) : NULL;

	if ((fMask & SENSORS_LIGHT_PLAIN) || (type != NULL && type->unsigned32BitValue() != kIOHIDEventTypeAmbientLightSensor)) {
		return NULL;
	}
	return copyEvent(kIOHIDEventTypeAmbientLightSensor);
}

/* the hub's thread: its own reading, kept for quiet() */
void
SweetHIDAmbientLight::light(const struct hakios_sensor_sample *s)
{
	uint32_t lux;
	uint64_t ns;

	absolutetime_to_nanoseconds(s->time, &ns);
	fReading = *s;
	shub_hid_als_read(&fQuiet, shub_hid_lux(s->v[0], &lux), ns / 1000);
	reading(s);
}

/* the hub's thread, at another sensor's sample: the hub is alive, and has had nothing new of the light for a second */
void
SweetHIDAmbientLight::quiet(uint64_t time)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(time, &ns);
	if (!(fMask & SENSORS_LIGHT_PLAIN) && shub_hid_als_again(&fQuiet, ns / 1000)) {
		fReading.time = time;
		reading(&fReading);
	}
}

int
SweetHIDAmbientLight::judge(const struct hakios_sensor_sample *s, uint64_t now_us, IOHIDEvent **event)
{
	uint32_t lux, cct;

	if (!shub_hid_lux(s->v[0], &lux)) {
		fAls.have = false;      /* the next valid reading is sent at once */
		return kInvalid;
	}
	if (!shub_hid_als_due(&fAls, lux, now_us)) {
		return kSkip;
	}
	*event = IOHIDEvent::ambientLightSensorEvent(s->time, lux);
	if (*event == NULL) {
		return kSkip;
	}
	(*event)->setIntegerValue(kIOHIDEventFieldAmbientLightSensorIlluminance, (SInt32)lux);
	cct = shub_hid_cct(s->v[1]);
	if (cct != 0) {
		(*event)->setIntegerValue(kIOHIDEventFieldAmbientLightSensorColorTemperature, (SInt32)cct);
	}
	shub_hid_als_sent(&fAls, lux, now_us);
	return kSend;
}

bool
SweetHIDProximity::start(IOService *provider)
{
	if (!startEnvironment(provider, SENSORS_PROXIMITY, "proximity sensor", kIOHIDEventTypeProximity, false)) {
		return false;
	}
	/* backboardd takes a proximity sensor only when it is the one at the top (iOS 16.5's inject.c, from its binaries) */
	setProperty("Placement", 1ULL, 32);
	gProximity = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: proximity sensor registered (page 0xff00 usage 8; shub_hid=%#x)\n", fMask);
	return true;
}

int
SweetHIDProximity::judge(const struct hakios_sensor_sample *s, uint64_t now_us __unused, IOHIDEvent **event)
{
	uint32_t mask;

	if (!shub_hid_proximity(s->v[0], &mask)) {
		fProx.have = false;
		return kInvalid;
	}
	if (!shub_hid_prox_due(&fProx, mask)) {
		return kSkip;
	}
	/* level 0: the hub's raw reading (v[1]) is not on any scale iOS's level is known to use */
	*event = IOHIDEvent::proximityEvent(s->time, (IOHIDProximityDetectionMask)mask, 0);
	if (*event == NULL) {
		return kSkip;
	}
	shub_hid_prox_sent(&fProx, mask);
	return kSend;
}

bool
SweetHIDCompass::start(IOService *provider)
{
	if (!startEnvironment(provider, SENSORS_COMPASS, "magnetometer", kIOHIDEventTypeCompass, true)) {
		return false;
	}
	gCompass = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: magnetometer registered (page 0xff00 usage 0xa; shub_hid=%#x)\n", fMask);
	return true;
}

int
SweetHIDCompass::judge(const struct hakios_sensor_sample *s, uint64_t now_us __unused, IOHIDEvent **event)
{
	int32_t ut[3];
	uint32_t accuracy;

	/* the hub's accuracy (0-3) is checked, not carried: the compass event has no field for it */
	if (!shub_hid_mag(s->v, ut, &accuracy)) {
		return kInvalid;
	}
	*event = IOHIDEvent::compassEvent(s->time, (IOFixed)ut[0], (IOFixed)ut[1], (IOFixed)ut[2]);
	return *event != NULL ? kSend : kSkip;
}

bool
SweetHIDBarometer::start(IOService *provider)
{
	if (!startEnvironment(provider, SENSORS_BAROMETER, "barometer", kIOHIDEventTypeAtmosphericPressure, true)) {
		return false;
	}
	gBarometer = this;
	hakios_ssp_tap(sensors_tap);
	registerService();
	IOLog("SWEET HID: barometer registered (page 0x20 usage 0x31, unverified; shub_hid=%#x)\n", fMask);
	return true;
}

int
SweetHIDBarometer::judge(const struct hakios_sensor_sample *s, uint64_t now_us __unused, IOHIDEvent **event)
{
	int32_t hpa;

	if (!shub_hid_pressure(s->v[0], &hpa)) {
		return kInvalid;
	}
	*event = IOHIDEvent::atmosphericPressureEvent(s->time, (IOFixed)hpa, fSequence++);
	return *event != NULL ? kSend : kSkip;
}
