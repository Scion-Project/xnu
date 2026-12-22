/*
 * Copyright (c) 2007-2024 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * @OSF_COPYRIGHT@
 */

#include <debug.h>
#include <mach_ldebug.h>
#include <mach_kdp.h>

#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/timer_queue.h>
#include <kern/processor.h>
#include <kern/startup.h>
#include <kern/debug.h>
#include <kern/monotonic.h>
#include <prng/random.h>
#include <machine/machine_routines.h>
#include <machine/commpage.h>
#include <machine/config.h>
#if HIBERNATION
#include <machine/pal_hibernate.h>
#endif /* HIBERNATION */
/* ARM64_TODO unify boot.h */
#if __arm64__
#include <pexpert/arm64/apt_msg.h>
#include <pexpert/arm64/boot.h>
#include <arm64/amcc_rorgn.h>
#else
#error Unsupported arch
#endif
#include <pexpert/arm/consistent_debug.h>
#include <pexpert/device_tree.h>
#include <arm64/proc_reg.h>
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
#include <arm64/sweet_early.h>
#include <arm64/sweet_a64e.h>
#endif
#include <arm/pmap.h>
#include <arm/caches_internal.h>
#include <arm/cpu_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpuid_internal.h>
#include <arm/misc_protos.h>
#include <arm/machine_cpu.h>
#include <arm/rtclock.h>
#include <vm/vm_map.h>

#include <libkern/kernel_mach_header.h>
#include <libkern/stack_protector.h>
#include <libkern/section_keywords.h>
#include <san/kasan.h>
#include <sys/kdebug.h>

#include <pexpert/pexpert.h>

#include <console/serial_protos.h>
#if defined(__arm64__)
#include <arm64/sweet_c2.h>
#endif

#if CONFIG_TELEMETRY
#include <kern/telemetry.h>
#endif

#if KPERF
#include <kperf/kptimer.h>
#endif /* KPERF */

#if HIBERNATION
#include <IOKit/IOPlatformExpert.h>
#endif /* HIBERNATION */

extern void     patch_low_glo(void);
extern int      serial_init(void);
extern void sleep_token_buffer_init(void);

extern vm_offset_t intstack_top;
#if __arm64__
extern vm_offset_t excepstack_top;
#endif

extern const char version[];
extern const char version_variant[];
extern int      disableConsoleOutput;

int             pc_trace_buf[PC_TRACE_BUF_SIZE] = {0};
int             pc_trace_cnt = PC_TRACE_BUF_SIZE;
int             debug_task;

SECURITY_READ_ONLY_LATE(bool) static_kernelcache = false;

TUNABLE(bool, restore_boot, "-restore", false);

#if HAS_BP_RET
/* Enable both branch target retention (0x2) and branch direction retention (0x1) across sleep */
uint32_t bp_ret = 3;
extern void set_bp_ret(void);
#endif

#if SCHED_HYGIENE_DEBUG

#if XNU_PLATFORM_iPhoneOS
#define DEFAULT_INTERRUPT_MASKED_TIMEOUT 12000   /* 500us */
#elif XNU_PLATFORM_XROS
#define DEFAULT_INTERRUPT_MASKED_TIMEOUT 12000   /* 500us */
#else
#define DEFAULT_INTERRUPT_MASKED_TIMEOUT 0xd0000 /* 35.499ms */
#endif /* XNU_PLATFORM_iPhoneOS */

TUNABLE_DT_WRITEABLE(sched_hygiene_mode_t, interrupt_masked_debug_mode,
    "machine-timeouts", "interrupt-masked-debug-mode",
    "interrupt-masked-debug-mode",
    SCHED_HYGIENE_MODE_PANIC,
    TUNABLE_DT_CHECK_CHOSEN);

MACHINE_TIMEOUT_DEV_WRITEABLE(interrupt_masked_timeout, "interrupt-masked",
    DEFAULT_INTERRUPT_MASKED_TIMEOUT, MACHINE_TIMEOUT_UNIT_TIMEBASE,
    NULL);
#if __arm64__
#define SSHOT_INTERRUPT_MASKED_TIMEOUT 0xf9999 /* 64-bit: 42.599ms */
#endif
MACHINE_TIMEOUT_DEV_WRITEABLE(stackshot_interrupt_masked_timeout, "sshot-interrupt-masked",
    SSHOT_INTERRUPT_MASKED_TIMEOUT, MACHINE_TIMEOUT_UNIT_TIMEBASE,
    NULL);
#undef SSHOT_INTERRUPT_MASKED_TIMEOUT
#endif

/*
 * A 6-second timeout will give the watchdog code a chance to run
 * before a panic is triggered by the xcall routine.
 */
#define XCALL_ACK_TIMEOUT_NS ((uint64_t) 6000000000)
uint64_t xcall_ack_timeout_abstime;

#ifndef __BUILDING_XNU_LIBRARY__
#define BOOTARGS_SECTION_ATTR __attribute__((section("__DATA, __const")))
#else /* __BUILDING_XNU_LIBRARY__ */
/* Special segments are not used when building for user-mode */
#define BOOTARGS_SECTION_ATTR
#endif /* __BUILDING_XNU_LIBRARY__ */

boot_args const_boot_args BOOTARGS_SECTION_ATTR;
boot_args      *BootArgs BOOTARGS_SECTION_ATTR;

TUNABLE(uint32_t, arm_diag, "diag", 0);

#if defined(FRANKEL)
#include <arm/frankel_bootargs.h>          /* the Pixel 10's own list; the S9's is below */
#define BOARD_DEFAULT_BOOTARGS frankel_default_bootargs
#elif defined(STARLTE)
#define BOARD_DEFAULT_BOOTARGS starlte_default_bootargs
#endif
#if defined(STARLTE)
/*
 * The Galaxy S9's known-good settings, built in.
 *
 * The loader hands over a 608-byte command line (its boot_args is the older layout; this kernel's line is
 * BOOT_LINE_LENGTH long), and the S9's settings alone fill almost all of it, so a test line had to drop
 * one setting to add another. Each argument below is appended, unless the loader's line already names it, to
 * the kernel's effective line: starlte_boot_line, a buffer of its own (PE_BOOT_ARGS_LENGTH bytes) that holds the
 * longest loader line and every default together, so no default is ever left out for room. PE_boot_args()
 * returns it, so PE_parse_boot_argn and kern.bootargs (user space: launchd) read the loader's arguments and the
 * defaults as one line, as before. boot_args' own CommandLine keeps the loader's line as it came.
 * "sweetpanic=1" is one of them on purpose: without it a panic leaves the phone on its last frame until someone holds
 * the keys (the USB console's "return" works either way since 9 November). It took the place of sweetreboot=86400,
 * which armed the same way out but also reset every boot into TWRP after a day: a test line that wants that names
 * sweetreboot= itself (tools/ios27/cmdline/starlte-*.txt do), and sweetwdog= is the way out of a hang.
 * Naming "sweetdef" on the loader's line (sweetdef=0) leaves the line exactly as the loader gave it.
 */
static const char starlte_default_bootargs[] =
    "debug=0xc serial=3 cpus=8 rd=ufsroot0 ufsroot=USERDATA ufsrw=1 rootrw=1 "
    "cs_enforcement_disable=1 ignition_level=1 launchd_unsecure_cache=1 wdt=-1 "
    "a5fb_keep_on=1 sweetfb_scale=1 sweetfb_lw=828 sweetfb_lh=1792 a5fb_noconsole=1 a5fb_hz=60 sweetfb_gpu=1 "
    "vm_compression_limit=196608 cs_integrity_skip=1 sweetmemscale=4 sweetacl=1 sweetpanic=1 usb_gadget=5 "
    "sweetinject=/usr/lib/s.dylib,backboardd,Preferences;/usr/lib/m.dylib,@bundle,-MobileSafari,-Photos,-com.apple.WebKit.WebContent,-IDSBlastDoorService;/usr/lib/b.dylib,backboardd "
    "sbprof=0 sbmtl=1 extra_ram=1 extra_ram_mask=127 cpufreq_gov=1 cpufreq_gov_big_min=1794000 "
    "sweetm3unpin=2 sweetspeed=459114495 " /* both S9s' line since 20 December 2026 (below); before: 24217599 = 0x187FF | 0x100000 (HFS pclass) | 0x200000 (MNT_CPROTECT) | 0x400000 (SweetKeyStore sls=3) | 0x1000000 (APFS purgeable fsctl) */
    /*
     * The S9's own hardware, on by default since 17 November 2026 so that one image has all of it to test together
     * (each was merged off; a run turns one off again by naming it on the loader's line: cp=0, abox=0, ...).
     * Appended last on purpose: when the loader's line leaves no room, these are the ones left out.
     * The temperatures read, the GPU's clock and the cores slowed by them, and a run ended at 110 C (tmu=3: until now
     * this tree read none by default and nothing stopped a hot run).
     * Sensors and rotation; restart and power off from iOS; the battery's gauge and the PMIC's clock, both read only;
     * Sileo's installs (persona_lax); Wi-Fi; the speakers, the codec, the microphone and Bluetooth; the modem, with its
     * NV data read from EFS READ ONLY into RAM (cp_nv=2: nothing is written to the phone) and its data context as
     * pdp_ip0 (cp_if=1: no data without cp_apn=, which only a run gives).
     */
    "tmu=3 shub=6 shub_hid=243 sweethalt=1 sweetfg=1 rtc_pmic=1 persona_lax=1 wifi_pcie=6 brcmfmac=8 "
    /* On by default since 24 November 2026: the charger guard (bsd/dev/starlte_charger.c): the charger's watchdog fed,
     * Samsung's temperature bands and limits for the charger type. Its fast-charge path (sweetafc=1) stays off. */
    "sweetchg=2 "
    "abox=8 max98512=3 cs47l93=6 abox_mic=3 abox_rmem=1 bt=7 "
    "cp=7 cp_nv=2 cp_delay=40 cp_rfs=1 cp_if=1 "
    /*
     * On by default since 18 November 2026, at the owner's word ("enable all features"; faults are for follow-ups):
     * the cameras (cam_s9=7, front and rear in one boot with cam_switch=1; without the root's camera step nothing
     * opens the device), the GPU's job interrupt (sgu_irq=1: attached and measured on a phone, 17 November), files
     * compressed as decmpfs type 16 read (decmpfs_lz4=1: the app switcher's snapshots; not yet run on a phone), and
     * dyld's @rpath for the AMFI stand-in's processes (sweetatpath=1: Books' and Podcasts' widgets).
     * Not here on purpose: sweetfb_dpp (the display's scaler: after its probe boot), sweetc2 (a core powered down has
     * never come back on a phone), gov_policy=3 and ocp_guard=4 (above 1794 MHz), sgu_depth (measured harmful).
     */
    "cam_s9=7 cam_switch=1 sgu_irq=1 decmpfs_lz4=1 sweetatpath=1 "
    /*
     * On by default since 28 November 2026, for the first gold master: what every test phone's own line has carried since
     * 18 November and was booted with on both S9s (phone 2 on 28 November: main + fork f2f59ddd, SpringBoard 21 s after the
     * flash, Wi-Fi 8 s later, 0xFE3B answered), so that a line the user makes with tools/ios27/s9/make-boot-image.sh boots
     * the same kernel as the phones. Each can still be turned off on the loader's line (bt_vsc=0, ...).
     * bt_vsc=1: answer the vendor commands iOS 27.2.1's bluetoothd sends (0xFE3B, LP-core statistics, 212 bytes).
     * bt_addr_efs=1: the phone's own Bluetooth address, read from EFS:/bluetooth/bt_addr READ ONLY (as cp_nv=2 reads the
     * modem's), instead of the chip's default address that every S9 shares.
     * sweet_priv_ent=1: privileges iOS grants by entitlement (cameracaptured, dasd, mDNSResponder, terminusd, symptomsd ...).
     * wifi_delay=10: Wi-Fi's link 10 s after the root, not 60.
     * Not here: bt_module= (the module is read from the chip's OTP when it is not named; one phone names its own to skip
     * that ~9 s wait) and sweetfb_lh= (it must match the device tree's canvas: make-boot-image.sh writes both).
     */
    "bt_vsc=1 bt_addr_efs=1 sweet_priv_ent=1 wifi_delay=10 "
    /*
     * Built in since 20 December 2026, to give the loader's 607 bytes room: the settings both S9s' lines carried, unchanged and
     * identical, through the iOS 27.3 runs of 18-20 December (phone 1 ch-27_3-appstore-v5, phone 2 ch-main-p2-b543), so that a
     * test line need not repeat them (and sweetspeed=, shub_hid=, abox_mic= above take those lines' values). Each can still be
     * set on the loader's line. Left on the line on purpose: sweetinject= (each line's own dylibs), sweetfb_lh= (the device
     * tree's canvas, written by make-boot-image.sh), sweetepoch= (the image's own time), devsh=, haptics= and torch= (asked for
     * by a line, never by default).
     */
    "sbgl=0 wifi_noise=1 sta_rejoin=3 cam_s9_cached=1 cam_idle_stop=3000 sweetsurfdim=16777216 sweetmanifest=1 sweetfb_align=1 "
    "backlight=1 cs47l93_hp=3 audio_receiver=1 shub_lcd=1 sweetwdog=60 sweetfb_fadeoff=3 sweetsyscfg=1";
#endif /* STARLTE */

#if defined(BOARD_DEFAULT_BOOTARGS)
/* STARLTE_BOOTARGS_ASSEMBLY_BEGIN: from here to ..._END builds on its own too (a host test of the line's assembly). */
static bool
starlte_bootarg_sep(char c)
{
	return c == ' ' || c == '\t';
}

/* Does a token of `line` have the name `key` (klen bytes)? "key", "key=value" and "-key" forms are whole names. */
static bool
starlte_bootarg_named(const char *line, const char *key, size_t klen)
{
	const char *p = line;

	while (*p) {
		while (starlte_bootarg_sep(*p)) {
			p++;
		}
		const char *t = p;
		while (*p && !starlte_bootarg_sep(*p) && *p != '=') {
			p++;
		}
		if ((size_t)(p - t) == klen && klen != 0 && strncmp(t, key, klen) == 0) {
			return true;
		}
		while (*p && !starlte_bootarg_sep(*p)) {
			p++;
		}
	}
	return false;
}

/*
 * A default that does not fit the kernel's line is left out, and until 17 November 2026 nothing said so: with a long
 * line from the loader the last defaults (the modem's, then the other hardware's) fell off silently and a feature
 * "did not start". Their names are kept here and said once the log is up (starlte_bootargs_report). Since
 * 18 November 2026 the effective line is long enough for the longest loader line and every default (the
 * _Static_assert below), so this is an alarm that should never fire.
 */
static char starlte_bootargs_dropped[256];
static unsigned starlte_bootargs_dropped_n;

/*
 * The effective line: the loader's line (`loader`), then each default it does not name, into `out` (outsz bytes).
 * Returns the line's length.
 */
static size_t
starlte_bootargs_assemble(char *out, size_t outsz, const char *loader, const char *d)
{
	size_t len = strlcpy(out, loader, outsz);

	if (len >= outsz) {
		len = outsz - 1;
	}
	if (starlte_bootarg_named(out, "sweetdef", 8)) {
		return len;
	}
	while (*d) {
		while (starlte_bootarg_sep(*d)) {
			d++;
		}
		const char *t = d, *k = d;
		while (*k && !starlte_bootarg_sep(*k) && *k != '=') {
			k++;
		}
		while (*d && !starlte_bootarg_sep(*d)) {
			d++;
		}
		size_t tlen = (size_t)(d - t);
		if (tlen == 0) {
			break;
		}
		if (starlte_bootarg_named(out, t, (size_t)(k - t))) {
			continue;
		}
		if (len + 1 + tlen >= outsz) {
			/* no room: its name (not its value) for the report */
			size_t nlen = (size_t)(k - t), have = strlen(starlte_bootargs_dropped);

			starlte_bootargs_dropped_n++;
			if (have + nlen + 2 < sizeof(starlte_bootargs_dropped)) {
				if (have != 0) {
					starlte_bootargs_dropped[have++] = ' ';
				}
				for (size_t i = 0; i < nlen; i++) {
					starlte_bootargs_dropped[have++] = t[i];
				}
				starlte_bootargs_dropped[have] = '\0';
			}
			continue;
		}
		if (len != 0) {
			out[len++] = ' ';
		}
		for (size_t i = 0; i < tlen; i++) {
			out[len++] = t[i];
		}
		out[len] = '\0';
	}
	return len;
}
/* STARLTE_BOOTARGS_ASSEMBLY_END */

/*
 * Every default appended costs at most its own bytes plus one separator, so the longest line the S9's loader can hand over
 * (STARLTE_LOADER_LINE: its payload's 607 bytes and the NUL, tools/ios27/s9/make-boot-image.sh) and all of
 * starlte_default_bootargs fit together: the defaults can no longer be left out for room. A default added past this budget stops
 * the build here instead of dropping silently on a phone. (Until 20 December 2026 the budget took the whole BOOT_LINE_LENGTH,
 * 1024, which no S9 loader fills; a longer line from another loader would still drop the last defaults, and say so.)
 */
#define STARLTE_LOADER_LINE 608
_Static_assert(PE_BOOT_ARGS_LENGTH >= STARLTE_LOADER_LINE + sizeof(BOARD_DEFAULT_BOOTARGS),
    "the effective boot line (PE_BOOT_ARGS_LENGTH) cannot hold the loader's line and every default");

/* Read by PE_boot_args() (pexpert/arm/pe_bootargs.c); read only once the kernel's constant data is locked down. */
char starlte_boot_line[PE_BOOT_ARGS_LENGTH] BOOTARGS_SECTION_ATTR;
static unsigned starlte_bootargs_len, starlte_bootargs_loader_len;

static void
starlte_bootargs_defaults(boot_args *ba)
{
	ba->CommandLine[BOOT_LINE_LENGTH - 1] = '\0';
	starlte_bootargs_loader_len = (unsigned)strlen(ba->CommandLine);
	starlte_bootargs_len = (unsigned)starlte_bootargs_assemble(starlte_boot_line, sizeof(starlte_boot_line),
	    ba->CommandLine, BOARD_DEFAULT_BOOTARGS);
}

/* Said once, when the log can carry it: how full the line is, and loudly which defaults are NOT in force. */
__startup_func
static void
starlte_bootargs_report(void)
{
	if (starlte_bootargs_dropped_n != 0) {
		printf("BOOTARGS: WARNING: %u built-in default(s) did NOT fit the kernel's line (%u of %u bytes; the "
		    "loader's line is too long) and are NOT IN FORCE: %s\n", starlte_bootargs_dropped_n, starlte_bootargs_len,
		    (unsigned)sizeof(starlte_boot_line), starlte_bootargs_dropped);
	} else if (starlte_bootargs_len != 0) {
		printf("BOOTARGS: the line is %u of %u bytes (%u from the loader); no built-in default was left out "
		    "for room\n", starlte_bootargs_len, (unsigned)sizeof(starlte_boot_line), starlte_bootargs_loader_len);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, starlte_bootargs_report);
#endif /* BOARD_DEFAULT_BOOTARGS */

#ifdef  APPLETYPHOON
static unsigned cpus_defeatures = 0x0;
extern void cpu_defeatures_set(unsigned int);
#endif

#if __arm64__ && __ARM_GLOBAL_SLEEP_BIT__
extern volatile boolean_t arm64_stall_sleep;
#endif

extern boolean_t force_immediate_debug_halt;

#if HAS_APPLE_PAC
SECURITY_READ_ONLY_LATE(boolean_t) diversify_user_jop = TRUE;
#endif

SECURITY_READ_ONLY_LATE(uint64_t) gDramBase;
SECURITY_READ_ONLY_LATE(uint64_t) gDramSize;
SECURITY_READ_ONLY_LATE(ppnum_t)  pmap_first_pnum;

SECURITY_READ_ONLY_LATE(bool) serial_console_enabled = false;

#if HAS_ARM_FEAT_SME
static SECURITY_READ_ONLY_LATE(bool) enable_sme = true;
#endif

#if APPLEVIRTUALPLATFORM
SECURITY_READ_ONLY_LATE(vm_offset_t) reset_vector_vaddr = 0;
#endif /* APPLEVIRTUALPLATFORM */

/*
 * Forward definition
 */
void arm_init(boot_args * args);

#if __arm64__
unsigned int page_shift_user32; /* for page_size as seen by a 32-bit task */

extern void configure_misc_apple_boot_args(void);
extern void configure_misc_apple_regs(bool is_boot_cpu);
extern void configure_timer_apple_regs(void);
extern void configure_late_apple_regs(bool cold_boot);
#endif /* __arm64__ */


/*
 * JOP rebasing
 */

#define dyldLogFunc(msg, ...)
#include <mach/dyld_kernel_fixups.h>

extern uint32_t __thread_starts_sect_start[] __asm("section$start$__TEXT$__thread_starts");
extern uint32_t __thread_starts_sect_end[]   __asm("section$end$__TEXT$__thread_starts");
#if defined(HAS_APPLE_PAC)
extern void OSRuntimeSignStructors(kernel_mach_header_t * header);
extern void OSRuntimeSignStructorsInFileset(kernel_mach_header_t * header);
#endif /* defined(HAS_APPLE_PAC) */

extern vm_offset_t vm_kernel_slide;
extern vm_offset_t segLOWESTKC, segHIGHESTKC, segLOWESTROKC, segHIGHESTROKC;
extern vm_offset_t segLOWESTAuxKC, segHIGHESTAuxKC, segLOWESTROAuxKC, segHIGHESTROAuxKC;
extern vm_offset_t segLOWESTRXAuxKC, segHIGHESTRXAuxKC, segHIGHESTNLEAuxKC;

#if SCION_NATIVE_PAC
#include <mach-o/fixup-chains.h>

/*
 * Scion: apply the DYLD_CHAINED_PTR_ARM64E_KERNEL (format 7) chains of a
 * standalone kernel. Targets are offsets from the image's first segment;
 * authenticated ones are signed with the keys PAC_INIT_KEY_STATE loaded, like
 * rebase_chain() does for threaded starts. Runs before anything uses a data
 * pointer, so it calls nothing that could need one. Returns false if the image
 * has no chained fixups (nothing done).
 */
MARK_AS_FIXUP_TEXT static bool
scion_rebase_chained_fixups(kernel_mach_header_t *mh)
{
	const struct load_command *lc = (const struct load_command *)((uintptr_t)mh + sizeof(*mh));
	const struct linkedit_data_command *fixups = NULL;
	uint64_t text_vmaddr = 0, linkedit_vmaddr = 0, linkedit_fileoff = 0;
	const kernel_segment_command_t *segs[16];
	uint32_t nsegs = 0;

	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const struct load_command *)((uintptr_t)lc + lc->cmdsize)) {
		if (lc->cmd == LC_DYLD_CHAINED_FIXUPS) {
			fixups = (const struct linkedit_data_command *)lc;
		} else if (lc->cmd == LC_SEGMENT_KERNEL) {
			const kernel_segment_command_t *sg = (const kernel_segment_command_t *)lc;
			if (nsegs < 16) {
				segs[nsegs++] = sg;
			}
			if (sg->segname[0] == '_' && sg->segname[2] == 'T' && sg->segname[3] == 'E' &&
			    sg->segname[4] == 'X' && sg->segname[5] == 'T' && sg->segname[6] == 0) {
				text_vmaddr = sg->vmaddr;
			} else if (sg->segname[2] == 'L' && sg->segname[3] == 'I' && sg->segname[4] == 'N' &&
			    sg->segname[5] == 'K' && sg->segname[6] == 'E' && sg->segname[7] == 'D') {
				linkedit_vmaddr = sg->vmaddr;
				linkedit_fileoff = sg->fileoff;
			}
		}
	}
	if (fixups == NULL || text_vmaddr == 0 || linkedit_vmaddr == 0) {
		return false;
	}

	const uintptr_t slide = (uintptr_t)mh - text_vmaddr;
	const uintptr_t base = (uintptr_t)mh;   /* where offset 0 of the image is now */
	const uint8_t *hdr_p = (const uint8_t *)(linkedit_vmaddr + slide + (fixups->dataoff - linkedit_fileoff));
	const struct dyld_chained_fixups_header *hdr = (const struct dyld_chained_fixups_header *)hdr_p;
	const struct dyld_chained_starts_in_image *img = (const struct dyld_chained_starts_in_image *)(hdr_p + hdr->starts_offset);

	for (uint32_t si = 0; si < img->seg_count && si < nsegs; si++) {
		if (img->seg_info_offset[si] == 0) {
			continue;
		}
		const struct dyld_chained_starts_in_segment *seg =
		    (const struct dyld_chained_starts_in_segment *)((const uint8_t *)img + img->seg_info_offset[si]);
		if (seg->pointer_format != DYLD_CHAINED_PTR_ARM64E_KERNEL) {
			panic("scion: chained fixups: pointer format %u", seg->pointer_format);
		}
		const uintptr_t seg_addr = base + seg->segment_offset;
		for (uint32_t pi = 0; pi < seg->page_count; pi++) {
			uint16_t start = seg->page_start[pi];
			if (start == DYLD_CHAINED_PTR_START_NONE) {
				continue;
			}
			uint32_t multi = 0;
			bool more = true;
			if (start & DYLD_CHAINED_PTR_START_MULTI) {
				multi = start & ~DYLD_CHAINED_PTR_START_MULTI;
			}
			while (more) {
				uint16_t off = start;
				if (start & DYLD_CHAINED_PTR_START_MULTI) {
					off = seg->page_start[multi] & ~DYLD_CHAINED_PTR_START_LAST;
					more = (seg->page_start[multi] & DYLD_CHAINED_PTR_START_LAST) == 0;
					multi++;
				} else {
					more = false;
				}
				uintptr_t loc = seg_addr + (uintptr_t)pi * seg->page_size + off;
				uint64_t next;
				do {
					uint64_t v = *(volatile uint64_t *)loc;
					uint64_t out;
					next = (v >> 51) & 0x7FF;
					if (v & (1ULL << 62)) {
						panic("scion: chained fixups: bind at %p", (void *)loc);
					}
					if (v & (1ULL << 63)) {
						uint64_t target = base + (v & 0xFFFFFFFFULL);
						uintptr_t disc = (uintptr_t)((v >> 32) & 0xFFFF);
						if (v & (1ULL << 48)) {
							disc = disc ? __builtin_ptrauth_blend_discriminator((void *)loc, disc) : loc;
						}
						switch ((v >> 49) & 3) {
						case 0: out = (uint64_t)__builtin_ptrauth_sign_unauthenticated((void *)target, ptrauth_key_asia, disc); break;
						case 1: out = (uint64_t)__builtin_ptrauth_sign_unauthenticated((void *)target, ptrauth_key_asib, disc); break;
						case 2: out = (uint64_t)__builtin_ptrauth_sign_unauthenticated((void *)target, ptrauth_key_asda, disc); break;
						default: out = (uint64_t)__builtin_ptrauth_sign_unauthenticated((void *)target, ptrauth_key_asdb, disc); break;
						}
					} else {
						out = ((v >> 43) & 0xFF) << 56 | (base + (v & 0x7FFFFFFFFFFULL));
					}
					*(volatile uint64_t *)loc = out;
					loc += next * 4;
				} while (next != 0);
			}
		}
	}
	return true;
}
#endif /* SCION_NATIVE_PAC */

static void
arm_slide_rebase_and_sign_image(void)
{
	kernel_mach_header_t *k_mh, *kc_mh = NULL;
	kernel_segment_command_t *seg;
	uintptr_t slide;

	k_mh = &_mh_execute_header;
	if (kernel_mach_header_is_in_fileset(k_mh)) {
		/*
		 * The kernel is part of a MH_FILESET kernel collection, determine slide
		 * based on first segment's mach-o vmaddr (requires first kernel load
		 * command to be LC_SEGMENT_64 of the __TEXT segment)
		 */
		seg = (kernel_segment_command_t *)((uintptr_t)k_mh + sizeof(*k_mh));
		assert(seg->cmd == LC_SEGMENT_KERNEL);
		slide = (uintptr_t)k_mh - seg->vmaddr;

		/*
		 * The kernel collection linker guarantees that the boot collection mach
		 * header vmaddr is the hardcoded kernel link address (as specified to
		 * ld64 when linking the kernel).
		 */
		kc_mh = (kernel_mach_header_t*)(VM_KERNEL_LINK_ADDRESS + slide);
		assert(kc_mh->filetype == MH_FILESET);

		/*
		 * rebase and sign jops
		 * Note that we can't call any functions before this point, so
		 * we have to hard-code the knowledge that the base of the KC
		 * is the KC's mach-o header. This would change if any
		 * segment's VA started *before* the text segment
		 * (as the HIB segment does on x86).
		 */
		const void *collection_base_pointers[KCNumKinds] = {[0] = kc_mh, };
		kernel_collection_slide((struct mach_header_64 *)kc_mh, collection_base_pointers);

		PE_set_kc_header(KCKindPrimary, kc_mh, slide);

		/*
		 * iBoot doesn't slide load command vmaddrs in an MH_FILESET kernel
		 * collection, so adjust them now, and determine the vmaddr range
		 * covered by read-only segments for the CTRR rorgn.
		 */
		kernel_collection_adjust_mh_addrs((struct mach_header_64 *)kc_mh, slide, false,
		    (uintptr_t *)&segLOWESTKC, (uintptr_t *)&segHIGHESTKC,
		    (uintptr_t *)&segLOWESTROKC, (uintptr_t *)&segHIGHESTROKC,
		    NULL, NULL, NULL);
#if defined(HAS_APPLE_PAC)
		OSRuntimeSignStructorsInFileset(kc_mh);
#endif /* defined(HAS_APPLE_PAC) */
	} else {
		/*
		 * Static kernelcache: iBoot slid kernel MachO vmaddrs, determine slide
		 * using hardcoded kernel link address
		 */
		slide = (uintptr_t)k_mh - VM_KERNEL_LINK_ADDRESS;

		/* rebase and sign jops */
		static_kernelcache = &__thread_starts_sect_end[0] != &__thread_starts_sect_start[0];
		if (static_kernelcache) {
			rebase_threaded_starts( &__thread_starts_sect_start[0],
			    &__thread_starts_sect_end[0],
			    (uintptr_t)k_mh, (uintptr_t)k_mh - slide, slide);
		}
#if SCION_NATIVE_PAC
		else {
			(void)scion_rebase_chained_fixups(k_mh);
		}
#endif /* SCION_NATIVE_PAC */
#if defined(HAS_APPLE_PAC)
		OSRuntimeSignStructors(&_mh_execute_header);
#endif /* defined(HAS_APPLE_PAC) */
	}


	/*
	 * Initialize slide global here to avoid duplicating this logic in
	 * arm_vm_init()
	 */
	vm_kernel_slide = slide;
}

void arm_static_if_init(boot_args *args);
MARK_AS_FIXUP_TEXT void
arm_static_if_init(boot_args *args)
{
	static_if_init(args->CommandLine);
}

void
arm_auxkc_init(void *mh, void *base)
{
	/*
	 * The kernel collection linker guarantees that the lowest vmaddr in an
	 * AuxKC collection is 0 (but note that the mach header is higher up since
	 * RW segments precede RO segments in the AuxKC).
	 */
	uintptr_t slide = (uintptr_t)base;
	kernel_mach_header_t *akc_mh = (kernel_mach_header_t*)mh;

	assert(akc_mh->filetype == MH_FILESET);
	PE_set_kc_header_and_base(KCKindAuxiliary, akc_mh, base, slide);

	/* rebase and sign jops */
	const void *collection_base_pointers[KCNumKinds];
	memcpy(collection_base_pointers, PE_get_kc_base_pointers(), sizeof(collection_base_pointers));
	kernel_collection_slide((struct mach_header_64 *)akc_mh, collection_base_pointers);

	kernel_collection_adjust_mh_addrs((struct mach_header_64 *)akc_mh, slide, false,
	    (uintptr_t *)&segLOWESTAuxKC, (uintptr_t *)&segHIGHESTAuxKC, (uintptr_t *)&segLOWESTROAuxKC,
	    (uintptr_t *)&segHIGHESTROAuxKC, (uintptr_t *)&segLOWESTRXAuxKC, (uintptr_t *)&segHIGHESTRXAuxKC,
	    (uintptr_t *)&segHIGHESTNLEAuxKC);
#if defined(HAS_APPLE_PAC)
	OSRuntimeSignStructorsInFileset(akc_mh);
#endif /* defined(HAS_APPLE_PAC) */
}

/*
 *		Routine:		arm_init
 *		Function:		Runs on the boot CPU, once, on entry from iBoot.
 */

__startup_func
void
arm_init(
	boot_args       *args)
{
	unsigned int    maxmem;
	uint32_t        memsize;
	uint64_t        xmaxmem;
	thread_t        thread;
	DTEntry chosen = NULL;
	unsigned int dt_entry_size = 0;

#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_boot_args(args->CommandLine);
	sweet_early_mark(1, "arm_init entered (MMU on)");

#endif
	arm_slide_rebase_and_sign_image();

	arm_static_if_init(args);

	/* If kernel integrity is supported, use a constant copy of the boot args. */
	const_boot_args = *args;
	BootArgs = args = &const_boot_args;
#if defined(BOARD_DEFAULT_BOOTARGS)
	starlte_bootargs_defaults(&const_boot_args);
#endif

#if APPLEVIRTUALPLATFORM
	reset_vector_vaddr = (vm_offset_t) &LowResetVectorBase;
#endif /* APPLEVIRTUALPLATFORM */

	cpu_data_init(&BootCpuData);
#if defined(A5XELTE)
	/* Samsung firmware can leave CNTVCT_EL0 at an arbitrary epoch.  XNU
	 * reserves its top bit for processor-idle accounting, so start the
	 * boot CPU's Mach time at one tick without changing the hardware timer. */
	rtclock_base_abstime = 1 - ml_get_hwclock();
	BootCpuData.cpu_base_timebase = rtclock_base_abstime;
#endif
#if defined(HAS_APPLE_PAC)
	/* bootstrap cpu process dependent key for kernel has been loaded by start.s */
	BootCpuData.rop_key = ml_default_rop_pid();
	BootCpuData.jop_key = ml_default_jop_pid();
#endif /* defined(HAS_APPLE_PAC) */

	PE_init_platform(FALSE, args); /* Get platform expert set up */
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(2, "PE_init_platform done");
#endif

#if __arm64__
	configure_timer_apple_regs();
	wfe_timeout_configure();
	wfe_timeout_init();

	configure_misc_apple_boot_args();
	configure_misc_apple_regs(true);

#if HAS_UPSI_FAILURE_INJECTION
	/* UPSI (Universal Panic and Stall Injection) Logic
	 * iBoot/XNU are both configured for failure injection at specific stages
	 * The injected failure and stage is populated through EDT properties by iBoot
	 *
	 * iBoot populates the EDT properties for XNU based upon PMU scratch bits
	 * This is done because the EDT is available sooner in XNU than the PMU Kext
	 */
	uint64_t const *upsi_info = NULL;

	/* Not usable TUNABLE here because TUNABLEs are parsed at a later point. */
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess) {
		panic("%s: Unable to find 'chosen' DT node", __FUNCTION__);
	}

	/* Check if there is a requested injection stage */
	if (SecureDTGetProperty(chosen, "injection_stage", (void const **)&upsi_info,
	    &dt_entry_size) == kSuccess) {
		assert3u(dt_entry_size, ==, 8);
		xnu_upsi_injection_stage = *upsi_info;
	}

	/* Check if there is a requested injection action */
	if (SecureDTGetProperty(chosen, "injection_action", (void const **)&upsi_info,
	    &dt_entry_size) == kSuccess) {
		assert3u(dt_entry_size, ==, 8);
		xnu_upsi_injection_action = *upsi_info;
	}

	check_for_failure_injection(XNU_STAGE_ARM_INIT);

	chosen = NULL; // Force a re-lookup later on since VM addresses are not final at this point
	dt_entry_size = 0;
#endif // HAS_UPSI_FAILURE_INJECTION


	{
		/*
		 * Select the advertised kernel page size.
		 */
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)
		/*
		 * sweet: keep the 4 KiB hardware page size at any RAM size. Above
		 * 1 GiB stock XNU switches to 16 KiB VM pages over 4 KiB hardware
		 * pages (TEST_PAGE_RATIO_4, last used on A7/A8), which panics
		 * intermittently here ("unaligned pmap_enter", S7 and S9 at
		 * 1.5 GiB); every iOS 18 fix in this series was made and tested
		 * with 4 KiB kernel pages under 16 KiB user maps.
		 */
		if (false) {
#else
		if (args->memSize > 1ULL * 1024 * 1024 * 1024) {
#endif
#else
		if (args->memSize > 1ULL * 1024 * 1024 * 1024) {
#endif
			/*
			 * arm64 device with > 1GB of RAM:
			 * kernel uses 16KB pages.
			 */
			PAGE_SHIFT_CONST = PAGE_MAX_SHIFT;
		} else {
			/*
			 * arm64 device with <= 1GB of RAM:
			 * kernel uses hardware page size
			 * (4KB for H6/H7, 16KB for H8+).
			 */
			PAGE_SHIFT_CONST = ARM_PGSHIFT;
		}

		/* 32-bit apps always see 16KB page size */
		page_shift_user32 = PAGE_MAX_SHIFT;
#ifdef  APPLETYPHOON
		if (PE_parse_boot_argn("cpus_defeatures", &cpus_defeatures, sizeof(cpus_defeatures))) {
			if ((cpus_defeatures & 0xF) != 0) {
				cpu_defeatures_set(cpus_defeatures & 0xF);
			}
		}
#endif
	}
#endif
#if HAS_ARM_FEAT_SME
	(void)PE_parse_boot_argn("enable_sme", &enable_sme, sizeof(enable_sme));
	if (enable_sme) {
		arm_sme_init(true);
	}
#endif

	ml_parse_cpu_topology();
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(3, "ml_parse_cpu_topology done");
#endif


	boot_cpu_id = ml_get_boot_cpu_number();
	assert(boot_cpu_id >= 0 && boot_cpu_id <= ml_get_max_cpu_number());

	BootCpuData.cpu_number = (unsigned short)boot_cpu_id;
	BootCpuData.intstack_top = (vm_offset_t) &intstack_top;
	BootCpuData.istackptr = &intstack_top;
#if __arm64__
	BootCpuData.excepstack_top = (vm_offset_t) &excepstack_top;
	BootCpuData.excepstackptr = &excepstack_top;
#endif
	CpuDataEntries[boot_cpu_id].cpu_data_vaddr = &BootCpuData;
	CpuDataEntries[boot_cpu_id].cpu_data_paddr = (void *)((uintptr_t)(args->physBase)
	    + ((uintptr_t)&BootCpuData
	    - (uintptr_t)(args->virtBase)));

	thread = thread_bootstrap();
	thread->machine.CpuDatap = &BootCpuData;
	thread->machine.pcpu_data_base_and_cpu_number =
	    ml_make_pcpu_base_and_cpu_number(0, BootCpuData.cpu_number);
	machine_set_current_thread(thread);

	/*
	 * Preemption is enabled for this thread so that it can lock mutexes without
	 * tripping the preemption check. In reality scheduling is not enabled until
	 * this thread completes, and there are no other threads to switch to, so
	 * preemption level is not really meaningful for the bootstrap thread.
	 */
	thread->machine.preemption_count = 0;
	cpu_bootstrap();
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(4, "cpu_bootstrap done");
#endif

	rtclock_early_init();

	kernel_debug_string_early("kernel_startup_bootstrap");
	kernel_startup_bootstrap();
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(5, "kernel_startup_bootstrap done");
#endif

	/*
	 * Initialize the timer callout world
	 */
	timer_call_init();

	cpu_init();

#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(6, "cpu_init done");
#endif
	processor_bootstrap();

	if (PE_parse_boot_argn("maxmem", &maxmem, sizeof(maxmem))) {
		xmaxmem = (uint64_t) maxmem * (1024 * 1024);
	} else if (PE_get_default("hw.memsize", &memsize, sizeof(memsize))) {
		xmaxmem = (uint64_t) memsize;
	} else {
		xmaxmem = 0;
	}

#if SCHED_HYGIENE_DEBUG
	{
		int wdt_boot_arg = 0;
		bool const wdt_disabled = (PE_parse_boot_argn("wdt", &wdt_boot_arg, sizeof(wdt_boot_arg)) && (wdt_boot_arg == -1));

		/* Disable if WDT is disabled */
		if (wdt_disabled || kern_feature_override(KF_INTERRUPT_MASKED_DEBUG_OVRD)) {
			interrupt_masked_debug_mode = SCHED_HYGIENE_MODE_OFF;
		}
		if (wdt_disabled || kern_feature_override(KF_PREEMPTION_DISABLED_DEBUG_OVRD)) {
			sched_preemption_disable_debug_mode = SCHED_HYGIENE_MODE_OFF;
		}
	}
#endif /* SCHED_HYGIENE_DEBUG */

	nanoseconds_to_absolutetime(XCALL_ACK_TIMEOUT_NS, &xcall_ack_timeout_abstime);

#if HAS_BP_RET
	PE_parse_boot_argn("bpret", &bp_ret, sizeof(bp_ret));
	set_bp_ret(); // Apply branch predictor retention settings to boot CPU
#endif

	PE_parse_boot_argn("immediate_NMI", &force_immediate_debug_halt, sizeof(force_immediate_debug_halt));

#if __ARM_PAN_AVAILABLE__
	__builtin_arm_wsr("pan", 1);
#endif  /* __ARM_PAN_AVAILABLE__ */

#if HAS_MTE
	panic("This code path should never be hit: MTE devices should always flow through the SPTM-assisted init");
#endif /* HAS_MTE */

	/*
	 * gPhysBase/Size only represent kernel-managed memory. These globals represent
	 * the actual DRAM base address and size as reported by iBoot through the
	 * device tree.
	 */
	unsigned long const *dram_base;
	unsigned long const *dram_size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess) {
		panic("%s: Unable to find 'chosen' DT node", __FUNCTION__);
	}

	if (SecureDTGetProperty(chosen, "dram-base", (void const **)&dram_base, &dt_entry_size) != kSuccess) {
		panic("%s: Unable to find 'dram-base' entry in the 'chosen' DT node", __FUNCTION__);
	}

	if (SecureDTGetProperty(chosen, "dram-size", (void const **)&dram_size, &dt_entry_size) != kSuccess) {
		panic("%s: Unable to find 'dram-size' entry in the 'chosen' DT node", __FUNCTION__);
	}

	gDramBase = *dram_base;
	gDramSize = *dram_size;
	pmap_first_pnum = (ppnum_t)atop(gDramBase);

#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(7, "entering arm_vm_init");
#endif
	arm_vm_init(xmaxmem, args);
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(15, "arm_vm_init returned");
#endif

	if (debug_boot_arg) {
		patch_low_glo();
	}

#if __arm64__ && WITH_CLASSIC_S2R
	sleep_token_buffer_init();
#endif

	PE_consistent_debug_inherit();

	/* Setup debugging output. */
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(16, "calling serial_init");
#endif
	const unsigned int serial_exists = serial_init();
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(19, "serial_init returned");
#endif
	kernel_startup_initialize_upto(STARTUP_SUB_KPRINTF);
	kprintf("kprintf initialized\n");
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_early_mark(20, "kprintf startup complete");
	if (serial_exists) {
		sweet_early_disable();
	}
#endif

	serialmode = 0;
	if (PE_parse_boot_argn("serial", &serialmode, sizeof(serialmode))) {
		/* Do we want a serial keyboard and/or console? */
		kprintf("Serial mode specified: %08X\n", serialmode);
		disable_iolog_serial_output = (serialmode & SERIALMODE_NO_IOLOG) != 0;
		enable_dklog_serial_output = restore_boot || (serialmode & SERIALMODE_DKLOG) != 0;
		int force_sync = serialmode & SERIALMODE_SYNCDRAIN;
		if (force_sync || PE_parse_boot_argn("drain_uart_sync", &force_sync, sizeof(force_sync))) {
			if (force_sync) {
				serialmode |= SERIALMODE_SYNCDRAIN;
				kprintf(
					"WARNING: Forcing uart driver to output synchronously."
					"printf()s/IOLogs will impact kernel performance.\n"
					"You are advised to avoid using 'drain_uart_sync' boot-arg.\n");
			}
		}
		/* If on-demand is selected, disable serials until reception. */
		bool on_demand = !!(serialmode & SERIALMODE_ON_DEMAND);
		if (on_demand && !(serialmode & SERIALMODE_INPUT)) {
			kprintf(
				"WARNING: invalid serial boot-args : ON_DEMAND (0x%x) flag "
				"requires INPUT(0x%x). Ignoring ON_DEMAND.\n",
				SERIALMODE_ON_DEMAND, SERIALMODE_INPUT
				);
			on_demand = 0;
		}
		serial_set_on_demand(on_demand);
	}
	if (kern_feature_override(KF_SERIAL_OVRD)) {
		serialmode = 0;
	}

	/* Start serial if requested and a serial device was enumerated in serial_init(). */
	if ((serialmode & SERIALMODE_OUTPUT) && serial_exists) {
		serial_console_enabled = true;
		(void)switch_to_serial_console(); /* Switch into serial mode from video console */
		disableConsoleOutput = FALSE;     /* Allow printfs to happen */
	}
	PE_create_console();

	/* setup console output */
	PE_init_printf(FALSE);

#if __arm64__
#if DEBUG
	dump_kva_space();
#endif
#endif

	cpu_machine_idle_init(TRUE);

	PE_init_platform(TRUE, &BootCpuData);

	/* Initialize the debug infrastructure system-wide and on the local core. */
	pe_arm_debug_init_early(&BootCpuData);

#if __arm64__
	extern bool cpu_config_correct;
	if (!cpu_config_correct) {
		panic("The cpumask=N boot arg cannot be used together with cpus=N, and the boot CPU must be enabled");
	}

	ml_map_cpu_pio();

#if APPLE_ARM64_ARCH_FAMILY
	configure_late_apple_regs(true);
#endif

#endif

	cpu_timebase_init(TRUE);

#if KPERF
	/* kptimer_curcpu_up() must be called after cpu_timebase_init */
	kptimer_curcpu_up();
#endif /* KPERF */

	PE_init_cpu();
#if __arm64__
	apt_msg_init();
	apt_msg_init_cpu();
#endif
	fiq_context_init(TRUE);


#if HIBERNATION
	pal_hib_init();
#endif /* HIBERNATION */

	/*
	 * Initialize the stack protector for all future calls
	 * to C code. Since kernel_bootstrap() eventually
	 * switches stack context without returning through this
	 * function, we do not risk failing the check even though
	 * we mutate the guard word during execution.
	 */
	__stack_chk_guard = (unsigned long)early_random();
	/* Zero a byte of the protector to guard
	 * against string vulnerabilities
	 */
	__stack_chk_guard &= ~(0xFFULL << 8);
	machine_startup(args);
}

/*
 * Routine:        arm_init_cpu
 * Function:
 *    Runs on S2R resume (all CPUs) and SMP boot (non-boot CPUs only).
 */

void
arm_init_cpu(
	cpu_data_t      *cpu_data_ptr,
	uint64_t __unused hib_header_phys)
{
#if __ARM_PAN_AVAILABLE__
	__builtin_arm_wsr("pan", 1);
#endif

#ifdef __arm64__
	configure_timer_apple_regs();
	configure_misc_apple_regs(false);
#endif
#if HAS_ARM_FEAT_SME
	if (enable_sme) {
		arm_sme_init(false);
	}
#endif

	os_atomic_andnot(&cpu_data_ptr->cpu_flags, SleepState, relaxed);


	machine_set_current_thread(cpu_data_ptr->cpu_active_thread);

#if APPLE_ARM64_ARCH_FAMILY
	configure_late_apple_regs(false);
#endif

#if HIBERNATION
	if ((cpu_data_ptr == &BootCpuData) && (gIOHibernateState == kIOHibernateStateWakingFromHibernate) && ml_is_quiescing()) {
		// the "normal" S2R code captures wake_abstime too early, so on a hibernation resume we fix it up here
		extern uint64_t wake_abstime;
		wake_abstime = gIOHibernateCurrentHeader->lastHibAbsTime;

		// since the hw clock stops ticking across hibernation, we need to apply an offset;
		// iBoot computes this offset for us and passes it via the hibernation header
		extern uint64_t hwclock_conttime_offset;
		hwclock_conttime_offset = gIOHibernateCurrentHeader->hwClockOffset;

		// during hibernation, we captured the idle thread's state from inside the PPL context, so we have to
		// fix up its preemption count
		unsigned int expected_preemption_count = (gEnforcePlatformActionSafety ? 2 : 1);
		if (get_preemption_level_for_thread(cpu_data_ptr->cpu_active_thread) !=
		    expected_preemption_count) {
			panic("unexpected preemption count %u on boot cpu thread (should be %u)",
			    get_preemption_level_for_thread(cpu_data_ptr->cpu_active_thread),
			    expected_preemption_count);
		}
		cpu_data_ptr->cpu_active_thread->machine.preemption_count--;
	}
#endif /* HIBERNATION */

#if __arm64__
	wfe_timeout_init();
	pmap_clear_user_ttb();
	flush_mmu_tlb();
#endif

	cpu_machine_idle_init(FALSE);

	cpu_init();

#ifdef  APPLETYPHOON
	if ((cpus_defeatures & (0xF << 4 * cpu_data_ptr->cpu_number)) != 0) {
		cpu_defeatures_set((cpus_defeatures >> 4 * cpu_data_ptr->cpu_number) & 0xF);
	}
#endif
	/* Initialize the timebase before serial_init, as some serial
	 * drivers use mach_absolute_time() to implement rate control
	 */
	cpu_timebase_init(FALSE);

#if KPERF
	/* kptimer_curcpu_up() must be called after cpu_timebase_init */
	kptimer_curcpu_up();
#endif /* KPERF */

	if (cpu_data_ptr == &BootCpuData && ml_is_quiescing()) {
#if __arm64__ && __ARM_GLOBAL_SLEEP_BIT__
		/*
		 * Prevent CPUs from going into deep sleep until all
		 * CPUs are ready to do so.
		 */
		arm64_stall_sleep = TRUE;
#endif
		serial_init();
		PE_init_platform(TRUE, NULL);
		commpage_update_timebase();
	}
	PE_init_cpu();
#if __arm64__
	apt_msg_init_cpu();
#endif

	fiq_context_init(TRUE);
	cpu_data_ptr->rtcPop = EndOfAllTime;
	timer_resync_deadlines();

	processor_t processor = PERCPU_GET_RELATIVE(processor, cpu_data, cpu_data_ptr);
	bool should_kprintf = processor_should_kprintf(processor, true);

	/* Start tracing (secondary CPU). */
#if DEVELOPMENT || DEBUG
	PE_arm_debug_enable_trace(should_kprintf);
#endif /* DEVELOPMENT || DEBUG */

#if KERNEL_INTEGRITY_KTRR || KERNEL_INTEGRITY_CTRR || KERNEL_INTEGRITY_PV_CTRR
	rorgn_validate_core();
#endif


	if (should_kprintf) {
		kprintf("arm_cpu_init(): cpu %d online\n", cpu_data_ptr->cpu_number);
	}

	if (cpu_data_ptr == &BootCpuData && ml_is_quiescing()) {
		if (kdebug_enable == 0) {
			__kdebug_only uint64_t elapsed = kdebug_wake();
			KDBG(IOKDBG_CODE(DBG_HIBERNATE, 15), mach_absolute_time() - elapsed);
		}

#if CONFIG_TELEMETRY
		bootprofile_wake_from_sleep();
#endif /* CONFIG_TELEMETRY */
	}
#if CONFIG_CPU_COUNTERS
	mt_wake_per_core();
#endif /* CONFIG_CPU_COUNTERS */

#if defined(KERNEL_INTEGRITY_CTRR)
	if (ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id] != CTRR_LOCKED) {
		lck_spin_lock(&ctrr_cpu_start_lck);
		ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id] = CTRR_LOCKED;
		thread_wakeup(&ctrr_cluster_locked[cpu_data_ptr->cpu_cluster_id]);
		lck_spin_unlock(&ctrr_cpu_start_lck);
	}
#endif

	secondary_cpu_main(NULL);
}

/*
 * Routine:		arm_init_idle_cpu
 * Function:	Resume from non-retention WFI.  Called from the reset vector.
 */
void __attribute__((noreturn))
arm_init_idle_cpu(
	cpu_data_t      *cpu_data_ptr)
{
#if __ARM_PAN_AVAILABLE__
	__builtin_arm_wsr("pan", 1);
#endif
#if defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_SWEET)
	sweet_ucache_cpu_init();        /* the reset put SCTLR_EL1 back to its default (sweetucache, sweet_ucache.h) */
#endif

	machine_set_current_thread(cpu_data_ptr->cpu_active_thread);

#if __arm64__
	wfe_timeout_init();
	pmap_clear_user_ttb();
	flush_mmu_tlb();
#endif

#ifdef  APPLETYPHOON
	if ((cpus_defeatures & (0xF << 4 * cpu_data_ptr->cpu_number)) != 0) {
		cpu_defeatures_set((cpus_defeatures >> 4 * cpu_data_ptr->cpu_number) & 0xF);
	}
#endif

	/*
	 * Update the active debug object to reflect that debug registers have been reset.
	 * This will force any thread with active debug state to resync the debug registers
	 * if it returns to userspace on this CPU.
	 */
	if (cpu_data_ptr->cpu_user_debug != NULL) {
		arm_debug_set(NULL);
	}

	fiq_context_init(FALSE);

#if SWEET_C2
	/* back from a power-down that sweetc2 asked for (osfmk/arm64/sweet_c2.c): PMU, GIC, timer */
	sweet_c2_resume(cpu_data_ptr);
#endif

	cpu_idle_exit(TRUE);
}
