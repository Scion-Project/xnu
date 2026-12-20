/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include "sweet_syscfg.h"

class SweetPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(SweetPlatformExpert);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetPlatformExpert, IODTPlatformExpert);

bool
SweetPlatformExpert::start(IOService *provider)
{
#if defined(A5XELTE)
	IOLog("A5XELTE: starting device-tree platform expert\n");
#else
	IOLog("SWEET: starting device-tree platform expert\n");
#endif
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	registerService();
#if defined(A5XELTE)
	IOLog("A5XELTE: platform expert registered\n");
#else
	IOLog("SWEET: platform expert registered\n");
#endif
	return true;
}

const char *
SweetPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
SweetPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
SweetPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	/*
	 * sweetmanifest=1 (off unless given; NOT run on a phone when written, 13 Dec 2026): an empty
	 * /chosen/manifest-properties node. On an iPhone iBoot puts the properties of the boot manifest there.
	 * libimage4's one-time set-up in a process looks up four nodes (/chosen, /product, /defaults and this one)
	 * and traps when one is missing ("failed to get manifest properties"): mobileassetd died of it once or
	 * twice a boot with dasd running (SIGTRAP in libimage4 under img4_chip_instantiate, 12 Dec 2026).
	 * We were not booted from a manifest, so the node has no properties: nothing is said about a chip, a
	 * board or a nonce, and whoever asks for one of them finds it absent.
	 */
	uint32_t manifest = 0;
	if (PE_parse_boot_argn("sweetmanifest", &manifest, sizeof(manifest)) && manifest == 1) {
		IORegistryEntry *chosen = root->childFromPath("chosen", gIODTPlane);
		IORegistryEntry *have = chosen != NULL ? chosen->childFromPath("manifest-properties", gIODTPlane) : NULL;
		if (chosen != NULL && have == NULL) {
			IORegistryEntry *node = new IORegistryEntry;
			if (node != NULL && node->init()) {
				node->setName("manifest-properties");
				bool ok = node->attachToParent(chosen, gIODTPlane);
				IOLog("SWEET PE: sweetmanifest: empty /chosen/manifest-properties %s\n", ok ? "added" : "NOT added");
			}
			OSSafeReleaseNULL(node);
		} else {
			IOLog("SWEET PE: sweetmanifest: %s\n", chosen == NULL ? "no /chosen" : "the node is already there");
		}
		OSSafeReleaseNULL(have);
		OSSafeReleaseNULL(chosen);
	}

	/*
	 * sweetsyscfg=1 (off unless given): /chosen "syscfg-v2-data", a system configuration with no keys
	 * (sweet_syscfg.h). Without one, MobileGestalt waits up to 5 s for an AppleDiagnosticDataAccessReadOnly service
	 * at every question that comes from it (CoreBrightness's glass colour on backboardd's main thread at boot).
	 * With it each such question finds no value at once. A configuration already there is left alone.
	 */
	uint32_t syscfg = 0;
	if (PE_parse_boot_argn("sweetsyscfg", &syscfg, sizeof(syscfg)) && syscfg == 1) {
		IORegistryEntry *chosen = root->childFromPath("chosen", gIODTPlane);
		uint8_t empty[SWEET_SYSCFG_HEADER];
		size_t length = sweet_syscfg_empty(empty, sizeof(empty));

		if (chosen == NULL) {
			IOLog("SWEET PE: sweetsyscfg: no /chosen\n");
		} else if (chosen->getProperty("syscfg-v2-data") != NULL) {
			IOLog("SWEET PE: sweetsyscfg: /chosen has a syscfg-v2-data already, left alone\n");
		} else {
			OSData *data = OSData::withBytes(empty, (unsigned int)length);
			bool ok = data != NULL && chosen->setProperty("syscfg-v2-data", data);
			IOLog("SWEET PE: sweetsyscfg: an empty syscfg-v2-data (%u bytes, no keys) %s /chosen\n", (unsigned)length,
			    ok ? "on" : "NOT on");
			OSSafeReleaseNULL(data);
		}
		OSSafeReleaseNULL(chosen);
	}

	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD) can match them. The GIC is
	 * driven by the platform code and gets no nub. The nubs hang off this
	 * platform expert: IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, "('gic')"));
		armio->release();
	}
}

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
