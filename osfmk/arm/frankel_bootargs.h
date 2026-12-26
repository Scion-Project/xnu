/*
 * The Pixel 10's built-in boot arguments: what iOS 27 needs of this layer on any board, and nothing that starts a driver
 * or names a root. Each is appended to the loader's line unless that line names it (arm_init.c). Included there only.
 *
 * Not here on purpose: rd=, ufs_root=, rootrw= and ufs_native_allow= (a root, and leave to write it, are the image's to
 * name), every lga_ argument, and the S9's drivers, which this board's kernel refuses (bsd/dev/frankel_stubs.c).
 */
#ifndef _ARM_FRANKEL_BOOTARGS_H_
#define _ARM_FRANKEL_BOOTARGS_H_

#include <arm64/sweet_speed.h>

/*
 * sweetspeed=0x13580d21, a sum of osfmk/arm64/sweet_speed.h's bits: IORTC, PROCLOG, NO_KQWL_LIMIT, FB_DEADLINE, FB_CAV,
 * FB_SEED_CLEAN, PCLASS, AKS_NOPASSCODE, PURGEABLE, SBX_EXT, SURFACE_LIMITS. The S9's instruction emulation, core,
 * panel, GPU and test bits are left out.
 */
_Static_assert(0x13580d21u == (SWEET_SPEED_IORTC | SWEET_SPEED_PROCLOG | SWEET_SPEED_NO_KQWL_LIMIT | SWEET_SPEED_FB_DEADLINE |
    SWEET_SPEED_FB_CAV | SWEET_SPEED_FB_SEED_CLEAN | SWEET_SPEED_PCLASS | SWEET_SPEED_AKS_NOPASSCODE |
    SWEET_SPEED_PURGEABLE | SWEET_SPEED_SBX_EXT | SWEET_SPEED_SURFACE_LIMITS), "sweetspeed= below is not the sum of its names");

static const char frankel_default_bootargs[] =
    "cs_enforcement_disable=1 cs_integrity_skip=1 ignition_level=1 launchd_unsecure_cache=1 persona_lax=1 wdt=-1 "
    "sweetacl=1 sweetatpath=1 sweet_priv_ent=1 sweetmanifest=1 sweetsyscfg=1 sweetsurfdim=16777216 sweetspeed=0x13580d21 "
    /* the screen: the panel's own 1080x2424, no kernel text over it once iOS has drawn, lit unless Power turned it off */
    "sweetfb_native=1 sweetfb_noconsole=1 a5fb_keep_on=1 "
    /* the backlight service CoreBrightness needs before iOS turns the screen off at a lock */
    "backlight=1 "
    /*
     * Two the S9's list has had all along. sweetfb_align=1: the display's DisplayPipePlaneBaseAlignment is a dictionary; as a
     * plain number it ends mediaplaybackd at the start of every film (SweetFramebuffer.cpp). decmpfs_lz4=1: files compressed
     * as type 16 can be read; without it the app switcher's saved pictures of apps are white.
     */
    "sweetfb_align=1 decmpfs_lz4=1";

#endif /* _ARM_FRANKEL_BOOTARGS_H_ */
