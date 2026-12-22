/*
 * Boot-arg sweetspeed bit flags (parsed once in osfmk/arm64/sweet_a64e.c).
 * All bits default to 0 unless explicitly requested via boot-args.
 */
#ifndef _ARM64_SWEET_SPEED_H_
#define _ARM64_SWEET_SPEED_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t sweet_speed_flags(void);

#ifdef __cplusplus
}
#endif

#define SWEET_SPEED_IORTC               0x00000001u     /*      1: skip 30 s wait for IORTC resource */
#define SWEET_SPEED_FP16                0x00000002u     /*      2: emulate FP16 instructions on M3 instead of A55 pin */
#define SWEET_SPEED_PACGA               0x00000004u     /*      4: emulate PACGA as Xn & 0xffffffff00000000 */
#define SWEET_SPEED_BOOTLOG             0x00000008u     /*      8: print "SBBOOT <ms> ms: ..." boot timing lines */
#define SWEET_SPEED_PINLOG              0x00000010u     /*     16: log M3->A55 FP16 thread pins ("STARLTE PIN") */
#define SWEET_SPEED_PROCLOG             0x00000020u     /*     32: process signal / exit / spawn resource limit logs */
#define SWEET_SPEED_GPU_ASYNC           0x00000040u     /*     64: async GPU submits (StarbiteMali selectors 0x105/0x106) */
#define SWEET_SPEED_PREWARM             0x00000080u     /*    128: prewarm GL/UI binaries into page cache at root mount */
#define SWEET_SPEED_NO_KQWL_LIMIT       0x00000100u     /*    256: drop launchd kqworkloop spawn limits */
#define SWEET_SPEED_PANEL               0x00000200u     /*    512: S6E3HA8 panel driver & rarer IOMFB selector logging */
#define SWEET_SPEED_FB_DEADLINE         0x00000400u     /*   1024: framebuffer 60 Hz timer keeps an absolute deadline */
#define SWEET_SPEED_FB_CAV              0x00000800u     /*   2048: CoreAnimation pacing aids (IOMFBDisplayRefresh) */
#define SWEET_SPEED_SWIPE_BENCH         0x00001000u     /*   4096: scripted touch input (script 5, frame-rate run) */
#define SWEET_SPEED_SWIPE_BRIGHT        0x00002000u     /*   8192: scripted touch input (script 6, brightness slider) */
#define SWEET_SPEED_PROF                0x00004000u     /*  16384: 1 ms per-CPU sampler & FB vsync gap histogram */
#define SWEET_SPEED_RAM_CANARY          0x00008000u     /*  32768: enable extra RAM canary pages */
#define SWEET_SPEED_CORES_0XF1          0x00010000u     /*  65536: recommend cpu0 + four M3s (0xf1) after boot */
#define SWEET_SPEED_LIT_FLOOR           0x00020000u     /* 131072: A55 cpufreq governor floor 1456 MHz */
#define SWEET_SPEED_GPU_QUEUE           0x00040000u     /* 262144: queued GPU app command-chain worker (starlte_gpu.c) */
#define SWEET_SPEED_FB_SEED_CLEAN       0x00080000u     /* 524288: cache-clean presented frame only when IOSurface seed changed */
#define SWEET_SPEED_PCLASS              0x00100000u     /* 0x100000: HFS+ data-protection class xattr bookkeeping */
#define SWEET_SPEED_CPROTECT            0x00200000u     /* 0x200000: mark data mount MNT_CPROTECT */
#define SWEET_SPEED_AKS_NOPASSCODE      0x00400000u     /* 0x400000: no effect: SweetKeyStore always answers so without a passcode */
#define SWEET_SPEED_SURFACE_RESNAP      0x00800000u     /* 8388608: resnapshot unwireable IOSurface client memory */
#define SWEET_SPEED_PURGEABLE           0x01000000u     /* 0x1000000: accept APFS purgeable fsctls on HFS+ */
#define SWEET_SPEED_SBX_EXT             0x02000000u     /* 0x2000000: issue/consume dummy sandbox extension handles */
#define SWEET_SPEED_KEYSTORE_PASSCODE   0x04000000u     /* 0x4000000: no effect, never used (a passcode is aks-keybag=1) */
#define SWEET_SPEED_GPU_MEM_CAP         0x08000000u     /* 134217728: cap wired GPU buffer memory per client/total */
#define SWEET_SPEED_SURFACE_LIMITS      0x10000000u     /* 268435456: return IOSurface limits (sel 13) to iOS callers */

#endif /* _ARM64_SWEET_SPEED_H_ */
