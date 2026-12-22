/*
 * SPDX-License-Identifier: MIT-0
 *
 * Host test of the key store as the kernel builds it: NativeKeyStoreEvents.cpp (UniXNU's AppleKeyStoreState) with Scion's
 * answers (SweetKeyStore.cpp), called through the user client with the argument shapes iOS 27's libaks uses. This file
 * is the board: a hardware number, the boot arguments, a clock, and a keybag file whose writes can be cut short.
 *
 *   - no passcode (the default): what docs/ios27/KEYSTORE.md of scion-kernel says works;
 *   - every key wrapped before the component opens, with and without a passcode, and nothing that is only out of reach at
 *     one boot is called broken, because securityd deletes what is;
 *   - keys wrapped before the component are read, aks=0 writes them again, a board without a number still works;
 *   - aks-keybag=1: set, lock, wrong and right passcode, change, remove, the messages, the waits over a restart;
 *   - a write of the keybag's file cut short anywhere: the phone comes back with the old or the new passcode, and its keys;
 *   - what a keybag is bound to: a second back end, one that is not there, does not answer, or refuses a guess for now;
 *   - passcode-reset=1 opens a phone that is locked, one that waits, one whose file is damaged, and may itself be cut short.
 *
 * Every boot is a child process, so nothing in memory survives one; "flash" does. tools/aks/run-tests.sh builds and runs it.
 */
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include "SweetKeyStoreBinding.h"
#include "SweetKeyStoreBoard.h"
#include "SweetKeyStoreSlots.h"

#define CHECK(c, ...) do { ++shared->checks; if (!(c)) { printf("FAIL %s:%d: %s  ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); fflush(stdout); _exit(1); } } while (0)

static const size_t kSlot = 4096;

/* what outlives a boot */
struct Shared {
	uint8_t flash[2 * kSlot];
	int cut;                        /* bytes of the next write that reach the flash before the power goes; -1: all, and it stays on */
	int cut_after;                  /* writes to let through first */
	unsigned checks, writes;
	uint8_t blob[8][512];
	uint32_t blob_size[8];
};
static Shared *shared;

/* one boot */
struct Boot {
	uint32_t wrap = 1, refkey = 1, keybag = 0, reset = 0;
	bool number = true;
	uint64_t uptime = 20;
	const struct sweet_aks_binding *driver = nullptr;       /* registered before the first client */
};
static Boot boot;
static uint64_t clock_base, clock_from;
static std::vector<uint32_t> messages;
enum { POWER_LOST = 77 };

extern "C" {
uint32_t
sweet_aks_arg(enum sweet_aks_args which)
{
	return which == SWEET_AKS_ARG_WRAP ? boot.wrap : which == SWEET_AKS_ARG_REFKEY ? boot.refkey :
	       which == SWEET_AKS_ARG_KEYBAG ? boot.keybag : boot.reset;
}
void sweet_aks_message(uint32_t message) { messages.push_back(message); }
void sweet_aks_log_call(uint32_t, uint32_t, uint64_t, int32_t) {}
void native_aks_board_service(IOService *) {}
size_t
native_aks_device_id(uint8_t *out, size_t capacity)
{
	if (!boot.number || capacity < 32) {
		return 0;
	}
	for (int i = 0; i < 32; i++) {
		out[i] = (uint8_t)(i * 7 + 1);
	}
	return 32;
}
void native_aks_keybag_lock(void) {}
void native_aks_keybag_unlock(void) {}
int native_aks_keybag_copyin(uint64_t from, void *to, size_t n) { memcpy(to, (const void *)(uintptr_t)from, n); return 0; }
uint64_t native_aks_keybag_now_seconds(void) { return clock_base + (boot.uptime - clock_from); }
void *native_aks_keybag_alloc_scratch(size_t n) { return malloc(n); }
void native_aks_keybag_free_scratch(void *p, size_t) { free(p); }
bool
native_aks_keybag_write_slot(uint32_t index, const uint8_t slot[4096])
{
	shared->writes++;
	if (shared->cut >= 0 && shared->cut_after-- == 0) {
		memcpy(shared->flash + index * kSlot, slot, (size_t)shared->cut);
		_exit(POWER_LOST);
	}
	memcpy(shared->flash + index * kSlot, slot, kSlot);
	return true;
}
/* as SweetKeyStoreBoard.cpp's, without the file */
void
sweet_aks_keybag_load(void)
{
	static bool loaded;
	if (!loaded) {
		uint8_t slots[2 * kSlot];
		memcpy(slots, shared->flash, sizeof(slots));
		sweet_aks_slots_mend(slots, slots + kSlot);
		clock_base = sweet_aks_clock_base_of(slots, slots + kSlot);
		clock_from = boot.uptime;
		loaded = native_aks_keybag_load_slots(slots, slots + kSlot) != kIOReturnUnsupported;
	}
}
}

/* * * * * calls, as libaks makes them */

struct Answer {
	IOReturn rc;
	uint64_t scalar;
	std::string bytes;
};
static IOUserClient *client;

static Answer
call(uint32_t selector, const std::vector<uint64_t> &in = {}, uint32_t out = 0, const std::string &structure = "", size_t capacity = 0)
{
	uint64_t scalars[16] = { 0xdeadbeef };
	std::vector<uint8_t> buffer(capacity ? capacity : 1);
	IOExternalMethodArguments a = {};
	a.scalarInput = in.data();
	a.scalarInputCount = (uint32_t)in.size();
	a.scalarOutput = scalars;
	a.scalarOutputCount = out;
	a.structureInput = structure.empty() ? nullptr : structure.data();
	a.structureInputSize = (uint32_t)structure.size();
	a.structureOutput = capacity ? buffer.data() : nullptr;
	a.structureOutputSize = (uint32_t)capacity;
	IOReturn rc = client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
	CHECK(a.structureOutputSize <= capacity, "selector %u", selector);
	return { rc, scalars[0], std::string((const char *)buffer.data(), capacity && rc == 0 ? a.structureOutputSize : 0) };
}
static uint64_t address(const std::string &s) { return s.empty() ? 0 : (uint64_t)(uintptr_t)s.data(); }
static IOReturn unlock(const std::string &code) { return call(9, { 0, address(code), code.size(), 0 }).rc; }
static Answer
change(const std::string &was, const std::string &now, uint64_t option = 0)
{
	return call(15, { 0, option, 0, address(was), was.size(), address(now), now.size(), 0, 0, 0, 0, 0 }, 1);
}
static IOReturn
verify(const std::string &code)
{
	uint32_t count = 1, length = (uint32_t)code.size();
	std::string packed((const char *)&count, 4);
	packed.append((const char *)&length, 4).append(code).append((4 - code.size() % 4) % 4, '\0');
	return call(42, {}, 0, packed).rc;
}
/* the INTEGER of `key` in a DER SET of SEQUENCE { UTF8String, INTEGER }, or -1 */
static int64_t
der(const std::string &set, const char *key)
{
	std::string want = std::string("\x0c") + (char)strlen(key) + key + "\x02";
	size_t at = set.find(want);
	if (at == std::string::npos) {
		return -1;
	}
	int64_t v = 0;
	size_t n = (uint8_t)set[at + want.size()];
	for (size_t i = 0; i < n; i++) {
		v = v << 8 | (uint8_t)set[at + want.size() + 1 + i];
	}
	return v;
}
static int64_t state(const char *key) { return der(call(17, { 0 }, 0, "", 256).bytes, key); }
static bool is_locked() { return state("sls") == 1; }

static const std::string kKey(32, 'k');
static Answer wrap(uint64_t pclass) { return call(10, { 0, pclass }, 1, kKey, 512); }
static Answer unwrap(uint64_t pclass, const std::string &blob) { return call(11, { 0, pclass }, 0, blob, 512); }
static void
keep(int i, const std::string &blob)
{
	memcpy(shared->blob[i], blob.data(), blob.size());
	shared->blob_size[i] = (uint32_t)blob.size();
}
static std::string kept(int i) { return std::string((const char *)shared->blob[i], shared->blob_size[i]); }

/* a boot: `what` in a child; how it ended */
static int
run(const Boot &with, const std::function<void()> &what)
{
	int status = 0;
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		boot = with;
		if (boot.driver != nullptr) {
			sweet_aks_register_binding(boot.driver);
		}
		IOService *service = native_keyevents_allocate();
		if (!service->start(nullptr) || service->newUserClient(nullptr, nullptr, 0, &client) != kIOReturnSuccess) {
			_exit(2);
		}
		if (call(0).rc != kIOReturnSuccess) {
			_exit(3);
		}
		what();
		_exit(0);
	}
	waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + status;
}
static void
must(int got, int want, const char *what)
{
	if (got != want) {
		printf("FAIL %s: ended with %d, not %d\n", what, got, want);
		exit(1);
	}
}
#define BOOT(with, ...) must(run(with, [&]() __VA_ARGS__), 0, "a boot, line " AKS_LINE(__LINE__))
#define AKS_LINE(n) AKS_LINE_(n)
#define AKS_LINE_(n) #n

static Boot keybag(uint32_t reset = 0) { Boot b; b.keybag = 1; b.reset = reset; return b; }
static void blank() { memset(shared->flash, 0, sizeof(shared->flash)); shared->cut = -1; shared->cut_after = 0; }

/* * * * * */

static void
no_passcode_contract()
{
	unsigned writes = shared->writes;

	CHECK(call(7, { 0 }, 1).scalar == 6, "unlocked since boot, no passcode");
	for (uint32_t selector : { 17u, 35u }) {
		Answer a = call(selector, { 0 }, 0, "", 256);
		CHECK(a.rc == 0 && der(a.bytes, "ss") == 6 && der(a.bytes, "sls") == 3, "selector %u", selector);
		for (const char *key : { "sb", "sfa", "sgs", "sas", "sgpe", "srcd" }) {
			CHECK(der(a.bytes, key) == 0, "%s", key);
		}
	}
	for (uint32_t selector : { 4u, 8u, 26u, 32u, 55u, 100u, 101u, 105u, 115u, 160u }) {
		CHECK(call(selector, { 0 }).rc == 0, "selector %u", selector);
	}
	CHECK(call(5, { 0, 0, 0, 0, 0 }).rc == 0 && call(12, { 0, 0, 0, 0, 0 }).rc == 0 && call(13, { 0 }).rc == 0, "bags");
	CHECK(call(27, { 0, 0 }).rc == 0, "an assertion dropped");
	CHECK(unlock("") == 0 && unlock("1234") == 0 && verify("1234") == 0, "nothing to compare with");
	CHECK(call(14, {}, 1).rc == 0 && call(14, {}, 1).scalar == 0, "the system bag");
	CHECK(call(40, { 0, 0 }, 1).scalar == 0 && call(107, {}, 1).scalar == 0, "generation, restore mode");
	Answer uuid = call(23, { 0 }, 0, "", 16);
	CHECK(uuid.rc == 0 && uuid.bytes.size() == 16 && uuid.bytes.substr(0, 5) == "scion", "the bag's UUID is the one it was");
	CHECK(call(103, {}, 1).scalar == 0 && call(102).rc == 0 && call(103, {}, 1).scalar == 1, "the first unlock was posted");
	CHECK(call(30, { 0 }, 0, std::string("\x31\x09\x30\x07\x0c\x02gp\x02\x01\x3c", 11)).rc == 0, "a grace period");
	Answer config = call(31, { 0 }, 0, "", 256);
	CHECK(der(config.bytes, "gp") == 60 && der(config.bytes, "mua") == 10 && der(config.bytes, "bd") == 0, "the configuration");

	/* the configuration's 32 KB buffer arrives as a descriptor, which has to be wired */
	IOMemoryDescriptor big;
	uint64_t handle = 0;
	IOExternalMethodArguments a = {};
	a.scalarInput = &handle;
	a.scalarInputCount = 1;
	a.structureOutputDescriptor = &big;
	CHECK(client->externalMethod(31, &a, nullptr, nullptr, nullptr) == 0 && big.bytes[0] == 0x31 && big.wired == 0 &&
	    a.structureOutputDescriptorSize == config.bytes.size(), "into a descriptor");

	CHECK(call(3, { 0 }, 0, "", 4096).rc == kIOReturnUnsupported, "no bag to save");
	CHECK(change("", "1234").rc == kIOReturnUnsupported, "a passcode cannot be set (%x)", (unsigned)change("", "1234").rc);
	CHECK(call(135, { 0, 0 }, 0, "", 4096).rc == kIOReturnUnsupported && call(57).rc == kIOReturnUnsupported, "what needs more");
	CHECK(call(2, { 0, 0, 0, 0, 0, 0, 0 }, 1).rc == kIOReturnUnsupported, "bags are not made");
	CHECK(messages.empty() && shared->writes == writes, "nothing is told and nothing is written");
}

static const std::string kOldBlob = std::string("S9AKSW01") + kKey;

static void
wrapping()
{
	Boot plain, off, none;
	off.wrap = 0;
	none.number = false;

	BOOT(plain, {
		Answer w = wrap(9);
		CHECK(w.rc == 0 && w.scalar == 9 && w.bytes.size() == 40, "the class comes back");
		CHECK(w.bytes.find("kkkk") == std::string::npos && w.bytes.compare(0, 8, "S9AKSW01") != 0, "not in clear");
		CHECK(unwrap(9, w.bytes).bytes == kKey, "and opens");
		keep(0, w.bytes);
		w.bytes[20] ^= 1;
		CHECK(unwrap(9, w.bytes).rc != 0, "a changed blob does not");
		CHECK(unwrap(9, kOldBlob).bytes == kKey, "a key of before the component");
		CHECK(unwrap(9, "S9AKSW01").rc != 0 && unwrap(9, "").rc != 0 && unwrap(9, std::string(400, 'x')).rc != 0, "sizes");
		CHECK(call(10, { 0, 9 }, 1, std::string(257, 'x'), 512).rc != 0 && call(10, { 0, 9 }, 1, "", 512).rc != 0, "sizes");
	});
	BOOT(plain, { CHECK(unwrap(9, kept(0)).bytes == kKey, "the same key at the next boot"); });
	BOOT(off, {
		CHECK(wrap(9).bytes == kOldBlob && unwrap(9, kOldBlob).bytes == kKey, "aks=0 wraps as before");
		CHECK(unwrap(9, kept(0)).bytes == kKey, "and still opens the others");
		CHECK(call(43, { 0 }, 0, "x", 512).rc == kIOReturnUnsupported, "no reference keys");
		no_passcode_contract();
	});
	none.keybag = 1;
	BOOT(none, {
		CHECK(wrap(9).bytes == kOldBlob && unwrap(9, kOldBlob).bytes == kKey, "a board without a number");
		CHECK(unwrap(9, kept(0)).rc == kIOReturnNotPermitted, "says locked: at an error securityd deletes the item");
		CHECK(call(43, { 0 }, 0, "x", 512).rc == kIOReturnUnsupported, "and has no key for this");
		no_passcode_contract();         /* a keybag is refused too: it would be tied to nothing */
	});
}

/*
 * The keychain of a phone that ran the kernel before the component (up to 0c97181): it kept no keybag file, only keys, each
 * as "S9AKSW01" and the key of up to 128 bytes, under any class and handle. All have to open, whatever the arguments are.
 */
static void
old_keys_open()
{
	for (uint64_t handle : { 0ull, 1ull, 501ull, (unsigned long long)-1, (unsigned long long)-6, 0xfffffffaull }) {
		for (uint64_t pclass = 0; pclass < 32; pclass++) {
			for (size_t n : { 1u, 16u, 32u, 40u, 64u, 72u, 127u, 128u }) {
				std::string key;
				for (size_t i = 0; i < n; i++) {
					key += (char)(i * 13 + n + pclass);
				}
				CHECK(call(11, { handle, pclass }, 0, "S9AKSW01" + key, 512).bytes == key, "class %u, %zu bytes", (unsigned)pclass, n);
			}
		}
	}
}

static void
old_keychain()
{
	Boot off, none;
	off.wrap = 0;
	none.number = false;

	blank();
	for (const Boot &b : { Boot(), off, none, keybag() }) {
		BOOT(b, { old_keys_open(); });
	}
	BOOT(keybag(), {
		CHECK(change("", "1234", 4).rc == 0, "a passcode is set over it");
		old_keys_open();
		keep(4, wrap(9).bytes);
	});
	BOOT(keybag(), {
		CHECK(unlock("1234") == 0, "and at the next boot");
		old_keys_open();
		CHECK(unwrap(9, kept(4)).bytes == kKey, "with a key of the bag");
	});
	/* one boot without the argument, or without the number: the bag's keys are out of reach, not lost */
	BOOT(Boot(), { CHECK(unwrap(9, kept(4)).rc == kIOReturnNotPermitted, "no keybag at this boot"); });
	none.keybag = 1;
	BOOT(none, { CHECK(unwrap(9, kept(4)).rc == kIOReturnNotPermitted, "no number at this boot"); });
	BOOT(keybag(), { CHECK(unlock("1234") == 0 && unwrap(9, kept(4)).bytes == kKey, "back"); });
	blank();
}

static const IOReturn kWrong = (IOReturn)0xe00002ceu, kWait = (IOReturn)0xe007c008u;

static void
passcode()
{
	blank();
	BOOT(keybag(), {
		CHECK(call(7, { 0 }, 1).scalar == 6 && state("sls") == 3, "no passcode yet");
		keep(1, wrap(6).bytes);
		Answer a = change("", "1234", 4);
		CHECK(a.rc == 0 && a.scalar == 1, "a new bag's handle");
		CHECK(call(3, { 1 }, 0, "", 4096).bytes.substr(0, 8) == "SCIONBAG", "what keybagd saves");
		CHECK(call(5, { 1, 0, 0, 0, 0 }).rc == 0 && call(105, { 0, 0, 0, 0 }).rc == 0 && call(14, {}, 1).scalar == 1, "adopted");
		CHECK(state("ss") == 4 && state("sls") == 0, "set and unlocked");
		Answer in_a = wrap(6);
		Answer in_c = wrap(8);
		keep(2, in_a.bytes);
		keep(3, in_c.bytes);
		CHECK(in_a.bytes.compare(0, 4, "UXKW") == 0, "a class key wraps it");
		CHECK(messages.empty(), "nothing changed for the clients");
		CHECK(call(8, { 0 }).rc == 0 && is_locked(), "locks");
		CHECK(messages == std::vector<uint32_t>({ 0xe3ffd00d }), "and says so once");
		CHECK(call(32, { 0 }).rc == 0 && messages.size() == 1, "locked twice");
		CHECK(unwrap(6, in_a.bytes).rc == kIOReturnNotPermitted && unwrap(8, in_c.bytes).bytes == kKey, "classes, locked");
		CHECK(call(100, { 0, 0 }).rc == kIOReturnNotPermitted, "no assertion keeps what is gone");
		CHECK(unlock("") == kIOReturnNotPermitted && unlock("1235") == kWrong && is_locked() && state("sfa") == 1, "wrong");
		CHECK(verify("9999") == kWrong && state("sfa") == 2 && verify("1234") == 0 && is_locked(), "verify opens nothing");
		CHECK(unlock("1234") == 0 && !is_locked() && state("sfa") == 0 && messages.size() == 3, "right (%zu)", messages.size());
		CHECK(messages[1] == 0xe3ffd00d && messages[2] == 0xe3ffd00f, "first unlock");
		CHECK(unwrap(6, in_a.bytes).bytes == kKey && unwrap(6, kept(1)).bytes == kKey, "and the keys are back");
		CHECK(change("0000", "5678").rc == kWrong && change("1234", "5678").rc == 0, "a change needs the old one");
		CHECK(unlock(std::string(300, '1')) == kIOReturnBadArgument, "too long");
	});
	BOOT(keybag(), {
		CHECK(is_locked() && call(7, { 0 }, 1).scalar == 1, "a restart locks, and nothing was unlocked since");
		CHECK(unwrap(6, kept(2)).rc != 0 && unwrap(8, kept(3)).rc != 0 && wrap(6).rc != 0, "no key before the first unlock");
		CHECK(unlock("1234") == kWrong && unlock("5678") == 0, "the new passcode");
		CHECK(messages == std::vector<uint32_t>({ 0xe3ffd00d, 0xe3ffd00f }), "told");
		CHECK(unwrap(6, kept(2)).bytes == kKey && unwrap(8, kept(3)).bytes == kKey, "keys wrapped under the old one");
		CHECK(change("5678", "").rc == 0 && state("ss") == 6 && state("sls") == 3, "removed");
		CHECK(call(8, { 0 }).rc == 0 && state("sls") == 3, "nothing locks");
		CHECK(unwrap(6, kept(2)).bytes == kKey, "keys stay readable");
	});
	BOOT(keybag(), { CHECK(state("sls") == 3 && unwrap(6, kept(2)).bytes == kKey, "still, after a restart"); });
}

static void
waits()
{
	Boot later = keybag();
	blank();
	later.uptime = 500000;                  /* a phone that was up for days */
	BOOT(later, {
		CHECK(change("", "1234").rc == 0 && call(8, { 0 }).rc == 0, "set");
		for (int i = 0; i < 4; i++) {
			CHECK(unlock("0") == kWrong && state("sb") == 0, "attempt %d", i);
		}
		CHECK(unlock("0") == kWait && state("sfa") == 5 && state("sb") == 60, "the fifth");
		boot.uptime += 59;
		CHECK(unlock("1234") == kWait && state("sb") == 1 && state("sfa") == 5, "refused and not counted");
	});
	BOOT(keybag(), {
		CHECK(state("sb") == 60 && state("sfa") == 5 && unlock("1234") == kWait, "a restart waits it again (%lld)", (long long)state("sb"));
		boot.uptime += 60;
		CHECK(state("sb") == 0 && unlock("0") == kWait && state("sb") == 300, "the sixth");
	});
	BOOT(keybag(), {
		CHECK(state("sb") == 300, "the longer one");
		boot.uptime += 300;
		CHECK(unlock("1234") == 0 && state("sfa") == 0, "and then opens");
	});
	BOOT(keybag(), { CHECK(state("sb") == 0 && unlock("1234") == 0, "no wait is left"); });
}

/* `act` with the power lost at every kind of place in its n-th write; `after` at the next boot, told whether that write was whole */
static void
cut_short(const char *what, int writes, const std::function<void()> &act, const std::function<void(int, bool)> &after)
{
	uint8_t before[2 * kSlot];
	memcpy(before, shared->flash, sizeof(before));
	for (int n = 0; n < writes; n++) {
		for (int cut : { 0, 1, 16, 48, 100, 512, 2048, 4064, 4095, 4096 }) {
			memcpy(shared->flash, before, sizeof(before));
			shared->cut = cut;
			shared->cut_after = n;
			must(run(keybag(), act), POWER_LOST, what);
			shared->cut = -1;
			must(run(keybag(), [&]() { after(n, cut == 4096); }), 0, what);
		}
	}
	memcpy(shared->flash, before, sizeof(before));
}

static void
torn_writes()
{
	blank();
	/* the first passcode: write 0 makes the bag, 1 sets the passcode, 2 covers what 0 wrote */
	cut_short("set", 3, []() { change("", "1234"); }, [](int n, bool whole) {
		bool set = n == 2 || (n == 1 && whole);
		CHECK(state("sls") == (set ? 1 : 3), "write %d whole %d", n, whole);
		CHECK(!set || unlock("1234") == 0, "the passcode");
		CHECK(set || change("", "2345").rc == 0, "can be set again");
	});
	for (int round = 0; round < 2; round++) {       /* so that each of the two slots is the one being written */
		blank();
		BOOT(keybag(), {
			CHECK(change("", "0000").rc == 0, "set");
			CHECK(change("0000", "1234").rc == 0, "changed");
			CHECK(round == 0 || (change("1234", "").rc == 0 && change("", "1234").rc == 0), "three records more");
			keep(4, wrap(6).bytes);
		});
		cut_short("change", 2, []() { unlock("1234"); change("1234", "5678"); }, [](int n, bool whole) {
			whole |= n == 1;        /* the second write covers the record of the old passcode */
			CHECK(is_locked() && unlock(whole ? "1234" : "5678") == kWrong, "whole %d", whole);
			CHECK(unlock(whole ? "5678" : "1234") == 0, "whole %d", whole);
			CHECK(unwrap(6, kept(4)).bytes == kKey, "its keys");
		});
		cut_short("a wrong passcode", 1, []() { unlock("0"); }, [](int, bool whole) {
			CHECK(is_locked() && state("sfa") == whole && unlock("1234") == 0, "whole %d", whole);
			CHECK(unwrap(6, kept(4)).bytes == kKey, "its keys");
		});
		cut_short("remove", 1, []() { unlock("1234"); change("1234", ""); }, [](int, bool whole) {
			CHECK(state("sls") == (whole ? 3 : 1) && unlock("1234") == 0, "whole %d", whole);
			CHECK(unwrap(6, kept(4)).bytes == kKey, "its keys");
		});
	}
	/* damage to one slot at rest: the other is taken, and asks for the same passcode; to both: shut, not open */
	for (size_t at : { (size_t)0, (size_t)81, (size_t)4090 }) {
		uint8_t before[2 * kSlot];
		memcpy(before, shared->flash, sizeof(before));
		for (int slot = 0; slot < 2; slot++) {
			memcpy(shared->flash, before, sizeof(before));
			shared->flash[slot * kSlot + at] ^= 0x20;
			BOOT(keybag(), { CHECK(is_locked() && unlock("0000") == kWrong && unlock("1234") == 0, "one slot"); });
		}
		memcpy(shared->flash, before, sizeof(before));
		shared->flash[at] ^= 0x20;
		shared->flash[kSlot + at] ^= 0x20;
		BOOT(keybag(), {
			CHECK(is_locked() && unlock("1234") == kIOReturnNotPermitted && unlock("") == kIOReturnNotPermitted, "both slots");
			CHECK(change("", "1").rc == kIOReturnNotPermitted && verify("1234") != 0 && call(8, { 0 }).rc != 0 && wrap(6).rc == kIOReturnNotPermitted, "stays shut");
		});
		memcpy(shared->flash, before, sizeof(before));
	}
}

/*
 * A second back end, of the reserved type: its secret is not in what the key store has, as a trusted environment's would
 * not be. `phone` is that secret, `answers` what it returns instead of an answer.
 */
static uint8_t phone = 1;
static int32_t answers = SWEET_AKS_BIND_OK;
static unsigned guesses;
static int32_t
other_prepare(uint8_t id[SWEET_AKS_BIND_ID_BYTES])
{
	memset(id, 0xc5, SWEET_AKS_BIND_ID_BYTES);
	return answers;
}
static int32_t
other_tangle(const uint8_t id[SWEET_AKS_BIND_ID_BYTES], const uint8_t in[32], uint8_t out[32])
{
	guesses++;
	for (int i = 0; i < 32; i++) {
		out[i] = (uint8_t)(in[i] * 5 + phone + i);
	}
	return id[3] != 0xc5 ? SWEET_AKS_BIND_FAILED : answers;
}
static const struct sweet_aks_binding other = { SWEET_AKS_BIND_KEYMINT, 1, other_prepare, other_tangle };
static const struct sweet_aks_binding later = { SWEET_AKS_BIND_KEYMINT, 2, other_prepare, other_tangle };

static uint32_t
bound_to(int slot)
{
	unixnu::aks_keybag::SlotImage record;
	return record.decode(shared->flash + slot * kSlot) ? record.bind.type << 8 | record.bind.version : 0;
}

/* the bag stays shut, whatever is asked of it, and as it was */
static void
stays_shut()
{
	uint8_t before[2 * kSlot];
	memcpy(before, shared->flash, sizeof(before));
	CHECK(is_locked() && unlock("1234") == kIOReturnNotPermitted && unlock("") == kIOReturnNotPermitted, "opens nothing");
	CHECK(change("1234", "1").rc != 0 && change("", "1").rc != 0 && verify("1234") != 0 && wrap(6).rc != 0, "makes nothing");
	CHECK(unwrap(6, kept(5)).rc == kIOReturnNotPermitted, "and calls no key lost: securityd would drop its item");
	CHECK(memcmp(before, shared->flash, sizeof(before)) == 0, "nothing is written");
}

static void
binding()
{
	Boot with_other = keybag();
	Boot with_later = keybag();
	with_other.driver = &other;
	with_later.driver = &later;
	blank();
	BOOT(keybag(), {
		CHECK(change("", "1234").rc == 0, "set");
		keep(5, wrap(6).bytes);
		CHECK(bound_to(0) == 0x101 && bound_to(1) == 0x101, "made in software");
	});
	uint8_t software[2 * kSlot];
	memcpy(software, shared->flash, sizeof(software));

	/* a kernel that has the second one opens the bag of the first, and moves it when the passcode is changed */
	BOOT(with_other, {
		CHECK(unlock("1234") == 0 && guesses == 0 && bound_to(0) == 0x101, "still software");
		CHECK(change("1234", "5678").rc == 0 && guesses == 1, "changed");
		CHECK(bound_to(0) == 0x201 && bound_to(1) == 0x201, "and no record of the first is left");
		CHECK(unwrap(6, kept(5)).bytes == kKey, "its keys");
	});
	uint8_t moved[2 * kSlot];
	memcpy(moved, shared->flash, sizeof(moved));

	/* a kernel without it, or with another version: shut and not misread, until it is there */
	BOOT(keybag(), { stays_shut(); });
	BOOT(with_later, {
		stays_shut();
		sweet_aks_register_binding(&other);
		IOUserClient *next = nullptr;
		CHECK(native_keyevents_allocate()->newUserClient(nullptr, nullptr, 0, &next) == 0 && call(0).rc == 0, "a client opens");
		CHECK(unlock("1234") == kWrong && unlock("5678") == 0 && unwrap(6, kept(5)).bytes == kKey, "the driver came later");
	});

	/* the records themselves: a software bag called the other's, and the other's called software: neither opens */
	for (int to_other = 0; to_other < 2; to_other++) {
		for (int slot = 0; slot < 2; slot++) {
			unixnu::aks_keybag::SlotImage record;
			CHECK(record.decode((to_other ? software : moved) + slot * kSlot), "a record");
			record.bind.type = to_other ? SWEET_AKS_BIND_KEYMINT : SWEET_AKS_BIND_SOFTWARE;
			record.encode(shared->flash + slot * kSlot);
		}
		BOOT(with_other, {
			CHECK(unlock("1234") != 0 && unlock("5678") != 0 && is_locked(), "relabelled");
		});
	}

	/* the bag on another phone; a back end that does not answer; one that refuses a guess for now */
	memcpy(shared->flash, moved, sizeof(moved));
	BOOT(with_other, {
		phone = 2;
		CHECK(unlock("5678") == kWrong, "another phone");
		phone = 1;
		answers = SWEET_AKS_BIND_FAILED;
		CHECK(unlock("5678") == SWEET_AKS_BIND_FAILED && verify("5678") == SWEET_AKS_BIND_FAILED, "no answer");
		CHECK(change("5678", "1").rc == SWEET_AKS_BIND_FAILED && is_locked(), "no answer");
		answers = SWEET_AKS_BIND_WAIT;
		CHECK(unlock("0") == kWait, "not now");
		answers = 12345;
		CHECK(unlock("5678") == SWEET_AKS_BIND_FAILED, "an answer nobody knows");
		CHECK(state("sfa") == 1, "none of them is a wrong passcode");
		answers = SWEET_AKS_BIND_OK;
		CHECK(unlock("5678") == 0 && change("5678", "").rc == 0 && bound_to(0) + bound_to(1) >= 0x201, "and it opens; removed");
	});
	/* a bag without a passcode is bound too: without the back end it is shut, not empty */
	BOOT(keybag(), { stays_shut(); });
	BOOT(with_other, {
		CHECK(state("sls") == 3 && unwrap(6, kept(5)).bytes == kKey, "with it, it opens by itself");
	});
	/* back to software: the reset, which needs no back end */
	BOOT(keybag(1), { CHECK(state("sls") == 3, "reset"); });
	BOOT(keybag(), { CHECK(change("", "1234").rc == 0 && bound_to(0) == 0x101 && bound_to(1) == 0x101, "software again"); });

	/* a first passcode while the back end does not answer: refused, and nothing is left behind */
	blank();
	BOOT(with_other, {
		answers = SWEET_AKS_BIND_FAILED;
		CHECK(change("", "1234").rc != 0 && state("sls") == 3, "refused");
	});
	BOOT(keybag(), { CHECK(state("sls") == 3 && change("", "1234").rc == 0, "as new"); });
}

static void
reset()
{
	auto open_and_new = []() {
		CHECK(state("ss") == 6 && state("sls") == 3 && state("sb") == 0 && unlock("") == 0, "open, no passcode");
		CHECK(unwrap(9, kOldBlob).bytes == kKey && unwrap(6, kept(1)).bytes == kKey, "what a passcode never wrapped");
		CHECK(change("", "4321").rc == 0 && call(8, { 0 }).rc == 0 && unlock("4321") == 0, "and one can be set");
	};
	for (int kind = 0; kind < 3; kind++) {
		blank();
		BOOT(keybag(), {
			CHECK(change("", "1234").rc == 0 && call(8, { 0 }).rc == 0, "set");
			for (int i = 0; kind == 1 && i < 5; i++) {
				(void)unlock("0");
			}
		});
		if (kind == 2) {
			memset(shared->flash, 0x5a, sizeof(shared->flash));
		}
		BOOT(keybag(), { CHECK(is_locked() && unlock("0") != 0, "shut, kind %d", kind); });
		BOOT(keybag(1), {
			CHECK(state("sls") == 3, "the boot with passcode-reset=1 is open already, kind %d", kind);
		});
		BOOT(keybag(), { open_and_new(); });

		/* the reset itself cut short, then asked again */
		blank();
		BOOT(keybag(), { CHECK(change("", "1234").rc == 0, "set"); });
		for (int n = 0; n < 2; n++) {
			shared->cut = 700;
			shared->cut_after = n;
			must(run(keybag(1), []() {}), POWER_LOST, "a reset cut short");
			shared->cut = -1;
			BOOT(keybag(1), { CHECK(state("sls") == 3, "again"); });
			BOOT(keybag(), { open_and_new(); });
		}
	}
	/* without aks-keybag=1 a passcode in the file does nothing: the phone is one without a passcode */
	BOOT(keybag(), { CHECK(is_locked(), "a passcode is set"); });
	BOOT(Boot(), { no_passcode_contract(); });
}

int
main()
{
	shared = (Shared *)mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset((void *)shared, 0, sizeof(*shared));
	shared->cut = -1;
	BOOT(Boot(), { no_passcode_contract(); });
	wrapping();
	old_keychain();
	passcode();
	waits();
	torn_writes();
	binding();
	reset();
	printf("PASS: the key store with Scion's answers: %u checks (no passcode, wrapping, passcode, waits, writes cut short, binding, reset)\n", shared->checks);
	return 0;
}
