"""Compile the actual service against a narrow host lifecycle test double.

Checks the open/answer boundaries, not real IOKit registration. Without aks every open is refused (closed boundary);
with it the user client also wraps and unwraps keys (10, 11) in a form checked against hashlib here, answers the
handshake/bookkeeping selectors, get_system (14), lock state (7), soft screen-lock (8, 32, 9), device state (17, 35;
decoded below the way libaks decodes it, with macOS-gated kIOReturnNotFound on per-user bag handles < -3), selector 43
(aks_ref_key_* DER/ACL engine with authenticated encrypted UXRK/UXRC envelopes), identity file safeguard checks,
forwards detail telemetry, and rejects unsupported selectors.
"""
from pathlib import Path
import hashlib
import subprocess
import tempfile

root = Path(__file__).resolve().parent
# The on-disk blob format: existing keychain items depend on it, so the test pins it independently of the C++ code.
identity = bytes(range(1, 9))
device_key = hashlib.sha256(b"UniXNU AppleKeyStore v1" + identity).digest()
plain_key = bytes(range(40))
tag = hashlib.sha256(device_key + b"T" + plain_key).digest()[:8]
stream = b"".join(hashlib.sha256(device_key + b"S" + tag + i.to_bytes(4, "little")).digest() for i in range(2))
expected_blob = (tag + bytes(a ^ b for a, b in zip(plain_key, stream))).hex()
expected_uuid = hashlib.sha256(device_key + b"U").hexdigest()[:32]
expected_guuid = hashlib.sha256(device_key + b"G").hexdigest()[:32]

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "IOKit").mkdir()
    (work / "IOKit/IOService.h").write_text(r'''
#pragma once
#include <cassert>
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
    int wireCount = 0; unsigned prepares = 0, completes = 0;
    IOReturn prepareResult = kIOReturnSuccess;
    size_t maxWrite = 4096;
    size_t getLength() const { return length; }
    IOReturn prepare() {
        if (prepareResult != kIOReturnSuccess) return prepareResult;
        ++wireCount; ++prepares; return kIOReturnSuccess;
    }
    IOReturn complete() { assert(wireCount > 0); --wireCount; ++completes; return kIOReturnSuccess; }
    size_t writeBytes(size_t offset, const void *p, size_t n) {
        assert(wireCount > 0);
        size_t take = n < maxWrite ? n : maxWrite;
        for (size_t i = 0; i < take; ++i) bytes[offset + i] = ((const uint8_t *)p)[i];
        return take;
    }
};
struct IOExternalMethodArguments {
    const uint64_t *scalarInput; uint32_t scalarInputCount; uint64_t *scalarOutput; uint32_t scalarOutputCount;
    void *structureOutput; uint32_t structureOutputSize;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr; uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr; uint32_t structureInputSize = 0;
};
struct IOExternalMethodDispatch {};
class IOService;
class IOUserClient : public OSObject {
public:
    bool terminated = false, started = false;
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    virtual bool start(IOService *) { started = true; return true; }
    void terminate() { terminated = true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
class IOService : public OSObject {
public:
    bool baseOK = true;
    unsigned properties = 0, failProperty = 0, publications = 0, stops = 0;
    virtual bool start(IOService *) { return baseOK; }
    virtual void stop(IOService *) { ++stops; }
    void setName(const char *) {}
    bool setProperty(const char *, bool) { return ++properties != failProperty; }
    void registerService() { ++publications; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) = 0;
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) = 0;
};
''')
    (work / "IOKit/IOUserClient.h").write_text("#pragma once\n#include <IOKit/IOService.h>\n")

    (work / "test_state.h").write_text(r'''
#pragma once
#include <cstddef>
#include <cstdint>
struct DetailEvent {
    uint32_t selector;
    uint32_t scalarInCount;
    uint64_t scalarIn0;
    int32_t result;
};
extern bool g_enabled;
extern bool g_haveIdentity;
extern unsigned g_refused, g_opened, g_calls, g_detailCalls;
extern uint32_t g_lockState;
extern int g_perUserNotFoundMode;
extern int g_softScreenLockMode;
extern int g_refKeyMode;
extern DetailEvent g_lastDetail;
''')

    (work / "callbacks_full.cpp").write_text(r'''
#include <cassert>
#include "test_state.h"
bool g_enabled = false;
bool g_haveIdentity = true;
unsigned g_refused = 0, g_opened = 0, g_calls = 0, g_detailCalls = 0;
uint32_t g_lockState = 0;
int g_perUserNotFoundMode = -1;
int g_softScreenLockMode = -1;
int g_refKeyMode = -1;
DetailEvent g_lastDetail = {};

extern "C" bool native_aks_state_enabled(void) { return g_enabled; }
extern "C" uint32_t native_aks_lock_state(void) { return g_lockState; }
extern "C" void native_keyevents_open_refused(void) { ++g_refused; }
extern "C" void native_aks_opened(void) { ++g_opened; }
extern "C" void native_aks_call(uint32_t, int32_t) { ++g_calls; }
extern "C" int native_aks_per_user_not_found(void) { return g_perUserNotFoundMode; }
extern "C" int native_aks_soft_screen_lock(void) { return g_softScreenLockMode; }
extern "C" int native_aks_ref_key_enabled(void) { return g_refKeyMode; }
extern "C" void native_aks_call_detail(uint32_t sel, uint32_t inCount, uint64_t in0, int32_t rc) {
    ++g_detailCalls;
    g_lastDetail = {sel, inCount, in0, rc};
}
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    assert(capacity >= 8);
    if (!g_haveIdentity) return 0;
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(i + 1);
    return 8;
}
''')

    (work / "callbacks_minimal.cpp").write_text(r'''
#include <cassert>
#include "test_state.h"
bool g_enabled = true;
bool g_haveIdentity = true;
unsigned g_refused = 0, g_opened = 0, g_calls = 0, g_detailCalls = 0;
uint32_t g_lockState = 3;
int g_perUserNotFoundMode = -1;
int g_softScreenLockMode = -1;
int g_refKeyMode = -1;
DetailEvent g_lastDetail = {};

extern "C" bool native_aks_state_enabled(void) { return g_enabled; }
extern "C" uint32_t native_aks_lock_state(void) { return g_lockState; }
extern "C" void native_keyevents_open_refused(void) { ++g_refused; }
extern "C" void native_aks_opened(void) { ++g_opened; }
extern "C" void native_aks_call(uint32_t, int32_t) { ++g_calls; }
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    assert(capacity >= 8);
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(i + 1);
    return 8;
}
''')

    (work / "test_full.cpp").write_text((r'''
#include <algorithm>
#include <cassert>
#include <climits>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>
#include "test_state.h"

static std::string hex(const uint8_t *p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
    return s;
}
#include "NativeKeyStoreEvents.cpp"
#include "NativeKeyStoreIdentityFile.h"

// The decoder libaks uses (_der_dict_iterate/_der_get_number): SET { SEQUENCE { UTF8String key, INTEGER|OCTET } ... }.
static bool decode_any(const uint8_t *p, size_t n, std::map<std::string, int64_t> &ints,
                       std::map<std::string, std::string> *octets = nullptr) {
    size_t i = 0;
    auto len = [&](size_t &l) { if (i >= n) return false; uint8_t b = p[i++]; if (b < 0x80) { l = b; return true; }
        if (b != 0x81 || i >= n) return false; l = p[i++]; return true; };
    if (n < 2 || p[i++] != 0x31) return false;
    size_t total; if (!len(total) || i + total != n) return false;
    while (i < n) {
        if (p[i++] != 0x30) return false;
        size_t sl; if (!len(sl) || i + sl > n) return false;
        size_t end = i + sl;
        if (p[i++] != 0x0c) return false;
        size_t kl; if (!len(kl) || i + kl > end) return false;
        std::string key((const char *)p + i, kl); i += kl;
        if (i >= end) return false;
        uint8_t tag = p[i++];
        size_t vl; if (!len(vl) || i + vl != end) return false;
        if (tag == 0x02) {
            if (vl == 0 || vl > 8) return false;
            int64_t v = (int8_t)p[i]; for (size_t k = 1; k < vl; ++k) v = (v << 8) | p[i + k];
            ints[key] = v;
        } else if (tag == 0x04 && octets) {
            (*octets)[key] = hex(p + i, vl);
        } else {
            return false;
        }
        i = end;
    }
    return true;
}
static bool decode(const uint8_t *p, size_t n, std::map<std::string, int64_t> &out) {
    return decode_any(p, n, out, nullptr);
}

// Host DER test builders for selector 43 requests.
static std::vector<uint8_t> derTlv(uint8_t tag, const uint8_t *data, size_t len) {
    std::vector<uint8_t> out;
    out.push_back(tag);
    if (len < 0x80) {
        out.push_back((uint8_t)len);
    } else if (len < 0x100) {
        out.push_back(0x81);
        out.push_back((uint8_t)len);
    } else {
        out.push_back(0x82);
        out.push_back((uint8_t)(len >> 8));
        out.push_back((uint8_t)(len & 0xff));
    }
    out.insert(out.end(), data, data + len);
    return out;
}
static std::vector<uint8_t> derUtf8(const std::string &s) {
    return derTlv(0x0c, reinterpret_cast<const uint8_t *>(s.data()), s.size());
}
static std::vector<uint8_t> derOctet(const std::vector<uint8_t> &v) {
    return derTlv(0x04, v.data(), v.size());
}
static std::vector<uint8_t> derBool(uint8_t rawVal) {
    return derTlv(0x01, &rawVal, 1);
}
static std::vector<uint8_t> derInt(int64_t v) {
    uint8_t raw[16];
    unixnu::aks_refkey::DerBuf b{raw, sizeof raw};
    unixnu::aks_refkey::writeInt(b, v);
    assert(b.ok);
    return std::vector<uint8_t>(raw, raw + b.len);
}
static std::vector<uint8_t> derDict(std::vector<std::pair<std::string, std::vector<uint8_t>>> kvs) {
    std::vector<std::vector<uint8_t>> elems;
    for (const auto &kv : kvs) {
        std::vector<uint8_t> pair = derUtf8(kv.first);
        pair.insert(pair.end(), kv.second.begin(), kv.second.end());
        elems.push_back(derTlv(0x30, pair.data(), pair.size()));
    }
    std::sort(elems.begin(), elems.end());
    std::vector<uint8_t> body;
    for (const auto &e : elems) body.insert(body.end(), e.begin(), e.end());
    return derTlv(0x31, body.data(), body.size());
}

static IOReturn callRefKey(IOUserClient *client, const std::vector<uint8_t> &req,
                           std::vector<uint8_t> &respOut, bool useDescriptor = false) {
    uint64_t bagIn[1] = {0};
    if (useDescriptor) {
        IOMemoryDescriptor desc;
        IOExternalMethodArguments a{bagIn, 1, nullptr, 0, nullptr, 0, &desc, 0, req.data(), (uint32_t)req.size()};
        IOReturn rc = client->externalMethod(43, &a);
        if (rc == kIOReturnSuccess) respOut.assign(desc.bytes, desc.bytes + a.structureOutputDescriptorSize);
        else respOut.clear();
        return rc;
    }
    uint8_t outBuf[4096];
    IOExternalMethodArguments a{bagIn, 1, nullptr, 0, outBuf, sizeof outBuf, nullptr, 0, req.data(), (uint32_t)req.size()};
    IOReturn rc = client->externalMethod(43, &a);
    if (rc == kIOReturnSuccess) respOut.assign(outBuf, outBuf + a.structureOutputSize);
    else respOut.clear();
    return rc;
}

static void testSelector43(IOUserClient *client) {
    using namespace unixnu::aks_refkey;

    // 1. Default on macOS (XNU_TARGET_OS_OSX=1): selector 43 stays unsupported.
    std::vector<uint8_t> resp;
    auto ocReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}});
    assert(callRefKey(client, ocReq, resp) == (IOReturn)0xe00002c7);

    // 2. Enable via runtime hook (equivalent to aks-refkey=1 or iPadOS/iOS default).
    g_refKeyMode = 1;

    // 3. Create symmetric ref-key ("oc"), verify canonical sorted DER SET and 'UXRK' magic + MAC.
    std::vector<uint8_t> rkBlob1, rkBlob2;
    assert(callRefKey(client, ocReq, rkBlob1, true) == kIOReturnSuccess);
    assert(callRefKey(client, ocReq, rkBlob2, false) == kIOReturnSuccess);
    assert(rkBlob1 != rkBlob2); // unique random key_id per create

    // Verify canonical DER SET sorting of outer and inner "rk" dicts.
    DerView innerRk;
    assert(dictFind({rkBlob1.data(), rkBlob1.size()}, "rk", innerRk));
    DerView idDer, idVal;
    assert(dictFind(innerRk, "id", idDer) && readExactTlv(idDer, kTagOctet, idVal));
    assert(idVal.len == kRefKeyIdFieldSize && loadLe32(idVal.data) == kRefKeyMagic);

    // 4. Encrypt ("oe") & Decrypt ("od") round-trip + plaintext confidentiality + tamper rejection.
    const std::string secretStr = "UniXNU-Super-Secret-Keychain-Payload-42!";
    std::vector<uint8_t> secret(secretStr.begin(), secretStr.end());
    auto oeReq = derDict({{"o", derUtf8("oe")}, {"rk", rkBlob1}, {"d", derOctet(secret)}});
    std::vector<uint8_t> cipherDer;
    assert(callRefKey(client, oeReq, cipherDer) == kIOReturnSuccess);

    // Verify ciphertext envelope has 'UXRC' magic and does NOT contain plaintext bytes.
    DerView env;
    assert(readExactTlv({cipherDer.data(), cipherDer.size()}, kTagOctet, env));
    assert(env.len == kCipherHeaderSize + secret.size());
    assert(loadLe32(env.data) == kRefCipherMagic);
    auto foundPlain = std::search(cipherDer.begin(), cipherDer.end(), secret.begin(), secret.end());
    assert(foundPlain == cipherDer.end());

    // Decrypt ("od") round-trip succeeds and recovers exact plaintext.
    auto odReq = derDict({{"o", derUtf8("od")}, {"rk", rkBlob1}, {"d", cipherDer}});
    std::vector<uint8_t> plainDer;
    assert(callRefKey(client, odReq, plainDer) == kIOReturnSuccess);
    DerView recovered;
    assert(readExactTlv({plainDer.data(), plainDer.size()}, kTagOctet, recovered));
    assert(recovered.len == secret.size() && memcmp(recovered.data, secret.data(), secret.size()) == 0);

    // Wrong ref-key ("rkBlob2") cannot unseal rkBlob1's ciphertext.
    auto wrongKeyOd = derDict({{"o", derUtf8("od")}, {"rk", rkBlob2}, {"d", cipherDer}});
    assert(callRefKey(client, wrongKeyOd, plainDer) == kReturnDecodeError);

    // Tampering with any byte in 'UXRC' (magic, class, key_id, tag, or ciphertext) is rejected.
    for (size_t offset : {size_t(0), size_t(4), size_t(12), size_t(24), size_t(31), env.len - 1}) {
        std::vector<uint8_t> badEnv(env.data, env.data + env.len);
        badEnv[offset] ^= 0x01;
        auto badOd = derDict({{"o", derUtf8("od")}, {"rk", rkBlob1}, {"d", derOctet(badEnv)}});
        assert(callRefKey(client, badOd, plainDer) == kReturnDecodeError);
    }

    // Tampering with 'UXRK' blob (MAC or key_id) is rejected.
    {
        std::vector<uint8_t> badBlob = rkBlob1;
        // Flip last byte of id field (inside inner rk).
        auto pos = std::search(badBlob.begin(), badBlob.end(), idVal.data, idVal.data + idVal.len);
        assert(pos != badBlob.end());
        *(pos + kRefKeyIdFieldSize - 1) ^= 0x80;
        auto badBlobOd = derDict({{"o", derUtf8("od")}, {"rk", badBlob}, {"d", cipherDer}});
        assert(callRefKey(client, badBlobOd, plainDer) == kReturnDecodeError);
    }

    // 5. Wrap ("ow") & Unwrap ("ouw") round-trip.
    auto owReq = derDict({{"o", derUtf8("ow")}, {"rk", rkBlob1}, {"d", derOctet(secret)}});
    std::vector<uint8_t> wrappedDer;
    assert(callRefKey(client, owReq, wrappedDer) == kIOReturnSuccess);
    auto ouwReq = derDict({{"o", derUtf8("ouw")}, {"rk", rkBlob1}, {"d", wrappedDer}});
    assert(callRefKey(client, ouwReq, plainDer) == kIOReturnSuccess);
    assert(readExactTlv({plainDer.data(), plainDer.size()}, kTagOctet, recovered));
    assert(recovered.len == secret.size() && memcmp(recovered.data, secret.data(), secret.size()) == 0);

    // 6. Create-and-encrypt ("ocwe") & Create-and-wrap ("ocww"): SEQUENCE { OCTET(cipher_der), OCTET(blob_der) }.
    for (const char *op : {"ocwe", "ocww"}) {
        auto req = derDict({{"o", derUtf8(op)}, {"bc", derInt(7)}, {"kt", derInt(0)}, {"d", derOctet(secret)}});
        std::vector<uint8_t> seqOut;
        assert(callRefKey(client, req, seqOut, true) == kIOReturnSuccess);
        DerView seqBody;
        assert(readExactTlv({seqOut.data(), seqOut.size()}, kTagSeq, seqBody));
        uint8_t t0 = 0, t1 = 0;
        DerView cOct, bOct;
        size_t l0 = 0, l1 = 0;
        assert(readTlv(seqBody, t0, cOct, l0) && t0 == kTagOctet);
        assert(readTlv({seqBody.data + l0, seqBody.len - l0}, t1, bOct, l1) && t1 == kTagOctet);
        assert(l0 + l1 == seqBody.len);
        std::vector<uint8_t> cVec(cOct.data, cOct.data + cOct.len);
        std::vector<uint8_t> bVec(bOct.data, bOct.data + bOct.len);
        auto decReq = derDict({{"o", derUtf8(std::string(op) == "ocwe" ? "od" : "ouw")}, {"rk", bVec}, {"d", cVec}});
        assert(callRefKey(client, decReq, plainDer) == kIOReturnSuccess);
        assert(readExactTlv({plainDer.data(), plainDer.size()}, kTagOctet, recovered));
        assert(recovered.len == secret.size() && memcmp(recovered.data, secret.data(), secret.size()) == 0);
    }

    // 7. Delete ("odel").
    auto delReq = derDict({{"o", derUtf8("odel")}, {"rk", rkBlob1}});
    assert(callRefKey(client, delReq, resp) == kIOReturnSuccess && resp.empty());

    // 8. Key-class validation: kKeyClassAkpu (12, and with generation bits) -> kIOReturnNotFound (0xe00002f0).
    for (int64_t badClass : {int64_t(12), int64_t(0x8000000c)}) {
        auto akpuReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(badClass)}, {"kt", derInt(0)}});
        assert(callRefKey(client, akpuReq, resp) == kReturnNotFound);
    }

    // 9. Asymmetric key rejection: kt != 0 -> kIOReturnUnsupported (0xe00002c7).
    for (int64_t asymKt : {int64_t(1), int64_t(3), int64_t(4)}) {
        auto asymOc = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(asymKt)}});
        assert(callRefKey(client, asymOc, resp) == kReturnUnsupported);
        auto asymOcwe = derDict({{"o", derUtf8("ocwe")}, {"bc", derInt(4)}, {"kt", derInt(asymKt)}, {"d", derOctet(secret)}});
        assert(callRefKey(client, asymOcwe, resp) == kReturnUnsupported);
    }

    // 10. ACL enforcement:
    //  a) "prp": true -> 0xe007c008
    auto prpTrueEd = derOctet(derDict({{"acl", derDict({{"prp", derBool(0x01)}, {"dacl", derBool(0x01)}})}}));
    auto prpReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", prpTrueEd}});
    assert(callRefKey(client, prpReq, resp) == kReturnPolicyError);

    //  b) Biometry/passcode constraint (unsupported ACL op or dict constraint) -> 0xe007c008
    auto bioAclEd = derOctet(derDict({{"acl", derDict({{"od", derDict({{"cbio", derInt(1)}})}})}}));
    auto bioReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", bioAclEd}});
    assert(callRefKey(client, bioReq, resp) == kReturnPolicyError);

    //  c) Metadata-only ACL ("prp": false, no op grants) -> 0xe007c008
    auto metaOnlyEd = derOctet(derDict({{"acl", derDict({{"prp", derBool(0x00)}})}}));
    auto metaReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", metaOnlyEd}});
    assert(callRefKey(client, metaReq, resp) == kReturnPolicyError);

    //  d) Malformed "prp" (non-boolean) -> 0xe007c009
    auto badPrpEd = derOctet(derDict({{"acl", derDict({{"prp", derInt(1)}})}}));
    auto badPrpReq = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", badPrpEd}});
    assert(callRefKey(client, badPrpReq, resp) == kReturnPolicyInvalid);

    //  e) Per-op ACL ("oe": true only -> allows "oe", refuses "od" and "odel" with 0xe007c008)
    auto oeOnlyEd = derOctet(derDict({{"acl", derDict({{"oe", derBool(0x01)}})}}));
    auto oeOnlyCreate = derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", oeOnlyEd}});
    std::vector<uint8_t> oeOnlyRk;
    assert(callRefKey(client, oeOnlyCreate, oeOnlyRk) == kIOReturnSuccess);
    assert(callRefKey(client, derDict({{"o", derUtf8("oe")}, {"rk", oeOnlyRk}, {"d", derOctet(secret)}}), cipherDer) == kIOReturnSuccess);
    assert(callRefKey(client, derDict({{"o", derUtf8("od")}, {"rk", oeOnlyRk}, {"d", cipherDer}}), plainDer) == kReturnPolicyError);
    assert(callRefKey(client, derDict({{"o", derUtf8("odel")}, {"rk", oeOnlyRk}}), resp) == kReturnPolicyError);

    //  f) "dacl": true allows all ops ("oe", "od", "odel")
    auto daclEd = derOctet(derDict({{"acl", derDict({{"dacl", derBool(0xff)}})}}));
    std::vector<uint8_t> daclRk;
    assert(callRefKey(client, derDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(0)}, {"ed", daclEd}}), daclRk) == kIOReturnSuccess);
    assert(callRefKey(client, derDict({{"o", derUtf8("oe")}, {"rk", daclRk}, {"d", derOctet(secret)}}), cipherDer) == kIOReturnSuccess);
    assert(callRefKey(client, derDict({{"o", derUtf8("od")}, {"rk", daclRk}, {"d", cipherDer}}), plainDer) == kIOReturnSuccess);
    assert(callRefKey(client, derDict({{"o", derUtf8("odel")}, {"rk", daclRk}}), resp) == kIOReturnSuccess);

    //  g) Unknown op -> kIOReturnUnsupported
    assert(callRefKey(client, derDict({{"o", derUtf8("osign")}}), resp) == kReturnUnsupported);

    g_refKeyMode = -1;
}

static void testIdentityFileSafeguard() {
    using namespace unixnu::aks_identity;
    IdentityFileAttrs good;
    good.onExpectedDevice = true;
    good.isRegularFile = true;
    good.hasUid = good.hasMode = good.hasNlink = good.hasSize = true;
    good.uid = 0;
    good.mode = 0600;
    good.nlink = 1;
    good.size = kIdentityBytes;
    assert(validateIdentityAttrs(good, false) == 0);

    IdentityFileAttrs createGood = good;
    createGood.size = 0;
    assert(validateIdentityAttrs(createGood, true) == 0);
    assert(validateIdentityAttrs(createGood, false) == 96); // ENODATA

    IdentityFileAttrs wrongDev = good; wrongDev.onExpectedDevice = false;
    assert(validateIdentityAttrs(wrongDev, false) == 18); // EXDEV
    IdentityFileAttrs notReg = good; notReg.isRegularFile = false;
    assert(validateIdentityAttrs(notReg, false) == 18); // EXDEV
    IdentityFileAttrs badUid = good; badUid.uid = 501;
    assert(validateIdentityAttrs(badUid, false) == 80); // EAUTH
    IdentityFileAttrs badMode = good; badMode.mode = 0644;
    assert(validateIdentityAttrs(badMode, false) == 80); // EAUTH
    IdentityFileAttrs badLink = good; badLink.nlink = 2;
    assert(validateIdentityAttrs(badLink, false) == 80); // EAUTH
    IdentityFileAttrs badSize = good; badSize.size = 16;
    assert(validateIdentityAttrs(badSize, false) == 80); // EAUTH
}

int main() {
    auto *device = static_cast<AppleKeyStore *>(native_keyevents_allocate());
    IOService *base = device;
    assert(base->start(nullptr) && device->publications == 1);
    struct Probe : IOUserClient { IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override { return 0; } };
    Probe sentinel;
    // Closed boundary (default): every open is refused and clears the output.
    for (UInt32 type : {0u, 1u, 7u, 0xffffffffu}) {
        IOUserClient *out = &sentinel;
        assert(base->newUserClient(nullptr, nullptr, type, nullptr, &out) == kIOReturnNotReady && !out);
        out = &sentinel;
        assert(base->newUserClient(nullptr, nullptr, type, &out) == kIOReturnNotReady && !out);
        assert(base->newUserClient(nullptr, nullptr, type, nullptr, nullptr) == kIOReturnNotReady);
    }
    assert(g_refused == 12 && !g_opened);
    // State mode: the client opens and answers only the state queries.
    g_enabled = true;
    IOUserClient *client = nullptr;
    assert(base->newUserClient(nullptr, nullptr, 0, nullptr, &client) == kIOReturnSuccess && client && client->started);
    assert(g_opened == 1);
    uint64_t in[1] = {0}, outScalar[1] = {0};
    IOExternalMethodArguments a{in, 1, outScalar, 1, nullptr, 0};
    assert(client->externalMethod(7, &a) == kIOReturnSuccess && outScalar[0] == 4);
    a.scalarInputCount = 2; assert(client->externalMethod(7, &a) == kIOReturnBadArgument);
    // get_system hands out the system bag handle 0; handshake and bookkeeping selectors succeed without outputs.
    outScalar[0] = 99; IOExternalMethodArguments sys{in, 0, outScalar, 1, nullptr, 0};
    assert(client->externalMethod(14, &sys) == kIOReturnSuccess && outScalar[0] == 0 && sys.scalarOutputCount == 1);
    IOExternalMethodArguments nosys{in, 0, nullptr, 0, nullptr, 0};
    assert(client->externalMethod(14, &nosys) == kIOReturnBadArgument);
    for (uint32_t sel : {0u, 4u, 5u, 9u, 12u, 13u, 26u, 27u, 55u, 101u, 102u}) {
        IOExternalMethodArguments h{nullptr, 0, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(sel, &h) == kIOReturnSuccess);
    }
    uint8_t buffer[0x1000];
    for (uint32_t want : {0u, 3u}) {
        g_lockState = want;
        for (uint32_t sel : {17u, 35u}) {
            // Device/system handles (-6 systemKeychain, -3..1; both 64-bit sign-extended and 32-bit zero-extended for -6) answer with the DER device state.
            for (uint64_t devBagIn : {
                     static_cast<uint64_t>(static_cast<int64_t>(-6)),
                     static_cast<uint64_t>(static_cast<uint32_t>(-6)),
                     static_cast<uint64_t>(static_cast<int64_t>(-3)),
                     static_cast<uint64_t>(static_cast<int64_t>(-2)),
                     static_cast<uint64_t>(static_cast<int64_t>(-1)),
                     static_cast<uint64_t>(static_cast<int64_t>(0)),
                     static_cast<uint64_t>(static_cast<int64_t>(1))}) {
                uint64_t bagIn[1] = {devBagIn};
                IOExternalMethodArguments s{bagIn, 1, nullptr, 0, buffer, sizeof buffer};
                assert(client->externalMethod(sel, &s) == kIOReturnSuccess && s.structureOutputSize > 20 && s.structureOutputSize < 200);
                std::map<std::string, int64_t> state;
                assert(decode(buffer, s.structureOutputSize, state));
                assert(state.size() == 10 && state["sls"] == want && state["ss"] == 4 && state["bh"] == 0 && state.count("sgpe") && state.count("srcd"));
                assert(g_lastDetail.selector == sel && g_lastDetail.scalarInCount == 1 &&
                       g_lastDetail.scalarIn0 == bagIn[0] && g_lastDetail.result == kIOReturnSuccess);
            }
            // Per-user/non-existent bag handles (< -3 except -6, both 64-bit sign-extended and 32-bit zero-extended) return kIOReturnNotFound on macOS.
            for (uint64_t userBag : {
                     static_cast<uint64_t>(static_cast<int64_t>(-4)),
                     static_cast<uint64_t>(static_cast<int64_t>(-5)),
                     static_cast<uint64_t>(static_cast<int64_t>(-7)),
                     static_cast<uint64_t>(static_cast<int64_t>(-501)),
                     static_cast<uint64_t>(static_cast<uint32_t>(-501)),
                     static_cast<uint64_t>(static_cast<int64_t>(INT32_MIN)),
                     static_cast<uint64_t>(static_cast<uint32_t>(INT32_MIN))}) {
                uint64_t bagIn[1] = {userBag};
                memset(buffer, 0xa5, 32);
                IOExternalMethodArguments u{bagIn, 1, nullptr, 0, buffer, sizeof buffer};
                assert(client->externalMethod(sel, &u) == (IOReturn)0xe00002f0);
                assert(buffer[0] == 0xa5);
                assert(g_lastDetail.selector == sel && g_lastDetail.scalarInCount == 1 &&
                       g_lastDetail.scalarIn0 == userBag && g_lastDetail.result == (int32_t)0xe00002f0);
            }
            // Runtime board override (aks-user-notfound=0) restores legacy device-state answers for -501.
            g_perUserNotFoundMode = 0;
            {
                uint64_t bagIn[1] = {static_cast<uint64_t>(static_cast<int64_t>(-501))};
                IOExternalMethodArguments u{bagIn, 1, nullptr, 0, buffer, sizeof buffer};
                assert(client->externalMethod(sel, &u) == kIOReturnSuccess);
                std::map<std::string, int64_t> state;
                assert(decode(buffer, u.structureOutputSize, state) && state["sls"] == want);
            }
            g_perUserNotFoundMode = -1;

            // Null scalarInput pointer when scalarInputCount == 1 is rejected as BadArgument without dereferencing.
            IOExternalMethodArguments nullIn{nullptr, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &nullIn) == kIOReturnBadArgument);
            assert(g_lastDetail.selector == sel && g_lastDetail.scalarInCount == 0 &&
                   g_lastDetail.scalarIn0 == 0 && g_lastDetail.result == kIOReturnBadArgument);

            // Large outputs come through an unprepared IOGeneralMemoryDescriptor that must be prepared/completed.
            IOMemoryDescriptor descriptor;
            IOExternalMethodArguments d{in, 1, nullptr, 0, nullptr, 0, &descriptor, 0};
            assert(client->externalMethod(sel, &d) == kIOReturnSuccess);
            assert(descriptor.prepares == 1 && descriptor.completes == 1 && descriptor.wireCount == 0);
            std::map<std::string, int64_t> viaDescriptor;
            assert(decode(descriptor.bytes, d.structureOutputDescriptorSize, viaDescriptor) && viaDescriptor["sls"] == want);
            IOMemoryDescriptor tiny; tiny.length = 10;
            IOExternalMethodArguments td{in, 1, nullptr, 0, nullptr, 0, &tiny, 0};
            assert(client->externalMethod(sel, &td) == kIOReturnNoSpace);
            assert(tiny.prepares == 0 && tiny.completes == 0 && tiny.wireCount == 0);
            IOExternalMethodArguments none{nullptr, 0, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &none) == kIOReturnSuccess);
            IOExternalMethodArguments small{in, 1, nullptr, 0, buffer, 10};
            assert(client->externalMethod(sel, &small) == kIOReturnNoSpace);
            IOExternalMethodArguments bad{in, 1, outScalar, 1, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &bad) == kIOReturnBadArgument);
            // Device handle (-3) returns device state; per-user session handles (< -3, e.g. -501) do not exist.
            uint64_t devBag[1] = {(uint64_t)(uint32_t)-3}, userBag[1] = {(uint64_t)(uint32_t)-501};
            IOExternalMethodArguments devReq{devBag, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &devReq) == kIOReturnSuccess);
            IOExternalMethodArguments userReq{userBag, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &userReq) == (IOReturn)0xe00002f0);
        }
    }
    // Soft screen-lock (selectors 8, 32, 9) on macOS: unlocked at boot -> sel 8/32 latches lock on device handle
    // -> null-passcode sel 9 returns kIOReturnNotPermitted (0xe00002e2) -> non-empty passcode sel 9 clears latch.
    {
        uint64_t devBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-3))};
        uint64_t userBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-501))};
        uint64_t nullUnlock[4] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0, 0, 0};
        uint64_t pwdUnlock[4] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0x1000, 8, 0};
        IOExternalMethodArguments nu{nullUnlock, 4, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(9, &nu) == kIOReturnSuccess);
        for (uint32_t lockSel : {8u, 32u}) {
            IOExternalMethodArguments badLock{devBag, 1, outScalar, 1, nullptr, 0};
            assert(client->externalMethod(lockSel, &badLock) == kIOReturnBadArgument);
            IOExternalMethodArguments nullLock{nullptr, 1, nullptr, 0, nullptr, 0};
            assert(client->externalMethod(lockSel, &nullLock) == kIOReturnBadArgument);
            IOExternalMethodArguments userLock{userBag, 1, nullptr, 0, nullptr, 0};
            assert(client->externalMethod(lockSel, &userLock) == (IOReturn)0xe00002f0);
            IOExternalMethodArguments devLock{devBag, 1, nullptr, 0, nullptr, 0};
            assert(client->externalMethod(lockSel, &devLock) == kIOReturnSuccess);
            assert(client->externalMethod(9, &nu) == (IOReturn)0xe00002e2);
            // Device state & lock-state queries remain unlocked while soft screen-lock is latched.
            outScalar[0] = 0;
            IOExternalMethodArguments ls{devBag, 1, outScalar, 1, nullptr, 0};
            assert(client->externalMethod(7, &ls) == kIOReturnSuccess && outScalar[0] == 4);
            IOExternalMethodArguments ds{devBag, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(17, &ds) == kIOReturnSuccess);
            // Non-empty passcode clears latch and succeeds.
            IOExternalMethodArguments pu{pwdUnlock, 4, nullptr, 0, nullptr, 0};
            assert(client->externalMethod(9, &pu) == kIOReturnSuccess);
            assert(client->externalMethod(9, &nu) == kIOReturnSuccess);
        }
        // Structure-input passcode also clears latch.
        IOExternalMethodArguments devLock{devBag, 1, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(8, &devLock) == kIOReturnSuccess);
        assert(client->externalMethod(9, &nu) == (IOReturn)0xe00002e2);
        const uint8_t pw[4] = {'p', 'a', 's', 's'};
        IOExternalMethodArguments spu{devBag, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, sizeof pw};
        assert(client->externalMethod(9, &spu) == kIOReturnSuccess);
        assert(client->externalMethod(9, &nu) == kIOReturnSuccess);
        // Runtime override (aks-screen-lock=0) restores legacy unsupported 8/32 and permissive 9.
        assert(client->externalMethod(8, &devLock) == kIOReturnSuccess);
        g_softScreenLockMode = 0;
        assert(client->externalMethod(8, &devLock) == (IOReturn)0xe00002c7);
        assert(client->externalMethod(32, &devLock) == (IOReturn)0xe00002c7);
        assert(client->externalMethod(9, &nu) == kIOReturnSuccess);
        g_softScreenLockMode = -1;
        // Clear latch left from prior lock before continuing.
        IOExternalMethodArguments pu{pwdUnlock, 4, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(9, &pu) == kIOReturnSuccess);
    }
    // Everything else is unsupported (including 42 verify_session, 43 on macOS default, 87/93 persona, 105 volume bag); missing args is an error.
    for (uint32_t sel : {1u, 2u, 3u, 6u, 15u, 16u, 18u, 36u, 42u, 43u, 73u, 87u, 93u, 105u, 1000u}) {
        IOExternalMethodArguments x{in, 1, outScalar, 1, buffer, sizeof buffer};
        assert(client->externalMethod(sel, &x) == (IOReturn)0xe00002c7);
    }
    assert(client->externalMethod(7, nullptr) == (IOReturn)0xe00002bc);
    // Without an identity no key is derived, and wrapping reports the plain AKS error (must run before first key/uuid derivation).
    {
        g_haveIdentity = false;
        uint64_t wrapIn[2] = {0, 7}, wrapOut[1] = {0};
        uint8_t key[40], blob[64];
        for (unsigned i = 0; i < sizeof key; ++i) key[i] = (uint8_t)i;
        IOExternalMethodArguments w{wrapIn, 2, wrapOut, 1, blob, sizeof blob, nullptr, 0, key, sizeof key};
        assert(client->externalMethod(10, &w) == (IOReturn)0xe00002bc);
        // aks_get_configuration (selector 31) still answers integer config (including gp=0) even without identity.
        {
            uint64_t devBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-3))};
            IOExternalMethodArguments cfg{devBag, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(31, &cfg) == kIOReturnSuccess && cfg.structureOutputSize == 73);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decode_any(buffer, cfg.structureOutputSize, ints, &octs));
            assert(ints.size() == 7 && octs.empty());
            assert(ints["gp"] == 0 && ints["cpg"] == 0 && ints["etp"] == 172800 && ints["epp"] == 604800 &&
                   ints["mua"] == 10 && ints["cf"] == 1 && ints["bd"] == 5);
        }
        g_haveIdentity = true;
        // The blob matches the independently computed format and the class comes back unchanged.
        w = IOExternalMethodArguments{wrapIn, 2, wrapOut, 1, blob, sizeof blob, nullptr, 0, key, sizeof key};
        assert(client->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == 48 && wrapOut[0] == 7);
        assert(hex(blob, 48) == EXPECTED_BLOB);
        uint8_t opened_key[64] = {};
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
        assert(client->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == 40 && !memcmp(opened_key, key, 40));
        // A different stored class opens the same key; the class is not part of the blob.
        uint64_t otherClass[2] = {0, 11};
        IOExternalMethodArguments v{otherClass, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
        assert(client->externalMethod(11, &v) == kIOReturnSuccess);
        // Every changed byte is refused, in the tag and in the ciphertext.
        for (unsigned at : {0u, 7u, 8u, 47u}) {
            blob[at] ^= 1;
            IOExternalMethodArguments bad{wrapIn, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
            assert(client->externalMethod(11, &bad) == (IOReturn)0xe00002bc);
            blob[at] ^= 1;
        }
        // Sizes and layouts: 1 and 256 bytes round trip, the rest is refused before any output.
        static uint8_t big[257], wrapped[300], back[300];
        for (size_t n : {size_t(1), size_t(33), size_t(256)}) {
            for (size_t i = 0; i < n; ++i) big[i] = (uint8_t)(i * 3);
            IOExternalMethodArguments r{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, (uint32_t)n};
            assert(client->externalMethod(10, &r) == kIOReturnSuccess && r.structureOutputSize == n + 8);
            IOExternalMethodArguments q{wrapIn, 2, nullptr, 0, back, sizeof back, nullptr, 0, wrapped, r.structureOutputSize};
            assert(client->externalMethod(11, &q) == kIOReturnSuccess && q.structureOutputSize == n && !memcmp(back, big, n));
        }
        IOExternalMethodArguments tooBig{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 257};
        assert(client->externalMethod(10, &tooBig) == kIOReturnBadArgument);
        IOExternalMethodArguments empty{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 0};
        assert(client->externalMethod(10, &empty) == kIOReturnBadArgument);
        IOExternalMethodArguments noScalar{wrapIn, 1, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 32};
        assert(client->externalMethod(10, &noScalar) == kIOReturnBadArgument);
        IOExternalMethodArguments shortOut{wrapIn, 2, wrapOut, 1, wrapped, 39, nullptr, 0, big, 32};
        assert(client->externalMethod(10, &shortOut) == kIOReturnNoSpace);
        IOExternalMethodArguments shortBlob{wrapIn, 2, nullptr, 0, back, sizeof back, nullptr, 0, wrapped, 8};
        assert(client->externalMethod(11, &shortBlob) == kIOReturnBadArgument);
        // The bag identifier is stable and the bookkeeping selectors succeed.
        uint8_t uuid[16];
        uint64_t bag[1] = {0};
        IOExternalMethodArguments id{bag, 1, nullptr, 0, uuid, sizeof uuid};
        assert(client->externalMethod(23, &id) == kIOReturnSuccess && id.structureOutputSize == 16 && hex(uuid, 16) == EXPECTED_UUID);
        uint64_t generation[1] = {9};
        IOExternalMethodArguments gen{wrapIn, 2, generation, 1, nullptr, 0};
        assert(client->externalMethod(40, &gen) == kIOReturnSuccess && generation[0] == 0);
        IOExternalMethodArguments flow{bag, 1, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(160, &flow) == kIOReturnSuccess);
        // Pin -501 behavior on other supported selectors (7, 10/11, 12, 23, 40) so cross-selector semantics stay explicit.
        uint64_t user501[2] = {static_cast<uint64_t>(static_cast<int64_t>(-501)), 7};
        outScalar[0] = 0;
        IOExternalMethodArguments lock501{user501, 1, outScalar, 1, nullptr, 0};
        assert(client->externalMethod(7, &lock501) == kIOReturnSuccess && outScalar[0] == 4);
        IOExternalMethodArguments unlock501{user501, 1, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(12, &unlock501) == kIOReturnSuccess);
        uint8_t uuid501[16] = {};
        IOExternalMethodArguments bag501{user501, 1, nullptr, 0, uuid501, sizeof uuid501};
        assert(client->externalMethod(23, &bag501) == kIOReturnSuccess && hex(uuid501, 16) == EXPECTED_UUID);
        uint64_t genOut[1] = {77};
        IOExternalMethodArguments gen501{user501, 2, genOut, 1, nullptr, 0};
        assert(client->externalMethod(40, &gen501) == kIOReturnSuccess && genOut[0] == 0);
        IOExternalMethodArguments wrap501{user501, 2, wrapOut, 1, blob, sizeof blob, nullptr, 0, key, sizeof key};
        assert(client->externalMethod(10, &wrap501) == kIOReturnSuccess && hex(blob, 48) == EXPECTED_BLOB);
        // aks_get_configuration (selector 31) with identity: exact 127-byte macOS DER SET (7 ints + guuid + uuuid).
        {
            uint64_t devBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-3))};
            IOExternalMethodArguments cfg{devBag, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(31, &cfg) == kIOReturnSuccess && cfg.structureOutputSize == 127);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decode_any(buffer, cfg.structureOutputSize, ints, &octs));
            assert(ints.size() == 7 && octs.size() == 2);
            assert(ints["gp"] == 0 && ints["cpg"] == 0 && ints["etp"] == 172800 && ints["epp"] == 604800 &&
                   ints["mua"] == 10 && ints["cf"] == 1 && ints["bd"] == 5);
            assert(octs["guuid"] == EXPECTED_GUUID && octs["uuuid"] == EXPECTED_UUID);
            // Large output descriptor path (libaks passes 0x8000-byte outBuf -> unprepared IOKit IOMemoryDescriptor).
            IOMemoryDescriptor desc;
            IOExternalMethodArguments cfgD{devBag, 1, nullptr, 0, nullptr, 0, &desc, 0};
            assert(client->externalMethod(31, &cfgD) == kIOReturnSuccess && cfgD.structureOutputDescriptorSize == 127);
            assert(desc.prepares == 1 && desc.completes == 1 && desc.wireCount == 0);
            // Descriptor prepare() failure and short writeBytes() must fail cleanly without leaking a wire.
            IOMemoryDescriptor prepFail; prepFail.prepareResult = kIOReturnVMError;
            IOExternalMethodArguments cfgPF{devBag, 1, nullptr, 0, nullptr, 0, &prepFail, 0};
            assert(client->externalMethod(31, &cfgPF) == kIOReturnVMError);
            assert(prepFail.prepares == 0 && prepFail.completes == 0 && prepFail.wireCount == 0);
            IOMemoryDescriptor shortWr; shortWr.maxWrite = 16;
            IOExternalMethodArguments cfgSW{devBag, 1, nullptr, 0, nullptr, 0, &shortWr, 0};
            assert(client->externalMethod(31, &cfgSW) == kIOReturnVMError);
            assert(shortWr.prepares == 1 && shortWr.completes == 1 && shortWr.wireCount == 0);
            // Per-user bag returns kIOReturnNotFound on macOS; bad args / small buffer rejected cleanly.
            IOExternalMethodArguments cfg501{user501, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(31, &cfg501) == (IOReturn)0xe00002f0);
            IOExternalMethodArguments cfgNull{nullptr, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(31, &cfgNull) == kIOReturnBadArgument);
            IOExternalMethodArguments cfgBadOut{devBag, 1, outScalar, 1, buffer, sizeof buffer};
            assert(client->externalMethod(31, &cfgBadOut) == kIOReturnBadArgument);
            IOExternalMethodArguments cfgSmall{devBag, 1, nullptr, 0, buffer, 32};
            assert(client->externalMethod(31, &cfgSmall) == kIOReturnNoSpace);
        }
    }
    testSelector43(client);
    testIdentityFileSafeguard();

    assert(client->clientClose() == kIOReturnSuccess && static_cast<IOUserClient *>(client)->terminated);
    assert(g_calls > 10 && g_detailCalls == g_calls);
    client->release();
    delete device;
    AppleKeyStore failed;
    failed.baseOK = false;
    assert(!failed.start(nullptr) && !failed.publications && !failed.properties);
    for (unsigned which : {1u, 2u}) {
        AppleKeyStore propertyFailure;
        propertyFailure.failProperty = which;
        assert(!propertyFailure.start(nullptr));
        assert(!propertyFailure.publications && propertyFailure.stops == 1);
    }
}
''').replace('EXPECTED_BLOB', '"' + expected_blob + '"').replace('EXPECTED_UUID', '"' + expected_uuid + '"').replace('EXPECTED_GUUID', '"' + expected_guuid + '"'))

    # Minimal-callback check: verifies weak_import absence on both macOS (default NotFound / sel 43 off)
    # and iPadOS/iOS (default Success / sel 43 on).
    (work / "test_minimal.cpp").write_text(r'''
#include <cassert>
#include <initializer_list>
#include "test_state.h"
#include "NativeKeyStoreEvents.cpp"

int main() {
    auto *device = static_cast<AppleKeyStore *>(native_keyevents_allocate());
    assert(device->start(nullptr));
    IOUserClient *client = nullptr;
    assert(device->newUserClient(nullptr, nullptr, 0, nullptr, &client) == kIOReturnSuccess && client);
    uint8_t buffer[256];
    uint64_t devBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-3))};
    uint64_t sysKeychainBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-6))};
    uint64_t userBag[1] = {static_cast<uint64_t>(static_cast<int64_t>(-501))};
    for (uint32_t sel : {17u, 31u, 35u}) {
        IOExternalMethodArguments d{devBag, 1, nullptr, 0, buffer, sizeof buffer};
        assert(client->externalMethod(sel, &d) == kIOReturnSuccess);
        IOExternalMethodArguments sk{sysKeychainBag, 1, nullptr, 0, buffer, sizeof buffer};
        assert(client->externalMethod(sel, &sk) == kIOReturnSuccess);
        IOExternalMethodArguments u{userBag, 1, nullptr, 0, buffer, sizeof buffer};
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        assert(client->externalMethod(sel, &u) == (IOReturn)0xe00002f0);
#else
        assert(client->externalMethod(sel, &u) == kIOReturnSuccess);
#endif
    }
    uint64_t nullUnlock[4] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0, 0, 0};
    IOExternalMethodArguments devLock{devBag, 1, nullptr, 0, nullptr, 0};
    IOExternalMethodArguments nu{nullUnlock, 4, nullptr, 0, nullptr, 0};
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    assert(client->externalMethod(8, &devLock) == kIOReturnSuccess);
    assert(client->externalMethod(9, &nu) == (IOReturn)0xe00002e2);
#else
    assert(client->externalMethod(8, &devLock) == (IOReturn)0xe00002c7);
    assert(client->externalMethod(9, &nu) == kIOReturnSuccess);
#endif
    // Selector 43 default gating: disabled on macOS, enabled on iPadOS/iOS.
    // Encode minimal "oc" request: SET { SEQ { "bc", 4 }, SEQ { "kt", 0 }, SEQ { "o", "oc" } }.
    uint8_t ocReq[64], scratch[64];
    uint8_t bcRaw[8], ktRaw[8], oRaw[8];
    unixnu::aks_refkey::DerBuf bcB{bcRaw, sizeof bcRaw}, ktB{ktRaw, sizeof ktRaw}, oB{oRaw, sizeof oRaw}, reqB{ocReq, sizeof ocReq};
    unixnu::aks_refkey::writeInt(bcB, 4);
    unixnu::aks_refkey::writeInt(ktB, 0);
    unixnu::aks_refkey::writeUtf8(oB, "oc");
    unixnu::aks_refkey::DictEntrySpec specs[3] = {{"bc", bcB.view()}, {"kt", ktB.view()}, {"o", oB.view()}};
    assert(unixnu::aks_refkey::writeSortedDict(reqB, specs, 3, scratch, sizeof scratch));
    IOExternalMethodArguments rkArgs{devBag, 1, nullptr, 0, buffer, sizeof buffer, nullptr, 0, reqB.data, (uint32_t)reqB.len};
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    assert(client->externalMethod(43, &rkArgs) == (IOReturn)0xe00002c7);
#else
    assert(client->externalMethod(43, &rkArgs) == kIOReturnSuccess && rkArgs.structureOutputSize > 20);
#endif
    assert(g_calls == 12 && g_detailCalls == 0);
    assert(client->clientClose() == kIOReturnSuccess);
    client->release();
    delete device;
}
''')

    common_flags = ["c++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-DNATIVE_AKS_HOST_TEST=1", "-fsanitize=address,undefined",
                    "-I", str(work), "-I", str(root)]
    subprocess.run([*common_flags, "-DXNU_TARGET_OS_OSX=1",
                    str(work / "test_full.cpp"), str(work / "callbacks_full.cpp"),
                    "-o", str(work / "test_full")], check=True)
    subprocess.run([str(work / "test_full")], check=True)

    weak_flags = ["-Wl,-U,_native_aks_per_user_not_found", "-Wl,-U,_native_aks_soft_screen_lock",
                  "-Wl,-U,_native_aks_call_detail"]
    for osx in (1, 0):
        out_bin = work / f"test_minimal_{osx}"
        subprocess.run([*common_flags, f"-DXNU_TARGET_OS_OSX={osx}", *weak_flags,
                        str(work / "test_minimal.cpp"), str(work / "callbacks_minimal.cpp"),
                        "-o", str(out_bin)], check=True)
        subprocess.run([str(out_bin)], check=True)

print("PASS: closed boundary, state/per-user/soft-lock, wrap/unwrap, selector 43 DER/ACL encrypted ref-keys, and identity file safeguard")
