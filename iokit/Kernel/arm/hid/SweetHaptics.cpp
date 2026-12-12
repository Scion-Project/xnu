/*
 * iOS 27 on STARLTE (12 Dec 2026): the registry entry iOS's haptic server waits for.
 *
 * iOS synthesizes vibration and haptic feedback as audio and plays it on the audio device whose UID is "Actuator" (on the
 * S9: scion-kernel userland/src/audio_plugin.c in audiomxd, which writes it to /dev/hakios-haptic, bsd/dev/starlte_haptic.c).
 * The haptic server (com.apple.audio.hapticd, in audiomxd) does not start until an AHSFirmwareReadyNotifier is in the
 * IOKit registry: on an iPhone the driver of the haptic engine's firmware publishes it once the firmware runs. Here there
 * is no firmware: the motor is driven by the kernel as soon as /dev/hakios-haptic is made, so this service says "ready"
 * from the start. It holds nothing and does nothing; its presence is the message.
 *
 * Published only with haptics=1 (the motor) or haptics=2 (a dry run: what iOS plays counted, the motor never driven),
 * on IOResources, by its class name (KernelConfigTables.cpp). Unverified until a phone run: whether the server looks it up
 * by class or by name (both are AHSFirmwareReadyNotifier here) and whether it reads any property of it.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>

class AHSFirmwareReadyNotifier : public IOService
{
	OSDeclareDefaultStructors(AHSFirmwareReadyNotifier);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AHSFirmwareReadyNotifier, IOService);

bool
AHSFirmwareReadyNotifier::start(IOService *provider)
{
	uint32_t haptics = 0;

	if (!PE_parse_boot_argn("haptics", &haptics, sizeof(haptics)) || (haptics != 1 && haptics != 2)) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	setName("AHSFirmwareReadyNotifier");
	registerService();
	IOLog("STARLTE HAPTIC: AHSFirmwareReadyNotifier published (haptics=%u): the haptic server may start\n", haptics);
	return true;
}
