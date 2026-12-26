/* SPDX-License-Identifier: MIT-0 */
/*
 * The battery's cells as iOS asks for them: AppleSmartBatteryPack, a service below the power source, whose "BatteryData"
 * holds "VirtualTemperature" in hundredths of a degree Celsius.
 *
 * dasd, which decides when background work runs, asks it before every activity (three times a second after the start) and
 * keeps heavy work back while the battery is warm. Without the service it takes the battery for cold, however hot it is,
 * and writes an error to the log each time.
 *
 * There is one only where the temperature is measured: a made-up 25 degrees would say "go on" for ever.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include "SweetBatteryPack.h"

class AppleSmartBatteryPack : public IOService {
	OSDeclareDefaultStructors(AppleSmartBatteryPack);
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService);

static bool
pack_set(IOService *pack, int32_t centi)
{
	OSDictionary *data = OSDictionary::withCapacity(1);
	OSNumber *number = OSNumber::withNumber((unsigned long long)(long long)centi, 64);
	bool ok = data && number && data->setObject("VirtualTemperature", number) && pack->setProperty("BatteryData", data);

	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(data);
	return ok;
}

void
sweet_battery_pack(IOService *battery, int32_t centi)
{
	static IOService *pack;
	IOService *made;

	if (pack) {
		(void)pack_set(pack, centi);
		return;
	}
	made = OSTypeAlloc(AppleSmartBatteryPack);
	/* the temperature is there before anybody can find the service */
	if (!made || !made->init() || !pack_set(made, centi) || !made->attach(battery)) {
		OSSafeReleaseNULL(made);
		return;
	}
	if (!made->start(battery)) {
		made->detach(battery);
		made->release();
		return;
	}
	made->registerService();
	pack = made;
	IOLog("SWEET BATTERY: its temperature is published: %d.%02d C\n", centi / 100, (centi < 0 ? -centi : centi) % 100);
}
