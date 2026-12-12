/*
 * Galaxy S9 (STARLTE) flashlight on iOS 27: bsd/dev/starlte_torch.c (boot-arg torch=1).
 */
#ifndef _SYS_HAKIOS_STARLTE_TORCH_H_
#define _SYS_HAKIOS_STARLTE_TORCH_H_

#ifdef __cplusplus
extern "C" {
#endif

/* from IOKitBSDInit (STARLTE), before the camera driver: the S2MPB02's torch set up once, /dev/hakios-torch made. Off: nothing. */
void starlte_torch_init(void);
/* from starlte_reboot_recovery(): dark (both of the LED's pins low); MMIO only, no lock, no bus. */
void starlte_torch_quiesce(void);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_HAKIOS_STARLTE_TORCH_H_ */
