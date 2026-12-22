/*
 * SPDX-License-Identifier: MIT-0
 *
 * As much of IOKit as the key store's files use, for tools/aks/keystore_host_test.cpp: no registry, no threads.
 */
#ifndef _AKS_HOST_IOSERVICE_H
#define _AKS_HOST_IOSERVICE_H
#include <cstddef>
#include <cstdint>
#include <cstring>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
typedef uint32_t UInt32;
typedef void *task_t;
typedef int IOReturn;
#define AKS_RETURN(name, value) constexpr IOReturn name = (IOReturn)(value)
AKS_RETURN(kIOReturnSuccess, 0);
AKS_RETURN(kIOReturnError, 0xe00002bcu);
AKS_RETURN(kIOReturnNoMemory, 0xe00002bdu);
AKS_RETURN(kIOReturnNoSpace, 0xe00002dbu);
AKS_RETURN(kIOReturnBadArgument, 0xe00002c2u);
AKS_RETURN(kIOReturnUnsupported, 0xe00002c7u);
AKS_RETURN(kIOReturnVMError, 0xe00002c8u);
AKS_RETURN(kIOReturnNotReady, 0xe00002d8u);
AKS_RETURN(kIOReturnNotPermitted, 0xe00002e2u);

class OSDictionary {};
class OSObject {
public:
	virtual ~OSObject() = default;
	void release() { delete this; }
};

class IOMemoryDescriptor {
public:
	uint8_t bytes[32768] = {};
	int wired = 0;
	size_t getLength() const { return sizeof(bytes); }
	IOReturn prepare() { ++wired; return kIOReturnSuccess; }
	IOReturn complete() { --wired; return kIOReturnSuccess; }
	size_t writeBytes(size_t at, const void *from, size_t n)
	{
		if (wired <= 0 || at + n > sizeof(bytes)) {
			return 0;
		}
		memcpy(bytes + at, from, n);
		return n;
	}
};

struct IOExternalMethodArguments {
	const uint64_t *scalarInput;
	uint32_t scalarInputCount;
	uint64_t *scalarOutput;
	uint32_t scalarOutputCount;
	const void *structureInput;
	uint32_t structureInputSize;
	void *structureOutput;
	uint32_t structureOutputSize;
	IOMemoryDescriptor *structureOutputDescriptor;
	uint32_t structureOutputDescriptorSize;
};
struct IOExternalMethodDispatch;
class IOService;

class IOUserClient : public OSObject {
public:
	virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
	bool attach(IOService *) { return true; }
	void detach(IOService *) {}
	virtual bool start(IOService *) { return true; }
	void terminate() {}
	virtual IOReturn clientClose() = 0;
	virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) = 0;
};
class IOService : public OSObject {
public:
	virtual bool start(IOService *) { return true; }
	virtual void stop(IOService *) {}
	void setName(const char *) {}
	bool setProperty(const char *, bool) { return true; }
	void registerService() {}
	virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) = 0;
	virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) = 0;
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#endif
