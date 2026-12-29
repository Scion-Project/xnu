/*
 * hakios.keystore.h: the saved finger's way into the key store (iokit/Kernel/MiniAppleKeyStore.cpp), for the driver of a phone's
 * fingerprint reader alone (scion-kernel's drivers/soc/exynos/hakios.exynos_tee.c). No selector and no sysctl leads here.
 */
#ifndef _SYS_HAKIOS_KEYSTORE_H_
#define _SYS_HAKIOS_KEYSTORE_H_

#include <stdbool.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
int hakios_keystore_finger_may(void);                   /* 0: a finger may unlock now; else why not (enum finger_may) */
bool hakios_keystore_finger_unlock(void);               /* the saved finger was seen; false: it may not unlock */
unsigned int hakios_keystore_finger_miss(void);         /* another finger was; returns how many in a row */
void hakios_keystore_finger_set(bool on, bool saved, bool newOne);      /* the switch, and whether a finger is saved */
void hakios_keystore_finger_watch(void (*kick)(void));  /* called when that may have changed */
__END_DECLS

#endif
