/*
 * SPDX-License-Identifier: MIT-0
 *
 * Between SweetKeyStore.cpp (what Scion's AppleKeyStore answers itself), NativeKeyStoreEvents.cpp (the key store: UniXNU's
 * AppleKeyStoreState) and SweetKeyStoreBoard.cpp (what they need of the kernel and the phone). tools/aks/ has another
 * implementation of the last one, for the host tests.
 */
#ifndef _SWEET_KEYSTORE_BOARD_H
#define _SWEET_KEYSTORE_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the boot arguments aks (1), aks-refkey (1), aks-keybag (0), passcode-reset (0) */
enum sweet_aks_args { SWEET_AKS_ARG_WRAP, SWEET_AKS_ARG_REFKEY, SWEET_AKS_ARG_KEYBAG, SWEET_AKS_ARG_RESET };

#ifdef __cplusplus
class IOService;
struct IOExternalMethodArguments;
namespace unixnu { namespace aks_keybag { struct KeybagCallbacks; } }

extern "C" {
/* asked or told by NativeKeyStoreEvents.cpp, which declares them itself, as upstream does its own: SweetKeyStore.cpp, */
bool native_aks_board_answer(uint32_t selector, struct IOExternalMethodArguments *args, int *result);
void native_aks_call(uint32_t selector, int32_t result);
void native_aks_call_detail(uint32_t selector, uint32_t scalars, uint64_t scalar0, int32_t result);
void native_aks_opened(void);
/* SweetKeyStoreBinding.cpp */
void native_aks_board_callbacks(unixnu::aks_keybag::KeybagCallbacks *cb);
/* and SweetKeyStoreBoard.cpp */
void native_aks_board_service(IOService *service);
bool native_aks_keybag_write_slot(uint32_t index, const uint8_t slot[4096]);

/* NativeKeyStoreEvents.cpp, for a host test: the service */
IOService *native_keyevents_allocate(void);
#endif

/* SweetKeyStoreBoard.cpp */
uint32_t sweet_aks_arg(enum sweet_aks_args which);
void sweet_aks_keybag_load(void);                               /* aks-keybag=1: the keybag's file, once it can be read */
void sweet_aks_message(uint32_t message);                       /* to the service's clients (MKBEventsRegister) */
void sweet_aks_log_call(uint32_t selector, uint32_t scalars, uint64_t scalar0, int32_t result);
size_t native_aks_device_id(uint8_t *out, size_t capacity);     /* 32 bytes derived from the hardware, or 0: this board has none */
int native_aks_keybag_copyin(uint64_t address, void *out, size_t length);

/* NativeKeyStoreEvents.cpp */
int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1);
int32_t native_aks_unlock_passcode_kernel(const uint8_t *passcode, size_t length);
int32_t native_aks_verify_passcode_kernel(const uint8_t *passcode, size_t length);
int32_t native_aks_set_passcode_kernel(const uint8_t *old_passcode, size_t old_length,
    const uint8_t *new_passcode, size_t new_length, uint32_t kdf);
int32_t native_aks_remove_passcode_kernel(const uint8_t *old_passcode, size_t old_length);
void native_aks_query_keybag_state(bool *has_passcode, bool *locked, uint32_t *failed, uint32_t *blocked);

/* SweetKeyStore.cpp */
int native_aks_keybag_enabled(void);
int native_aks_passcode_reset(void);

/* SweetKeyStoreBoard.cpp, for a driver: a board whose hardware number is behind a driver: the driver's function that reads it (bytes written, or 0) */
void sweet_aks_register_hardware_number(size_t (*read)(uint8_t *out, size_t capacity));
#ifdef __cplusplus
}
#endif

#endif /* _SWEET_KEYSTORE_BOARD_H */
