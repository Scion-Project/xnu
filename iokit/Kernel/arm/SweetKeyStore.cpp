/*
 * The board's half of AppleKeyStore for SWEET, the Galaxy S9 and the Pixel 10.
 *
 * Apple's AppleKeyStore kext (closed, SEP-backed) owns the keybags behind data protection. Here the service and its user
 * client are UniXNU's AppleKeyStoreState (NativeKeyStoreEvents.cpp and the headers beside it): software key wrapping with a
 * key derived from the hardware, reference keys (selector 43), and an optional keybag with a passcode. Before each of its
 * answers it asks native_aks_board_answer() below, which gives the ones it does not have or gives for macOS:
 *
 *   - the contract of a device with no passcode, as iOS 27 (24A446) wants it (docs/ios27/KEYSTORE.md in scion-kernel):
 *     state flags 6 and lock state 3, a lock that does nothing and succeeds (8, 32), the configuration and its grace period
 *     (30, 31), a fixed bag UUID (23), verify password (42), assertion promote (100), the first-unlock notification
 *     (102, 103), the change epilogue (105), "SE support in restore mode" (107), prewarm (115). It was behind boot-arg
 *     sweetspeed&0x400000; it is the only contract now and the bit does nothing;
 *   - keys wrapped before this component: tag 'S9AKSW01' and the key in clear. They are read for ever, and written only
 *     when the component's wrapping is off (aks=0) or the board has no hardware number to derive a key from;
 *   - with a keybag (aks-keybag=1), the argument shapes iOS 27 uses for a passcode (3, 5, 9, 14, 15, 42), which are not
 *     the macOS ones upstream reads.
 *
 * THIS IS SOFTWARE PROTECTION, NOT HARDWARE DATA PROTECTION: whoever runs code in this kernel, or knows the number the key
 * is derived from and this source, has the key. It keeps a copy of the storage alone from being read, and nothing more.
 *
 * Boot arguments: aks=0 (the old wrapping), aks-refkey=0 (no selector 43), aks-keybag=1 (a persistent keybag with a
 * passcode, off by default), passcode-reset=1 (empty that keybag).
 */
#if defined(NATIVE_AKS_HOST_TEST)
#define SWEET 1
#else
#include <pexpert/arm64/board_config.h>
#endif

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <string.h>
#include "SweetKeyStoreBoard.h"

/* libaks selectors answered here (AppleKeyStore.framework, iOS 16 to 27). */
enum {
	kAKSSaveBag            = 3,
	kAKSSetSystem          = 5,
	kAKSLockDevice         = 8,
	kAKSUnlockDevice       = 9,
	kAKSWrapKey            = 10,
	kAKSUnwrapKey          = 11,
	kAKSGetSystem          = 14,
	kAKSChangeSecret       = 15,
	kAKSGetBagUUID         = 23,
	kAKSAssertHold         = 26,
	kAKSSetConfiguration   = 30,
	kAKSGetConfiguration   = 31,
	kAKSLockDeviceNow      = 32,
	kAKSVerifyPassword     = 42,
	kAKSAssertPromote      = 100,
	kAKSAssertConsume      = 101,
	kAKSNotifyStateSet     = 102,
	kAKSNotifyStateIsSet   = 103,
	kAKSChangeEpilogue     = 105,
	kAKSSESupportInRMIsSet = 107,
	kAKSPrewarm            = 115,
	kAKSMementoGetState    = 139,
};

/* flags ("ss", selector 7): bit 0 locked, bit 1 no passcode, bit 2 unlocked since boot; lock state ("sls"): 3 no passcode */
#define SWEET_AKS_STATE_NOPASSCODE      0x6
#define SWEET_AKS_SLS_DISABLED          3
#define SWEET_AKS_MAX_UNLOCK_ATTEMPTS   10      /* "mua"; nothing here wipes */
#define SWEET_AKS_MAX_PASSCODE          256
#define SWEET_AKS_KDF_ARGON2ID          1
/* the messages MKBEventsRegister listens for */
#define SWEET_AKS_MSG_LOCK_STATE        0xe3ffd00du
#define SWEET_AKS_MSG_FIRST_UNLOCK      0xe3ffd00fu

/* the tag in front of a key wrapped before the component */
static const uint8_t sweet_aks_wrap_tag[8] = { 'S', '9', 'A', 'K', 'S', 'W', '0', '1' };
#define SWEET_AKS_MAX_KEY               128

static uint32_t sweet_aks_grace_period;         /* "gp", as set by selector 30; kept for this boot */
static bool sweet_aks_notify_state;             /* selector 102 was called */
static uint64_t sweet_aks_system_handle;        /* 0, or what the last change of the passcode gave */
static uint64_t sweet_aks_pending_handle;       /* given by selector 15, adopted by 5; 0: none */

static void
sweet_aks_wipe(void *p, size_t n)
{
	volatile uint8_t *v = (volatile uint8_t *)p;
	while (n--) {
		*v++ = 0;
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * what the component asks */

/* aks=0 leaves keys wrapped as before the component; a board without a hardware number has no other way */
static bool
sweet_aks_component(void)
{
	static int state = -1;
	int now = __atomic_load_n(&state, __ATOMIC_RELAXED);

	if (now < 0) {
		uint8_t id[32];
		now = sweet_aks_arg(SWEET_AKS_ARG_WRAP) != 0;
		if (now && native_aks_device_id(id, sizeof(id)) == 0) {
			return false;           /* asked again: a driver may bring the number later */
		}
		sweet_aks_wipe(id, sizeof(id));
		__atomic_store_n(&state, now, __ATOMIC_RELAXED);
	}
	return now == 1;
}

extern "C" {
void
native_keyevents_open_refused(void)
{
}

bool
native_aks_state_enabled(void)
{
	return true;
}

uint32_t
native_aks_lock_state(void)
{
	return SWEET_AKS_SLS_DISABLED;
}

uint32_t
native_aks_state_flags(void)
{
	return SWEET_AKS_STATE_NOPASSCODE;
}

int
native_aks_per_user_not_found(void)
{
	return 0;                       /* macOS */
}

int
native_aks_soft_screen_lock(void)
{
	return 0;                       /* macOS */
}

int
native_aks_ref_key_enabled(void)
{
	return sweet_aks_component() && sweet_aks_arg(SWEET_AKS_ARG_REFKEY) != 0;
}

int
native_aks_keybag_enabled(void)
{
	return sweet_aks_arg(SWEET_AKS_ARG_KEYBAG) == 1 && sweet_aks_component();
}

int
native_aks_passcode_reset(void)
{
	return sweet_aks_arg(SWEET_AKS_ARG_RESET) == 1;
}
}

/* a passcode is set (aks-keybag=1), or the keybag is damaged and stays shut; *locked: the device is */
static bool
sweet_aks_passcode(bool *locked)
{
	bool has = false, shut = false;

	if (native_aks_keybag_enabled() > 0) {
		native_aks_query_keybag_state(&has, &shut, NULL, NULL);
	}
	if (locked != NULL) {
		*locked = shut;
	}
	return has || shut;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * answers */

/* len bytes to the caller's output structure (inband or descriptor) */
static IOReturn
sweet_aks_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		/* a big buffer on the other side (the configuration's 32 KB) arrives as a memory descriptor: wire it first */
		IOMemoryDescriptor *out = args->structureOutputDescriptor;
		IOReturn ret;
		if (len > out->getLength()) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, buf, len);
			out->complete();
			args->structureOutputDescriptorSize = len;
		}
		return ret;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

static IOReturn
sweet_aks_scalar_out(IOExternalMethodArguments *args, uint64_t value)
{
	if (args->scalarOutputCount < 1 || args->scalarOutput == NULL) {
		return kIOReturnBadArgument;
	}
	args->scalarOutput[0] = value;
	args->scalarOutputCount = 1;
	return kIOReturnSuccess;
}

/* Append SEQUENCE { UTF8String key, INTEGER value } (short forms only). */
static uint32_t
sweet_aks_der_pair(uint8_t *p, const char *key, uint8_t value)
{
	uint8_t klen = (uint8_t)strlen(key);
	uint32_t n = 0;
	p[n++] = 0x30;
	p[n++] = (uint8_t)(2 + klen + 3);
	p[n++] = 0x0c;
	p[n++] = klen;
	memcpy(p + n, key, klen);
	n += klen;
	p[n++] = 0x02;
	p[n++] = 0x01;
	p[n++] = value;
	return n;
}

/*
 * Configuration (selector 31; MKBGetDeviceConfigurations): "gp" the grace period in seconds, "mua" the maximum of unlock
 * attempts, "bd" the backoff delay. All are below 128 ("gp": selector 30 keeps what fits).
 */
static IOReturn
sweet_aks_configuration(IOExternalMethodArguments *args)
{
	uint8_t buf[64];
	uint32_t n = 2;
	n += sweet_aks_der_pair(buf + n, "bd", 0);
	n += sweet_aks_der_pair(buf + n, "gp", (uint8_t)sweet_aks_grace_period);
	n += sweet_aks_der_pair(buf + n, "mua", SWEET_AKS_MAX_UNLOCK_ATTEMPTS);
	buf[0] = 0x31;
	buf[1] = (uint8_t)(n - 2);
	return sweet_aks_struct_out(args, buf, n);
}

/*
 * Set configuration (selector 30): a DER SET of SEQUENCE { UTF8String key, INTEGER value }. The grace period "gp" is kept
 * (below 128 seconds: the answer's INTEGER is one byte); with no passcode it applies to nothing.
 */
static void
sweet_aks_set_configuration(const uint8_t *der, uint32_t size)
{
	uint32_t i = 0;
	if (der == NULL || size < 2 || (der[0] != 0x31 && der[0] != 0x30)) {
		return;
	}
	i = (der[1] & 0x80) ? 2 + (der[1] & 0x7f) : 2;
	while (i + 2 <= size && der[i] == 0x30 && !(der[i + 1] & 0x80)) {
		uint32_t end = i + 2 + der[i + 1];
		uint32_t k = i + 2;
		if (end > size) {
			return;
		}
		if (k + 2 <= end && der[k] == 0x0c && k + 2 + der[k + 1] + 2 <= end) {
			uint32_t klen = der[k + 1];
			uint32_t v = k + 2 + klen;
			if (der[v] == 0x02 && der[v + 1] >= 1 && der[v + 1] <= 8 && v + 2 + der[v + 1] <= end) {
				uint64_t value = 0;
				for (uint32_t b = 0; b < der[v + 1]; b++) {
					value = (value << 8) | der[v + 2 + b];
				}
				if (klen == 2 && der[k + 2] == 'g' && der[k + 3] == 'p') {
					sweet_aks_grace_period = value > 127 ? 127 : (uint32_t)value;
				}
			}
		}
		i = end;
	}
}

/* aks_wrap_key as before the component: scalars [handle, class], key in; class out, tag + key out. */
static IOReturn
sweet_aks_wrap(IOExternalMethodArguments *args)
{
	uint8_t buf[sizeof(sweet_aks_wrap_tag) + SWEET_AKS_MAX_KEY];
	uint32_t len = args->structureInputSize;
	IOReturn ret;

	if (args->structureInput == NULL || len == 0 || len > SWEET_AKS_MAX_KEY || args->scalarInputCount < 2 ||
	    args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	memcpy(buf, sweet_aks_wrap_tag, sizeof(sweet_aks_wrap_tag));
	memcpy(buf + sizeof(sweet_aks_wrap_tag), args->structureInput, len);
	ret = sweet_aks_struct_out(args, buf, (uint32_t)sizeof(sweet_aks_wrap_tag) + len);
	sweet_aks_wipe(buf, sizeof(buf));
	return ret == kIOReturnSuccess ? sweet_aks_scalar_out(args, args->scalarInput[1]) : ret;
}

static bool
sweet_aks_is_old_wrap(const IOExternalMethodArguments *args)
{
	return args->structureInput != NULL && args->structureInputSize > sizeof(sweet_aks_wrap_tag) &&
	       args->structureInputSize <= sizeof(sweet_aks_wrap_tag) + SWEET_AKS_MAX_KEY &&
	       memcmp(args->structureInput, sweet_aks_wrap_tag, sizeof(sweet_aks_wrap_tag)) == 0;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * a passcode (aks-keybag=1), in iOS 27's shapes */

/* the passcode a caller gives by address and length (scalars i, i + 1) */
static bool
sweet_aks_copy_passcode(const IOExternalMethodArguments *args, unsigned int i, uint8_t *buf, size_t *length)
{
	uint64_t address = args->scalarInput[i], n = args->scalarInput[i + 1];

	if (n > SWEET_AKS_MAX_PASSCODE || (n != 0 && (address == 0 || native_aks_keybag_copyin(address, buf, (size_t)n) != 0))) {
		return false;
	}
	*length = (size_t)n;
	return true;
}

/* 9: [0] handle, [1] the passcode's address, [2] its length, [3] 0 */
static IOReturn
sweet_aks_unlock(IOExternalMethodArguments *args)
{
	uint8_t passcode[SWEET_AKS_MAX_PASSCODE];
	size_t length = 0;
	IOReturn ret = kIOReturnBadArgument;

	args->scalarOutputCount = 0;
	if (args->scalarInputCount >= 3 && sweet_aks_copy_passcode(args, 1, passcode, &length)) {
		ret = (IOReturn)native_aks_unlock_passcode_kernel(passcode, length);
	}
	sweet_aks_wipe(passcode, sizeof(passcode));
	return ret;
}

/* 42: a structure { u32 count, then each item as { u32 length, bytes padded to 4 } }, the passcode first */
static IOReturn
sweet_aks_verify(IOExternalMethodArguments *args)
{
	const uint8_t *in = (const uint8_t *)args->structureInput;
	uint32_t count, length;

	args->scalarOutputCount = 0;
	if (in == NULL || args->structureInputSize < 8) {
		return kIOReturnBadArgument;
	}
	memcpy(&count, in, sizeof(count));
	memcpy(&length, in + 4, sizeof(length));
	if (count == 0 || length == 0 || length > SWEET_AKS_MAX_PASSCODE || length > args->structureInputSize - 8) {
		return kIOReturnBadArgument;
	}
	return (IOReturn)native_aks_verify_passcode_kernel(in + 8, length);
}

/*
 * 15: [0] handle, [1] the generation option (not 0: a new bag, whose handle is the answer and which selector 5 then makes the
 * system's), [3] [4] the old passcode, [5] [6] the new one. The bag stays the same one: only what its master key is wrapped with changes.
 */
static IOReturn
sweet_aks_change(IOExternalMethodArguments *args)
{
	uint8_t was[SWEET_AKS_MAX_PASSCODE], now[SWEET_AKS_MAX_PASSCODE];
	size_t was_length = 0, now_length = 0;
	IOReturn ret = kIOReturnBadArgument;

	if (args->scalarInputCount >= 7 && args->scalarOutputCount >= 1 && args->scalarOutput != NULL &&
	    sweet_aks_copy_passcode(args, 3, was, &was_length) && sweet_aks_copy_passcode(args, 5, now, &now_length)) {
		ret = (IOReturn)(now_length == 0 ? native_aks_remove_passcode_kernel(was, was_length) :
		    native_aks_set_passcode_kernel(was, was_length, now, now_length, SWEET_AKS_KDF_ARGON2ID));
	}
	sweet_aks_wipe(was, sizeof(was));
	sweet_aks_wipe(now, sizeof(now));
	if (ret != kIOReturnSuccess) {
		args->scalarOutputCount = 0;
		return ret;
	}
	if (args->scalarInput[1] != 0) {
		sweet_aks_pending_handle = sweet_aks_system_handle + 1;
		return sweet_aks_scalar_out(args, sweet_aks_pending_handle);
	}
	return sweet_aks_scalar_out(args, args->scalarInput[0]);
}

/* 3: what keybagd keeps in systembag.kb; nobody reads it back, so it holds no key, wrapped or not */
static IOReturn
sweet_aks_save_bag(IOExternalMethodArguments *args)
{
	uint8_t blob[64] = { 'S', 'C', 'I', 'O', 'N', 'B', 'A', 'G', 1 };

	args->scalarOutputCount = 0;
	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	memcpy(blob + 16, &args->scalarInput[0], sizeof(uint64_t));
	blob[24] = sweet_aks_passcode(NULL);
	return sweet_aks_struct_out(args, blob, sizeof(blob));
}

/* true: *result is the answer to this selector; false: the component's own answer is right */
static bool
sweet_aks_answer(uint32_t selector, IOExternalMethodArguments *args, IOReturn *result)
{
	static const uint8_t bag_uuid[16] = { 0x73, 0x63, 0x69, 0x6f, 0x6e, 0x00, 0x40, 0x00, 0x80, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x01 };
	bool keybag = native_aks_keybag_enabled() > 0, locked = false;
	bool passcode = sweet_aks_passcode(&locked);

	*result = kIOReturnSuccess;
	switch (selector) {
	case kAKSWrapKey:
		if (sweet_aks_component()) {
			return false;
		}
		*result = sweet_aks_wrap(args);
		return true;
	case kAKSUnwrapKey:
		args->scalarOutputCount = 0;
		if (!sweet_aks_is_old_wrap(args)) {
			return false;
		}
		*result = sweet_aks_struct_out(args, (const uint8_t *)args->structureInput + sizeof(sweet_aks_wrap_tag),
		    args->structureInputSize - (uint32_t)sizeof(sweet_aks_wrap_tag));
		return true;
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
		args->scalarOutputCount = 0;
		return !passcode;               /* no passcode: nothing to lock */
	case kAKSUnlockDevice:
		if (!passcode) {
			return false;
		}
		*result = sweet_aks_unlock(args);
		return true;
	case kAKSVerifyPassword:
		args->scalarOutputCount = 0;
		if (passcode) {
			*result = sweet_aks_verify(args);
		}                               /* no passcode: nothing to compare with */
		return true;
	case kAKSChangeSecret:
		if (!keybag) {
			return false;           /* unsupported, and the device stays without a passcode */
		}
		*result = sweet_aks_change(args);
		return true;
	case kAKSSaveBag:
		if (!keybag) {
			return false;
		}
		*result = sweet_aks_save_bag(args);
		return true;
	case kAKSSetSystem:
		if (sweet_aks_pending_handle != 0) {
			sweet_aks_system_handle = sweet_aks_pending_handle;
			sweet_aks_pending_handle = 0;
		}
		args->scalarOutputCount = 0;
		return true;
	case kAKSGetSystem:
		*result = sweet_aks_scalar_out(args, sweet_aks_system_handle);
		return true;
	case kAKSAssertHold:
	case kAKSAssertPromote:
	case kAKSAssertConsume:                 /* an assertion that keeps the keys: refused once locked */
		args->scalarOutputCount = 0;
		*result = locked ? kIOReturnNotPermitted : kIOReturnSuccess;
		return true;
	case kAKSGetBagUUID:
		args->scalarOutputCount = 0;
		*result = sweet_aks_struct_out(args, bag_uuid, sizeof(bag_uuid));
		return true;
	case kAKSSetConfiguration:
		args->scalarOutputCount = 0;
		sweet_aks_set_configuration((const uint8_t *)args->structureInput, args->structureInputSize);
		return true;
	case kAKSGetConfiguration:
		args->scalarOutputCount = 0;
		*result = sweet_aks_configuration(args);
		return true;
	case kAKSNotifyStateSet:
		sweet_aks_notify_state = true;
		args->scalarOutputCount = 0;
		return true;
	case kAKSNotifyStateIsSet:
		*result = sweet_aks_scalar_out(args, sweet_aks_notify_state);
		return true;
	case kAKSSESupportInRMIsSet:
		*result = sweet_aks_scalar_out(args, 0);
		return true;
	case kAKSMementoGetState:               /* unanswered, keybagd takes its path for a device without a Secure Enclave */
		*result = kIOReturnUnsupported;
		return true;
	case kAKSChangeEpilogue:
	case kAKSPrewarm:
		args->scalarOutputCount = 0;
		return true;
	default:
		return false;
	}
}

bool
native_aks_board_answer(uint32_t selector, IOExternalMethodArguments *args, IOReturn *result)
{
	IOReturn answer;

	if (!sweet_aks_answer(selector, args, &answer)) {
		return false;           /* *result stays "unsupported" for what the component does not know either */
	}
	*result = answer;
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * after an answer */

static uint32_t sweet_aks_told;                 /* the lock state the service's clients know: 0 not asked yet, 1 open, 2 locked */
static uint32_t sweet_aks_first_unlock;         /* the first unlock has been told */

void
native_aks_opened(void)
{
	uint32_t unknown = 0;
	bool locked = false;

	if (native_aks_keybag_enabled() <= 0) {
		return;
	}
	sweet_aks_keybag_load();
	(void)sweet_aks_passcode(&locked);
	__atomic_compare_exchange_n(&sweet_aks_told, &unknown, locked ? 2u : 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void
native_aks_call(uint32_t selector, __unused int32_t result)
{
	bool locked = false;
	uint32_t now, before;

	if (native_aks_keybag_enabled() <= 0 || (selector != kAKSLockDevice && selector != kAKSLockDeviceNow &&
	    selector != kAKSUnlockDevice && selector != kAKSChangeSecret)) {
		return;
	}
	(void)sweet_aks_passcode(&locked);
	now = locked ? 2u : 1u;
	before = __atomic_exchange_n(&sweet_aks_told, now, __ATOMIC_ACQ_REL);
	if (before == 0 || before == now) {
		return;
	}
	sweet_aks_message(SWEET_AKS_MSG_LOCK_STATE);
	if (!locked && __atomic_exchange_n(&sweet_aks_first_unlock, 1u, __ATOMIC_ACQ_REL) == 0) {
		sweet_aks_message(SWEET_AKS_MSG_FIRST_UNLOCK);
	}
}

/* the first call of each selector and the first failures, with the caller: never an argument's contents */
void
native_aks_call_detail(uint32_t selector, uint32_t scalars, uint64_t scalar0, int32_t result)
{
	static uint64_t logged[4];
	static uint32_t failures;
	bool first = selector >= 256 ||
	    !(__atomic_fetch_or(&logged[selector >> 6], 1ULL << (selector & 63), __ATOMIC_RELAXED) & (1ULL << (selector & 63)));

	if (result != kIOReturnSuccess && __atomic_load_n(&failures, __ATOMIC_RELAXED) < 32) {
		__atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
		first = true;
	}
	if (first) {
		sweet_aks_log_call(selector, scalars, scalar0, result);
	}
}
#endif /* SWEET */
