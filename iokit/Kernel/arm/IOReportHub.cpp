/*
 * IOReportHub for SWEET: the kernel end of libIOReport subscriptions.
 *
 * libIOReport finds channels in user space: it reads the IOReportLegend of
 * every service whose IOReportLegendPublic is true. To sample them it opens
 * the IOReportHub service (type 0) and uses this user client:
 *
 *   0  open              no arguments
 *   2  configure         struct in: IOReportInterestList (ninterests, then
 *                        {provider registry ID, channel ID, channel type});
 *                        scalar out: the memory type of the sample buffer
 *   3  update            scalar in: that memory type. The buffer is filled
 *                        with the IOReportElements of every channel
 *   5  update deltas     scalar in: that memory type and a client tag. As 3,
 *                        but each value is the change since the last call
 *                        with the same tag (since start for a new tag)
 *
 * The client maps the buffer with IOConnectMapMemory(memory type) and walks
 * it as packed 64-byte IOReportElements, one run of nelements per channel;
 * all-zero space (nelements 0) is skipped.
 *
 * Apple's kernels get this service from the IOReportFamily kext. Here it
 * sits on the standard driver API: configureReport(kIOReportEnable /
 * kIOReportGetDimensions / kIOReportDisable) and updateReport(
 * kIOReportCopyChannelData) into an IOBufferMemoryDescriptor. Only services
 * with a public legend are used, and only channel IDs listed in it.
 */
#define IOKIT_ENABLE_SHARED_PTR
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKernelReportStructs.h>
#include <IOKit/IOReportTypes.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSSharedPtr.h>
#include <sys/proc.h>

enum {
	kIOReportHubOpen              = 0,
	kIOReportHubConfigureInterests = 2,
	kIOReportHubUpdate            = 3,
	kIOReportHubUpdateDeltas      = 5,
};

#define kIOReportHubBufferType  1u      /* the one memory type a client maps */
#define kIOReportHubMaxInterests 4096u
#define kIOReportHubMaxElements  8192u  /* 512 KiB of samples per client */
#define kIOReportHubSnapshots    8u     /* tags remembered for update deltas */

static_assert(sizeof(IOReportElement) == 64, "IOReportElement layout");
static_assert(sizeof(IOReportInterest) == 24, "IOReportInterest layout");
static_assert(offsetof(IOReportInterestList, interests) == 8, "IOReportInterestList layout");

struct IOReportHubSnapshot {
	uint64_t         tag;
	uint64_t         lastUse;
	IOReportElement *elements;
	uint32_t         count;
};

class IOReportHub : public IOService {
	OSDeclareDefaultStructors(IOReportHub);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void applyDeltas(uint64_t tag, IOReportElement *cur, uint32_t count);

private:
	IOLock             *fSnapLock;
	uint64_t            fSnapClock;
	IOReportHubSnapshot fSnaps[kIOReportHubSnapshots];
};

OSDefineMetaClassAndStructors(IOReportHub, IOService);

bool
IOReportHub::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	fSnapLock = IOLockAlloc();
	if (fSnapLock == NULL) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IOReportUserClient");
	registerService();
	IOLog("IOReportHub: registered\n");
	return true;
}

static bool
ior_same_element(const IOReportElement *a, const IOReportElement *b)
{
	return a->provider_id == b->provider_id && a->channel_id == b->channel_id &&
	       a->channel_type.element_idx == b->channel_type.element_idx &&
	       a->channel_type.report_format == b->channel_type.report_format;
}

static void
ior_sub(uint64_t *cur, uint64_t prev)
{
	if (*cur != kIOReportInvalidValue && prev != kIOReportInvalidValue) {
		*cur -= prev;
	}
}

/* Turn cur[] into changes since the last call with this tag, and remember cur[] for the next one. */
void
IOReportHub::applyDeltas(uint64_t tag, IOReportElement *cur, uint32_t count)
{
	IOReportElement *raw = NULL;
	IOReportHubSnapshot *slot = NULL;

	if (count) {
		raw = (IOReportElement *)IOMallocData(count * sizeof(IOReportElement));
		if (raw == NULL) {
			return;         /* no memory: absolute values, nothing remembered */
		}
		bcopy(cur, raw, count * sizeof(IOReportElement));
	}

	IOLockLock(fSnapLock);
	for (uint32_t i = 0; i < kIOReportHubSnapshots; i++) {
		if (fSnaps[i].elements != NULL && fSnaps[i].tag == tag) {
			slot = &fSnaps[i];
			break;
		}
	}
	if (slot != NULL) {
		const IOReportElement *prev = slot->elements;
		for (uint32_t i = 0; i < count; i++) {
			IOReportElement *e = &cur[i];
			const IOReportElement *p = NULL;
			if (e->channel_type.nelements == 0) {
				continue;
			}
			if (i < slot->count && ior_same_element(e, &prev[i])) {
				p = &prev[i];   /* the usual case: same channels, same order */
			} else {
				for (uint32_t j = 0; j < slot->count; j++) {
					if (ior_same_element(e, &prev[j])) {
						p = &prev[j];
						break;
					}
				}
			}
			if (p == NULL) {
				continue;       /* new channel: its value counts from its start */
			}
			switch (e->channel_type.report_format) {
			case kIOReportFormatSimple:
				ior_sub(&e->values.v[0], p->values.v[0]);
				break;
			case kIOReportFormatSimpleArray:
				for (int k = 0; k < IOR_VALUES_PER_ELEMENT; k++) {
					ior_sub(&e->values.v[k], p->values.v[k]);
				}
				break;
			case kIOReportFormatState:      /* state_id, intransitions, upticks, last_intransition */
				ior_sub(&e->values.v[1], p->values.v[1]);
				ior_sub(&e->values.v[2], p->values.v[2]);
				break;
			case kIOReportFormatHistogram:  /* hits, min, max, sum */
				ior_sub(&e->values.v[0], p->values.v[0]);
				ior_sub(&e->values.v[3], p->values.v[3]);
				break;
			default:
				break;
			}
		}
	} else {
		slot = &fSnaps[0];
		for (uint32_t i = 0; i < kIOReportHubSnapshots; i++) {
			if (fSnaps[i].elements == NULL) {
				slot = &fSnaps[i];
				break;
			}
			if (fSnaps[i].lastUse < slot->lastUse) {
				slot = &fSnaps[i];
			}
		}
	}
	IOReportElement *old = slot->elements;
	uint32_t oldCount = slot->count;
	slot->tag = tag;
	slot->lastUse = ++fSnapClock;
	slot->elements = raw;
	slot->count = raw ? count : 0;
	IOLockUnlock(fSnapLock);

	if (old != NULL) {
		IOFreeData(old, oldCount * sizeof(IOReportElement));
	}
}

struct IOReportHubProvider {
	IOService           *service;       /* retained */
	IOReportChannelList *channels;
	vm_size_t            channelsSize;
	uint32_t             nelements;     /* from kIOReportGetDimensions */
	bool                 enabled;
};

class IOReportUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOReportUserClient);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

private:
	IOReturn configure(IOExternalMethodArguments *args);
	IOReturn update(IOExternalMethodArguments *args, bool deltas);
	void teardown(void);

	IOReportHub              *fHub;
	IOLock                   *fLock;
	IOReportHubProvider      *fProviders;       /* fNProviders allocated, used ones first */
	uint32_t                  fNProviders;
	uint32_t                  fNElements;
	IOReportElement          *fWork;            /* fNElements, kernel only */
	IOBufferMemoryDescriptor *fScratch;         /* one provider's updateReport */
	IOBufferMemoryDescriptor *fBuffer;          /* mapped by the client */
};

OSDefineMetaClassAndStructors(IOReportUserClient, IOUserClient);

bool
IOReportUserClient::start(IOService *provider)
{
	fHub = OSDynamicCast(IOReportHub, provider);
	if (fHub == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	return fLock != NULL;
}

void
IOReportUserClient::teardown(void)
{
	for (uint32_t i = 0; i < fNProviders; i++) {
		IOReportHubProvider *p = &fProviders[i];
		if (p->enabled && !p->service->isInactive()) {
			int n = 0;
			p->service->configureReport(p->channels, kIOReportDisable, &n, NULL);
		}
		p->enabled = false;
		OSSafeReleaseNULL(p->service);
		if (p->channels != NULL) {
			IOFreeData(p->channels, p->channelsSize);
			p->channels = NULL;
		}
	}
	if (fProviders != NULL) {
		IODelete(fProviders, IOReportHubProvider, fNProviders);
		fProviders = NULL;
	}
	fNProviders = 0;
	if (fWork != NULL) {
		IOFreeData(fWork, fNElements * sizeof(IOReportElement));
		fWork = NULL;
	}
	fNElements = 0;
	OSSafeReleaseNULL(fScratch);
	OSSafeReleaseNULL(fBuffer);
}

IOReturn
IOReportUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		teardown();
		IOLockUnlock(fLock);
	}
	terminate();
	return kIOReturnSuccess;
}

void
IOReportUserClient::free(void)
{
	teardown();
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOReportUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(fLock);
	if (type == kIOReportHubBufferType && fBuffer != NULL) {
		fBuffer->retain();
		*memory = fBuffer;
		*options = 0;   /* the kernel never reads it back */
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(fLock);
	return ret;
}

/* The channel type a public legend gives for chid, or false when it does not list chid. */
static bool
ior_legend_type(OSArray *legend, uint64_t chid, uint64_t *type)
{
	for (unsigned int i = 0; i < legend->getCount(); i++) {
		OSDictionary *entry = OSDynamicCast(OSDictionary, legend->getObject(i));
		OSArray *chans = entry ? OSDynamicCast(OSArray, entry->getObject(kIOReportLegendChannelsKey)) : NULL;
		if (chans == NULL) {
			continue;
		}
		for (unsigned int j = 0; j < chans->getCount(); j++) {
			OSArray *ch = OSDynamicCast(OSArray, chans->getObject(j));
			OSNumber *id = ch ? OSDynamicCast(OSNumber, ch->getObject(kIOReportChannelIDIdx)) : NULL;
			OSNumber *ty = ch ? OSDynamicCast(OSNumber, ch->getObject(kIOReportChannelTypeIdx)) : NULL;
			if (id != NULL && ty != NULL && id->unsigned64BitValue() == chid) {
				*type = ty->unsigned64BitValue();
				return true;
			}
		}
	}
	return false;
}

IOReturn
IOReportUserClient::configure(IOExternalMethodArguments *args)
{
	IOReturn ret = kIOReturnBadArgument;
	IOReportInterestList *list = NULL;
	vm_size_t listSize = args->structureInputDescriptor ?
	    args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t n, used = 0, total = 0, maxProvider = 0;
	vm_size_t bufSize;

	if (fProviders != NULL) {
		return kIOReturnBusy;           /* one subscription per connection */
	}
	if (args->scalarOutputCount < 1 || listSize < offsetof(IOReportInterestList, interests)) {
		return kIOReturnBadArgument;
	}
	if (listSize > offsetof(IOReportInterestList, interests) + kIOReportHubMaxInterests * sizeof(IOReportInterest)) {
		return kIOReturnNoSpace;
	}
	list = (IOReportInterestList *)IOMallocZeroData(listSize);
	if (list == NULL) {
		return kIOReturnNoMemory;
	}
	if (args->structureInputDescriptor) {
		if (args->structureInputDescriptor->readBytes(0, list, listSize) != listSize) {
			goto out;
		}
	} else {
		bcopy(args->structureInput, list, listSize);
	}
	n = list->ninterests;
	if (n == 0 || n > kIOReportHubMaxInterests ||
	    listSize != offsetof(IOReportInterestList, interests) + n * sizeof(IOReportInterest)) {
		goto out;
	}

	/* One entry per distinct provider, in first-seen order. */
	fProviders = IONewZero(IOReportHubProvider, n);
	if (fProviders == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	fNProviders = n;        /* entries past the used ones stay empty */
	for (uint32_t i = 0; i < n; i++) {
		uint64_t pid = list->interests[i].provider_id;
		bool seen = false;
		for (uint32_t k = 0; k < i && !seen; k++) {
			seen = (list->interests[k].provider_id == pid);
		}
		if (seen) {
			continue;
		}

		OSSharedPtr<OSDictionary> match = IOService::registryEntryIDMatching(pid, OSSharedPtr<OSDictionary>());
		OSSharedPtr<IOService> svc = match ? IOService::copyMatchingService(match.get()) : nullptr;
		if (!svc || svc->isInactive()) {
			continue;
		}
		OSSharedPtr<OSObject> pub = svc->copyProperty(kIOReportLegendPublicKey);
		OSSharedPtr<OSObject> legendObj = svc->copyProperty(kIOReportLegendKey);
		OSArray *legend = OSDynamicCast(OSArray, legendObj.get());
		if (pub.get() != kOSBooleanTrue || legend == NULL) {
			continue;
		}

		uint32_t nch = 0;
		for (uint32_t k = i; k < n; k++) {
			nch += (list->interests[k].provider_id == pid);
		}
		vm_size_t chSize = offsetof(IOReportChannelList, channels) + nch * sizeof(IOReportChannel);
		IOReportChannelList *chl = (IOReportChannelList *)IOMallocZeroData(chSize);
		if (chl == NULL) {
			ret = kIOReturnNoMemory;
			goto out;
		}
		for (uint32_t k = i; k < n; k++) {
			const IOReportInterest *in = &list->interests[k];
			uint64_t type;
			bool dup = false;
			if (in->provider_id != pid || !ior_legend_type(legend, in->channel.channel_id, &type)) {
				continue;
			}
			for (uint32_t c = 0; c < chl->nchannels && !dup; c++) {
				dup = (chl->channels[c].channel_id == in->channel.channel_id);
			}
			if (dup) {
				continue;
			}
			chl->channels[chl->nchannels].channel_id = in->channel.channel_id;
			bcopy(&type, &chl->channels[chl->nchannels].channel_type, sizeof(type));
			chl->nchannels++;
		}
		if (chl->nchannels == 0) {
			IOFreeData(chl, chSize);
			continue;
		}

		IOReportHubProvider *p = &fProviders[used++];
		p->service = svc.detach();
		p->channels = chl;
		p->channelsSize = chSize;
		int enabled = 0, dims = 0;
		p->service->configureReport(chl, kIOReportEnable, &enabled, NULL);
		p->enabled = true;
		p->service->configureReport(chl, kIOReportGetDimensions, &dims, NULL);
		p->nelements = dims > 0 ? (uint32_t)dims : 0;
		if (p->nelements > kIOReportHubMaxElements - total) {
			p->nelements = 0;       /* does not fit: no partial channels */
		}
		total += p->nelements;
		if (p->nelements > maxProvider) {
			maxProvider = p->nelements;
		}
	}
	if (used == 0 || total == 0) {
		ret = kIOReturnNotFound;
		goto out;
	}

	fNElements = total;
	fWork = (IOReportElement *)IOMallocZeroData(total * sizeof(IOReportElement));
	fScratch = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, maxProvider * sizeof(IOReportElement), 64).detach();
	bufSize = round_page(total * sizeof(IOReportElement));
	fBuffer = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, bufSize, page_size).detach();
	if (fWork == NULL || fScratch == NULL || fBuffer == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	bzero(fBuffer->getBytesNoCopy(), bufSize);
	fBuffer->setLength(bufSize);
	args->scalarOutput[0] = kIOReportHubBufferType;
	args->scalarOutputCount = 1;
	ret = kIOReturnSuccess;

	{
		uint32_t nch = 0;
		char name[32];
		for (uint32_t i = 0; i < used; i++) {
			nch += fProviders[i].channels->nchannels;
		}
		proc_selfname(name, sizeof(name));
		IOLog("IOReportHub: %s subscribed %u of %u channels on %u providers, %u elements\n",
		    name, nch, n, used, total);
	}

out:
	if (ret != kIOReturnSuccess) {
		teardown();
	}
	IOFreeData(list, listSize);
	return ret;
}

IOReturn
IOReportUserClient::update(IOExternalMethodArguments *args, bool deltas)
{
	uint32_t off = 0;

	if (fBuffer == NULL) {
		return kIOReturnNotReady;
	}
	if (args->scalarInputCount < (deltas ? 2u : 1u) || args->scalarInput[0] != kIOReportHubBufferType) {
		return kIOReturnBadArgument;
	}
	bzero(fWork, fNElements * sizeof(IOReportElement));
	for (uint32_t i = 0; i < fNProviders && off < fNElements; i++) {
		IOReportHubProvider *p = &fProviders[i];
		if (p->service == NULL || p->nelements == 0 || p->service->isInactive()) {
			continue;
		}
		int got = 0;
		fScratch->setLength(0);
		p->service->updateReport(p->channels, kIOReportCopyChannelData, &got, fScratch);
		uint32_t have = (uint32_t)(fScratch->getLength() / sizeof(IOReportElement));
		if (have > p->nelements) {
			have = p->nelements;
		}
		if (have > fNElements - off) {
			have = fNElements - off;
		}
		bcopy(fScratch->getBytesNoCopy(), &fWork[off], have * sizeof(IOReportElement));
		off += have;
	}
	if (deltas) {
		fHub->applyDeltas(args->scalarInput[1], fWork, off);
	}
	bcopy(fWork, fBuffer->getBytesNoCopy(), fNElements * sizeof(IOReportElement));
	return kIOReturnSuccess;
}

IOReturn
IOReportUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret;

	IOLockLock(fLock);
	switch (selector) {
	case kIOReportHubOpen:
		ret = kIOReturnSuccess;
		break;
	case kIOReportHubConfigureInterests:
		ret = configure(args);
		break;
	case kIOReportHubUpdate:
		ret = update(args, false);
		break;
	case kIOReportHubUpdateDeltas:
		ret = update(args, true);
		break;
	default:
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(fLock);
	return ret;
}
#endif /* SWEET */
