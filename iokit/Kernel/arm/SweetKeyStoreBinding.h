/*
 * SPDX-License-Identifier: MIT-0
 *
 * The one place where the keybag (NativeKeyStoreKeybag.h, aks-keybag=1) is bound to the phone: every key that opens a bag
 * goes through a back end's tangle(). There is one back end in this kernel, in software (SweetKeyStoreBinding.cpp): it mixes
 * in the hardware number, which any program with the kernel's rights can read. A driver can register a second one whose
 * secret this kernel never sees, a key a trusted environment made and keeps.
 *
 *   passcode - Argon2id - tangle - KEK - AES key wrap - the bag's master key - the class keys
 *
 * A bag records the type, the version and the id of what it was made with. One made with something this kernel does not have
 * (or that has not registered yet) stays shut and is not written over; it is looked at again when a client opens. A back end
 * that is registered is the one new records use, so a bag made in software moves to it when its passcode is next changed.
 * C and C++.
 */
#ifndef _SWEET_KEYSTORE_BINDING_H
#define _SWEET_KEYSTORE_BINDING_H

#include <stdint.h>

enum {                                  /* in the bag: never reuse a number */
	SWEET_AKS_BIND_SOFTWARE = 1,
	SWEET_AKS_BIND_KEYMINT = 2,     /* reserved: a key of the stock KeyMint service. Not written */
};
#define SWEET_AKS_BIND_ID_BYTES 16

/* what the two functions below return. Neither of the last two counts as a wrong passcode */
#define SWEET_AKS_BIND_OK       0
#define SWEET_AKS_BIND_FAILED   ((int32_t)0xe00002bc)   /* no answer, or no such key: the bag stays shut */
#define SWEET_AKS_BIND_WAIT     ((int32_t)0xe007c008)   /* the back end limits guesses, and refuses this one for now */

struct sweet_aks_binding {
	uint32_t type, version;
	/* the back end's key on this phone, made if there is none: its id. The same one each time while the key exists */
	int32_t (*prepare)(uint8_t id[SWEET_AKS_BIND_ID_BYTES]);
	/* 32 bytes that need that key and `in`; the same for the same `in`, for ever. Called on a caller's thread; may sleep */
	int32_t (*tangle)(const uint8_t id[SWEET_AKS_BIND_ID_BYTES], const uint8_t in[32], uint8_t out[32]);
};

#ifdef __cplusplus
extern "C"
#endif
void sweet_aks_register_binding(const struct sweet_aks_binding *back_end);

#endif /* _SWEET_KEYSTORE_BINDING_H */
