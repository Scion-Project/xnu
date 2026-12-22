#!/usr/bin/env python3
"""Host verification for AppleKeyStoreState crypto, keybag, file safeguards, and passcode policy."""
from pathlib import Path
import hashlib
import hmac
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent


def write_iokit_stubs(work: Path) -> None:
    (work / "IOKit").mkdir(exist_ok=True)
    (work / "IOKit/IOService.h").write_text(r'''
#pragma once
#include <cstdint>
#include <cstddef>
using UInt32 = uint32_t;
using task_t = void *;
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNotReady = -7;
constexpr IOReturn kIOReturnBadArgument = -8;
constexpr IOReturn kIOReturnNoSpace = -9;
constexpr IOReturn kIOReturnNoMemory = -10;
constexpr IOReturn kIOReturnError = -11;
constexpr IOReturn kIOReturnVMError = -12;
class OSDictionary {};
class OSObject { public: virtual ~OSObject() = default; void release() { delete this; } };
class IOMemoryDescriptor {
public:
    uint8_t bytes[4096]; size_t length = 4096;
    size_t getLength() const { return length; }
    IOReturn prepare() { return kIOReturnSuccess; }
    IOReturn complete() { return kIOReturnSuccess; }
    size_t writeBytes(size_t offset, const void *p, size_t n) {
        for (size_t i = 0; i < n; ++i) bytes[offset + i] = static_cast<const uint8_t *>(p)[i];
        return n;
    }
};
class IOService : public OSObject {
public:
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    void setName(const char *) {}
    bool setProperty(const char *, bool) { return true; }
    void registerService() {}
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, class IOUserClient **) { return kIOReturnError; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, class IOUserClient **) { return kIOReturnError; }
};
#define OSDeclareDefaultStructors(c) public: virtual ~c() override = default;
#define OSDefineMetaClassAndStructors(c, b)
''')
    (work / "IOKit/IOUserClient.h").write_text(r'''
#pragma once
#include "IOService.h"
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
    uint64_t *scalarInput = nullptr; uint32_t scalarInputCount = 0;
    uint64_t *scalarOutput = nullptr; uint32_t scalarOutputCount = 0;
    void *structureOutput = nullptr; uint32_t structureOutputSize = 0;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr; uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr; uint32_t structureInputSize = 0;
};
class IOUserClient : public IOService {
public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    void terminate() {}
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) { return kIOReturnError; }
};
''')


def expected_pbkdf2_hex(pw: bytes, salt: bytes, iters: int, dklen: int = 32) -> str:
    return hashlib.pbkdf2_hmac("sha256", pw, salt, iters, dklen=dklen).hex()


def expected_blake2b_hex(msg: bytes, digest_size: int = 64) -> str:
    return hashlib.blake2b(msg, digest_size=digest_size).hexdigest()


def expected_hmac_hex(key: bytes, msg: bytes) -> str:
    return hmac.new(key, msg, hashlib.sha256).hexdigest()


def main() -> None:
    pbkdf2_vec = expected_pbkdf2_hex(b"passwordPASSWORDpassword", b"saltSALTsaltSALTsaltSALTsaltSALTsalt", 4096, 32)
    b2b_empty = expected_blake2b_hex(b"", 64)
    b2b_abc = expected_blake2b_hex(b"abc", 64)
    hmac_vec = expected_hmac_hex(b"Jefe", b"what do ya want for nothing?")

    with tempfile.TemporaryDirectory() as td:
        work = Path(td)
        write_iokit_stubs(work)

        (work / "test_vectors_and_engine.cpp").write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"
#include "NativeKeyStoreKeybagFile.h"
#include "NativeKeyStorePasscodePolicy.h"

namespace crypto = unixnu::aks_crypto;
namespace kb = unixnu::aks_keybag;
namespace kbf = unixnu::aks_keybag_file;
namespace pol = unixnu::aks_policy;

static std::string toHex(const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(d[p[i] >> 4]);
        s.push_back(d[p[i] & 0xf]);
    }
    return s;
}

static std::vector<uint8_t> fromHex(const char *hex) {
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
        assert(false);
        return 0;
    };
    std::vector<uint8_t> out;
    size_t len = strlen(hex);
    assert((len % 2) == 0);
    for (size_t i = 0; i < len; i += 2) {
        out.push_back(static_cast<uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
}

static void testCryptoVectors() {
    // SHA-256 ("abc")
    uint8_t dig[32];
    crypto::sha256(reinterpret_cast<const uint8_t *>("abc"), 3, dig);
    assert(toHex(dig, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // HMAC-SHA-256 RFC 4231 test case 2
    crypto::hmacSha256(reinterpret_cast<const uint8_t *>("Jefe"), 4,
                       reinterpret_cast<const uint8_t *>("what do ya want for nothing?"), 28, dig);
    assert(toHex(dig, 32) == "EXPECTED_HMAC");

    // PBKDF2-HMAC-SHA-256 (4096 iterations)
    assert(crypto::pbkdf2HmacSha256(
        reinterpret_cast<const uint8_t *>("passwordPASSWORDpassword"), 24,
        reinterpret_cast<const uint8_t *>("saltSALTsaltSALTsaltSALTsaltSALTsalt"), 36,
        4096, dig, 32));
    assert(toHex(dig, 32) == "EXPECTED_PBKDF2");

    // FIPS 197 Appendix C.3 AES-256
    auto aesKey = fromHex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    auto aesPt  = fromHex("00112233445566778899aabbccddeeff");
    auto aesExp = fromHex("8ea2b7ca516745bfeafc49904b496089");
    uint8_t aesCt[16], aesDec[16];
    crypto::Aes256 aes(aesKey.data());
    aes.encryptBlock(aesPt.data(), aesCt);
    assert(memcmp(aesCt, aesExp.data(), 16) == 0);
    aes.decryptBlock(aesCt, aesDec);
    assert(memcmp(aesDec, aesPt.data(), 16) == 0);

    // RFC 3394 Section 4.6 (256-bit KEK, 256-bit key)
    auto kek = fromHex("000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F");
    auto kwPt = fromHex("00112233445566778899AABBCCDDEEFF000102030405060708090A0B0C0D0E0F");
    auto kwExp = fromHex("28C9F404C4B810F4CBCCB35CFB87F8263F5786E2D80ED326CBC7F0E71A99F43BFB988B9B7A02DD21");
    uint8_t kwOut[40], kwDec[32];
    assert(crypto::aes256KeyWrap(kek.data(), kwPt.data(), 32, kwOut));
    assert(memcmp(kwOut, kwExp.data(), 40) == 0);
    assert(crypto::aes256KeyUnwrap(kek.data(), kwOut, 40, kwDec));
    assert(memcmp(kwDec, kwPt.data(), 32) == 0);
    // Tampered wrap must fail and wipe output.
    kwOut[10] ^= 0x01;
    memset(kwDec, 0xaa, sizeof kwDec);
    assert(!crypto::aes256KeyUnwrap(kek.data(), kwOut, 40, kwDec));
    for (uint8_t b : kwDec) assert(b == 0);

    // BLAKE2b-512 (RFC 7693)
    uint8_t b2[64];
    crypto::blake2b(nullptr, 0, b2, 64);
    assert(toHex(b2, 64) == "EXPECTED_B2B_EMPTY");
    crypto::blake2b(reinterpret_cast<const uint8_t *>("abc"), 3, b2, 64);
    assert(toHex(b2, 64) == "EXPECTED_B2B_ABC");

    // Single-lane (p=1) Argon2id v1.3 cross-checked against OpenSSL 4.1.0 (t=3, m=32 KiB, out=32 B)
    // Note: RFC 9106 Section 5.3 uses p=4 (tag 0d640df5...); this engine targets single-lane p=1.
    uint8_t a2Pw[32], a2Salt[16], a2Sec[8], a2Ad[12], a2Out[32];
    memset(a2Pw, 0x01, sizeof a2Pw);
    memset(a2Salt, 0x02, sizeof a2Salt);
    memset(a2Sec, 0x03, sizeof a2Sec);
    memset(a2Ad, 0x04, sizeof a2Ad);
    size_t scratchSz = crypto::argon2idScratchBytes(32);
    std::vector<uint8_t> scratch(scratchSz);
    assert(crypto::argon2id(a2Pw, sizeof a2Pw, a2Salt, sizeof a2Salt,
                            3, 32, scratch.data(), scratch.size(),
                            a2Out, sizeof a2Out,
                            a2Sec, sizeof a2Sec, a2Ad, sizeof a2Ad));
    assert(toHex(a2Out, 32) == "3c944a05c2fc9c7e9432e506c83e0a5e950a872e8d1e378ac99a8e4de6bbaba5");
}

struct MockEnv {
    uint8_t slots[2][kb::kSlotSize] = {};
    uint64_t now = 1000;
    uint64_t rngCounter = 1;
    bool failWrites = false;
    uint32_t writes = 0;
    uint8_t devId[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
};

static bool mockRng(void *ctx, uint8_t *dst, size_t len) {
    auto *e = static_cast<MockEnv *>(ctx);
    for (size_t off = 0; off < len; off += 32) {
        uint8_t in[16];
        crypto::storeLe64(in, ++e->rngCounter);
        crypto::storeLe64(in + 8, e->now);
        uint8_t d[32];
        crypto::sha256(in, sizeof in, d);
        size_t take = (len - off < 32) ? (len - off) : 32;
        memcpy(dst + off, d, take);
    }
    return true;
}
static bool mockDevKey(void *ctx, uint8_t out[32]) {
    auto *e = static_cast<MockEnv *>(ctx);
    crypto::sha256(e->devId, sizeof e->devId, out);
    return true;
}
static uint64_t mockNow(void *ctx) { return static_cast<MockEnv *>(ctx)->now; }
static void *mockAlloc(void *, size_t n) { return calloc(1, n); }
static void mockFree(void *, void *p, size_t n) {
    crypto::wipeMemory(p, n);
    free(p);
}
static bool mockWrite(void *ctx, uint32_t idx, const uint8_t data[kb::kSlotSize]) {
    auto *e = static_cast<MockEnv *>(ctx);
    if (e->failWrites || idx > 1) return false;
    memcpy(e->slots[idx], data, kb::kSlotSize);
    ++e->writes;
    return true;
}

static kb::KeybagCallbacks makeCb(MockEnv &e) {
    kb::KeybagCallbacks cb;
    cb.ctx = &e;
    cb.randomBytes = mockRng;
    cb.deviceKey = mockDevKey;
    cb.nowSeconds = mockNow;
    cb.allocScratch = mockAlloc;
    cb.freeScratch = mockFree;
    cb.writeSlot = mockWrite;
    return cb;
}

static void testKeybagLifecycle() {
    MockEnv env;
    auto cb = makeCb(env);
    kb::KeybagEngine engine;

    // 1. Fresh empty slots -> passwordless (sls=3, ss=6)
    assert(engine.loadFromSlots(env.slots[0], env.slots[1], cb) == kb::kStatusSuccess);
    assert(!engine.hasPasscode() && !engine.isLocked());
    assert(engine.lockState() == kb::kLockDisabled);
    assert(engine.stateFlags() == (kb::kStateNoPasscode | kb::kStateUnlockedSinceBoot));

    // 2. Initialize passwordless keybag -> wrap/unwrap A/B/C/D work, Class P returns NotFound
    assert(engine.initPasswordless(cb) == kb::kStatusSuccess);
    const uint8_t sampleKey[32] = {0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t blobA[kb::kWrapMaxBlobBytes], blobC[kb::kWrapMaxBlobBytes], blobP[kb::kWrapMaxBlobBytes];
    uint8_t plainOut[kb::kWrapMaxPlainBytes];
    size_t lenA = 0, lenC = 0, lenP = 0, pLen = 0;

    assert(engine.wrapKey(kb::kKeyClassA, sampleKey, sizeof sampleKey, blobA, sizeof blobA, lenA) == kb::kStatusSuccess);
    assert(engine.wrapKey(kb::kKeyClassC, sampleKey, sizeof sampleKey, blobC, sizeof blobC, lenC) == kb::kStatusSuccess);
    assert(engine.wrapKey(kb::kKeyClassAkpu, sampleKey, sizeof sampleKey, blobP, sizeof blobP, lenP) == kb::kStatusNotFound);

    // 3. Enable passcode with Argon2id (small 32 KiB x 2 passes for fast unit test)
    const uint8_t pw1[] = "s3cr3t-pass";
    uint8_t salt1[kb::kSaltBytes];
    mockRng(&env, salt1, sizeof salt1);
    kb::KdfParams a2Params{kb::kKdfArgon2id, 2, 32, 0};
    kb::PreparedKey prep1;
    assert(kb::KeybagEngine::derivePasscodeKey(cb, pw1, sizeof pw1 - 1, salt1, a2Params, prep1));
    assert(engine.commitPasscodeChange(nullptr, prep1, cb) == kb::kStatusSuccess);
    assert(engine.hasPasscode() && !engine.isLocked() && engine.lockState() == kb::kLockUnlocked);
    assert(engine.wrapKey(kb::kKeyClassAkpu, sampleKey, sizeof sampleKey, blobP, sizeof blobP, lenP) == kb::kStatusSuccess);

    // 4. Lock -> A, B, P blocked (0xe00002e2), C and D still readable
    assert(engine.lock() == kb::kStatusSuccess);
    assert(engine.isLocked() && engine.lockState() == kb::kLockLocked);
    assert(engine.unwrapKey(kb::kKeyClassA, blobA, lenA, plainOut, sizeof plainOut, pLen) == kb::kStatusNotPermitted);
    assert(engine.unwrapKey(kb::kKeyClassAkpu, blobP, lenP, plainOut, sizeof plainOut, pLen) == kb::kStatusNotPermitted);
    assert(engine.unwrapKey(kb::kKeyClassC, blobC, lenC, plainOut, sizeof plainOut, pLen) == kb::kStatusSuccess);
    assert(pLen == sizeof sampleKey && memcmp(plainOut, sampleKey, sizeof sampleKey) == 0);

    // 5. Wrong passcode escalation & backoff; bag wrap/unwrap NEVER returns 0xe007c008
    const uint8_t badPw[] = "wrong!";
    kb::PreparedKey badPrep;
    assert(kb::KeybagEngine::derivePasscodeKey(cb, badPw, sizeof badPw - 1, engine.activeSalt(),
                                               engine.activeKdfParams(), badPrep));
    for (uint32_t i = 1; i <= 4; ++i) {
        assert(engine.unlockWithPrepared(badPrep, cb) == kb::kStatusWrongPasscode);
        assert(engine.blockedRemainingSec(cb) == 0);
    }
    assert(engine.unlockWithPrepared(badPrep, cb) == kb::kStatusBlocked);
    assert(engine.blockedRemainingSec(cb) == 60);
    // While blocked, bag unwrap MUST return 0xe00002e2, NEVER 0xe007c008.
    int32_t unwrapRc = engine.unwrapKey(kb::kKeyClassA, blobA, lenA, plainOut, sizeof plainOut, pLen);
    assert(unwrapRc == kb::kStatusNotPermitted && unwrapRc != kb::kStatusBlocked);
    assert(engine.unlockWithPrepared(prep1, cb) == kb::kStatusBlocked);  // even right passcode blocked during backoff

    // Verify backoff table directly
    assert(kb::backoffSecondsForFailures(4) == 0);
    assert(kb::backoffSecondsForFailures(5) == 60);
    assert(kb::backoffSecondsForFailures(6) == 300);
    assert(kb::backoffSecondsForFailures(7) == 900);
    assert(kb::backoffSecondsForFailures(8) == 900);
    assert(kb::backoffSecondsForFailures(9) == 3600);

    // Advance past backoff -> right passcode unlocks & clears failure counter
    env.now += 61;
    assert(engine.unlockWithPrepared(prep1, cb) == kb::kStatusSuccess);
    assert(!engine.isLocked() && engine.failedAttempts() == 0);
    assert(engine.unwrapKey(kb::kKeyClassA, blobA, lenA, plainOut, sizeof plainOut, pLen) == kb::kStatusSuccess);
    assert(memcmp(plainOut, sampleKey, sizeof sampleKey) == 0);
    assert(engine.unwrapKey(kb::kKeyClassAkpu, blobP, lenP, plainOut, sizeof plainOut, pLen) == kb::kStatusSuccess);
    assert(memcmp(plainOut, sampleKey, sizeof sampleKey) == 0);

    // 6. Two-phase passcode change with write failure rollback
    const uint8_t pw2[] = "new-pass-42";
    uint8_t salt2[kb::kSaltBytes];
    mockRng(&env, salt2, sizeof salt2);
    kb::KdfParams pbParams{kb::kKdfPbkdf2Sha256, 0, 0, 1000};
    kb::PreparedKey prep2;
    assert(kb::KeybagEngine::derivePasscodeKey(cb, pw2, sizeof pw2 - 1, salt2, pbParams, prep2));
    env.failWrites = true;
    assert(engine.commitPasscodeChange(&prep1, prep2, cb) == kb::kStatusError);
    env.failWrites = false;
    // Old passcode still works!
    assert(engine.verifyWithPrepared(prep1, cb) == kb::kStatusSuccess);

    // Now succeed change -> existing blobs remain decryptable!
    assert(engine.commitPasscodeChange(&prep1, prep2, cb) == kb::kStatusSuccess);
    assert(engine.unwrapKey(kb::kKeyClassA, blobA, lenA, plainOut, sizeof plainOut, pLen) == kb::kStatusSuccess);
    assert(memcmp(plainOut, sampleKey, sizeof sampleKey) == 0);
    assert(engine.unwrapKey(kb::kKeyClassAkpu, blobP, lenP, plainOut, sizeof plainOut, pLen) == kb::kStatusSuccess);
    assert(memcmp(plainOut, sampleKey, sizeof sampleKey) == 0);

    // 7. Enrollment of ownership tag + reload from disk with single-slot torn write
    uint8_t ownerTag[kb::kVerifierBytes] = {0xde, 0xad, 0xbe, 0xef};
    assert(engine.enrollOwnershipTag(ownerTag, cb) == kb::kStatusSuccess);
    assert(engine.hasOwnership());

    // Corrupt slot 1 (flip a byte) -> reload must recover slot 0!
    uint8_t savedSlot0[kb::kSlotSize], savedSlot1[kb::kSlotSize];
    memcpy(savedSlot0, env.slots[0], kb::kSlotSize);
    memcpy(savedSlot1, env.slots[1], kb::kSlotSize);
    env.slots[1][200] ^= 0xff;
    kb::KeybagEngine reloaded;
    assert(reloaded.loadFromSlots(env.slots[0], env.slots[1], cb) == kb::kStatusSuccess);
    assert(reloaded.hasPasscode() && reloaded.isLocked());
    assert(reloaded.generation() > 0);

    // Dual-slot corruption -> fail closed (0xe00002e2)
    env.slots[0][200] ^= 0xff;
    kb::KeybagEngine corrupt;
    assert(corrupt.loadFromSlots(env.slots[0], env.slots[1], cb) == kb::kStatusNotPermitted);
    assert(corrupt.isCorrupted() && corrupt.isLocked());
    assert(corrupt.unwrapKey(kb::kKeyClassC, blobC, lenC, plainOut, sizeof plainOut, pLen) == kb::kStatusNotPermitted);

    // Restore intact slots and test passcode_reset=1 wipe
    memcpy(env.slots[0], savedSlot0, kb::kSlotSize);
    memcpy(env.slots[1], savedSlot1, kb::kSlotSize);
    assert(corrupt.reset(cb) == kb::kStatusSuccess);
    assert(!corrupt.isCorrupted() && !corrupt.hasPasscode() && corrupt.lockState() == kb::kLockDisabled);

    // Sync policy classification
    assert(kb::classifySyncError(0) == kb::SyncPolicy::FullOk);
    assert(kb::classifySyncError(22) == kb::SyncPolicy::FallbackFsync);
    assert(kb::classifySyncError(25) == kb::SyncPolicy::FallbackFsync);
    assert(kb::classifySyncError(45) == kb::SyncPolicy::FallbackFsync);
    assert(kb::classifySyncError(5) == kb::SyncPolicy::Error);

    // Keybag file attribute safeguard
    kbf::FileAttrs a{true, true, true, true, true, true, 0, 0100600, 1, kb::kDualSlotBytes};
    assert(kbf::validateKeybagAttrs(a, false) == 0);
    a.mode = 0100644;
    assert(kbf::validateKeybagAttrs(a, false) == 80);
    a.mode = 0100600;
    a.onExpectedDevice = false;
    assert(kbf::validateKeybagAttrs(a, false) == 18);
    a.onExpectedDevice = true;
    a.size = 0;
    assert(kbf::validateKeybagAttrs(a, false) == 96);
    assert(kbf::validateKeybagAttrs(a, true) == 0);

    // 8. PasscodePolicyEngine wired to real KeybagEngine verifier
    assert(engine.unlockWithPrepared(prep2, cb) == kb::kStatusSuccess);
    pol::PasscodePolicyEngine policy;
    struct PolCtx {
        MockEnv *env;
        kb::KeybagEngine *kb;
        kb::KeybagCallbacks cb;
    } pctx{&env, &engine, cb};
    pol::PolicyCallbacks pcb;
    pcb.ctx = &pctx;
    pcb.randomBytes = [](void *c, uint8_t *dst, size_t len) {
        return mockRng(static_cast<PolCtx *>(c)->env, dst, len);
    };
    pcb.nowSeconds = [](void *c) { return static_cast<PolCtx *>(c)->env->now; };
    pcb.hasPasscode = [](void *c) { return static_cast<PolCtx *>(c)->kb->hasPasscode(); };
    pcb.verifyPasscode = [](void *c, const uint8_t *s, size_t n) -> int32_t {
        auto *pc = static_cast<PolCtx *>(c);
        kb::PreparedKey pk;
        if (!kb::KeybagEngine::derivePasscodeKey(pc->cb, s, n, pc->kb->activeSalt(),
                                                 pc->kb->activeKdfParams(), pk)) return -1;
        return pc->kb->verifyWithPrepared(pk, pc->cb);
    };

    uint8_t h1[pol::kHandleBytes];
    assert(policy.createContext(pcb, h1, 60) == pol::kErrSuccess);
    assert(policy.rejectIfHardwareOnly(pol::CommandOp::SepControl) == pol::kErrNotSupported);
    assert(policy.rejectIfHardwareOnly(pol::CommandOp::KernelControl) == pol::kErrNotSupported);
    assert(policy.setEnv("biometry.state", pw2, 1) == pol::kErrNotSupported);
    assert(policy.setEnv("app.mode", pw2, 2) == pol::kErrSuccess);
    assert(policy.addCredential(h1, 99u, pw2, 3, pcb) == pol::kErrNotSupported);
    assert(policy.addCredential(h1, pol::kCredPassphraseEntered, badPw, sizeof badPw - 1, pcb) == pol::kErrSuccess);
    auto rFail = policy.verifyPolicy(h1, pol::RequirementKind::Passcode, pcb);
    assert(rFail.state == pol::RequirementState::NotSatisfied && rFail.status == pol::kErrAuthFailed);
    auto rBio = policy.verifyPolicy(h1, pol::RequirementKind::Biometry, pcb);
    assert(rBio.state == pol::RequirementState::NotSatisfied && rBio.status == pol::kErrNotSupported);
    assert(policy.addCredential(h1, pol::kCredPassphraseEntered, pw2, sizeof pw2 - 1, pcb) == pol::kErrSuccess);
    auto rOk = policy.verifyPolicy(h1, pol::RequirementKind::Passcode, pcb);
    assert(rOk.state == pol::RequirementState::Satisfied && rOk.status == pol::kErrSuccess);
    // Context expiry wipes secret
    env.now += 61;
    assert(!policy.containsCredential(h1, pol::kCredPassphraseEntered, pcb));
    auto st = policy.stats();
    assert(st.policiesPassed == 1 && st.policiesFailed == 2 && st.biometryRejected == 2 && st.sepRejected == 3);
}

int main() {
    testCryptoVectors();
    testKeybagLifecycle();
    puts("PASS: crypto vectors (SHA-256, HMAC, PBKDF2, AES-256 FIPS197, RFC3394, BLAKE2b, Argon2id p=1), dual-slot keybag, and passcode policy");
    return 0;
}
'''.replace("EXPECTED_HMAC", hmac_vec)
           .replace("EXPECTED_PBKDF2", pbkdf2_vec)
           .replace("EXPECTED_B2B_EMPTY", b2b_empty)
           .replace("EXPECTED_B2B_ABC", b2b_abc))

        # Integration test against real NativeKeyStoreEvents.cpp with keybag mode enabled.
        (work / "callbacks_integration.cpp").write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "NativeKeyStoreCrypto.h"

static uint8_t gDisk[2][4096];
static uint64_t gClock = 2000;
static std::mutex gKbMutex;
static const uint8_t gId[8] = {10, 20, 30, 40, 50, 60, 70, 80};

extern "C" {
const uint8_t *test_get_slot(uint32_t idx) { return gDisk[idx]; }
void native_aks_keybag_lock(void) { gKbMutex.lock(); }
void native_aks_keybag_unlock(void) { gKbMutex.unlock(); }
static bool gFailCopyin = false;
void test_set_fail_copyin(bool fail) { gFailCopyin = fail; }
int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len) {
    if (gFailCopyin || !uaddr || !dst) return 14;
    memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
    return 0;
}
void native_keyevents_open_refused(void) { assert(false); }
bool native_aks_state_enabled(void) { return true; }
uint32_t native_aks_lock_state(void) { return 3; }
int native_aks_keybag_enabled(void) { return 1; }
int native_aks_passcode_reset(void) { return 0; }
uint64_t native_aks_keybag_now_seconds(void) { return gClock; }
bool native_aks_keybag_write_slot(uint32_t idx, const uint8_t data[4096]) {
    if (idx > 1) return false;
    memcpy(gDisk[idx], data, 4096);
    return true;
}
void *native_aks_keybag_alloc_scratch(size_t bytes) { return calloc(1, bytes); }
void native_aks_keybag_free_scratch(void *ptr, size_t bytes) {
    unixnu::aks_crypto::wipeMemory(ptr, bytes);
    free(ptr);
}
void native_aks_call(uint32_t, int32_t) {}
void native_aks_opened(void) {}
size_t native_aks_device_id(uint8_t *out, size_t cap) {
    if (cap < sizeof gId) return 0;
    memcpy(out, gId, sizeof gId);
    return sizeof gId;
}
}
''')
        (work / "test_integration.cpp").write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "IOKit/IOService.h"
#include "IOKit/IOUserClient.h"
#include "NativeKeyStoreEvents.cpp"

extern "C" const uint8_t *test_get_slot(uint32_t idx);
extern "C" void test_set_fail_copyin(bool fail);

static size_t packVerifyItem(uint8_t *out, const void *item0, uint32_t len0,
                             const void *item1 = nullptr, uint32_t len1 = 0) {
    size_t pos = 0;
    auto putItem = [&](const void *p, uint32_t l) {
        out[pos++] = static_cast<uint8_t>(l & 0xff);
        out[pos++] = static_cast<uint8_t>((l >> 8) & 0xff);
        out[pos++] = static_cast<uint8_t>((l >> 16) & 0xff);
        out[pos++] = static_cast<uint8_t>((l >> 24) & 0xff);
        if (p && l) {
            memcpy(out + pos, p, l);
            pos += l;
            uint32_t pad = (-l) & 3u;
            memset(out + pos, 0, pad);
            pos += pad;
        }
    };
    putItem(item0, len0);
    putItem(item1, len1);
    return pos;
}

int main() {
    auto *dev = static_cast<AppleKeyStore *>(native_keyevents_allocate());
    assert(dev->start(nullptr));
    IOUserClient *c = nullptr;
    assert(dev->newUserClient(nullptr, nullptr, 0, nullptr, &c) == kIOReturnSuccess);

    // Load empty dual slots -> fresh passwordless keybag.
    assert(native_aks_keybag_load_slots(test_get_slot(0), test_get_slot(1)) == 0);

    // Legacy wrap before passcode set (must still unwrap after passcode is set!).
    uint64_t wIn[2] = {0, 8}, wOut[1] = {0};
    uint8_t key[32];
    for (unsigned i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(0x30 + i);
    uint8_t legacyBlob[256], kbBlob[512], plain[256];
    IOExternalMethodArguments wLeg{wIn, 2, wOut, 1, legacyBlob, sizeof legacyBlob, nullptr, 0, key, sizeof key};
    assert(c->externalMethod(10, &wLeg) == kIOReturnSuccess && wLeg.structureOutputSize == 40);

    // sel=84 (aks_fv_owners_exist, sub_op=17, 4 scalar in, 0 scalar out, optional DER SEQUENCE{OCTET STRING} out).
    uint8_t fvDer[16] = {};
    uint64_t fvIn[4] = {17, 0, 0, 0};
    IOExternalMethodArguments fv{fvIn, 4, nullptr, 0, fvDer, sizeof fvDer};
    assert(c->externalMethod(84, &fv) == (IOReturn)0xe00002f0);
    assert(fv.structureOutputSize == 5 && fvDer[0] == 0x30 && fvDer[1] == 0x03 &&
           fvDer[2] == 0x04 && fvDer[3] == 0x01 && fvDer[4] == 0x00);

    // Set passcode via PBKDF2 kernel hook -> Class C & A wrap emits 'UXKW'.
    const uint8_t pw[] = "MacOS-Pass-27";
    assert(native_aks_set_passcode_kernel(nullptr, 0, pw, sizeof pw - 1, unixnu::aks_keybag::kKdfPbkdf2Sha256) == 0);
    bool hasPw = false, locked = false; uint32_t fails = 0, blocked = 0;
    native_aks_query_keybag_state(&hasPw, &locked, &fails, &blocked);
    assert(hasPw && !locked && fails == 0 && blocked == 0);

    // Legacy blob still unwraps cleanly!
    IOExternalMethodArguments uLeg{wIn, 2, nullptr, 0, plain, sizeof plain, nullptr, 0, legacyBlob, wLeg.structureOutputSize};
    assert(c->externalMethod(11, &uLeg) == kIOReturnSuccess && uLeg.structureOutputSize == 32);
    assert(memcmp(plain, key, 32) == 0);

    // New wrap uses 'UXKW' envelope.
    uint64_t wInA[2] = {0, 6};
    IOExternalMethodArguments wKb{wInA, 2, wOut, 1, kbBlob, sizeof kbBlob, nullptr, 0, key, sizeof key};
    assert(c->externalMethod(10, &wKb) == kIOReturnSuccess);
    assert(unixnu::aks_keybag::KeybagEngine::isKeybagBlob(kbBlob, wKb.structureOutputSize));

    // Lock via sel=8 -> unwrap Class A fails (0xe00002e2), empty unlock sel=9 fails (0xe00002e2).
    uint64_t devBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-3))};
    IOExternalMethodArguments lk{devBag, 1, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(8, &lk) == kIOReturnSuccess);
    IOExternalMethodArguments uKbLocked{wInA, 2, nullptr, 0, plain, sizeof plain, nullptr, 0, kbBlob, wKb.structureOutputSize};
    assert(c->externalMethod(11, &uKbLocked) == (IOReturn)0xe00002e2);
    IOExternalMethodArguments ulEmpty{devBag, 1, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(9, &ulEmpty) == (IOReturn)0xe00002e2);

    // Unlock via sel=9 with real passcode -> Class A unwraps cleanly!
    IOExternalMethodArguments ulOk{devBag, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, sizeof pw - 1};
    assert(c->externalMethod(9, &ulOk) == kIOReturnSuccess);
    IOExternalMethodArguments uKbOk{wInA, 2, nullptr, 0, plain, sizeof plain, nullptr, 0, kbBlob, wKb.structureOutputSize};
    assert(c->externalMethod(11, &uKbOk) == kIOReturnSuccess && uKbOk.structureOutputSize == 32);
    assert(memcmp(plain, key, 32) == 0);

    // Verify passcode hook + sel=42 (macOS 27.3 ABI: 5 scalar inputs, packed user buffer in in[2]/in[3]).
    assert(native_aks_verify_passcode_kernel(pw, sizeof pw - 1) == 0);
    assert(native_aks_verify_passcode_kernel(reinterpret_cast<const uint8_t *>("nope"), 4) == (int32_t)0xe00002ce);
    uint8_t packedOk[256] = {}, packedBad[256] = {};
    size_t packedOkLen = packVerifyItem(packedOk, pw, sizeof pw - 1);
    size_t packedBadLen = packVerifyItem(packedBad, "nope", 4);
    uint64_t vpInOk[5] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0,
                          reinterpret_cast<uintptr_t>(packedOk), packedOkLen, 0};
    IOExternalMethodArguments vpOk{vpInOk, 5, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(42, &vpOk) == kIOReturnSuccess);
    uint64_t vpInBad[5] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0,
                           reinterpret_cast<uintptr_t>(packedBad), packedBadLen, 0};
    IOExternalMethodArguments vpBad{vpInBad, 5, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(42, &vpBad) == (IOReturn)0xe00002ce);
    // Malformed / copyin failure / per-user checks on sel=42.
    test_set_fail_copyin(true);
    assert(c->externalMethod(42, &vpOk) == kIOReturnBadArgument);
    test_set_fail_copyin(false);
    uint64_t vpTrunc[5] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0,
                           reinterpret_cast<uintptr_t>(packedOk), 6, 0};
    IOExternalMethodArguments vpTruncArgs{vpTrunc, 5, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(42, &vpTruncArgs) == kIOReturnBadArgument);
    uint64_t vpUserIn[5] = {static_cast<uint64_t>(static_cast<int64_t>(-501)), 0,
                            reinterpret_cast<uintptr_t>(packedOk), packedOkLen, 0};
    IOExternalMethodArguments vpUser{vpUserIn, 5, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(42, &vpUser) == (IOReturn)0xe00002f0);

    // sel=15 (aks_change_secret, macOS 27.3 ABI: 12 scalar inputs, 1 scalar output).
    const uint8_t pw2[] = "MacOS-Pass-New-27";
    uint64_t csOut[1] = {99};
    uint64_t csBadOld[12] = {0, 0, 0xff, reinterpret_cast<uintptr_t>("wrong"), 5,
                             reinterpret_cast<uintptr_t>(pw2), sizeof pw2 - 1, 0, 0, 0, 0, 0};
    IOExternalMethodArguments csBad{csBadOld, 12, csOut, 1, nullptr, 0};
    assert(c->externalMethod(15, &csBad) == (IOReturn)0xe00002ce && csBad.scalarOutputCount == 0);
    // Reject non-zero KEK length.
    uint64_t csKek[12] = {0, 0, 0xff, reinterpret_cast<uintptr_t>(pw), sizeof pw - 1,
                          reinterpret_cast<uintptr_t>(pw2), sizeof pw2 - 1, 0x1000, 32, 0, 0, 0};
    IOExternalMethodArguments csKekArgs{csKek, 12, csOut, 1, nullptr, 0};
    assert(c->externalMethod(15, &csKekArgs) == (IOReturn)0xe00002c7);
    // Real passcode change via sel=15 (Argon2id!).
    uint64_t csOk[12] = {0, 0, 0xff, reinterpret_cast<uintptr_t>(pw), sizeof pw - 1,
                         reinterpret_cast<uintptr_t>(pw2), sizeof pw2 - 1, 0, 0, 0, 0, 0};
    IOExternalMethodArguments csOkArgs{csOk, 12, csOut, 1, nullptr, 0};
    assert(c->externalMethod(15, &csOkArgs) == kIOReturnSuccess && csOkArgs.scalarOutputCount == 1 && csOut[0] == 0);
    uint8_t packedNew[256] = {};
    size_t packedNewLen = packVerifyItem(packedNew, pw2, sizeof pw2 - 1);
    uint64_t vpInNew[5] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0,
                           reinterpret_cast<uintptr_t>(packedNew), packedNewLen, 0};
    IOExternalMethodArguments vpNew{vpInNew, 5, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(42, &vpNew) == kIOReturnSuccess);
    assert(c->externalMethod(42, &vpOk) == (IOReturn)0xe00002ce);

    // Ownership enrollment via sel=84 (sub_op=16) flips sub_op=17 to success + DER 30 03 04 01 01; unknown sub-op unsupported.
    uint8_t fvGrantInBuf[8] = {0x30, 0x06, 0x04, 0x04, 1, 2, 3, 4};
    uint64_t fvGrantIn[4] = {16, 0, reinterpret_cast<uintptr_t>(fvGrantInBuf), sizeof fvGrantInBuf};
    fv.structureOutputSize = sizeof fvDer;
    IOExternalMethodArguments fvGrant{fvGrantIn, 4, nullptr, 0, fvDer, sizeof fvDer};
    assert(c->externalMethod(84, &fvGrant) == kIOReturnSuccess);
    assert(fvGrant.structureOutputSize == 5 && fvDer[0] == 0x30 && fvDer[1] == 0x03 &&
           fvDer[2] == 0x04 && fvDer[3] == 0x01 && fvDer[4] == 0x01);
    fv.structureOutputSize = sizeof fvDer;
    assert(c->externalMethod(84, &fv) == kIOReturnSuccess);
    assert(fv.structureOutputSize == 5 && fvDer[0] == 0x30 && fvDer[1] == 0x03 &&
           fvDer[2] == 0x04 && fvDer[3] == 0x01 && fvDer[4] == 0x01);
    uint64_t fvDelIn[4] = {11, 0, 0, 0};
    IOExternalMethodArguments fvDel{fvDelIn, 4, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(84, &fvDel) == kIOReturnSuccess);
    uint64_t fvBadIn[4] = {18, 0, 0, 0};
    IOExternalMethodArguments fvBad{fvBadIn, 4, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(84, &fvBad) == (IOReturn)0xe00002c7);

    // sel=3 (aks_save_bag) & sel=6 (aks_load_bag) round-trip + corrupt rejection.
    uint8_t savedBag[4096] = {};
    IOExternalMethodArguments sb{devBag, 1, nullptr, 0, savedBag, sizeof savedBag};
    assert(c->externalMethod(3, &sb) == kIOReturnSuccess && sb.structureOutputSize == 4096);
    uint64_t lbOut[1] = {99};
    IOExternalMethodArguments lb{nullptr, 0, lbOut, 1, nullptr, 0, nullptr, 0, savedBag, sizeof savedBag};
    assert(c->externalMethod(6, &lb) == kIOReturnSuccess && lbOut[0] == 0);
    savedBag[100] ^= 0x55;
    IOExternalMethodArguments lbBad{nullptr, 0, lbOut, 1, nullptr, 0, nullptr, 0, savedBag, sizeof savedBag};
    assert(c->externalMethod(6, &lbBad) == (IOReturn)0xe00002e2);

    // sel=34 (aks_stash_create) reports 1 when unlocked, 0 when locked via sel=84 sub_op=25.
    uint64_t stIn[2] = {0, 0}, stOut[1] = {99};
    IOExternalMethodArguments st{stIn, 2, stOut, 1, nullptr, 0};
    assert(c->externalMethod(34, &st) == kIOReturnSuccess && stOut[0] == 1);
    uint64_t fvLockIn[4] = {25, 0, 0, 0};
    IOExternalMethodArguments fvLock{fvLockIn, 4, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(84, &fvLock) == kIOReturnSuccess);
    assert(c->externalMethod(34, &st) == kIOReturnSuccess && stOut[0] == 0);
    // Unlock again for subsequent checks.
    IOExternalMethodArguments ulNew{devBag, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw2, sizeof pw2 - 1};
    assert(c->externalMethod(9, &ulNew) == kIOReturnSuccess);

    // sel=74 (aks_fv_new_access_token), sel=76 (aks_fv_new_verifier), sel=78 (aks_fv_get_size).
    uint8_t tokDer[128] = {};
    uint64_t tokIn[2] = {0, 0};
    IOExternalMethodArguments tokArgs{tokIn, 2, nullptr, 0, tokDer, sizeof tokDer};
    assert(c->externalMethod(74, &tokArgs) == kIOReturnSuccess);
    assert(tokArgs.structureOutputSize == 80 && tokDer[0] == 0x30 && tokDer[1] == 78 &&
           tokDer[2] == 0x04 && tokDer[3] == 68 &&
           tokDer[72] == 0x04 && tokDer[73] == 0x00 &&
           tokDer[74] == 0x04 && tokDer[75] == 0x04 &&
           tokDer[76] == 0 && tokDer[77] == 0 && tokDer[78] == 0 && tokDer[79] == 0);
    uint8_t verDer[128] = {};
    uint64_t verIn[3] = {0, 0, 0};
    IOExternalMethodArguments verArgs{verIn, 3, nullptr, 0, verDer, sizeof verDer};
    assert(c->externalMethod(76, &verArgs) == kIOReturnSuccess);
    assert(verArgs.structureOutputSize == 72 && verDer[0] == 0x30 && verDer[1] == 70 &&
           verDer[2] == 0x04 && verDer[3] == 68);
    uint64_t vsIn[1] = {0}, vsOut[1] = {0};
    IOExternalMethodArguments vsArgs{vsIn, 1, vsOut, 1, nullptr, 0};
    assert(c->externalMethod(78, &vsArgs) == kIOReturnSuccess && vsOut[0] == 68);

    // sel=84 sub_op=26 (aks_fv_sidp_status) and sel=85 (aks_fv_get_blob_state, 13 DER keys).
    uint64_t sidpIn[4] = {26, 0, 0, 0};
    fv.structureOutputSize = sizeof fvDer;
    IOExternalMethodArguments sidpArgs{sidpIn, 4, nullptr, 0, fvDer, sizeof fvDer};
    assert(c->externalMethod(84, &sidpArgs) == kIOReturnSuccess);
    assert(sidpArgs.structureOutputSize == 9 &&
           fvDer[0] == 0x30 && fvDer[1] == 0x07 && fvDer[2] == 0x04 && fvDer[3] == 0x05 &&
           fvDer[4] == 0x30 && fvDer[5] == 0x03 && fvDer[6] == 0x04 && fvDer[7] == 0x01 && fvDer[8] == 0x00);
    uint8_t bsDer[256] = {};
    IOExternalMethodArguments bsArgs{nullptr, 0, nullptr, 0, bsDer, sizeof bsDer, nullptr, 0, verDer, verArgs.structureOutputSize};
    assert(c->externalMethod(85, &bsArgs) == kIOReturnSuccess && bsArgs.structureOutputSize > 80 && bsDer[0] == 0x31);
    auto hasBsKey = [&](const char *k) {
        size_t kl = strlen(k);
        for (size_t i = 0; i + kl <= bsArgs.structureOutputSize; ++i) {
            if (memcmp(bsDer + i, k, kl) == 0) return true;
        }
        return false;
    };
    assert(hasBsKey("kt") && hasBsKey("kid") && hasBsKey("id") && hasBsKey("sfa") && hasBsKey("sb") && hasBsKey("vgsg"));

    // sel=88, 94, 107.
    IOExternalMethodArguments emptyArgs{nullptr, 0, nullptr, 0, nullptr, 0};
    assert(c->externalMethod(88, &emptyArgs) == kIOReturnSuccess);
    assert(c->externalMethod(94, &emptyArgs) == kIOReturnSuccess);
    uint64_t seOut[1] = {99};
    IOExternalMethodArguments seArgs{nullptr, 0, seOut, 1, nullptr, 0};
    assert(c->externalMethod(107, &seArgs) == kIOReturnSuccess && seOut[0] == 0);

    // sel=139 & sel=142 (_aks_get_internal_state) emit full DER SET containing uuuid, slpu, slma.
    uint8_t ist[384] = {};
    IOExternalMethodArguments istArgs{devBag, 1, nullptr, 0, ist, sizeof ist};
    assert(c->externalMethod(142, &istArgs) == kIOReturnSuccess && istArgs.structureOutputSize > 100 && ist[0] == 0x31);
    auto hasKey = [&](const char *k) {
        size_t kl = strlen(k);
        for (size_t i = 0; i + kl <= istArgs.structureOutputSize; ++i) {
            if (memcmp(ist + i, k, kl) == 0) return true;
        }
        return false;
    };
    assert(hasKey("ss") && hasKey("sls") && hasKey("sfa") && hasKey("sb") && hasKey("uuuid") && hasKey("slpu") && hasKey("slma"));
    IOExternalMethodArguments memArgs{devBag, 1, nullptr, 0, ist, sizeof ist};
    assert(c->externalMethod(139, &memArgs) == kIOReturnSuccess && memArgs.structureOutputSize == istArgs.structureOutputSize);

    // sel=7 reports unlocked-since-boot (4).
    uint64_t lsOut[1] = {0};
    IOExternalMethodArguments ls{devBag, 1, lsOut, 1, nullptr, 0};
    assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lsOut[0] == 4);

    // Remove passcode via sel=15 (new_len == 0) -> sel=42 returns NotFound and legacy blob still unwraps.
    uint64_t csRem[12] = {0, 0, 0xff, reinterpret_cast<uintptr_t>(pw2), sizeof pw2 - 1,
                          0, 0, 0, 0, 0, 0, 0};
    IOExternalMethodArguments csRemArgs{csRem, 12, csOut, 1, nullptr, 0};
    assert(c->externalMethod(15, &csRemArgs) == kIOReturnSuccess && csRemArgs.scalarOutputCount == 1);
    assert(c->externalMethod(42, &vpNew) == (IOReturn)0xe00002f0);
    IOExternalMethodArguments uLegAfter{wIn, 2, nullptr, 0, plain, sizeof plain, nullptr, 0, legacyBlob, wLeg.structureOutputSize};
    assert(c->externalMethod(11, &uLegAfter) == kIOReturnSuccess && uLegAfter.structureOutputSize == 32);

    assert(c->clientClose() == kIOReturnSuccess);
    c->release();
    delete dev;
    puts("PASS: NativeKeyStoreEvents keybag integration (legacy, UXKW, sel 3/6/7/8/9/15/34/42/76/78/84/88/94/107/139/142)");
    return 0;
}
''')

        # 1. Host ASan+UBSan crypto vectors + engine + policy suite
        flags = ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-DNATIVE_AKS_HOST_TEST=1", "-fsanitize=address,undefined",
                 "-I", str(work), "-I", str(ROOT)]
        subprocess.run([*flags, str(work / "test_vectors_and_engine.cpp"),
                        "-o", str(work / "test_vectors_and_engine")], check=True)
        subprocess.run([str(work / "test_vectors_and_engine")], check=True)

        # 2. Integration test with NativeKeyStoreEvents.cpp
        weak_flags = ["-Wl,-U,_native_aks_per_user_not_found", "-Wl,-U,_native_aks_soft_screen_lock",
                      "-Wl,-U,_native_aks_call_detail"]
        subprocess.run([*flags, "-DXNU_TARGET_OS_OSX=1", *weak_flags,
                        str(work / "test_integration.cpp"),
                        str(work / "callbacks_integration.cpp"),
                        "-o", str(work / "test_integration")], check=True)
        subprocess.run([str(work / "test_integration")], check=True)

        # 3. 8-thread TSan stress test on pure-integer crypto primitives
        (work / "test_tsan.cpp").write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include "NativeKeyStoreCrypto.h"

namespace crypto = unixnu::aks_crypto;

int main() {
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([t]() {
            uint8_t kek[32], pt[32], wrapped[40], out[32], tag[32];
            memset(kek, 0x10 + t, sizeof kek);
            memset(pt, 0x20 + t, sizeof pt);
            uint8_t salt[16];
            memset(salt, 0x30 + t, sizeof salt);
            std::vector<uint8_t> scratch(crypto::argon2idScratchBytes(16));
            for (int i = 0; i < 8; ++i) {
                assert(crypto::aes256KeyWrap(kek, pt, 32, wrapped));
                assert(crypto::aes256KeyUnwrap(kek, wrapped, 40, out));
                assert(memcmp(out, pt, 32) == 0);
                assert(crypto::pbkdf2HmacSha256(pt, 32, salt, 16, 64, tag, 32));
                assert(crypto::argon2id(pt, 32, salt, 16, 1, 16, scratch.data(), scratch.size(), tag, 32));
            }
        });
    }
    for (auto &th : threads) th.join();
    puts("PASS: 8-thread TSan crypto stress test");
    return 0;
}
''')
        subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-DNATIVE_AKS_HOST_TEST=1", "-fsanitize=thread", "-pthread",
                        "-I", str(ROOT), str(work / "test_tsan.cpp"),
                        "-o", str(work / "test_tsan")], check=True)
        subprocess.run([str(work / "test_tsan")], check=True)

        # 3. ARM64 freestanding pure-integer check (zero FP/NEON instructions!)
        llvm_objdump = Path("/opt/homebrew/opt/llvm/bin/llvm-objdump")
        if llvm_objdump.exists():
            (work / "check_nofp.cpp").write_text(r'''
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"
#include "NativeKeyStorePasscodePolicy.h"
extern "C" void keep_refs() {
    uint8_t k[32] = {}, pt[32] = {}, out[40] = {};
    unixnu::aks_crypto::aes256KeyWrap(k, pt, 32, out);
    unixnu::aks_crypto::sha256(pt, 32, out);
    unixnu::aks_crypto::blake2b(pt, 32, out, 32);
    unixnu::aks_keybag::KeybagEngine e;
    (void)e.lockState();
    unixnu::aks_policy::PasscodePolicyEngine p;
    (void)p.stats();
}
''')
            obj = work / "check_nofp.o"
            subprocess.run(["clang++", "-target", "arm64-apple-darwin", "-std=c++17", "-O2",
                            "-ffreestanding", "-nostdinc++", "-fno-exceptions", "-fno-rtti",
                            "-mgeneral-regs-only", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT), "-c", str(work / "check_nofp.cpp"), "-o", str(obj)], check=True)
            dis = subprocess.check_output([str(llvm_objdump), "-d", str(obj)], text=True)
            bad = re.findall(r"\b(fadd|fsub|fmul|fdiv|fmov|fcmp|ld1|st1|fmla|fcvt)\b|\bq[0-9]+\b|\bv[0-9]+\b", dis)
            assert not bad, f"Unexpected FP/NEON instructions: {bad[:10]}"
            print("PASS: arm64 freestanding -nostdinc++ -mgeneral-regs-only (zero FP/NEON instructions)")


if __name__ == "__main__":
    main()
