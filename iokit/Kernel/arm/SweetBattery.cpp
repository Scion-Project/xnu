/*
 * Built-in iOS battery bring-up service. Default: 100%, AC, not charging.
 * sweetbattery=1: read-only PM6150 polling every 30 seconds; voltage-derived
 * SOC is an UNCALIBRATED estimate, not a replacement for the Linux QG algo.
 * See report.md for binary evidence, register provenance and integration.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_HEROLTE)
#include <device/device_types.h> /* io_buf_ptr_t for private OSKext headers */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <pexpert/pexpert.h>
#include "SweetBatteryPack.h"
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
/* bsd/dev/herolte_battery.c: MAX77854 fuel gauge, read-only. */
extern "C" int herolte_fg_init(void);
extern "C" int herolte_fg_read(unsigned *percent, unsigned *mv, int *ma,
    unsigned *rem_mah, unsigned *full_mah);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/hakios.charger.h>
#define BATTERY_DESIGN_MAH 3000u        /* SM-G960F EB-BG960ABE */
#else
#define BATTERY_DESIGN_MAH 3000u        /* SM-G930F EB-BG930ABE */
#endif
#else
/* bsd/dev/sweet_spmi.c */
extern "C" int sweet_spmi_init(void);
extern "C" int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
/* The Pixel 10: its MAX77779 gauge is scion-kernel's driver (max77779=2), whose last report is asked for here. */
#include <sys/hakios.battery_shown.h>
#define BATTERY_DESIGN_MAH 4970u        /* Pixel 10, typical */
#else
#define BATTERY_DESIGN_MAH 5020u
#endif
#endif

class SweetBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(SweetBattery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
private:
	IOWorkLoop *fLoop;
	IOTimerEventSource *fTimer;
	bool fTimerAdded, fRunning, fReal;
	int fLastMode;
	int32_t fTempCenti;             /* the battery's thermistor (sweetchg=), else 2500, not measured */
	bool fTempMeasured;
	int fLastType;
	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(unsigned percent, unsigned mv, int ma, bool external,
	    bool capable, bool charging, bool full, bool measured, bool currentValid);
	void poll(void);
	void publishAdapter(bool external, int type, uint32_t input_ma, uint32_t vbus_mv);
	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
	static bool readWord(unsigned address, uint16_t *value);
	static unsigned estimatePercent(unsigned mv);
};
OSDefineMetaClassAndStructors(SweetBattery, IOPMPowerSource);

bool
SweetBattery::init(OSDictionary *dictionary)
{
	/* IOCatalogue calls init(dictionary). This XNU's IOPMPowerSource only
	 * overrides init(void): explicitly run it to allocate its PS dictionary
	 * and symbols, then copy the matching personality into the registry. */
	if (!IOPMPowerSource::init()) {
		return false;
	}
	fLoop = NULL;
	fTimer = NULL;
	fTimerAdded = fRunning = fReal = false;
	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (!it) {
			return false;
		}
		OSObject *object;
		bool ok = true;
		while ((object = it->getNextObject())) {
			const OSSymbol *key = OSDynamicCast(OSSymbol, object);
			if (!key || !setProperty(key, dictionary->getObject(key))) {
				ok = false;
				break;
			}
		}
		it->release();
		if (!ok) {
			return false;
		}
	}
	fLastMode = -1;
	fTempCenti = 2500;
	fTempMeasured = false;
	fLastType = -2;
	return true;
}

void
SweetBattery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
SweetBattery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
SweetBattery::publish(unsigned percent, unsigned mv, int ma, bool external,
    bool capable, bool charging, bool full, bool measured, bool currentValid)
{
	/* Use consistent mAh units (DT nominal). powerd computes C*100/M. */
	const unsigned capacity = (BATTERY_DESIGN_MAH * percent + 50u) / 100u;
	setBatteryInstalled(true);
	setCurrentCapacity(capacity);
	setMaxCapacity(BATTERY_DESIGN_MAH);
	setExternalConnected(external);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(false);
	/* An uncalibrated voltage curve must not assert a critical shutdown. */
	setAtCriticalLevel(false);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1); /* Unknown; never publish zero minutes on error. */
	setCycleCount(0);     /* Placeholder: cycle learning is not implemented. */
	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", capacity);
	putNumber("AppleRawMaxCapacity", BATTERY_DESIGN_MAH);
	putNumber("DesignCapacity", BATTERY_DESIGN_MAH);
	putNumber("InstantAmperage", (UInt32)ma);
	/* iOS battery convention: centidegrees C; the battery's thermistor with sweetchg=, else a fixed 25 C, NOT measured. */
	putNumber("Temperature", (UInt32)fTempCenti);
	putBool("SweetBatteryHardwareSampleValid", measured);
	putBool("SweetBatteryCurrentValid", currentValid);
	putBool("SweetBatterySOCEstimated", measured);
	putBool("SweetBatteryTemperatureEstimated", !fTempMeasured);
	putBool("SweetBatteryFallback", !measured);
	putNumber("SweetBatteryPercent", percent);

	/* IOPMCopyBatteryInfo's per-source compatibility dictionary. */
	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
		    kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
		    kIOBatteryFlagsKey};
		UInt32 values[] = {capacity, BATTERY_DESIGN_MAH, mv, (UInt32)ma, 0,
		    (UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
		    (charging ? kIOBatteryCharge : 0))};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			OSNumber *number = OSNumber::withNumber(values[i], 32);
			if (number) {
				legacy->setObject(keys[i], number);
				number->release();
			}
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}
	updateStatus(); /* Flush PS properties and send 0xe0024100 on change. */
	if (fTempMeasured) {
		sweet_battery_pack(this, fTempCenti);
	}
	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		IOLog("SWEET BATTERY: %s, %u%% %umV external=%d charging=%d\n",
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
		    measured ? "MAX77854 fuel gauge" : "static fallback",
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
		    measured ? "MAX77779 fuel gauge" : "static fallback",
#else
		    measured ? "PM6150 / estimated SOC" : "static fallback",
#endif
		    percent, mv, external, charging);
		fLastMode = mode;
	}
}

#if !defined(ARM64_BOARD_CONFIG_HEROLTE)
/* Keep the proven single-byte observer command. Read two matching whole
 * words to reject most torn ADC samples without writing the QG HOLD bit.
 * This is a bounded consistency check, not a hardware snapshot guarantee. */
bool
SweetBattery::readWord(unsigned address, uint16_t *value)
{
	uint16_t previous = 0;
	for (unsigned attempt = 0; attempt < 4; ++attempt) {
		uint8_t lo, hi;
		if (sweet_spmi_read(0, address, &lo) ||
		    sweet_spmi_read(0, address + 1, &hi)) {
			return false;
		}
		uint16_t next = (uint16_t)((unsigned)lo | ((unsigned)hi << 8));
		if (attempt && next == previous) {
			*value = next;
			return true;
		}
		previous = next;
	}
	return false;
}

unsigned
SweetBattery::estimatePercent(unsigned mv)
{
	/* Generic single-cell curve, intentionally NOT advertised as QG SOC.
	 * Load sag, temperature, aging and charging introduce large errors. */
	static const unsigned volts[] = {3400, 3500, 3600, 3700, 3800, 3900,
	    4000, 4100, 4200, 4350};
	static const unsigned soc[] = {1, 5, 10, 20, 40, 60, 75, 85, 93, 100};
	if (mv <= volts[0]) {
		return soc[0];
	}
	for (unsigned i = 1; i < sizeof(volts) / sizeof(volts[0]); ++i) {
		if (mv < volts[i]) {
			return soc[i - 1] + (mv - volts[i - 1]) * (soc[i] - soc[i - 1]) /
			       (volts[i] - volts[i - 1]);
		}
	}
	return 100;
}
#endif

/*
 * The adapter's details as powerd reads them (kIOPMPSAdapterDetailsKey): the family from the charger type (the codes of
 * IOPSKeysPrivate.h's kIOPSFamilyCode*, as Scion's hakios.battery.cpp uses them), the input limit, VBUS 5 or 9 V.
 */
void
SweetBattery::publishAdapter(bool external, int type, uint32_t input_ma, uint32_t vbus_mv)
{
	OSDictionary *adapter = OSDictionary::withCapacity(5);
	UInt32 family;

	if (!adapter) {
		return;
	}
	switch (external ? type : 0) {
	case 0: family = 0; break;                      /* kIOPSFamilyCodeDisconnected */
	case 1: family = 0xe0004000; break;             /* SDP: kIOPSFamilyCodeUSBHost */
	case 2: family = 0xe0004005; break;             /* CDP: kIOPSFamilyCodeUSBChargingPortDownstream */
	case 3: case 4: family = 0xe0004004; break;     /* DCP, AFC: kIOPSFamilyCodeUSBChargingPortDedicated */
	default: family = 0xe0004007; break;            /* kIOPSFamilyCodeUSBUnknown */
	}
	const UInt32 values[] = { family, external ? (vbus_mv * input_ma + 500000u) / 1000000u : 0, external ? input_ma : 0,
		                  external ? vbus_mv : 0 };
	const char *keys[] = { kIOPMPSAdapterDetailsFamilyKey, kIOPMPSAdapterDetailsWattsKey,
		               kIOPMPSAdapterDetailsAmperageKey, kIOPMPSAdapterDetailsVoltage };
	for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
		if (!external && i > 0) {
			break;
		}
		OSNumber *number = OSNumber::withNumber(values[i], 32);
		if (number) {
			adapter->setObject(keys[i], number);
			number->release();
		}
	}
	if (external) {
		adapter->setObject("IsWireless", kOSBooleanFalse);
	}
	const OSSymbol *symbol = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
	if (symbol) {
		setPSProperty(symbol, adapter);
		symbol->release();
	}
	adapter->release();
}

#if defined(ARM64_BOARD_CONFIG_HEROLTE)
void
SweetBattery::poll(void)
{
	unsigned percent, mv, rem, full;
	int ma;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	bool vbus = false;
	int rc = fReal ? starlte_fg_read(&percent, &mv, &ma, &rem, &full, &vbus) : -1;
#else
	int rc = fReal ? herolte_fg_read(&percent, &mv, &ma, &rem, &full) : -1;
#endif
	/* Zero, floating or implausible data cannot become 0% battery. */
	if (rc != 0 || mv < 2800 || mv > 4600) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	/* No charger driver: the gauge's charge current marks a cable. */
	bool charging = ma > 20;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* sweetchg=1 or 2: the charger says whether it charges (its CHG_DTLS with charging on), whether it is done, what the
	 * cable is, and the battery's temperature (starlte_charger.c) */
	struct starlte_chg_report chg;
	if (starlte_chg_report(&chg) == 0) {
		fTempCenti = chg.temp_centi;
		fTempMeasured = true;
		publishAdapter(chg.external, chg.type, chg.input_ma, chg.vbus_mv);
		if (chg.type != fLastType) {
			IOLog("SWEET BATTERY: %s; %u%% %umV %dmA, battery %d.%02d C\n", chg.type_name, percent, mv, ma,
			    chg.temp_centi / 100, (chg.temp_centi < 0 ? -chg.temp_centi : chg.temp_centi) % 100);
			fLastType = chg.type;
		}
		publish(percent, mv, ma, chg.external, chg.external, chg.charging, chg.external && (chg.full || percent >= 100),
		    true, true);
		return;
	}
	/* On the S9 the switch's VBUS bit says whether a cable is in, charging or not (full, or the charger's watchdog). */
	if (vbus && !charging) {
		static unsigned vlogged;
		if (vlogged++ % 10 == 0) {
			IOLog("SWEET BATTERY: %u%% %umV %dmA rem=%umAh full=%umAh (cable in, not charging)\n", percent, mv, ma, rem, full);
		}
		publish(percent, mv, ma, true, true, false, percent >= 99, true, true);
		return;
	}
#endif
	static unsigned logged;
	if (logged++ % 10 == 0) {
		IOLog("SWEET BATTERY: %u%% %umV %dmA rem=%umAh full=%umAh\n",
		    percent, mv, ma, rem, full);
	}
	publish(percent, mv, ma, charging, charging, charging, false, true, true);
}
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
void
SweetBattery::poll(void)
{
	/* What the gauge's driver last reported, if it has within two minutes and it can be a battery's (the driver's side
	 * decides both); else the static fallback, which never says "empty". Nothing is read from hardware here. */
	struct hakios_battery_shown s;
	if (!fReal || !hakios_battery_latest(&s)) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	fTempCenti = s.temperature_centi;
	fTempMeasured = true;
	publishAdapter(s.external != 0, s.adapter, s.adapter_ma, s.adapter_mv);
	if (s.adapter != fLastType) {
		IOLog("SWEET BATTERY: on the cable: kind %d, %u mA at %u mV offered\n", s.adapter, s.adapter_ma, s.adapter_mv);
		fLastType = s.adapter;
	}
	publish(s.percent, s.mv, s.ma, s.external != 0, s.external != 0, s.charging != 0, s.full != 0, true, true);
}
#else
void
SweetBattery::poll(void)
{
	uint8_t type, present, usb, path, charger, error, temperature;
	uint16_t rawVoltage;
	bool valid = fReal &&
	    !sweet_spmi_read(0, 0x4804, &type) && type == 0x0d &&
	    !sweet_spmi_read(0, 0x4808, &present) && (present & 1u) &&
	    readWord(0x48c0, &rawVoltage) && rawVoltage != 0x8000 &&
	    !sweet_spmi_read(0, 0x1310, &usb) &&
	    !sweet_spmi_read(0, 0x110b, &path) &&
	    !sweet_spmi_read(0, 0x1006, &charger) &&
	    !sweet_spmi_read(0, 0x1007, &error) &&
	    !sweet_spmi_read(0, 0x100d, &temperature);
	unsigned mv = valid ? (unsigned)(((uint64_t)rawVoltage * 194637u) / 1000000u) : 0;
	/* Zero, reset, floating, or implausible data cannot become 0% battery. */
	valid = valid && mv >= 2800 && mv <= 4600;
	if (!valid) {
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	bool external = (usb & 0x10u) != 0;
	bool capable = external && (path & 0x10u) && (path & 1u) && !(path & 0x40u);
	unsigned state = charger & 7u;
	bool charging = capable && state >= 1 && state <= 4 &&
	    !(error & 2u) && !(temperature & 0x0cu);
	/* Inhibit (0) does not by itself establish full capacity. */
	bool full = external && state == 5 && !(error & 2u);
	int ma = 0;
	uint8_t subtype;
	uint16_t rawCurrent;
	bool currentValid = !sweet_spmi_read(0, 0x4805, &subtype) &&
	    (subtype == 3 || subtype == 4) && readWord(0x48c2, &rawCurrent) &&
	    rawCurrent != 0x8000;
	if (currentValid) {
		int signedRaw = (rawCurrent & 0x8000u) ? (int)rawCurrent - 65536 : (int)rawCurrent;
		/* Linux: negative=charging; IOPMPowerSource: positive=charging, mA. */
		ma = (int)(-((int64_t)signedRaw * (subtype == 3 ? 152588 : 305176)) / 1000000);
	}
	publish(full ? 100 : estimatePercent(mv), mv, ma, external, capable,
	    charging, full, true, currentValid);
}
#endif

void
SweetBattery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (self && self->fRunning) {
		self->poll();
		sender->setTimeoutMS(self->fTempMeasured ? 10000 : 30000);
	}
}

bool
SweetBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* The MAX77854 path is Exynos 8890 pins and HSI2C. sweetfg=1: the S9's own MAX77705 gauge (read only); else the
	 * static fallback (100 %, on AC). */
	{
		uint32_t fg = 0;
		unsigned p0, v0, r0, f0;
		int a0;
		bool b0;
		fReal = PE_parse_boot_argn("sweetfg", &fg, sizeof(fg)) && fg != 0 &&
		    starlte_fg_read(&p0, &v0, &a0, &r0, &f0, &b0) == 0;
		IOLog("SWEET BATTERY: sweetfg=%u: MAX77705 gauge %s\n", fg, fReal ? "read" : "not used");
	}
#elif defined(ARM64_BOARD_CONFIG_HEROLTE)
	/* Default on; herofg=0 keeps the static fallback. */
	fReal = herolte_fg_init() == 0;
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
	/* max77779=2: the gauge's driver reports every few seconds; without it, the static fallback and no timer */
	{
		uint32_t fg = 0;
		fReal = PE_parse_boot_argn("max77779", &fg, sizeof(fg)) && fg >= 2;
		IOLog("SWEET BATTERY: max77779=%u: MAX77779 gauge %s\n", fg, fReal ? "its last report asked for" : "not used");
	}
#else
	int real = 0;
	(void)PE_parse_boot_argn("sweetbattery", &real, sizeof(real));
	fReal = real == 1 && sweet_spmi_init() == 0;
#endif
	/* Publish a complete source BEFORE registerService wakes powerd. */
	poll();
	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &SweetBattery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(30000);
		} else {
			fReal = false;
			poll();
			IOLog("SWEET BATTERY: timer unavailable; static fallback\n");
		}
	}
	registerService();
	return true;
}

void
SweetBattery::stop(IOService *provider)
{
	if (fLoop && fTimerAdded) {
		/* Serialize against a running timer callback, including rearming. */
		(void)fLoop->runAction(&SweetBattery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
SweetBattery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	self->fTimer->cancelTimeout();
	self->fTimer->disable();
	return kIOReturnSuccess;
}

void
SweetBattery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	IOPMPowerSource::free();
}
#endif /* ARM64_BOARD_CONFIG_SWEET || ARM64_BOARD_CONFIG_HEROLTE */
