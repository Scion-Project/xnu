/*
 * SPDX-License-Identifier: MIT-0
 *
 * The keybag's binding to the phone (SweetKeyStoreBinding.h): the software back end, and the calls the keybag makes to
 * whichever back end a bag names. Host-tested with the rest (tools/aks).
 */
#ifndef NATIVE_AKS_HOST_TEST
#include <pexpert/arm64/board_config.h>
#endif

#if defined(SWEET) || defined(NATIVE_AKS_HOST_TEST)
#include "SweetKeyStoreBinding.h"
#include "SweetKeyStoreBoard.h"
#include "NativeKeyStoreKeybag.h"

using unixnu::aks_crypto::Sha256;
using unixnu::aks_crypto::wipeMemory;
using unixnu::aks_keybag::BindRecord;
using unixnu::aks_keybag::KeybagCallbacks;

/* * * * * the software back end: a hash of the hardware number (SweetKeyStoreBoard.cpp) and the input */

static int32_t
software_prepare(uint8_t id[SWEET_AKS_BIND_ID_BYTES])
{
	memset(id, 0, SWEET_AKS_BIND_ID_BYTES);         /* there is only one number */
	return SWEET_AKS_BIND_OK;
}

static int32_t
software_tangle(const uint8_t *, const uint8_t in[32], uint8_t out[32])
{
	static const char label[] = "Scion keybag, software binding v1";
	uint8_t number[32];
	Sha256 hash;

	if (native_aks_device_id(number, sizeof(number)) != sizeof(number)) {
		return SWEET_AKS_BIND_FAILED;
	}
	hash.update(label, sizeof(label) - 1);
	hash.update(number, sizeof(number));
	hash.update(in, 32);
	hash.final(out);
	wipeMemory(number, sizeof(number));
	return SWEET_AKS_BIND_OK;
}

static const struct sweet_aks_binding software = { SWEET_AKS_BIND_SOFTWARE, 1, software_prepare, software_tangle };

/* * * * * choosing one */

static const struct sweet_aks_binding *volatile registered;

void
sweet_aks_register_binding(const struct sweet_aks_binding *back_end)
{
	__atomic_store_n(&registered, back_end, __ATOMIC_RELEASE);
}

static const struct sweet_aks_binding *
binding_of(const BindRecord &record)
{
	const struct sweet_aks_binding *other = __atomic_load_n(&registered, __ATOMIC_ACQUIRE);

	if (other != nullptr && other->type == record.type && other->version == record.version) {
		return other;
	}
	return record.type == software.type && record.version == software.version ? &software : nullptr;
}

static bool
bind_known(void *, const BindRecord &record)
{
	return binding_of(record) != nullptr;
}

static int32_t
bind_new(void *, BindRecord &record)
{
	const struct sweet_aks_binding *b = __atomic_load_n(&registered, __ATOMIC_ACQUIRE);

	b = b != nullptr ? b : &software;
	record.type = b->type;
	record.version = b->version;
	return b->prepare(record.id);
}

/*
 * The key that opens a record. The input goes in beside the back end's answer, so that a back end with a fault leaves what
 * the passcode is worth by itself, and the record's type, version and id do, so that no two records share a key.
 */
static int32_t
bind(void *, const BindRecord &record, bool passcode, const uint8_t in[32], uint8_t out[32])
{
	static const char label[] = "Scion keybag, binding v1";
	const struct sweet_aks_binding *b = binding_of(record);
	uint8_t answer[32] = {}, head[9];
	Sha256 hash;
	int32_t status;

	status = b != nullptr ? b->tangle(record.id, in, answer) : SWEET_AKS_BIND_FAILED;
	if (status == SWEET_AKS_BIND_OK) {
		unixnu::aks_crypto::storeLe32(head, record.type);
		unixnu::aks_crypto::storeLe32(head + 4, record.version);
		head[8] = passcode;
		hash.update(label, sizeof(label) - 1);
		hash.update(head, sizeof(head));
		hash.update(record.id, sizeof(record.id));
		hash.update(in, 32);
		hash.update(answer, sizeof(answer));
		hash.final(out);
	}
	wipeMemory(answer, sizeof(answer));
	return status == SWEET_AKS_BIND_OK || status == SWEET_AKS_BIND_WAIT ? status : SWEET_AKS_BIND_FAILED;
}

void
native_aks_board_callbacks(KeybagCallbacks *cb)
{
	cb->bindKnown = bind_known;
	cb->bindNew = bind_new;
	cb->bind = bind;
}
#endif /* SWEET */
