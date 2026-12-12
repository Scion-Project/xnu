/*
 * Galaxy S9 (STARLTE) vibration motor on iOS 27: bsd/dev/starlte_haptic.c (boot-arg haptics=1; haptics=2 a dry run).
 */
#ifndef _SYS_HAKIOS_STARLTE_HAPTIC_H_
#define _SYS_HAKIOS_STARLTE_HAPTIC_H_

#ifdef __cplusplus
extern "C" {
#endif

/* from IOKitBSDInit (STARLTE), before user space: /dev/hakios-haptic made; with haptics=1 the motor set up. Off: nothing. */
void starlte_haptic_init(void);
/* from starlte_reboot_recovery(): the motor still (the PWM stopped, its boost off); MMIO only, no lock, no bus. */
void starlte_haptic_quiesce(void);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_HAKIOS_STARLTE_HAPTIC_H_ */
