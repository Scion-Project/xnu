/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. On the S9 (sweetfb_fadeoff, default)
 *      off dims the panel's brightness over 200 ms and then sends it display
 *      off (DCS 28); on sends display on (29) after iOS's first new frame.
 *      Elsewhere (and sweetfb_fadeoff=0) off fades the picture over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "SweetSurface.h"
#include "hakios.sweetfb_frameinfo.h"   /* scion-kernel drivers/display/sweetfb, profiles/ios-27.copy */
#include "hakios.sweetfb_rec.h"         /* each iOS build's swap record in 27.2's shape (scion-kernel drivers/display/sweetfb) */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include "hakios.sweetfb_present.h"   /* sweetfb_nowait's state machine (scion-kernel drivers/display/sweetfb, fork_copy) */
#include <sys/hakios.starlte_display_power.h>     /* bsd/dev/starlte_display_power.c: the screen as iOS asked */
#include "hakios.sweetfb_lockblank.h"   /* sweetfb_lockblank's rule (scion-kernel drivers/display/sweetfb, fork_copy) */
#include "hakios.sweetfb_fadeoff.h"     /* sweetfb_fadeoff's off and on (scion-kernel drivers/display/sweetfb, fork_copy) */
#include "hakios.sweetfb_phaselock.h"   /* sweetfb_lock: the tick on the panel's refresh (scion-kernel drivers/display/sweetfb) */
#include "hakios.sweetfb_dpp_retry.h"   /* sweetfb_dpp retry and backoff rule (scion-kernel drivers/display/sweetfb) */
#include <sys/errno.h>
#include "hakios.sweetfb_swapbright.h"  /* the swap record's brightness (scion-kernel drivers/display/sweetfb) */
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
#include <sys/hakios.sweet_hid.h>       /* hid/SweetHID.cpp: the last Power key down (sweet_hid_power_down_at) */
#include "hakios.sweetbl_policy.h"      /* when iOS's display off is honoured (scion-kernel drivers/display/sweetfb) */
#include <sys/hakios.sweet_bl.h>        /* SweetBacklight.cpp: its way back (sweet_bl_backboardd_gone) */
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
#include "SweetFramebufferPanel.h"      /* the display core and the panel: frames, the screen off and on, the brightness */
#include "SweetFramebufferPace.h"       /* the ticks and the rate, 60 or 120 Hz */
#include "SweetFramebufferFlip.h"       /* a second buffer, so that no frame is shown half drawn */
#include "SweetFramebufferGpu.h"        /* a frame the GPU is still drawing waits */
#include "SweetFramebufferDamage.h"     /* rows a buffer already holds are not copied again (sweetfb_damage=1) */
#include "SweetFramebufferScanout.h"    /* whole surfaces shown as they are (disp_scanout=) */
#endif

extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
extern "C" uint64_t a5xelte_power_pressed_at;   /* bsd/dev/a5xelte_keys.c */
#endif

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <sys/hakios.herolte_gpu.h>
#include <sys/hakios.starlte_gpu.h>
#include <sys/hakios.sweet_fb.h>
#include <sys/hakios.starlte_touch.h>        /* starlte_touch_script_t0 (bsd/dev/starlte_touch.c) */
#include <arm64/sweet_speed.h>          /* boot-arg sweetspeed (osfmk/arm64/sweet_a64e.c) */
/*
 * boot-arg sweetfb_prof=1 (off by default): where a frame waits, in the ten-second lines the gap histogram is printed with
 * ("A5XELTE FB prof: ..."): how long a swap call was held (for the chains of the swap before it), how long the tick that
 * took a frame slept for that frame's own chains, the present, the time from the swap to the end of its present, the real
 * time between ticks, and for every tick that found no new frame within six ticks of the last one, what the window server
 * was doing: held in a swap call, GPU chains of it queued or running (the frame is being drawn, its swap has not come), or
 * nothing of it on the GPU at all (it is computing, or waiting for something else). Counters only: two clock reads a swap.
 */
static uint32_t sweet_fb_prof;  /* (sweet_fb_first_present is defined under HEROLTE below, at the end for FRANKEL) */
static volatile int32_t sweet_fb_pf_inswap;
static struct {
	uint64_t swaps, held_ns, held_max;                      /* swap calls, and how long they were held */
	uint64_t frames, slept_ns, slept_max, present_ns;       /* frames taken by a tick: the sleep for their chains, the present */
	uint64_t shown_ns, shown_max;                           /* swap recorded -> its present done */
	uint64_t ticks, period_ns, period_max, last_tick_at;    /* real time between ticks */
	uint64_t last_shown_tick;
	uint32_t empty_inswap, empty_gpu, empty_idle;           /* ticks without a new frame, by what the window server was at */
	uint64_t empty_depth;
} sweet_fb_pf;
static uint64_t sweet_fb_pf_stamp;                              /* when the pending swap was recorded */
/*
 * boot-arg sweetfb_trace=S (off by default): the order of things, once. A ring of the last 768 frame events with their
 * times; S seconds after the scripted input (sweetspeed&4096) saw its first frame the ring is printed, oldest first, as
 * "FBT: <microseconds since the first one printed><letter><number> ..." (twelve to a line):
 *   T a tick begins (number: app chains queued or running)      F the tick takes a frame (its swap's number)
 *   G that frame's chains are done                              P its present is done
 *   S a swap call comes in (chains queued)                      R the swap is recorded (it was held until now)
 *   B the GPU's queue gets its first chain after being empty    E the queue runs empty (chains run since B)
 *   W a client's thread begins a GPU wait, X it ends (StarbiteMali.cpp: the number says which thread and which wait)
 * One store and a clock read an event; nothing is printed until the dump.
 * The ring also starts at a write of S to kern.hakios.sweetfb_trace_go on the USB console (no scripted input needed): it is
 * emptied and printed S seconds later (6144 events, ~10 to 15 s of swipes). The dump's first line gives the first event's
 * mach_absolute_time, so user-space stamps (mach_absolute_time) line up with it. P's number is the DECON's frame counter
 * when dpu_probe=1 made it readable (0 otherwise): the refresh the present finished in.
 */
#define SWEET_FB_TR_N   6144
static uint32_t sweet_fb_trace;
static struct {
	uint64_t at;
	uint32_t arg;
	char what;
} sweet_fb_tr[SWEET_FB_TR_N];
static uint64_t sweet_fb_tr_t0;         /* kern.hakios.sweetfb_trace_go: when the ring was started (0: the scripted input's) */
static volatile uint32_t sweet_fb_tr_n;
static bool sweet_fb_tr_dumped;
/* every frame presented since boot (one thread counts): bsd/dev/starlte_touch.c prints it between the scripted input's steps */
extern "C" { unsigned long long sweet_fb_frames_shown; }

void
sweet_fb_trace_event(char what, uint32_t arg)
{
	if (!sweet_fb_trace || sweet_fb_tr_dumped) {
		return;
	}
	uint32_t at = __atomic_fetch_add(&sweet_fb_tr_n, 1, __ATOMIC_RELAXED) % SWEET_FB_TR_N;
	sweet_fb_tr[at].at = mach_absolute_time();
	sweet_fb_tr[at].arg = arg;
	sweet_fb_tr[at].what = what;
}

static void
sweet_fb_trace_dump(void)
{
	sweet_fb_tr_dumped = true;
	uint32_t n = sweet_fb_tr_n, count = n < SWEET_FB_TR_N ? n : SWEET_FB_TR_N, first = n < SWEET_FB_TR_N ? 0 : n % SWEET_FB_TR_N;
	uint64_t t0 = sweet_fb_tr[first].at, t0ns = 0;
	absolutetime_to_nanoseconds(t0, &t0ns);
	IOLog("FBT: first event at mach_absolute_time %llu (%llu us)\n", t0, t0ns / 1000);
	char line[200];
	int len = 0;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t at = (first + i) % SWEET_FB_TR_N;
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(sweet_fb_tr[at].at - t0, &ns);
		len += snprintf(line + len, sizeof(line) - (size_t)len, " %llu%c%u", ns / 1000, sweet_fb_tr[at].what, sweet_fb_tr[at].arg);
		if ((i % 12) == 11 || i + 1 == count) {
			IOLog("FBT:%s\n", line);
			len = 0;
			if ((i % 96) == 95) {
				IOSleep(20);            /* (the console's reader is slower than this loop) */
			}
		}
	}
	IOLog("FBT: done, %u events\n", count);
}

/* whether the ring takes events now (StarbiteMali.cpp asks before it looks up a waiting thread's name) */
bool
sweet_fb_trace_active(void)
{
	return sweet_fb_trace != 0 && !sweet_fb_tr_dumped;
}

/* kern.hakios.sweetfb_trace_go (bsd/dev/starlte_gpu.c): start the ring now, print it S seconds later */
void
sweet_fb_trace_go(uint32_t s)
{
	sweet_fb_tr_dumped = true;              /* (no events while it is reset) */
	__atomic_store_n(&sweet_fb_tr_n, 0, __ATOMIC_RELAXED);
	sweet_fb_tr_t0 = mach_absolute_time();
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (starlte_touch_script_t0 == 0) {
		starlte_touch_script_t0 = sweet_fb_tr_t0;      /* (sgu_dump's clock too, when no scripted input ran) */
	}
#endif
	sweet_fb_trace = s;
	__atomic_store_n(&sweet_fb_tr_dumped, s == 0, __ATOMIC_RELEASE);
	IOLog("FBT: started at mach_absolute_time %llu, printed in %u s\n", sweet_fb_tr_t0, s);
}

static uint32_t sweet_fb_gaps[5];       /* vsync ticks between presented frames (sweetspeed&16384, see the present path) */
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
static uint32_t sweet_fb_sbx;
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* the S6E3HA8 panel brightness (bsd/dev/hakios.s6e3ha8.c; on with boot-arg sweetspeed&512) */
#include <sys/hakios.s6e3ha8.h>
/*
 * sweetfb_fadeoff (on by default; sweetfb_fadeoff=0: the old pixel fade; =3: also the panel's power mode read back after
 * each display off and on, for a phone test). A lock dims in the panel's own brightness, a step each vsync over 200 ms,
 * and goes dark by the panel's display off (DCS 28); a wake lights it (DCS 29) once iOS's first new frame is on the panel,
 * at the brightness from before the lock's dim. The buffer the panel scans out is never drawn while the panel is lit (the
 * old fade halved it by the CPU each vsync while the panel read it: bands down the screen at every lock, phone 2, 16
 * December 2026). iOS's swap brightness goes the same way (ramped, as Apple's display firmware does). The rule:
 * scion-kernel drivers/display/sweetfb/hakios.sweetfb_fadeoff.h; the panel stays powered, nothing else is told.
 */
static uint32_t sweet_fb_fadeoff = 1;
static struct sfo_state sweet_fb_fo;
static int sweet_fb_fo_want = -1;               /* the swap brightness as a level, for the next tick (-1: nothing new) */
static bool sweet_fb_fo_off;                    /* fPowerOff as the rule last saw it */
static uint64_t sweet_fb_fo_on_at;              /* mach_absolute_time() of the on it waits on */
static uint64_t sweet_fb_shown_swap_at;         /* the SwapEnd time of the frame last put on the panel */
static uint32_t sweet_fb_fo_steps;              /* brightness steps since the off */
static uint32_t sweet_fb_fo_on_retry;           /* display on (29) not taken by the DSIM: tried again next tick (3 times) */
/* the panel's brightness as asked through kern.hakios.brightness (backboardd's b.dylib: the slider and SpringBoard's dim, the
 * lock's own dim; on this phone the swap record carries none): ramped like the swap brightness */
static void
sweet_fb_fo_want_level(int level)
{
	__atomic_store_n(&sweet_fb_fo_want, level < 0 ? 0 : level > 255 ? 255 : level, __ATOMIC_RELAXED);
}
/* the brightness in a swap's record (hakios.sweetfb_swapbright.h): a change goes to the panel (sweetspeed&512) */
static uint64_t sweet_fb_last_brightness = ~0ULL;
static void
sweet_fb_swap_brightness(const uint8_t *rec, uint32_t size)
{
	uint64_t bits;
	uint32_t nits;
	int level;

	if ((sweet_fb_sbx & 512) == 0 || !sfsb_read(rec, size, &bits) || bits == sweet_fb_last_brightness) {
		return;
	}
	sweet_fb_last_brightness = bits;
	uint64_t milli = sfsb_milli(bits);
	if (sfsb_decode(bits, &level, &nits)) {
		level = sweet_fb_fadeoff ? hakios_panel_level_of_nits(nits) : hakios_panel_brightness_nits(nits);
	} else if (!sweet_fb_fadeoff && hakios_panel_brightness(level) != 0) {
		level = -1;
	}
	if (sweet_fb_fadeoff) {
		__atomic_store_n(&sweet_fb_fo_want, level, __ATOMIC_RELAXED);    /* ramped to at the vsync */
	}
	static unsigned said;
	if (said < 60) {
		said++;
		IOLog("SWEET FB: swap brightness %llu.%03llu (raw %#llx) -> panel level %d\n", milli / 1000, milli % 1000,
		    bits, level);
	}
}
static bool
sweet_fb_is_brightness(const char *key)
{
	static const char want[] = "brightness";
	for (unsigned i = 0; i < sizeof(want); i++) {
		char c = key[i];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (c != want[i]) {
			return false;
		}
	}
	return true;
}
#endif

#if defined(ARM64_BOARD_CONFIG_HEROLTE)
static void sweet_fb_copy_init(void);
/* No CPU copies to the panel before this mach time (herolte_gpu.c). */
uint64_t sweet_fb_hold_until;
/* Last surface copied full-screen to the panel (GPU copy test). */
static uint32_t sweet_fb_last_surface_id;
/* mach_absolute_time() of the first swap that put pixels on the panel (0: none yet), for scripted
 * test input (starlte_touch.c, sweetswipe=1) */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
extern "C" void hakios_exynos_cpufreq_frame(void);     /* bsd/dev/hakios.exynos_cpufreq.c: the frame boost */
#endif
uint64_t sweet_fb_first_present;
/* bsd/dev/herolte_gpu.c: the Mali scales a surface to the whole panel. On
 * STARLTE (whose board config also defines HEROLTE) the S9's Mali-G72 does
 * it instead: bsd/dev/starlte_gpu.c, ready once its boot-time GPU tests
 * have passed. */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#define herolte_gpu_present_slot starlte_gpu_present_slot
#define herolte_gpu_present_map starlte_gpu_present_map
#define herolte_gpu_present_draw starlte_gpu_present_draw
#endif
#define SWEET_FB_GPU_MAX_PAGES 3072     /* one 12 MiB GPU slot (starlte_gpu.c): 1242x2208 x 5120 B */
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
/*
 * boot-arg sweetfb_dpp (ON by default on the S9 since 18 Dec 2026; sweetfb_dpp=0 is the way back, and
 * kern.hakios.sweetfb_dpp=0/1 while the system runs, the USB console's "sysctl"): the present by the DPU's scaler.
 * docs/ios27/PRESENT.md (scion-kernel) has the design. First run on a phone 18 Dec 2026 (phone 2, main-951c8da, by sysctl):
 * every frame flipped, no flip waited for, none left, no DPU error, and the home-screen tearing of today's present gone
 * (seen by the owner); the scaled copy costs 1.0 ms a frame instead of 2.0.
 *
 * Today (sweetfb_scale=1 sweetfb_gpu=1) a frame ends with a GPU job that scales the 828 x 1702 swap surface to the
 * panel's 1440 x 2960 in the boot framebuffer at 0xCC000000, which the DECON reads at every refresh (and which the job
 * draws while it is read: it can tear). With sweetfb_dpp=1 the job copies the frame one pixel for one into one of three
 * buffers of the frame's own size in the display's carve-out (bsd/dev/hakios.exynos_dpu.c, hakios_scanout_memory():
 * physically contiguous, below 4 GB, outside the VM), and the DECON's window reads it through VGF0, whose DPP scales
 * it to the panel (hakios_scanout_attach(2, ...), as the 16.5 kernel's fb_dpp=1 does). The job writes 5.7 MB a frame
 * instead of 17.0 and shades 1.41 million pixels instead of 4.26; the DECON reads 5.7 MB a refresh instead of 17.0.
 *
 * A buffer is drawn only when it is neither the one the DECON shows nor the one a flip waits to show; a flip (the
 * IDMA's base address and a shadow update) is asked for only once the one before it has been taken at a refresh
 * (hakios_scanout_latched()), so nothing is drawn into what is read, and frames reach the panel at most once a refresh.
 *
 * Every way out goes back to today's present (the scaled copy into the boot framebuffer, which the DECON reads again on
 * the boot loader's channel: hakios_scanout_detach()), and says why in the framebuffer's ten-second line:
 *   - the DECON not as expected, the carve-out the VM's, the buffers not mapped for the GPU, the scaler refused or
 *     reporting an error (the DPU driver's own lines say which): given up for the boot (until the sysctl asks again);
 *   - the copy job failed, or a flip not taken in 100 ms: given up likewise;
 *   - a frame the DPP path cannot take (more than one layer, a part of the display, another size or format): left at
 *     that frame, the shown buffer first drawn scaled into the boot framebuffer so that the frame drawn over it is
 *     whole; asked for again after SWEET_FB_DPP_QUIET frames it can take, SWEET_FB_DPP_RETRIES times in a boot;
 *   - the display off (RequestPowerChange 0): left the same way before the fade, asked for again at the next frame;
 *   - kern.hakios.sweetfb_dpp=0: left the same way at the next tick.
 * While the DPP shows the frames, what is written into the boot framebuffer is not seen: the kernel's text console
 * (sweetfb_noconsole=1 is how it is anyway with the GUI) and a panic's screen. The USB console's "shot" reads the
 * buffer VGF0 shows (hakios_fb_scanned(), 828 x 1702, unscaled).
 */
extern "C" int hakios_scanout_probe(uint64_t fb_phys, uint32_t width, uint32_t height, uint32_t rowbytes);
extern "C" int hakios_scanout_memory(uint64_t bytes, unsigned count, uint64_t *phys);
extern "C" int hakios_scanout_attach(int mode, const uint64_t *phys, unsigned count, uint32_t width, uint32_t height,
    uint32_t rowbytes, unsigned shown);
extern "C" int hakios_scanout_flip(unsigned index);
extern "C" int hakios_scanout_latched(void);
extern "C" void hakios_scanout_detach(const char *why);
extern "C" uint32_t hakios_scanout_refreshes(void);
extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
#define SWEET_FB_DPP_BUFFERS    3
#define SWEET_FB_DPP_STUCK_MS   100     /* a flip not taken by then: detach */
/* how dppLeave() leaves: SFDPP_LEAVE_* from hakios.sweetfb_dpp_retry.h */
static struct {
	bool tried, ready;              /* set up once: the DECON probed, the buffers had and mapped for the GPU */
	bool attached;                  /* VGF0 scales the buffers to the panel */
	struct sfdpp_retry retry;       /* bounded retries with backoff */
	int fail_kind;                  /* SFDPP_LEAVE_* for the last dppPresent() failure while attached */
	const char *why;                /* why it was last left or given up */
	uint32_t rearm_seen;
	uint64_t phys[SWEET_FB_DPP_BUFFERS], step;
	uint32_t w, h, rowbytes;
	vm_offset_t kva;                /* the buffers for the CPU (write-combined): the console's shot, the fallback */
	int front, pending;             /* the buffer the DECON shows, the one a flip waits to show (-1: none) */
	int path;                       /* the frame just presented: 0 the CPU, 1 the GPU's scaled copy, 2 the DPP */
	uint32_t last_swap;             /* the swap id of the last SwapEnd */
	/* the ten-second line's counters */
	uint32_t by_dpp, by_gpu, by_cpu, flips, waited, left, attaches, err_failures, refreshes_at;
	uint64_t wait_abs, wait_max;
	uint32_t sw_calls, sw_last, sw_before, sw_other, sw_logged;
	/* the swap surfaces (layer 0): which ids came in the window, and how often a swap named the one before's again */
	uint32_t sf_ids[4], sf_count, sf_more, sf_same, sf_prev;
} sweet_fb_dp;                                  /* (front, pending -1 and quiet SWEET_FB_DPP_QUIET from start()) */
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#define SWEET_FB_DPP_WAIT_MS    20      /* a flip waits at most this long for the one before to be taken */
/*
 * sweetfb_lock (kern.hakios.sweetfb_lock, microseconds; boot-arg sweetfb_lock; 1500 by default, 0: the free 60 Hz grid):
 * while VGF0 shows the frames, the tick is kept that long after the moment the DECON takes a flip, on the panel's own
 * period (scion-kernel drivers/display/sweetfb/hakios.sweetfb_phaselock.h says why and how). Two thread calls read the
 * DECON: the edge probe (the frame counter around its expected change, about once a second) and, until the latch
 * offset is known, the latch probe (the shadow request of a flip just asked for, until it clears).
 */
static struct spl_state sweet_fb_pl;
static IOSimpleLock *sweet_fb_pl_lock;
static thread_call_t sweet_fb_pl_edge_call, sweet_fb_pl_latch_call;
static uint32_t sweet_fb_pl_edge_on, sweet_fb_pl_latch_on;     /* a probe armed or running */
static uint64_t sweet_fb_pl_start_ns, sweet_fb_pl_spin_ns;     /* the edge probe's planned window */
static uint32_t sweet_fb_pl_late;                                /* probes that woke after their window */

static uint64_t
sweet_fb_pl_ns(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns;
}

static uint64_t
sweet_fb_pl_abs(uint64_t ns)
{
	uint64_t abs;
	nanoseconds_to_absolutetime(ns, &abs);
	return abs;
}

static bool
sweet_fb_pl_wanted(void)
{
	return __atomic_load_n(&sweet_fb_lock_us, __ATOMIC_RELAXED) != 0 && sweet_fb_dp.attached && sweet_fb_pl_lock != NULL;
}

/* plan the edge probe's next window (sweet_fb_pl_lock held) and arm it */
static void
sweet_fb_pl_arm(uint64_t now_ns, int pace)
{
	spl_plan(&sweet_fb_pl, now_ns, pace, &sweet_fb_pl_start_ns, &sweet_fb_pl_spin_ns);
	thread_call_enter_delayed_with_leeway(sweet_fb_pl_edge_call, NULL, sweet_fb_pl_abs(sweet_fb_pl_start_ns), 0,
	    THREAD_CALL_DELAY_LEEWAY);
}

static void
sweet_fb_pl_edge(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	if (!sweet_fb_pl_wanted()) {
		IOSimpleLockLock(sweet_fb_pl_lock);
		spl_init(&sweet_fb_pl);         /* (the DECON may be restarted before the next one: from scratch) */
		IOSimpleLockUnlock(sweet_fb_pl_lock);
		__atomic_store_n(&sweet_fb_pl_edge_on, 0, __ATOMIC_RELEASE);
		return;
	}
	uint64_t start = sweet_fb_pl_start_ns, end = start + sweet_fb_pl_spin_ns;
	uint64_t prev = mach_absolute_time(), prev_ns = sweet_fb_pl_ns(prev), edge_ns = 0;
	uint32_t c0 = hakios_scanout_refreshes(), count = c0;
	bool late = sweet_fb_pl.locked && prev_ns > start + sweet_fb_pl_spin_ns / 2;
	while (!late && prev_ns < end) {
		uint64_t t = mach_absolute_time();
		count = hakios_scanout_refreshes();
		uint64_t t_ns = sweet_fb_pl_ns(t);
		if (count != c0) {
			edge_ns = (prev_ns + t_ns) / 2;
			break;
		}
		prev_ns = t_ns;
	}
	IOSimpleLockLock(sweet_fb_pl_lock);
	if (late) {
		sweet_fb_pl_late++;
	} else if (edge_ns != 0) {
		spl_edge(&sweet_fb_pl, edge_ns, count);
	} else {
		spl_miss(&sweet_fb_pl);
	}
	sweet_fb_pl_arm(sweet_fb_pl_ns(mach_absolute_time()), !late);
	IOSimpleLockUnlock(sweet_fb_pl_lock);
}

static void
sweet_fb_pl_latch(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	uint64_t t0 = mach_absolute_time(), prev = t0, lim = sweet_fb_pl_abs(SWEET_FB_DPP_WAIT_MS * 1000000ULL);
	if (!hakios_scanout_latched()) {
		for (;;) {
			uint64_t t = mach_absolute_time();
			if (hakios_scanout_latched()) {
				IOSimpleLockLock(sweet_fb_pl_lock);
				if (sweet_fb_pl.locked) {
					spl_latch(&sweet_fb_pl, sweet_fb_pl_ns((prev + t) / 2), sweet_fb_pl.edge_ns);
				}
				IOSimpleLockUnlock(sweet_fb_pl_lock);
				break;
			}
			if (t - t0 > lim) {
				break;
			}
			prev = t;
		}
	}
	/* (taken before it was looked at: no sample; the next flip is looked at) */
	__atomic_store_n(&sweet_fb_pl_latch_on, 0, __ATOMIC_RELEASE);
}

/* the tick's next deadline (absolute time) and interval, moved onto the panel's refresh while sweetfb_lock is on */
static uint64_t
sweet_fb_pl_next(uint64_t next, uint64_t *interval)
{
	if (!sweet_fb_pl_wanted()) {
		*interval = sweet_fb_pl_abs(SPL_NOMINAL_NS);
		return next;
	}
	if (__atomic_exchange_n(&sweet_fb_pl_edge_on, 1, __ATOMIC_ACQ_REL) == 0) {
		IOSimpleLockLock(sweet_fb_pl_lock);
		sweet_fb_pl_arm(sweet_fb_pl_ns(mach_absolute_time()), 1);
		IOSimpleLockUnlock(sweet_fb_pl_lock);
	}
	int64_t target = (int64_t)__atomic_load_n(&sweet_fb_lock_us, __ATOMIC_RELAXED) * 1000;
	uint64_t period;
	IOSimpleLockLock(sweet_fb_pl_lock);
	uint64_t n = spl_tick(&sweet_fb_pl, sweet_fb_pl_ns(next), target, SPL_STEP_NS, &period);
	IOSimpleLockUnlock(sweet_fb_pl_lock);
	*interval = sweet_fb_pl_abs(period);
	return sweet_fb_pl_abs(n);
}

/* a flip was just asked for: while the latch offset is not known, the latch probe looks at when it is taken */
static void
sweet_fb_pl_flipped(void)
{
	if (!sweet_fb_pl_wanted() || sweet_fb_pl.latch_known || !sweet_fb_pl.locked) {
		return;
	}
	if (__atomic_exchange_n(&sweet_fb_pl_latch_on, 1, __ATOMIC_ACQ_REL) == 0) {
		thread_call_enter(sweet_fb_pl_latch_call);
	}
}
#endif

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetDotPitch             = 28,
	kSweetFBNotifications           = 72,
	kSweetFBChangeFrameInfo         = 73,   /* sweetfb_frameinfo */
	kSweetFBSupportedFrameInfo      = 74,
};

/* the shortest swap record taken: macOS 13 (Ventura) sends 0x468, iOS 16 0x46c, iPadOS 18 0x514; every
 * field read here (swap id 0x50 .. enabled mask 0x104, +0x48 on iPadOS 18) lies far inside it */
#define SWEET_FB_SWAP_REC_SIZE          0x400
#define SWEET_FB_SWAP_REC_MAX           0x600   /* iPadOS 18 sends 0x514 */
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           16      /* IOMFB 27: 0..11 (7 = relbuf info) */
#define SWEET_FB_NOTIFY_RELBUF          7
/* relbuf state (defined with sweet_fb_swap_id() further down) */
static int sweet_fb_relbuf;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
/*
 * boot-arg sweetfb_nowait=1 (off by default; NOT run on a phone when written, 18 Nov 2026): the vsync tick never sleeps for the
 * GPU (without it a tick that takes a frame whose chains are still running sleeps until they are done and holds the timer: "tick
 * slept for the GPU avg 11-12 ms", "ticks avg 20 ms" while swiping, 17 Nov). A frame stays recorded until the first tick after
 * its chains are done (the GPU queue's done number, written by the queue's worker as it retires each chain); a newer swap
 * replaces it meanwhile; a frame that waits too long is taken by the old sleeping path, counted, and with the GPU idle logged
 * once as a logic error. The state machine is hakios.sweetfb_present.h (host-tested); docs/ios27/PRESENT.md.
 */
static uint32_t sweet_fb_nowait;
#endif
static uint32_t sweet_fb_relbuf_sent;
/*
 * boot-arg sweetfb_frameinfo=N (1 by default on STARLTE, 0 elsewhere; see hakios.sweetfb_frameinfo.h): IOMFB's
 * frame info. N's bits offer keys: 1 Presentation_time, 2 Last_Fence_or_Event_Time (STARLTE only). Selector 74 lists
 * them, 73 takes a client's mask, and each shown swap goes to every client that asked as notification type 3.
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
extern "C" uint32_t sweet_fb_fi, sweet_fb_fi_when, sweet_fb_phase_on;
extern "C" int32_t sweet_fb_fi_shift_us;
extern "C" uint64_t sweet_fb_phase_bins[16], sweet_fb_phase_replaced, sweet_fb_phase_fi, sweet_fb_phase_ticks;
static uint64_t sweet_fb_last_tick;             /* due time of the last refresh tick (mach_absolute_time) */
static uint64_t sweet_fb_tick_due;              /* sweetspeed&1024: the due time of the next tick */
#else
static uint32_t sweet_fb_fi;
static const uint32_t sweet_fb_fi_when = 0;
#endif
static uint32_t sweet_fb_fi_sent;
/*
 * sweetfb_cav=1 (default off): CoreAnimation pacing aids for iOS 27.
 * iOS 27 backboardd does not pace on IOMFB vsync (type 5) or FrameInfo (type 3): IOMFBServer
 * drives renders from its own CADisplayTimer, period = AppleInternalDisplay::heartbeat_rate()
 * (1/60 s unless "IOMFBDisplayRefresh" says otherwise). CA::WindowServer::Server::render_for_time
 * clamps the next update to >= now + 0.1 s (10 Hz) whenever CA's own display power state is not
 * "on" (RequestPowerChange(0) was its last word; a5fb_keep_on keeps the panel lit, CA still
 * throttles). With the boot-arg:
 *  - "IOMFBDisplayRefresh" = { displayMinRefreshInterval = 2^32/60 (1/60 s in 2^-32 s),
 *    displayRefreshStepMachTime = 16.667 ms in mach ticks } is published;
 *  - once a second: "SWEET FB CAV: <n> swaps/s, CA power <on|off>" (CA power = last sel 12 arg);
 *  - every sel 12 call with its uptime; the swap record's brightness fields when they change.
 */
static int sweet_fb_cav;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
/*
 * sweetfb_lockblank (on by default; sweetfb_lockblank=0: the old way): after a Power press that locks the phone the
 * panel is drawn black, and the first swap after lights it again. iOS 27 never sends RequestPowerChange(0) on this
 * phone (CoreBrightness has no container for the panel), so the lock screen stayed lit while iOS dropped every touch
 * (phone 2, 14 Dec 2026: "it hangs when I lock and try to unlock"). The rule, and why a lock is told from a wake by its
 * frames: scion-kernel drivers/display/sweetfb/hakios.sweetfb_lockblank.h. Only the pixels go black (the off path's
 * fade); the panel stays powered and nothing else is told.
 */
static uint32_t sweet_fb_lockblank = 1;
static struct sflb_state sweet_fb_lb;
static uint64_t sweet_fb_last_swap_at;          /* mach_absolute_time of the last SwapEnd */
#endif
/*
 * boot-arg sweetfb_rate=30 (off by default; NOT run on a phone when written, 9 Dec 2026; scion-kernel docs/ios27/SMOOTH.md):
 * the display said to refresh at most 30 times a second, by the answer CoreAnimation reads for it (sweetfb_cav's
 * "IOMFBDisplayRefresh", whose displayMinRefreshInterval becomes 1/30 s; the step stays one 60 Hz refresh). For a phone
 * whose heavy frames cannot hold 60: an even 33.3 ms cadence instead of today's mixture of 16.7, 33.3 and 50 ms intervals
 * (~20 / 75 / 5 % of a flick's). Implies sweetfb_cav=1 (its once-a-second "N swaps/s" line is the check). 60 or absent:
 * today's behaviour; any other value is refused with a line.
 */
static uint32_t sweet_fb_rate = 60;
static uint32_t sweet_fb_cav_swaps;             /* SwapEnd calls since the last rate line */
static int sweet_fb_cav_power = -1;             /* last RequestPowerChange argument, -1 none yet */
/* iOS 27 SwapEnd record = IOMFB's fb + 0x18 (kern_SwapEnd sends 0x6e0 bytes from there);
 * kern_SwapSetBrightness stores a double at fb + 0x376 and sets the byte at fb + 0x36c */
#define SWEET_FB_REC27_BRIGHT_SET       0x354
#define SWEET_FB_REC27_BRIGHT           0x35e
static uint32_t sweet_fb_swap_id(const uint8_t *rec);
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_VSYNC_US               16667
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
#define SWEET_FB_DOT_PITCH              A5XELTE_FB_DOT_PITCH
#else
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
#endif
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	bool          fScaled;                  /* sweetfb_scale: logical = 2/3 panel, x1.5 */
	bool          fApart;                   /* the default surface is a buffer of its own, not the panel's memory */
	bool          fGpu;                     /* sweetfb_gpu: scaled by the Mali, bilinear */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	SweetSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_MAX];      /* latest swap, not yet shown */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	struct sfp    fPres;                                /* sweetfb_nowait: what fPending is waiting for (fDirty == fPres.recorded) */
#endif
	uint64_t      fPendingSeq;                          /* the last GPU chain queued when it came (STARLTE, sweetspeed&262144) */
	bool          fDirty;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	bool          fPerfLog;       /* A5-only copy timing; never on the donor */
	uint64_t      fPerfFrames;
	uint64_t      fPerfBytes;
	uint64_t      fPerfNS;
	uint64_t      fPerfMaxNS;
	uint64_t      fPerfWindowStart;
#endif
	bool          fPowerOff;      /* RequestPowerChange(0) */
	uint32_t      fFadeStep;      /* fade-out steps done while off */

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec, uint32_t size);
	void relbuf(uint32_t swapId);
	void frameInfo(uint32_t swapId, uint64_t presented, uint64_t fence);
	uint64_t present(const uint8_t *rec);
	void sweetSaveUnderRect(int32_t dx, int32_t dy, int32_t w, int32_t h);
	void sweetSaveUnder(bool save);
	uint64_t scaledCopy(uintptr_t src, uint32_t srcRowBytes, int32_t dx, int32_t dy,
	    int32_t w, int32_t h);
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
	bool gpuPresent(SweetSurface *s, int32_t sx, int32_t sy, int32_t w, int32_t h);
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	bool dppWanted(void);
	bool dppSetup(void);
	bool dppPresent(int slot, uint32_t off, uint32_t stride, uint32_t w, uint32_t h);
	void dppLeave(const char *why, bool restore, int how);
	void fadeoffApply(unsigned act, int level);
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	uint64_t presentToPanel(const uint8_t *rec);
	bool scanLeave(bool base);
	static void scanTold(uint32_t what, uint32_t swapId, SweetSurface *surface);
#endif
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

#if defined(ARM64_BOARD_CONFIG_FRANKEL)
static AppleCLCD *sweet_fb_panel_service;      /* the one there is, for the display core's calls */
#endif

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];
	uint32_t            fFIMask;        /* sweetfb_frameinfo: the keys this client enabled (selector 73) */
#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
	uint64_t            fOpenedAt;      /* mach_absolute_time() of the open */
	uint64_t            fFirstOn;       /* of its first RequestPowerChange(1), 0 = none yet */
	bool                fBackboardd;    /* opened by backboardd (SweetBacklight.cpp's way back counts its ends) */
	int                 fPid;           /* of the process that opened it */
	bool                fGone;          /* clientClose counted */
#endif

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

/* the panel's memory as start() found it, for hakios_fb_scanned() below */
static uintptr_t sweet_fb_scan_base;
static uint32_t sweet_fb_scan_width, sweet_fb_scan_height, sweet_fb_scan_rowbytes;

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	/* The loader's DECON handoff scans out this physical XRGB8888 buffer.
	 * It does not fill boot_args.Video, so PE_current_console is empty.
	 * Keep the physical address out of the donor path. */
	fPhys = A5XELTE_FB_PA;
	fWidth = A5XELTE_FB_WIDTH;
	fHeight = A5XELTE_FB_HEIGHT;
	fRowBytes = A5XELTE_FB_STRIDE;
#else
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
#endif
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
	/* iPhone X userland on the 1440x2560 panel: its 1125x2436 canvas is
	 * shown centered (fOffX/fOffY are negative), unscaled. */
	if (!native) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
	/* Experimental: the CPU renderer (no GPU) draws 960x1706, 2.25x fewer
	 * pixels than the panel, and present() scales it x1.5 (nearest). */
	int scale = 0;
	PE_parse_boot_argn("sweetfb_scale", &scale, sizeof(scale));
	if (scale) {
		fScaled = true;
		fLogicalW = fWidth * 2 / 3;
		fLogicalH = fHeight * 2 / 3;
		/* sweetfb_lw/sweetfb_lh: another logical size (it must match the
		 * ADT canvas). 960 px is 320 points at @3x, narrower than any
		 * iPhone iOS 16 lays out for; 1125x2001 is 375x667 points, the
		 * iPhone 8 / SE screen in the panel's 16:9. */
		uint32_t lw = 0, lh = 0;
		PE_parse_boot_argn("sweetfb_lw", &lw, sizeof(lw));
		PE_parse_boot_argn("sweetfb_lh", &lh, sizeof(lh));
		if (lw >= 320 && lw <= fWidth && lh >= 480 && lh <= fHeight) {
			fLogicalW = lw;
			fLogicalH = lh;
		}
		/* sweetfb_gpu=1: full-screen frames go through the Mali instead
		 * (herolte_gpu.c), bilinear; scaledCopy() stays the fallback. */
		int gpu = 0;
		PE_parse_boot_argn("sweetfb_gpu", &gpu, sizeof(gpu));
		fGpu = gpu != 0;
	}
#elif !defined(ARM64_BOARD_CONFIG_A5XELTE)
	if (!native && fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
#endif
	fOffX = fScaled ? 0 : (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = fScaled ? 0 : (int32_t)(fLogicalH - fHeight) / 2;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	/* The default surface must have the presented size (a mismatch left
	 * every swap layer empty). Scaled, it is a buffer of its own, presented
	 * like any other: CoreAnimation double-buffers between it and a surface
	 * of its own, and when it was the panel's top-left part every other
	 * frame landed on the panel unscaled (iPadOS 18 boot52: the doubled
	 * band above the scaled picture). */
	fApart = fScaled;
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	fApart = fApart || sweet_flip_wanted(); /* (with two buffers for the panel, neither is always the one shown) */
	sweet_scan_start(fWidth, fHeight, fApart && !fScaled && fLogicalW == fWidth && fLogicalH == fHeight);
#endif
	fSurface = fApart ? sweet_surface_create_buffer(fLogicalW, fLogicalH, SWEET_FB_FORMAT_BGRA) :
	    sweet_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL && !fApart ? fSurface->kernelAddress() : 0;
	/* Scaled, scaledCopy() writes the whole panel, so it needs a mapping of
	 * all of it (with the panel's top-left part as the default surface, the
	 * lower rows went past its end: black lower third and stray writes, seen
	 * on the S9). */
	if (fApart && fSurface != NULL) {
		SweetSurface *panel = sweet_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes,
		    SWEET_FB_FORMAT_BGRA);
		fPixels = panel != NULL ? panel->kernelAddress() : 0;
		IOLog("SWEET FB: %s: panel mapping %ux%u\n", fScaled ? "scaled" : "a default surface of its own", fWidth, fHeight);
	}
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	if (fApart && fPixels != 0) {
		sweet_flip_start(fPixels, fPhys, fWidth, fHeight, fRowBytes);
		sweet_damage_start(fHeight);
	}
#endif
	fWorkLoop = IOWorkLoop::workLoop();
	sweet_fb_scan_base = fPixels;
	sweet_fb_scan_width = fWidth;
	sweet_fb_scan_height = fHeight;
	sweet_fb_scan_rowbytes = fRowBytes;
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 10;
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_pace_start(fVsync);
	hz = sweet_pace.hz;
#endif
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	/* A5's 1080x1920 panel copies 8.29 MB per full frame. Keep the
	 * donor's 10 Hz default while allowing 30 Hz on this board. */
	hz = 30;
#endif
	PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	PE_parse_boot_argn("a5fb_hz", &hz, sizeof(hz));
	int perf = 1;
	PE_parse_boot_argn("a5fb_perf", &perf, sizeof(perf));
	fPerfLog = perf != 0;
	fPerfFrames = fPerfBytes = fPerfNS = fPerfMaxNS = 0;
	fPerfWindowStart = mach_absolute_time();
#endif
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	if (hz == 0) {
		hz = 30;
	} else if (hz > 60) {
		hz = 60;
	}
	/* Round the tick interval up so 31-59 Hz never silently means 60 Hz. */
	fFlushTicks = (60 + hz - 1) / hz;
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
	fFlushTicks = (hz == 0 || hz >= sweet_pace.hz) ? 1 : sweet_pace.hz / hz;
#else
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
#endif
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
	sweet_fb_copy_init();
#endif
#if !defined(ARM64_BOARD_CONFIG_FRANKEL)
	fVsync->setTimeoutUS(SWEET_FB_VSYNC_US);
#endif

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	/*
	 * The alignment of a plane's first byte that this display takes: 64. iOS 27 reads the property as a DICTIONARY
	 * holding PlaneBaseAlignmentLinear (a number): QuartzCore's window server checks the type first and passes a number
	 * by, but VideoToolbox (FigGetAlignmentForIOSurfaceOutputToDisplayService) asks the value for the key without a
	 * check, so a plain number here is sent a dictionary's message and the asking program ends on the exception:
	 * mediaplaybackd on every AVPlayer item (no film plays in any app), cameracaptured on the preview's last node.
	 * sweetfb_align=1 publishes it as iOS expects, {PlaneBaseAlignmentLinear = 64}: the same value VideoToolbox falls
	 * back to when the key is missing. 0 or absent: the plain number, as before (until a phone has shown the screen
	 * unchanged with 1).
	 */
	{
		uint32_t align_dict = 0;
		OSDictionary *align = NULL;
		OSNumber *linear = NULL;

		PE_parse_boot_argn("sweetfb_align", &align_dict, sizeof(align_dict));
		if (align_dict == 1) {
			align = OSDictionary::withCapacity(1);
			linear = OSNumber::withNumber(64ULL, 32);
		}
		if (align != NULL && linear != NULL && align->setObject("PlaneBaseAlignmentLinear", linear)) {
			setProperty("DisplayPipePlaneBaseAlignment", align);
			IOLog("SWEET FB: sweetfb_align=1: DisplayPipePlaneBaseAlignment is {PlaneBaseAlignmentLinear = 64}\n");
		} else {
			setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
		}
		OSSafeReleaseNULL(linear);
		OSSafeReleaseNULL(align);
	}
	/*
	 * What this display takes as a layer. present() draws 4-byte BGRA layers only (layer 0 copied or scaled, the layers
	 * above blended as premultiplied BGRA): no YCbCr layer, neither packed nor 4:2:0 two-plane, and no RGB of more than
	 * one plane. QuartzCore's window server assumes a display takes all of these unless it says otherwise
	 * (CA::WindowServer::AppleDisplay::update_display_limits reads these four keys from the framebuffer service), and
	 * then hands the camera preview's '420f' surfaces to SwapEnd as a layer of their own, which was never drawn.
	 * Told the truth, it composites such content into layer 0 on the GPU.
	 */
	setProperty("IOMFBYUVSupportKey", false);
	setProperty("IOMFBYUVPackedUnSupported", true);
	setProperty("IOMFBYUV420UnSupported", true);
	setProperty("IOMFBRGBMultiPlaneSupportKey", false);
	/*
	 * How many layers a swap may enable (the same reader: IOMFBNumLayers {MaxNumLayers}; absent, QuartzCore takes the
	 * display to have several). With several, the window server hands a full-screen Metal layer to SwapEnd as a layer
	 * of its own under its own, and draws only the glass over it itself: Maps' map (20 Dec, both phones) was black but
	 * for what a glass panel or the status bar's edge sampled, with "a frame of more than one layer" from the moment
	 * Maps opened, and every such frame left the DPP path for the CPU's copy. sweetfb_layers=N (default 1): N layers
	 * are published, so the window server composites everything into layer 0 on the GPU; 0 publishes nothing, as before.
	 */
	{
		uint32_t layers = 1;
		PE_parse_boot_argn("sweetfb_layers", &layers, sizeof(layers));
		OSDictionary *num = layers ? OSDictionary::withCapacity(1) : NULL;
		OSNumber *max = layers ? OSNumber::withNumber((unsigned long long)layers, 32) : NULL;
		if (num != NULL && max != NULL && num->setObject("MaxNumLayers", max)) {
			setProperty("IOMFBNumLayers", num);
			IOLog("SWEET FB: sweetfb_layers=%u: IOMFBNumLayers is {MaxNumLayers = %u}\n", layers, layers);
		} else {
			IOLog("SWEET FB: sweetfb_layers=%u: IOMFBNumLayers not published (QuartzCore assumes several layers)\n", layers);
		}
		OSSafeReleaseNULL(max);
		OSSafeReleaseNULL(num);
	}
	PE_parse_boot_argn("sweetfb_cav", &sweet_fb_cav, sizeof(sweet_fb_cav));
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	PE_parse_boot_argn("sweetfb_lockblank", &sweet_fb_lockblank, sizeof(sweet_fb_lockblank));
	IOLog("SWEET FB: lock blank %s (sweetfb_lockblank=%u)\n", sweet_fb_lockblank ? "on" : "off", sweet_fb_lockblank);
	PE_parse_boot_argn("sweetfb_fadeoff", &sweet_fb_fadeoff, sizeof(sweet_fb_fadeoff));
	sfo_init(&sweet_fb_fo);
	if (sweet_fb_fadeoff) {
		hakios_panel_want_hook(sweet_fb_fo_want_level);
	}
	IOLog("SWEET FB: fade-off %s (sweetfb_fadeoff=%u): %s\n", sweet_fb_fadeoff ? "on" : "off", sweet_fb_fadeoff,
	    sweet_fb_fadeoff ? "a lock dims by the panel's brightness and goes dark by its display off (28); a wake lights it "
	    "(29) after iOS's first new frame" : "a lock fades the picture by the CPU (the old way)");
#endif
	{
		/* also on with boot-arg sweetspeed&2048 */
		if ((sweet_speed_flags() & 2048) != 0) {
			sweet_fb_cav = 1;
		}
	}
	if (PE_parse_boot_argn("sweetfb_rate", &sweet_fb_rate, sizeof(sweet_fb_rate))) {
		if (sweet_fb_rate == 30) {
			sweet_fb_cav = 1;
		} else if (sweet_fb_rate != 60) {
			IOLog("SWEET FB: sweetfb_rate=%u refused (30 or 60): 60 Hz as before\n", sweet_fb_rate);
			sweet_fb_rate = 60;
		}
	}
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	if (sweet_fb_cav) {
		sweet_pace_publish(this, sweet_fb_rate < SWEET_PACE_HZ ? sweet_fb_rate : sweet_pace.hz);
	}
#else
	if (sweet_fb_cav) {
		uint64_t step = 0;
		nanoseconds_to_absolutetime(16666667ULL, &step);
		OSDictionary *refresh = OSDictionary::withCapacity(2);
		/* 1/60 s (or 1/30 s with sweetfb_rate=30), in 2^-32 s units */
		OSNumber *interval = OSNumber::withNumber((4294967296ULL + sweet_fb_rate / 2) / sweet_fb_rate, 32);
		OSNumber *ticks = OSNumber::withNumber(step, 32);
		if (refresh != NULL && interval != NULL && ticks != NULL) {
			refresh->setObject("displayMinRefreshInterval", interval);
			refresh->setObject("displayRefreshStepMachTime", ticks);
			setProperty("IOMFBDisplayRefresh", refresh);
		}
		OSSafeReleaseNULL(interval);
		OSSafeReleaseNULL(ticks);
		OSSafeReleaseNULL(refresh);
		IOLog("SWEET FB CAV: sweetfb_cav=1: IOMFBDisplayRefresh published (at most %u Hz, step %llu ticks), rate log on\n",
		    sweet_fb_rate, step);
	}
#endif
	{
		/* with async GPU submits (sweetspeed&64) the GPU present waits for the app's chain
		 * itself (starlte_gpu.c sg_run): tell hakios-gl not to glFinish every frame. */
		if ((sweet_speed_flags() & 64) != 0) {
			setProperty("HakiosWaitsForGPU", true);
		}
	}
	PE_parse_boot_argn("sweetfb_relbuf", &sweet_fb_relbuf, sizeof(sweet_fb_relbuf));
	PE_parse_boot_argn("sweetfb_frameinfo", &sweet_fb_fi, sizeof(sweet_fb_fi));
#if !defined(ARM64_BOARD_CONFIG_STARLTE)
	sweet_fb_fi &= ~(1u << SFI_KEY_FENCE);  /* no GPU completion time known here */
#endif
	sweet_fb_fi = sfi_on(sweet_fb_fi);
	if (sweet_fb_fi != 0) {
		IOLog("SWEET FB: sweetfb_frameinfo=%u: frame info offered, %u key(s)\n", sweet_fb_fi, sfi_count(sweet_fb_fi));
	} else {
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		IOLog("SWEET FB: sweetfb_frameinfo=0: frame info off\n");
#endif
	}
	PE_parse_boot_argn("sweetfb_prof", &sweet_fb_prof, sizeof(sweet_fb_prof));
	PE_parse_boot_argn("sweetfb_trace", &sweet_fb_trace, sizeof(sweet_fb_trace));
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (PE_parse_boot_argn("sweetfb_nowait", &sweet_fb_nowait, sizeof(sweet_fb_nowait)) && sweet_fb_nowait != 0) {
		sweet_fb_nowait = 1;
		IOLog("A5XELTE FB: sweetfb_nowait=1: a tick does not sleep for a frame's GPU chains; a frame not done waits for a "
		    "later tick\n");
	}
	{
		uint32_t dpp = 1;  /* on by default on the S9 (18 Dec 2026); sweetfb_dpp=0: today's present, the scaled copy */
		PE_parse_boot_argn("sweetfb_dpp", &dpp, sizeof(dpp));
		if (dpp == 1) {
			sweet_fb_dpp_want = 1;
			IOLog("A5XELTE FB dpp: sweetfb_dpp=1 (the default): frames of %ux%u to be scaled by the DPU's VGF0 (set up at "
			    "the first frame the GPU presents; sweetfb_dpp=0 or kern.hakios.sweetfb_dpp=0 goes back)\n", fLogicalW,
			    fLogicalH);
		} else {
			IOLog("A5XELTE FB dpp: sweetfb_dpp=%u: off, today's present (the scaled copy into the boot framebuffer)\n", dpp);
		}
		sweet_fb_dp.rearm_seen = sweet_fb_dpp_rearm;
		sweet_fb_dp.front = sweet_fb_dp.pending = -1;
		sfdpp_retry_init(&sweet_fb_dp.retry);
	}
	{
		uint32_t lock_us = sweet_fb_lock_us;
		if (PE_parse_boot_argn("sweetfb_lock", &lock_us, sizeof(lock_us)) && lock_us > 16000) {
			lock_us = sweet_fb_lock_us;
		}
		sweet_fb_lock_us = lock_us;
		spl_init(&sweet_fb_pl);
		sweet_fb_pl_lock = IOSimpleLockAlloc();
		sweet_fb_pl_edge_call = thread_call_allocate_with_priority(sweet_fb_pl_edge, NULL, THREAD_CALL_PRIORITY_KERNEL_HIGH);
		sweet_fb_pl_latch_call = thread_call_allocate_with_priority(sweet_fb_pl_latch, NULL, THREAD_CALL_PRIORITY_KERNEL_HIGH);
		IOLog("A5XELTE FB lock: sweetfb_lock=%u: %s\n", lock_us, lock_us != 0 ? "the tick that many microseconds after the "
		    "DECON takes a flip, on the panel's period, while VGF0 shows the frames" : "off, the tick on a free 60 Hz grid");
	}
#endif
	if (sweet_fb_relbuf) {
		setProperty("SupportRelbufInfoCb", 1ULL, 32);
		IOLog("SWEET FB: sweetfb_relbuf=1: SupportRelbufInfoCb published, relbuf info sent per swap\n");
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	sweet_fb_sbx = sweet_speed_flags();
	hakios_s6e3ha8_init();
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_fb_panel_service = this;
	sweet_scan_ready(fLock, &AppleCLCD::scanTold);
#endif
	registerService();
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	IOLog("A5XELTE FB: requested %u Hz, effective %u Hz, copy timing %s\n",
	    hz, 60 / fFlushTicks, fPerfLog ? "on" : "off");
#endif
	return true;
}

/*
 * The panel's memory for the USB console's "shot" (drivers/usb/hakios.dwc3.c): this board has no vinfo for it to fall
 * back on (the shot failed with "a picture of 0x0"). 1 ("the shown buffer"), or 0 before the framebuffer has started.
 */
int
hakios_fb_scanned(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes, unsigned *index)
{
	if (sweet_fb_scan_base == 0) {
		return 0;
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* sweetfb_dpp: the buffer VGF0 reads (the one a flip waited for, once the DECON has taken it); read unlocked */
	if (sweet_fb_dp.attached && sweet_fb_dp.kva != 0) {
		int pending = sweet_fb_dp.pending, front = sweet_fb_dp.front;
		int shown = pending >= 0 && hakios_scanout_latched() ? pending : front;
		if (shown >= 0 && shown < SWEET_FB_DPP_BUFFERS) {
			*base = sweet_fb_dp.kva + (uintptr_t)(sweet_fb_dp.step * (uint64_t)shown);
			*width = sweet_fb_dp.w;
			*height = sweet_fb_dp.h;
			*rowbytes = sweet_fb_dp.rowbytes;
			*index = (unsigned)shown;
			return 2;
		}
	}
#endif
	*base = sweet_fb_scan_base;
	*width = sweet_fb_scan_width;
	*height = sweet_fb_scan_height;
	*rowbytes = sweet_fb_scan_rowbytes;
	*index = 0;
	return 1;
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	uint64_t due = sweet_fb_tick_due != 0 && sweet_fb_tick_due <= now ? sweet_fb_tick_due : now;
	__atomic_store_n(&sweet_fb_last_tick, due, __ATOMIC_RELEASE);
	if (sweet_fb_phase_on) {
		(void)__atomic_add_fetch(&sweet_fb_phase_ticks, 1, __ATOMIC_RELAXED);
	}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_pace_begin(sender);
	if (sweet_fb_cav && (count % sweet_pace.hz) == 0) {
#else
	if (sweet_fb_cav && (count % 60) == 0) {
#endif
		uint32_t n = __atomic_exchange_n(&sweet_fb_cav_swaps, 0, __ATOMIC_RELAXED);
		IOLog("SWEET FB CAV: %u swaps/s, CA power %s\n", n,
		    sweet_fb_cav_power < 0 ? "?" : sweet_fb_cav_power ? "on" : "OFF (CA clamps to 10 Hz)");
	}
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	int lb = SFLB_NONE;
	if (sweet_fb_lockblank) {
		uint64_t press = __atomic_load_n(&sweet_hid_power_down_at, __ATOMIC_RELAXED);
		uint64_t swapped = __atomic_load_n(&sweet_fb_last_swap_at, __ATOMIC_RELAXED);
		uint64_t now_ns = 0, press_ns = 0, swap_ns = 0;
		absolutetime_to_nanoseconds(now, &now_ns);
		if (press != 0) {
			absolutetime_to_nanoseconds(press, &press_ns);
		}
		if (swapped != 0) {
			absolutetime_to_nanoseconds(swapped, &swap_ns);
		}
		/* iOS's own off (selector 12) is fPowerOff without a blank of ours */
		lb = sflb_tick(&sweet_fb_lb, now_ns, press_ns, swap_ns, fb->fPowerOff && !sweet_fb_lb.blanked);
		if (lb == SFLB_BLANK) {
			fb->fPowerOff = true;           /* the fade below, as for RequestPowerChange(0) */
			fb->fFadeStep = 0;
		} else if (lb == SFLB_UNBLANK) {
			fb->fPowerOff = false;
			fb->fFadeStep = 0;
			fb->fDirty = true;              /* redraw the latest frame, as RequestPowerChange(1) does */
			if (sweet_fb_nowait) {
				sfp_redraw(&fb->fPres);
			}
		}
	}
	if (lb != SFLB_NONE) {
		IOLog("SWEET FB: lock blank: %s (%u black, %u lit again)\n",
		    lb == SFLB_BLANK ? "black after a lock (no frame since the Power press)" : "lit again by a frame",
		    sweet_fb_lb.blanks, sweet_fb_lb.unblanks);
	}
	/* sweetfb_fadeoff: the off and on (iOS's selector 12 and the lock blank alike: fPowerOff) and the brightness, a step a
	 * tick; what it asks of the panel is done once fLock is let go (fadeoffApply) */
	unsigned fo_act = 0;
	int fo_level = -1;
	bool fo_dimming = false;
	if (sweet_fb_fadeoff) {
		uint64_t fo_now = 0;
		absolutetime_to_nanoseconds(now, &fo_now);
		int want = __atomic_exchange_n(&sweet_fb_fo_want, -1, __ATOMIC_RELAXED);
		if (want >= 0) {
			sfo_want(&sweet_fb_fo, fo_now, want);
		}
		if (fb->fPowerOff != sweet_fb_fo_off) {
			sweet_fb_fo_off = fb->fPowerOff;
			if (sweet_fb_fo_off) {
				uint64_t press = __atomic_load_n(&sweet_hid_power_down_at, __ATOMIC_RELAXED), press_ns = 0;
				if (press != 0 && press <= now) {
					absolutetime_to_nanoseconds(press, &press_ns);
				}
				sweet_fb_fo_steps = 0;
				sfo_off(&sweet_fb_fo, fo_now, press_ns);
			} else {
				sweet_fb_fo_on_at = now;
				sfo_on(&sweet_fb_fo, fo_now);
			}
		}
		fo_act = sfo_tick(&sweet_fb_fo, fo_now, sweet_fb_shown_swap_at > sweet_fb_fo_on_at, &fo_level);
		fo_dimming = sweet_fb_fo.phase == SFO_DIMMING;
	}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (fb->fPowerOff && sweet_fb_fadeoff && !fo_dimming) {
		/* dark (or going dark this tick): nothing drawn, nothing shown */
		IOLockUnlock(fb->fLock);
		if (fo_act != 0 || sweet_fb_fo_on_retry != 0) {
			fb->fadeoffApply(fo_act, fo_level);
		}
		sender->setTimeoutUS(SWEET_FB_VSYNC_US);
		return;
	}
	if (fb->fPowerOff && !sweet_fb_fadeoff) {
#else
	if (fb->fPowerOff) {
#endif
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		if (step == 0 && sweet_fb_dp.attached) {
			/* the fade is drawn into the boot framebuffer: the DECON back on it first, with the picture shown */
			fb->dppLeave("the display off", true, SFDPP_LEAVE_AGAIN);
		}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
		if (step == 0) {
			(void)fb->scanLeave(true);      /* the fade is drawn into the display's own buffer, over what is seen */
		}
		sweet_damage_forget(fb->fPixels);
#endif
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
			sweet_panel_presented();        /* (nothing is sent to a panel that sleeps) */
#endif
		}
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
		sweet_pace_end(sender);
#else
		sender->setTimeoutUS(SWEET_FB_VSYNC_US);
#endif
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	flush = flush && sweet_flip_ready() && sweet_gpu_drawn(fb->fPending);
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (sweet_fb_trace && !sweet_fb_tr_dumped) {
		sweet_fb_trace_event('T', starlte_gpu_user_pending());
		uint64_t since = 0, tr_t0 = sweet_fb_tr_t0 != 0 ? sweet_fb_tr_t0 : starlte_touch_script_t0;
		if (tr_t0 != 0) {
			absolutetime_to_nanoseconds(now - tr_t0, &since);
			if (since >= (uint64_t)sweet_fb_trace * NSEC_PER_SEC) {
				sweet_fb_trace_dump();
			}
		}
	}
#endif
	uint64_t pf_stamp = 0;
	if (sweet_fb_prof) {
		if (sweet_fb_pf.last_tick_at != 0) {
			uint64_t d = now - sweet_fb_pf.last_tick_at;
			sweet_fb_pf.ticks++;
			sweet_fb_pf.period_ns += d;
			if (d > sweet_fb_pf.period_max) {
				sweet_fb_pf.period_max = d;
			}
		}
		sweet_fb_pf.last_tick_at = now;
		pf_stamp = sweet_fb_pf_stamp;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		if (!flush && sweet_fb_pf.last_shown_tick != 0 && count - sweet_fb_pf.last_shown_tick <= 6) {
			unsigned depth = starlte_gpu_user_pending();
			if (sweet_fb_pf_inswap > 0) {
				sweet_fb_pf.empty_inswap++;
			} else if (depth != 0) {
				sweet_fb_pf.empty_gpu++;
				sweet_fb_pf.empty_depth += depth;
			} else {
				sweet_fb_pf.empty_idle++;
			}
		}
#endif
	}
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
	/* bsd/dev/herolte_gpu.c holds the panel for its GPU-drawn test frames. */
	if (flush && now < sweet_fb_hold_until) {
		flush = false;
	}
#endif
	uint8_t *rec = NULL;
	uint64_t recSeq = 0;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	uint64_t recSwapAt = 0;         /* sweetfb_fadeoff: the SwapEnd time of the frame shown this tick */
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (flush && sweet_fb_nowait) {
		/* sweetfb_nowait: taken only when its chains are done (or for the old path: see hakios.sweetfb_present.h) */
		uint32_t pid, idle_before = fb->fPres.idle_fallbacks;
		uint64_t pseq;
		enum sfp_action act = sfp_tick(&fb->fPres, starlte_gpu_user_done(), starlte_gpu_user_pending() == 0, &pid, &pseq);
		flush = act == SFP_SHOW || act == SFP_FALLBACK;
		if (fb->fPres.idle_fallbacks != idle_before && !fb->fPres.warned) {
			fb->fPres.warned = true;
			IOLog("A5XELTE FB nowait: SELF-CHECK: swap %u (GPU chain %llu) not seen done after %u ticks with the GPU idle (done "
			    "%llu): taken by the old path; every such frame is counted on the nowait line\n", pid, pseq, SFP_IDLE_TICKS,
			    starlte_gpu_user_done());
		}
	}
#endif
	if (flush) {
		rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_MAX);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_MAX);
			recSeq = fb->fPendingSeq;
			fb->fDirty = false;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
			recSwapAt = __atomic_load_n(&sweet_fb_last_swap_at, __ATOMIC_RELAXED);
			IOLockWakeup(fb->fLock, &fb->fDirty, false);    /* kern.hakios.sweetfb_hold: a swap waiting for this */
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
			IOLockWakeup(fb->fLock, &fb->fDirty, false);    /* sweet_gpu_hold: a swap waiting for this */
			sweet_scan.copying = true;
#endif
		}
	}
	IOLockUnlock(fb->fLock);
	uint64_t fi_fence = 0;  /* sweetfb_frameinfo: when this frame's chains were seen done */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (fo_act != 0 || sweet_fb_fo_on_retry != 0) {
		fb->fadeoffApply(fo_act, fo_level);     /* (the brightness while lit or dimming; the display on) */
	}
	{
		/* kern.hakios.sweetfb_dpp: off at the next tick; a write of 1 lets a DPP that gave itself up try again */
		uint32_t rearm = __atomic_load_n(&sweet_fb_dpp_rearm, __ATOMIC_ACQUIRE);
		if (rearm != sweet_fb_dp.rearm_seen) {
			sweet_fb_dp.rearm_seen = rearm;
			sfdpp_retry_rearm(&sweet_fb_dp.retry);
		}
		if (sweet_fb_dp.attached && __atomic_load_n(&sweet_fb_dpp_want, __ATOMIC_ACQUIRE) == 0) {
			fb->dppLeave("switched off (kern.hakios.sweetfb_dpp=0)", true, SFDPP_LEAVE_OFF);
		}
	}
	if (rec != NULL) {
		sweet_fb_trace_event('F', sweet_fb_swap_id(rec));
	}
	if (rec != NULL && recSeq != 0) {
		/* asleep, not spinning, until this frame's own chains are done (not the next frame's, queued since) */
		(void)starlte_gpu_user_wait_seq(recSeq, true);
	}
	if (rec != NULL) {
		sweet_fb_trace_event('G', 0);
		fi_fence = sweet_fb_fi ? mach_continuous_time() : 0;
	}
	uint64_t pf_woke = sweet_fb_prof ? mach_absolute_time() : 0;
#else
	(void)recSeq; (void)fi_fence; uint64_t pf_woke = sweet_fb_prof ? mach_absolute_time() : 0; /* FRANKEL (generic boards): as STARLTE */
#endif
	if (rec != NULL) {
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
		uint64_t before = fb->fPerfLog ? mach_absolute_time() : 0;
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		sweet_fb_dp.path = 0;
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
		uint64_t bytes = fb->presentToPanel(rec);
		IOLockLock(fb->fLock);
		sweet_scan.copying = false;
		IOLockWakeup(fb->fLock, &sweet_scan.copying, false);
		IOLockUnlock(fb->fLock);
#else
		uint64_t bytes = fb->present(rec);
#endif
		sweet_fb_frames_shown++;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		__atomic_store_n(&sweet_fb_shown_swap_at, recSwapAt, __ATOMIC_RELAXED);        /* sweetfb_fadeoff's "fresh" */
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		if (bytes != 0) {
			if (sweet_fb_dp.path == 2) {
				sweet_fb_dp.by_dpp++;
			} else if (sweet_fb_dp.path == 1) {
				sweet_fb_dp.by_gpu++;
			} else {
				sweet_fb_dp.by_cpu++;
			}
		}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		sweet_fb_trace_event('P', sweet_fb_trace ? hakios_scanout_refreshes() : 0);
#else
		sweet_fb_trace_event('P', 0);
#endif
		if (sweet_fb_fi) {
			uint64_t presented = mach_continuous_time();
#if defined(ARM64_BOARD_CONFIG_STARLTE)
			if (sweet_fb_fi_when == 1) {
				presented = due + (presented - mach_absolute_time());
				int32_t shift = __atomic_load_n(&sweet_fb_fi_shift_us, __ATOMIC_RELAXED);
				if (shift != 0) {
					uint64_t by;
					nanoseconds_to_absolutetime((uint64_t)(shift < 0 ? -(int64_t)shift : shift) * 1000ULL, &by);
					presented = shift < 0 ? presented - by : presented + by;
				}
			}
#endif
			fb->frameInfo(sweet_fb_swap_id(rec), presented, fi_fence);
		}
		if (sweet_fb_relbuf) {
			fb->relbuf(sweet_fb_swap_id(rec));
		}
		if (sweet_fb_prof) {
			uint64_t done = mach_absolute_time();
			sweet_fb_pf.frames++;
			sweet_fb_pf.last_shown_tick = count;
			sweet_fb_pf.slept_ns += pf_woke - now;
			if (pf_woke - now > sweet_fb_pf.slept_max) {
				sweet_fb_pf.slept_max = pf_woke - now;
			}
			sweet_fb_pf.present_ns += done - pf_woke;
			if (pf_stamp != 0 && done > pf_stamp) {
				sweet_fb_pf.shown_ns += done - pf_stamp;
				if (done - pf_stamp > sweet_fb_pf.shown_max) {
					sweet_fb_pf.shown_max = done - pf_stamp;
				}
			}
		}
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
		if (fb->fPerfLog) {
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - before, &ns);
			fb->fPerfFrames++;
			{
				/* sweetspeed&16384: vsync ticks between presented frames (1 = 60 fps, 2 = one tick missed, 7+ = idle) */
				static uint64_t last_tick;
				uint64_t gap = count - last_tick;
				last_tick = count;
				if ((sweet_fb_sbx & 16384) != 0) {
					sweet_fb_gaps[gap <= 1 ? 0 : gap == 2 ? 1 : gap == 3 ? 2 : gap <= 6 ? 3 : 4]++;
				}
			}
			fb->fPerfBytes += bytes;
			fb->fPerfNS += ns;
			if (ns > fb->fPerfMaxNS) {
				fb->fPerfMaxNS = ns;
			}
		}
#else
		(void)bytes;
#endif
		IOFreeData(rec, SWEET_FB_SWAP_REC_MAX);
	}
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	/* Aggregate after 300 callbacks; measure wall time because expensive
	 * copies can delay the timer and reduce the actual frame rate. */
	if (fb->fPerfLog && (count % 300) == 0) {
		uint64_t elapsedNS = 0;
		uint64_t finished = mach_absolute_time();
		absolutetime_to_nanoseconds(finished - fb->fPerfWindowStart, &elapsedNS);
		if (fb->fPerfFrames != 0 && elapsedNS != 0) {
			uint64_t fpsTenths = fb->fPerfFrames * 10000000000ULL / elapsedNS;
			IOLog("A5XELTE FB: frames=%llu elapsed_ms=%llu fps=%llu.%llu bytes=%llu avg_copy_us=%llu max_copy_us=%llu\n",
			    fb->fPerfFrames, elapsedNS / 1000000, fpsTenths / 10,
			    fpsTenths % 10, fb->fPerfBytes,
			    fb->fPerfNS / fb->fPerfFrames / 1000, fb->fPerfMaxNS / 1000);
			if ((sweet_fb_sbx & 16384) != 0) {
				IOLog("A5XELTE FB gaps: 1:%u 2:%u 3:%u 4-6:%u 7+:%u\n", sweet_fb_gaps[0], sweet_fb_gaps[1], sweet_fb_gaps[2],
				    sweet_fb_gaps[3], sweet_fb_gaps[4]);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
				if (sweet_fb_nowait) {
					struct sfp *ps = &fb->fPres;
					IOLog("A5XELTE FB nowait: frames shown done %u; ticks that left a frame for a later one (its chains not "
					    "done) %u, frames a newer one replaced meanwhile %u; taken by the old path: GPU slow %u, SELF-CHECK %u\n",
					    ps->shown, ps->deferred, ps->replaced, ps->fallbacks, ps->idle_fallbacks);
					ps->shown = ps->deferred = ps->replaced = ps->fallbacks = ps->idle_fallbacks = 0;
				}
#endif
			}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
			if (sweet_fb_dpp_want || sweet_fb_dp.tried) {
				/* sweetfb_dpp: which way the frames went, the flips, the waits for the flip before, and SwapWait */
				uint32_t refreshes = hakios_scanout_refreshes();
				uint64_t wait_ns = 0, wait_max_ns = 0;
				absolutetime_to_nanoseconds(sweet_fb_dp.wait_abs, &wait_ns);
				absolutetime_to_nanoseconds(sweet_fb_dp.wait_max, &wait_max_ns);
				IOLog("A5XELTE FB dpp: %s%s%s; frames by the DPP %u, by the GPU's scaled copy %u, by the CPU %u; flips %u, "
				    "%u found the flip before not yet taken (waited avg %llu us, max %llu us); DECON refreshes %u; left %u, "
				    "attached %u, retries %u (err %u/%u, fail %u, wait %u); SwapWait %u (for the last swap %u, the one before %u, "
				    "other %u); swap surfaces %u (%u %u %u %u, %u more), the same as the swap before's %u\n",
				    sweet_fb_dp.attached ? "on, VGF0 scales" : sweet_fb_dp.retry.given_up ? "given up: " : "off",
				    !sweet_fb_dp.attached && sweet_fb_dp.why != NULL && !sweet_fb_dp.retry.given_up ? ", last left: " : "",
				    !sweet_fb_dp.attached && sweet_fb_dp.why != NULL ? sweet_fb_dp.why : "",
				    sweet_fb_dp.by_dpp, sweet_fb_dp.by_gpu, sweet_fb_dp.by_cpu, sweet_fb_dp.flips, sweet_fb_dp.waited,
				    sweet_fb_dp.waited ? wait_ns / sweet_fb_dp.waited / 1000 : 0, wait_max_ns / 1000,
				    refreshes - sweet_fb_dp.refreshes_at, sweet_fb_dp.left, sweet_fb_dp.attaches,
				    sweet_fb_dp.retry.retries_total, sweet_fb_dp.retry.err_retries, SFDPP_MAX_ERR_RETRIES,
				    sweet_fb_dp.err_failures, sweet_fb_dp.retry.quiet_need, sweet_fb_dp.sw_calls,
				    sweet_fb_dp.sw_last, sweet_fb_dp.sw_before, sweet_fb_dp.sw_other, sweet_fb_dp.sf_count,
				    sweet_fb_dp.sf_ids[0], sweet_fb_dp.sf_ids[1], sweet_fb_dp.sf_ids[2], sweet_fb_dp.sf_ids[3], sweet_fb_dp.sf_more,
				    sweet_fb_dp.sf_same);
				sweet_fb_dp.refreshes_at = refreshes;
				bzero(sweet_fb_dp.sf_ids, sizeof(sweet_fb_dp.sf_ids));
				sweet_fb_dp.sf_count = sweet_fb_dp.sf_more = sweet_fb_dp.sf_same = 0;
				sweet_fb_dp.by_dpp = sweet_fb_dp.by_gpu = sweet_fb_dp.by_cpu = sweet_fb_dp.flips = sweet_fb_dp.waited = 0;
				sweet_fb_dp.left = sweet_fb_dp.attaches = sweet_fb_dp.err_failures = 0;
				sweet_fb_dp.wait_abs = sweet_fb_dp.wait_max = 0;
				if (sweet_fb_lock_us != 0 && sweet_fb_pl_lock != NULL) {
					IOSimpleLockLock(sweet_fb_pl_lock);
					struct spl_state pl = sweet_fb_pl;
					sweet_fb_pl.probes = sweet_fb_pl.relocks = sweet_fb_pl.steps = 0;
					uint32_t late = sweet_fb_pl_late;
					sweet_fb_pl_late = 0;
					IOSimpleLockUnlock(sweet_fb_pl_lock);
					IOLog("A5XELTE FB lock: %s; period %llu ns, a flip taken %lld us from the counter's change%s; tick %u us "
					    "after it; probes %u (%u woke late), relocks %u, ticks moved %u\n",
					    pl.locked ? "locked" : "not locked", pl.period_ns, pl.latch_ns / 1000,
					    pl.latch_known ? "" : " (not measured yet)", sweet_fb_lock_us, pl.probes, late, pl.relocks, pl.steps);
				}
				sweet_fb_dp.sw_calls = sweet_fb_dp.sw_last = sweet_fb_dp.sw_before = sweet_fb_dp.sw_other = 0;
			}
#endif
			if (sweet_fb_prof) {
				uint64_t v[9] = { sweet_fb_pf.held_ns, sweet_fb_pf.held_max, sweet_fb_pf.slept_ns, sweet_fb_pf.slept_max,
					          sweet_fb_pf.present_ns, sweet_fb_pf.shown_ns, sweet_fb_pf.shown_max, sweet_fb_pf.period_ns,
					          sweet_fb_pf.period_max };
				for (unsigned i = 0; i < 9; i++) {
					absolutetime_to_nanoseconds(v[i], &v[i]);
					v[i] /= 1000;
				}
				uint64_t sw = sweet_fb_pf.swaps ? sweet_fb_pf.swaps : 1, fr = sweet_fb_pf.frames ? sweet_fb_pf.frames : 1;
				uint64_t tk = sweet_fb_pf.ticks ? sweet_fb_pf.ticks : 1;
				IOLog("A5XELTE FB prof: %llu swaps held avg %llu us (max %llu) | %llu frames: tick slept for the GPU avg %llu us "
				    "(max %llu), present avg %llu us, swap to shown avg %llu us (max %llu)\n",
				    sweet_fb_pf.swaps, v[0] / sw, v[1], sweet_fb_pf.frames, v[2] / fr, v[3], v[4] / fr, v[5] / fr, v[6]);
				IOLog("A5XELTE FB prof2: ticks avg %llu us (max %llu); with no new frame: in a swap call %u, "
				    "drawing (GPU depth avg %llu) %u, nothing on the GPU %u\n",
				    v[7] / tk, v[8], sweet_fb_pf.empty_inswap,
				    sweet_fb_pf.empty_gpu ? sweet_fb_pf.empty_depth / sweet_fb_pf.empty_gpu : 0, sweet_fb_pf.empty_gpu,
				    sweet_fb_pf.empty_idle);
				uint64_t keep_tick = sweet_fb_pf.last_tick_at, keep_shown = sweet_fb_pf.last_shown_tick;
				bzero(&sweet_fb_pf, sizeof(sweet_fb_pf));
				sweet_fb_pf.last_tick_at = keep_tick;
				sweet_fb_pf.last_shown_tick = keep_shown;
			}
		}
		bzero(sweet_fb_gaps, sizeof(sweet_fb_gaps));
		fb->fPerfFrames = fb->fPerfBytes = fb->fPerfNS = fb->fPerfMaxNS = 0;
		fb->fPerfWindowStart = finished;
	}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* boot-arg sweetspeed&1024: a fixed 60 Hz cadence. Re-arming 16.7 ms after the present (as below) made the
	 * tick ~19-20 ms plus timer slack, so backboardd's 41-52 swaps/s while swiping showed as 33-36 frames. */
	if ((sweet_fb_sbx & 1024) != 0) {
		static uint64_t interval, next;
		uint64_t t = mach_absolute_time();
		if (interval == 0) {
			nanoseconds_to_absolutetime(16666667ULL, &interval);
		}
		if (next == 0) {
			next = now + interval;
		} else {
			next += interval;
		}
		next = sweet_fb_pl_next(next, &interval);       /* sweetfb_lock: on the panel's refresh */
		/* If a long present or GPU wait pushed us past the deadline, advance on the
		 * 60 Hz grid instead of resetting to t + interval/8 (which broke phase and
		 * fired a premature tick 2 ms later). Zero leeway avoids timer coalescing. */
		while (next <= t + interval / 8) {
			next += interval;
		}
		sweet_fb_tick_due = next;
		sender->wakeAtTime(kIOTimeOptionsWithLeeway, next, 0);
		return;
	}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_pace_end(sender);
#else
	sender->setTimeoutUS(SWEET_FB_VSYNC_US);
#endif
}

void
AppleCLCD::relbuf(uint32_t swapId)
{
	uint64_t now = mach_absolute_time();
	uint64_t values[5] = { swapId, (uint32_t)now, (uint32_t)(now >> 32), (uint32_t)now, (uint32_t)(now >> 32) };
	IOLockLock(fLock);
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		((IOMobileFramebufferUserClient *)fClients->getObject(i))->notify(SWEET_FB_NOTIFY_RELBUF, values, 5);
	}
	IOLockUnlock(fLock);
	if (++sweet_fb_relbuf_sent <= 3 || (sweet_fb_relbuf_sent % 1000) == 0) {
		IOLog("SWEET FB: relbuf info for swap %u (%u sent)\n", swapId, sweet_fb_relbuf_sent);
	}
}

/* sweetfb_frameinfo: a shown swap's frame info (type 3) to each client that enabled a key (hakios.sweetfb_frameinfo.h) */
void
AppleCLCD::frameInfo(uint32_t swapId, uint64_t presented, uint64_t fence)
{
	struct sfi_frame f;
	f.swap_id = swapId;
	f.value[SFI_KEY_PRESENTED] = presented;
	f.value[SFI_KEY_FENCE] = fence;
	uint64_t values[SFI_ARGS], said = 0;
	uint32_t n, sent = 0;
	IOLockLock(fLock);
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
		n = sfi_message(sweet_fb_fi, c->fFIMask, &f, values);
		if (n != 0) {
			c->notify(SFI_TYPE, values, n);
			said = values[0];
			sent = n;
		}
	}
	IOLockUnlock(fLock);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (sent != 0 && sweet_fb_phase_on) {
		(void)__atomic_add_fetch(&sweet_fb_phase_fi, 1, __ATOMIC_RELAXED);
	}
#endif
	if (sent != 0 && (++sweet_fb_fi_sent <= 3 || (sweet_fb_fi_sent % 1000) == 0)) {
		IOLog("SWEET FB: frame info for swap %u: mask %#llx, %u values (%u sent)\n", swapId, said, sent - 2,
		    sweet_fb_fi_sent);
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

static uint32_t sweet_fb_swaps_logged;
static uint64_t sweet_fb_swap_count;
/*
 * sweetfb_relbuf=1 (iOS 27 on STARLTE): publish "SupportRelbufInfoCb" = 1 and send IOMFB's
 * relbuf-info notification (type 7: swap id, release time, release time) for every swap as soon
 * as its surfaces are no longer needed: after present() copied/scaled them to the panel, or when
 * a newer swap replaced it before it was shown. iOS 27's CoreAnimation (IOMFBServer::
 * relbuf_info_callback / IOMFBDisplay::wait_for_relbuf_info) paces frames on these; without the
 * property IOMobileFramebufferRelbufInfo refuses (0xe00002c7) and backboardd swapped about once
 * every 5 s.
 */
static uint32_t
sweet_fb_swap_id(const uint8_t *rec)
{
	const uint32_t sh = get32(rec, 0x98) != 0 && get32(rec, 0x50) == 0 ? 0x48 : 0;
	return get32(rec, 0x50 + sh);
}

#if defined(ARM64_BOARD_CONFIG_HEROLTE)
/*
 * A full 1440x2560 frame is 14.7 MB into write-combined memory: 10-20 ms
 * on one core (a5fb_perf). Helper threads copy row bands next to the
 * caller. Boot-arg sweetfb_copythreads=N helpers (default 3, 0 = off).
 */
#define SWEET_FB_COPY_MAX_HELPERS 7
struct sweet_fb_copy_job {
	uintptr_t       dst;
	uintptr_t       src;
	uint64_t        dstStride, srcStride;
	size_t          rowBytes;
	int32_t         rows;
};
static IOLock *sweet_fb_copy_lock;
static struct sweet_fb_copy_job sweet_fb_copy;
static uint32_t sweet_fb_copy_helpers;
static uint64_t sweet_fb_copy_generation;
static uint32_t sweet_fb_copy_pending;

static void
sweet_fb_copy_band(const struct sweet_fb_copy_job *job, uint32_t band, uint32_t bands)
{
	int32_t first = (int32_t)((int64_t)job->rows * band / bands);
	int32_t last = (int32_t)((int64_t)job->rows * (band + 1) / bands);
	for (int32_t y = first; y < last; y++) {
		memcpy((void *)(job->dst + (uint64_t)y * job->dstStride),
		    (const void *)(job->src + (uint64_t)y * job->srcStride), job->rowBytes);
	}
}

static void
sweet_fb_copy_helper(void *arg, wait_result_t wr __unused)
{
	uint32_t band = (uint32_t)(uintptr_t)arg;
	uint64_t seen = 0;
	for (;;) {
		IOLockLock(sweet_fb_copy_lock);
		while (sweet_fb_copy_generation == seen) {
			IOLockSleep(sweet_fb_copy_lock, &sweet_fb_copy_generation, THREAD_UNINT);
		}
		seen = sweet_fb_copy_generation;
		struct sweet_fb_copy_job job = sweet_fb_copy;
		IOLockUnlock(sweet_fb_copy_lock);

		sweet_fb_copy_band(&job, band, sweet_fb_copy_helpers + 1);

		IOLockLock(sweet_fb_copy_lock);
		if (--sweet_fb_copy_pending == 0) {
			IOLockWakeup(sweet_fb_copy_lock, &sweet_fb_copy_pending, false);
		}
		IOLockUnlock(sweet_fb_copy_lock);
	}
}

static void
sweet_fb_copy_init(void)
{
	uint32_t helpers = 3;
	PE_parse_boot_argn("sweetfb_copythreads", &helpers, sizeof(helpers));
	if (helpers > SWEET_FB_COPY_MAX_HELPERS) {
		helpers = SWEET_FB_COPY_MAX_HELPERS;
	}
	sweet_fb_copy_lock = IOLockAlloc();
	if (sweet_fb_copy_lock == NULL) {
		return;
	}
	uint32_t started = 0;
	for (uint32_t i = 0; i < helpers; i++) {
		thread_t thread;
		/* Band 0 is the caller's; helper i copies band i + 1. */
		if (kernel_thread_start(&sweet_fb_copy_helper, (void *)(uintptr_t)(i + 1), &thread) != KERN_SUCCESS) {
			break;
		}
		thread_deallocate(thread);
		started++;
	}
	sweet_fb_copy_helpers = started;
	IOLog("A5XELTE FB: parallel copy with %u helper threads\n", started);
}

/* Copies rows; returns after every band is done. */
static void
sweet_fb_copy_rows(uintptr_t dst, uint64_t dstStride, uintptr_t src, uint64_t srcStride,
    size_t rowBytes, int32_t rows)
{
	struct sweet_fb_copy_job job = { dst, src, dstStride, srcStride, rowBytes, rows };
	uint32_t helpers = sweet_fb_copy_helpers;
	if (helpers == 0 || rows < 64) {
		sweet_fb_copy_band(&job, 0, 1);
		return;
	}
	IOLockLock(sweet_fb_copy_lock);
	sweet_fb_copy = job;
	sweet_fb_copy_pending = helpers;
	sweet_fb_copy_generation++;
	IOLockWakeup(sweet_fb_copy_lock, &sweet_fb_copy_generation, false);
	IOLockUnlock(sweet_fb_copy_lock);

	sweet_fb_copy_band(&job, 0, helpers + 1);

	IOLockLock(sweet_fb_copy_lock);
	while (sweet_fb_copy_pending != 0) {
		IOLockSleep(sweet_fb_copy_lock, &sweet_fb_copy_pending, THREAD_UNINT);
	}
	IOLockUnlock(sweet_fb_copy_lock);
}
#endif

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec, uint32_t size)
{
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	__atomic_store_n(&sweet_fb_last_swap_at, mach_absolute_time(), __ATOMIC_RELAXED);   /* sweetfb_lockblank */
	sweet_fb_swap_brightness(rec, size);
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_panel_swap_brightness(rec, size);
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* with the GPU's chain queue (sweetspeed&262144): the frame is drawn once every chain queued by now is done */
	uint64_t seq = starlte_gpu_user_seq();
	/*
	 * And at most two frames are in flight: this swap returns once the chains of the swap before it are done. The
	 * window server draws the next frame while the GPU works on this one (the overlap the queue is for), but it
	 * cannot run further ahead: with nothing to hold it, a scene the GPU needs more than a refresh for would fill
	 * the queue (256 chains, a dozen frames) and every touch would be answered that many frames late.
	 */
	static uint64_t prevSwapSeq;
	uint64_t prev = __atomic_exchange_n(&prevSwapSeq, seq, __ATOMIC_RELAXED);
	uint64_t pf_t0 = sweet_fb_prof ? mach_absolute_time() : 0;
	sweet_fb_trace_event('S', starlte_gpu_user_pending());
	if (sweet_fb_prof) {
		(void)__atomic_add_fetch(&sweet_fb_pf_inswap, 1, __ATOMIC_RELAXED);
	}
	if (prev != 0 && prev != seq) {
		(void)starlte_gpu_user_wait_seq(prev, true);
	}
	if (sweet_fb_prof) {
		uint64_t pf_t1 = mach_absolute_time();
		(void)__atomic_sub_fetch(&sweet_fb_pf_inswap, 1, __ATOMIC_RELAXED);
		sweet_fb_pf.swaps++;                    /* (one window server: its swaps do not race each other) */
		sweet_fb_pf.held_ns += pf_t1 - pf_t0;
		if (pf_t1 - pf_t0 > sweet_fb_pf.held_max) {
			sweet_fb_pf.held_max = pf_t1 - pf_t0;
		}
		sweet_fb_pf_stamp = pf_t1;
	}
#else
	uint64_t seq = 0;
#endif
	sweet_fb_trace_event('R', sweet_fb_swap_id(rec));
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (sweet_fb_phase_on) {
		static uint64_t refresh;
		uint64_t lt = __atomic_load_n(&sweet_fb_last_tick, __ATOMIC_ACQUIRE), r = mach_absolute_time();
		if (refresh == 0) {
			nanoseconds_to_absolutetime(16666667ULL, &refresh);
		}
		if (lt != 0 && r >= lt) {
			uint64_t bin = (r - lt) * 16 / refresh;
			(void)__atomic_add_fetch(&sweet_fb_phase_bins[bin > 15 ? 15 : bin], 1, __ATOMIC_RELAXED);
		}
	}
	__atomic_store_n(&sweet_fb_dp.last_swap, sweet_fb_swap_id(rec), __ATOMIC_RELAXED);
	if (sweet_fb_dpp_want || sweet_fb_dp.tried) {
		/* (one window server: its swaps do not race each other) */
		const uint32_t sh = get32(rec, 0x98) != 0 && get32(rec, 0x50) == 0 ? 0x48 : 0;
		uint32_t id0 = (get32(rec, 0x104 + sh) & 1u) ? get32(rec, 0x54 + sh) : 0;
		if (id0 != 0) {
			unsigned k;
			for (k = 0; k < sweet_fb_dp.sf_count && sweet_fb_dp.sf_ids[k] != id0; k++) {
			}
			if (k == sweet_fb_dp.sf_count) {
				if (k < 4) {
					sweet_fb_dp.sf_ids[sweet_fb_dp.sf_count++] = id0;
				} else {
					sweet_fb_dp.sf_more++;
				}
			}
			if (id0 == sweet_fb_dp.sf_prev) {
				sweet_fb_dp.sf_same++;
			}
			sweet_fb_dp.sf_prev = id0;
		}
	}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	SweetSurface *whole = sweet_scan_pick(rec, fWidth, fHeight);    /* a surface the display could read by itself */
#endif
	IOLockLock(fLock);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	{
		/* kern.hakios.sweetfb_hold: wait for the tick to take the frame before this one, rather than replace it */
		uint32_t hold_us = __atomic_load_n(&sweet_fb_hold_us, __ATOMIC_ACQUIRE);
		if (hold_us != 0 && fDirty && !fPowerOff && !sweet_fb_nowait) {
			uint64_t h0 = mach_absolute_time(), deadline, held;
			clock_interval_to_deadline(hold_us, NSEC_PER_USEC, &deadline);
			sweet_fb_trace_event('H', sweet_fb_swap_id(fPending));
			while (fDirty && !fPowerOff) {
				if (IOLockSleepDeadline(fLock, &fDirty, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - h0, &held);
			sweet_fb_trace_event('h', (uint32_t)(held / 1000));
			(void)__atomic_add_fetch(&sweet_fb_hold_n, 1, __ATOMIC_RELAXED);
			(void)__atomic_add_fetch(&sweet_fb_hold_ns, held, __ATOMIC_RELAXED);
			if (held > sweet_fb_hold_max_ns) {
				sweet_fb_hold_max_ns = held;    /* (one window server: its swaps do not race each other) */
			}
			if (fDirty) {
				(void)__atomic_add_fetch(&sweet_fb_hold_timeouts, 1, __ATOMIC_RELAXED);
			}
		}
	}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	sweet_gpu_hold(fLock, &fDirty, &fPowerOff);
	if (whole != NULL) {
		sweet_scan_after_copy(fLock);
	}
#endif
	uint32_t replaced = fDirty ? sweet_fb_swap_id(fPending) : 0;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (replaced != 0 && sweet_fb_phase_on) {
		(void)__atomic_add_fetch(&sweet_fb_phase_replaced, 1, __ATOMIC_RELAXED);
	}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (sweet_fb_nowait) {
		(void)sfp_swap(&fPres, sweet_fb_swap_id(rec), seq);
	}
#endif
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_MAX);
	fPendingSeq = seq;
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	/* the first frame is copied: it is what ends the boot screen (present()). So is one whose turn a copy has now */
	bool scanned = whole != NULL && !fDirty && !fPowerOff && sweet_fb_first_present != 0 && sweet_scan_offer(whole, sweet_fb_swap_id(rec));
	fDirty = !scanned;
#else
	fDirty = true;
#endif
	IOLockUnlock(fLock);
	if (sweet_fb_relbuf && replaced != 0) {
		relbuf(replaced);
	}
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
	OSSafeReleaseNULL(whole);
	if (scanned) {
		sweet_scan_settle();
	}
#endif
#if defined(ARM64_BOARD_CONFIG_HEROLTE) || defined(ARM64_BOARD_CONFIG_STARLTE)
	/* Raw record of the first swaps: offset=value of every non-zero word
	 * (STARLTE: iPadOS 18's record is 0x514 bytes with a new layout). */
	static uint32_t dumped;
	bool has_surface = false;
	for (uint32_t l = 0; l < 4; l++) {
		if (get32(rec, 0x54 + 4 * l) != 0 || get32(rec, 0x9c + 4 * l) != 0) {
			has_surface = true;
		}
	}
	if (has_surface && dumped < 8) {
		char line[160];
		int n = 0;
		dumped++;
		IOLog("HEROLTE FB: rec %llu size 0x%x\n", sweet_fb_swap_count, size);
		for (uint32_t off = 0; off + 4 <= size; off += 4) {
			uint32_t v = get32(rec, off);
			if (v == 0) {
				continue;
			}
			n += snprintf(line + n, sizeof(line) - n, " %x=%x", off, v);
			if (n > (int)sizeof(line) - 24) {
				IOLog("HEROLTE FB: rec %llu%s\n", sweet_fb_swap_count, line);
				n = 0;
			}
		}
		IOLog("HEROLTE FB: rec %llu%s\n", sweet_fb_swap_count, n ? line : " end");
	}
#endif
	if (sweet_fb_cav) {
		__atomic_fetch_add(&sweet_fb_cav_swaps, 1, __ATOMIC_RELAXED);
		static uint64_t lastBright = ~0ULL;
		static unsigned brightLines;
		if (size >= SWEET_FB_REC27_BRIGHT + 8 && rec[SWEET_FB_REC27_BRIGHT_SET] != 0) {
			uint64_t bits;
			memcpy(&bits, rec + SWEET_FB_REC27_BRIGHT, sizeof(bits));
			if (bits != lastBright && brightLines < 200) {
				brightLines++;
				lastBright = bits;
				IOLog("SWEET FB CAV: swap brightness (double bits) %#llx\n", bits);
			}
		}
	}
	if ((++sweet_fb_swap_count % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sweet_fb_swap_count);
	}
}

/*
 * sweetfb_scale: the logical rect (dx,dy,w,h) at src goes to panel pixels
 * x1.5, nearest neighbour (two source pixels become three). A panel row
 * whose source row equals the previous one is copied from it. Called only
 * from present(), which the vsync timer serializes.
 */
static bool sweet_fb_blend;	/* scaledCopy() of a layer above the first: blend, do not copy */

uint64_t
AppleCLCD::scaledCopy(uintptr_t src, uint32_t srcRowBytes, int32_t dx, int32_t dy,
    int32_t w, int32_t h)
{
	static uint16_t column[2048];
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* S9 1440x2960: the logical canvas keeps its aspect, scaled to the
	 * full height (or width), centred between black bars. */
	int32_t lw = (int32_t)fLogicalW, lh = (int32_t)fLogicalH;
	int32_t outW = (int32_t)((int64_t)lw * fHeight / lh), outH = (int32_t)fHeight;
	if (outW > (int32_t)fWidth) {
		outW = (int32_t)fWidth;
		outH = (int32_t)((int64_t)lh * fWidth / lw);
	}
	int32_t barX = ((int32_t)fWidth - outW) / 2, barY = ((int32_t)fHeight - outH) / 2;
	static bool barsCleared;
	if (!barsCleared) {
		barsCleared = true;
		memset((void *)fPixels, 0, (size_t)fRowBytes * fHeight);
	}
	int32_t spx0 = barX + (int32_t)((int64_t)dx * outW / lw);
	int32_t spx1 = barX + (int32_t)(((int64_t)(dx + w) * outW + lw - 1) / lw);
	int32_t spy0 = barY + (int32_t)((int64_t)dy * outH / lh);
	int32_t spy1 = barY + (int32_t)(((int64_t)(dy + h) * outH + lh - 1) / lh);
	if (spx1 > barX + outW) {
		spx1 = barX + outW;
	}
	if (spy1 > barY + outH) {
		spy1 = barY + outH;
	}
	int32_t spw = spx1 - spx0;
	if (spw <= 0 || spy1 <= spy0 || spw > (int32_t)(sizeof(column) / sizeof(column[0]))) {
		return 0;
	}
	for (int32_t x = 0; x < spw; x++) {
		int32_t c = (int32_t)((int64_t)(spx0 + x - barX) * lw / outW) - dx;
		column[x] = (uint16_t)(c < 0 ? 0 : (c >= w ? w - 1 : c));
	}
	int32_t sprev = -1;
	uint32_t *sprevRow = NULL;
	for (int32_t py = spy0; py < spy1; py++) {
		int32_t r = (int32_t)((int64_t)(py - barY) * lh / outH) - dy;
		r = r < 0 ? 0 : (r >= h ? h - 1 : r);
		uint32_t *out = (uint32_t *)(fPixels + (uint64_t)py * fRowBytes + (uint64_t)spx0 * 4);
		if (sweet_fb_blend) {
			/* layers above the first (the pointer, overlays): premultiplied BGRA over what is
			 * there, so a transparent pixel leaves the frame below instead of a black box */
			const uint32_t *in = (const uint32_t *)(src + (uint64_t)r * srcRowBytes);
			for (int32_t x = 0; x < spw; x++) {
				uint32_t v = in[column[x]], a = v >> 24;
				if (a == 0) {
					continue;
				}
				if (a == 255) {
					out[x] = v;
					continue;
				}
				uint32_t o = out[x], k = 255 - a, res = 0xff000000u;
				for (uint32_t sh = 0; sh < 24; sh += 8) {
					uint32_t c = ((v >> sh) & 0xff) + (((o >> sh) & 0xff) * k + 127) / 255;
					res |= (c > 255 ? 255 : c) << sh;
				}
				out[x] = res;
			}
			continue;
		}
		if (r == sprev && sprevRow != NULL) {
			memcpy(out, sprevRow, (size_t)spw * 4);
		} else {
			const uint32_t *in = (const uint32_t *)(src + (uint64_t)r * srcRowBytes);
			for (int32_t x = 0; x < spw; x++) {
				out[x] = in[column[x]];
			}
			sprev = r;
		}
		sprevRow = out;
	}
	return (uint64_t)spw * (uint64_t)(spy1 - spy0) * 4;
#endif
	int32_t px0 = dx * 3 / 2, px1 = (dx + w) * 3 / 2;
	int32_t py0 = dy * 3 / 2, py1 = (dy + h) * 3 / 2;
	if (px1 > (int32_t)fWidth) {
		px1 = (int32_t)fWidth;
	}
	if (py1 > (int32_t)fHeight) {
		py1 = (int32_t)fHeight;
	}
	int32_t pw = px1 - px0;
	if (pw <= 0 || py1 <= py0 || pw > (int32_t)(sizeof(column) / sizeof(column[0]))) {
		return 0;
	}
	for (int32_t x = 0; x < pw; x++) {
		int32_t c = (px0 + x) * 2 / 3 - dx;
		column[x] = (uint16_t)(c < 0 ? 0 : (c >= w ? w - 1 : c));
	}
	int32_t previous = -1;
	uint32_t *prevRow = NULL;
	for (int32_t py = py0; py < py1; py++) {
		int32_t r = py * 2 / 3 - dy;
		r = r < 0 ? 0 : (r >= h ? h - 1 : r);
		uint32_t *out = (uint32_t *)(fPixels + (uint64_t)py * fRowBytes + (uint64_t)px0 * 4);
		if (r == previous && prevRow != NULL) {
			memcpy(out, prevRow, (size_t)pw * 4);
		} else {
			const uint32_t *in = (const uint32_t *)(src + (uint64_t)r * srcRowBytes);
			for (int32_t x = 0; x < pw; x++) {
				out[x] = in[column[x]];
			}
			previous = r;
		}
		prevRow = out;
	}
	return (uint64_t)pw * (uint64_t)(py1 - py0) * 4;
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* 0396: the panel pixels under the pointer (at most 320 x 320 panel pixels: the 128-point pointer at 1.65x) */
#define SWEET_SU_MAX 320
static uint32_t sweet_su_buf[SWEET_SU_MAX * SWEET_SU_MAX];
static int32_t sweet_su_x, sweet_su_y, sweet_su_w, sweet_su_h;
static bool sweet_su_have;
volatile int32_t sweet_fb_cur_x, sweet_fb_cur_y;
volatile uint32_t sweet_fb_cur_seq;

/* the panel rectangle scaledCopy() writes for logical (dx, dy, w, h) */
void
AppleCLCD::sweetSaveUnderRect(int32_t dx, int32_t dy, int32_t w, int32_t h)
{
	int32_t lw = (int32_t)fLogicalW, lh = (int32_t)fLogicalH;
	int32_t outW = (int32_t)((int64_t)lw * fHeight / lh), outH = (int32_t)fHeight;
	if (outW > (int32_t)fWidth) {
		outW = (int32_t)fWidth;
		outH = (int32_t)((int64_t)lh * fWidth / lw);
	}
	int32_t barX = ((int32_t)fWidth - outW) / 2, barY = ((int32_t)fHeight - outH) / 2;
	int32_t x0 = barX + (int32_t)((int64_t)dx * outW / lw);
	int32_t x1 = barX + (int32_t)(((int64_t)(dx + w) * outW + lw - 1) / lw);
	int32_t y0 = barY + (int32_t)((int64_t)dy * outH / lh);
	int32_t y1 = barY + (int32_t)(((int64_t)(dy + h) * outH + lh - 1) / lh);
	x0 = x0 < 0 ? 0 : x0;
	y0 = y0 < 0 ? 0 : y0;
	x1 = x1 > barX + outW ? barX + outW : x1;
	y1 = y1 > barY + outH ? barY + outH : y1;
	sweet_su_x = x0;
	sweet_su_y = y0;
	sweet_su_w = x1 - x0 > SWEET_SU_MAX ? SWEET_SU_MAX : (x1 > x0 ? x1 - x0 : 0);
	sweet_su_h = y1 - y0 > SWEET_SU_MAX ? SWEET_SU_MAX : (y1 > y0 ? y1 - y0 : 0);
}

/* save (true) the panel pixels of the current rectangle, or put the saved ones back (false) */
void
AppleCLCD::sweetSaveUnder(bool save)
{
	if (sweet_su_w <= 0 || sweet_su_h <= 0) {
		sweet_su_have = false;
		return;
	}
	for (int32_t y = 0; y < sweet_su_h; y++) {
		uint32_t *panel = (uint32_t *)(fPixels + (uint64_t)(sweet_su_y + y) * fRowBytes + (uint64_t)sweet_su_x * 4);
		uint32_t *buf = &sweet_su_buf[y * SWEET_SU_MAX];
		if (save) {
			memcpy(buf, panel, (size_t)sweet_su_w * 4);
		} else {
			memcpy(panel, buf, (size_t)sweet_su_w * 4);
		}
	}
	sweet_su_have = save;
}
#endif

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/*
 * boot-arg sweetfb_layerlog=1 (off by default; a measurement, nothing is drawn differently): every swap that enables more
 * than one layer is described, the first 24 such swaps and then one every 2 s (at most 240 descriptions):
 *   "SWEET FB LAYERS: swap S mask M: L id fmt 'xxxx' WxH bpe E bpr B planes P [p0 WxH bpr B off O bpe E] [p1 ...]
 *    a X,Y WxH b X,Y WxH"  per enabled layer,
 * the record's non-zero words of the first 4 such swaps (the fields beyond the rectangles: transform, blend, opacity),
 * the pixels of the layer below over each upper layer's destination (16 x 16 grid: how many have alpha 0, mean alpha, mean RGB, how
 * many are lit), the upper layer's own picture (BGRA: the same; two planes: luma mean and lit, chroma means), and with
 * sweetfb_layerlog=2 the time a CPU conversion of a two-plane 4:2:0 layer to the panel's pixels would cost (each panel row
 * of the destination converted into a row buffer, nearest sampling, BT.601: an estimate, the row is not shown).
 */
static int sweet_fb_layerlog = -1;

static void
sweet_fb_fourcc(uint32_t f, char out[5])
{
	for (int i = 0; i < 4; i++) {
		char c = (char)((f >> (24 - 8 * i)) & 0xff);
		out[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
	}
	out[4] = 0;
}

static void
sweet_fb_layer_describe(const uint8_t *rec, uint32_t sh, uint32_t panelW, uint32_t panelH, uint32_t lw, uint32_t lh)
{
	static uint32_t described, recs;
	static uint64_t last;
	if (sweet_fb_layerlog < 0) {
		sweet_fb_layerlog = 0;
		PE_parse_boot_argn("sweetfb_layerlog", &sweet_fb_layerlog, sizeof(sweet_fb_layerlog));
	}
	if (sweet_fb_layerlog <= 0 || described >= 240) {
		return;
	}
	uint32_t mask = get32(rec, 0x104 + sh), n = 0;
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		n += (mask & (1u << l)) && get32(rec, 0x54 + sh + 4 * l) != 0;
	}
	if (n < 2) {
		return;
	}
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now - last, &ns);
	if (described >= 24 && ns < 2000000000ULL) {
		return;
	}
	last = now;
	described++;
	uint32_t swap = get32(rec, 0x50 + sh);
	if (recs < 4) {
		char line[160];
		int k = 0;
		recs++;
		for (uint32_t off = 0; off + 4 <= SWEET_FB_SWAP_REC_MAX; off += 4) {
			uint32_t v = get32(rec, off);
			if (v == 0) {
				continue;
			}
			k += snprintf(line + k, sizeof(line) - k, " %x=%x", off, v);
			if (k > (int)sizeof(line) - 24) {
				IOLog("SWEET FB LAYERS: rec swap %u%s\n", swap, line);
				k = 0;
			}
		}
		IOLog("SWEET FB LAYERS: rec swap %u%s\n", swap, k ? line : " end");
	}
	SweetSurface *s0 = NULL;        /* the nearest enabled layer below the one described */
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		uint32_t id = get32(rec, 0x54 + sh + 4 * l);
		if (!(mask & (1u << l)) || id == 0) {
			continue;
		}
		const uint8_t *a = rec + 0x64 + sh + 16 * l, *b = rec + 0xc4 + sh + 16 * l;
		int32_t bx = (int32_t)get32(b, 0), by = (int32_t)get32(b, 4), bw = (int32_t)get32(b, 8), bh = (int32_t)get32(b, 12);
		SweetSurface *s = sweet_surface_copy(id);
		char cc[5] = "----", p0[80] = "", p1[80] = "";
		if (s != NULL) {
			sweet_fb_fourcc(s->pixelFormat, cc);
			if (s->planeCount > 0) {
				snprintf(p0, sizeof(p0), " [p0 %ux%u bpr %u off %u bpe %u]", s->planes[0].width, s->planes[0].height,
				    s->planes[0].bytesPerRow, s->planes[0].offset, s->planes[0].bytesPerElement);
			}
			if (s->planeCount > 1) {
				snprintf(p1, sizeof(p1), " [p1 %ux%u bpr %u off %u bpe %u]", s->planes[1].width, s->planes[1].height,
				    s->planes[1].bytesPerRow, s->planes[1].offset, s->planes[1].bytesPerElement);
			}
		}
		IOLog("SWEET FB LAYERS: swap %u mask %#x: %u id %u fmt '%s' %ux%u bpe %u bpr %u planes %u%s%s a %d,%d %ux%u b %d,%d %dx%d\n",
		    swap, mask, l, id, cc, s ? s->width : 0, s ? s->height : 0, s ? s->bytesPerElement : 0, s ? s->bytesPerRow : 0,
		    s ? s->planeCount : 0, p0, p1, (int32_t)get32(a, 0), (int32_t)get32(a, 4), get32(a, 8), get32(a, 12), bx, by, bw, bh);
		uintptr_t base = s ? s->kernelAddress() : 0;
		if (l > 0 && bw > 0 && bh > 0) {
			/* layer 0 under this layer's destination: a hole (alpha 0) or a picture? */
			uintptr_t b0 = s0 ? s0->kernelAddress() : 0;
			if (b0 != 0 && s0->planeCount < 2 && s0->bytesPerRow != 0) {
				uint32_t zero = 0, lit = 0;
				uint64_t sa = 0, sr = 0, sg = 0, sb = 0;
				for (uint32_t gy = 0; gy < 16; gy++) {
					for (uint32_t gx = 0; gx < 16; gx++) {
						uint32_t px = (uint32_t)bx + (gx * 2 + 1) * (uint32_t)bw / 32, py = (uint32_t)by + (gy * 2 + 1) * (uint32_t)bh / 32;
						if (px >= s0->width || py >= s0->height) {
							continue;
						}
						uint32_t v = *(const volatile uint32_t *)(b0 + s0->offset + (size_t)py * s0->bytesPerRow + px * 4);
						uint32_t A = v >> 24, R = (v >> 16) & 0xff, G = (v >> 8) & 0xff, B = v & 0xff;
						zero += A == 0;
						lit += (R * 3 + G * 6 + B) / 10 > 16;
						sa += A; sr += R; sg += G; sb += B;
					}
				}
				IOLog("SWEET FB LAYERS: swap %u: the layer below (surface %u) under layer %u's destination: alpha 0 at %u/256, "
				    "mean a %llu rgb %llu,%llu,%llu, lit %u/256\n", swap, s0->id, l, zero, sa / 256, sr / 256, sg / 256, sb / 256, lit);
			}
			if (base != 0 && s->planeCount >= 2 && s->planes[0].bytesPerElement == 1 && s->planes[1].bytesPerElement == 2) {
				uint32_t lit = 0;
				uint64_t sy = 0, su = 0, sv = 0;
				int32_t ax = (int32_t)get32(a, 0), ay = (int32_t)get32(a, 4);
				uint32_t aw = get32(a, 8), ah = get32(a, 12);
				for (uint32_t gy = 0; gy < 16; gy++) {
					for (uint32_t gx = 0; gx < 16; gx++) {
						uint32_t px = (uint32_t)ax + (gx * 2 + 1) * aw / 32, py = (uint32_t)ay + (gy * 2 + 1) * ah / 32;
						if (px >= s->planes[0].width || py >= s->planes[0].height) {
							continue;
						}
						uint32_t Y = *(const volatile uint8_t *)(base + s->planes[0].offset + (size_t)py * s->planes[0].bytesPerRow + px);
						const volatile uint8_t *c = (const volatile uint8_t *)(base + s->planes[1].offset +
						    (size_t)(py / 2) * s->planes[1].bytesPerRow + (px / 2) * 2);
						lit += Y > 32;
						sy += Y; su += c[0]; sv += c[1];
					}
				}
				IOLog("SWEET FB LAYERS: swap %u: layer %u (two planes) over its source: Y mean %llu lit %u/256, Cb %llu Cr %llu\n",
				    swap, l, sy / 256, lit, su / 256, sv / 256);
				if (sweet_fb_layerlog >= 2) {
					/* the cost of converting it on the CPU at the panel's scale, into a row buffer */
					static uint32_t row[2048];
					int32_t outW = (int32_t)((int64_t)lw * panelH / lh), outH = (int32_t)panelH;
					if (outW > (int32_t)panelW) {
						outW = (int32_t)panelW;
						outH = (int32_t)((int64_t)lh * panelW / lw);
					}
					int32_t pw = (int32_t)((int64_t)bw * outW / lw), ph = (int32_t)((int64_t)bh * outH / lh);
					pw = pw > 2048 ? 2048 : pw;
					uint64_t t0 = mach_absolute_time(), acc = 0;
					for (int32_t y = 0; y < ph; y++) {
						uint32_t sy2 = (uint32_t)ay + (uint32_t)((int64_t)y * ah / ph);
						const uint8_t *yr = (const uint8_t *)(base + s->planes[0].offset + (size_t)sy2 * s->planes[0].bytesPerRow);
						const uint8_t *cr = (const uint8_t *)(base + s->planes[1].offset + (size_t)(sy2 / 2) * s->planes[1].bytesPerRow);
						for (int32_t x = 0; x < pw; x++) {
							uint32_t sx2 = (uint32_t)ax + (uint32_t)((int64_t)x * aw / pw);
							int32_t Y = yr[sx2], U = cr[(sx2 & ~1u)] - 128, V = cr[(sx2 & ~1u) + 1] - 128;
							int32_t R = Y + ((359 * V) >> 8), G = Y - ((88 * U + 183 * V) >> 8), B = Y + ((454 * U) >> 8);
							R = R < 0 ? 0 : R > 255 ? 255 : R; G = G < 0 ? 0 : G > 255 ? 255 : G; B = B < 0 ? 0 : B > 255 ? 255 : B;
							row[x] = 0xff000000u | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
						}
						acc += row[y % (pw > 0 ? pw : 1)];
					}
					uint64_t cns = 0;
					absolutetime_to_nanoseconds(mach_absolute_time() - t0, &cns);
					IOLog("SWEET FB LAYERS: swap %u: a CPU conversion of layer %u to %dx%d panel pixels takes %llu us (row buffer, "
					    "not shown; check %llx)\n", swap, l, pw, ph, cns / 1000, acc & 0xff);
				}
			}
		}
		if (s != NULL) {
			OSSafeReleaseNULL(s0);
			s0 = s;
		}
	}
	OSSafeReleaseNULL(s0);
}
#endif

uint64_t
AppleCLCD::present(const uint8_t *rec)
{
	/* iPadOS 18 (IOMobileFramebuffer 0x514-byte record): the same fields
	 * 0x48 further in (swap id 0x98, surface ids 0x9c, enabled mask 0x14c);
	 * the record is zero past 0x46c on iOS 16, so the swap id tells. */
	const uint32_t sh = get32(rec, 0x98) != 0 && get32(rec, 0x50) == 0 ? 0x48 : 0;
	uint32_t mask = get32(rec, 0x104 + sh);
	uint64_t copied = 0;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	sweet_fb_layer_describe(rec, sh, fWidth, fHeight, fLogicalW, fLogicalH);
	if (sweet_fb_dp.attached) {
		/* sweetfb_dpp takes a frame of one layer, layer 0: any other is drawn into the boot framebuffer as before */
		for (uint32_t layer = 1; layer < SWEET_FB_LAYERS; layer++) {
			if ((mask & (1u << layer)) && get32(rec, 0x54 + sh + 4 * layer) != 0) {
				dppLeave("a frame of more than one layer", true, SFDPP_LEAVE_FRAME);
				break;
			}
		}
	}
#endif


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
		if (PE_parse_boot_argn("a5fb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#else
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#endif
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			sweet_console_muted = 1;
		} else {
			/* The GUI presents now: end the quiet boot (pe_serial.c) and let kernel text draw as it always did. */
			sweet_console_muted = 0;
		}
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + sh + 4 * layer);
		const uint8_t *a = rec + 0x64 + sh + 16 * layer;
		const uint8_t *b = rec + 0xc4 + sh + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50 + sh), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || (s == fSurface && !fApart)) {
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (s->planeCount > 1) {
			/* a surface of planes (YCbCr 4:2:0, ...) is not a format this display takes (see start()): not drawn as
			 * if it were BGRA; said once per format */
			static uint32_t told[4];
			uint32_t k;
			for (k = 0; k < 4 && told[k] != 0 && told[k] != s->pixelFormat; k++) {
			}
			if (k < 4 && told[k] == 0) {
				told[k] = s->pixelFormat;
				IOLog("SWEET FB: layer %u surface %u format %#x (%u planes) is not a format this display takes: not drawn\n",
				    layer, id, s->pixelFormat, s->planeCount);
			}
			src = 0;
		}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		{
			/* sweetfbstats=1: what is on screen, without eyes on the panel. For a full-screen
			 * layer, at most once a second: a 16 x 16 grid of the surface's pixels (BGRA) ->
			 * how many are not black, the average colour, and a 16-character row picture. */
			static int on = -1;
			static uint64_t last;
			if (on < 0) {
				on = 0;
				PE_parse_boot_argn("sweetfbstats", &on, sizeof(on));
			}
			uint64_t now = mach_absolute_time(), ns = 0;
			absolutetime_to_nanoseconds(now - last, &ns);
			if (on && src && bpe == 4 && s->width >= 256 && s->height >= 256 && ns > 1000000000ULL) {
				last = now;
				uint32_t lit = 0;
				uint64_t r = 0, g = 0, bl = 0;
				char rows[16][17];
				for (uint32_t gy = 0; gy < 16; gy++) {
					for (uint32_t gx = 0; gx < 16; gx++) {
						uint32_t px = (gx * 2 + 1) * s->width / 32, py = (gy * 2 + 1) * s->height / 32;
						uint32_t v = *(const volatile uint32_t *)(src + (size_t)py * s->bytesPerRow + px * 4);
						uint32_t B = v & 0xff, G = (v >> 8) & 0xff, R = (v >> 16) & 0xff;
						uint32_t y = (R * 3 + G * 6 + B) / 10;
						lit += y > 16;
						r += R; g += G; bl += B;
						rows[gy][gx] = " .:-=+*#%@"[y * 10 / 256];
					}
					rows[gy][16] = 0;
				}
				IOLog("SWEET FBSTAT: swap %u surface %u %ux%u: %u/256 lit, avg rgb %llu,%llu,%llu\n",
				    get32(rec, 0x50 + sh), id, s->width, s->height, lit, r / 256, g / 256, bl / 256);
				for (uint32_t gy = 0; gy < 16; gy++) {
					IOLog("SWEET FBSTAT: |%s|\n", rows[gy]);
				}
			}
		}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		{
			/* sweetfbdump=N: once, at the first full-screen present after N s of uptime, the
			 * layer at 1/6 scale as 12-bit colour (3 hex digits a pixel, R G B nibbles), 69
			 * pixels a line: "SWEET FBDUMP W H y x0 hex" (tools/macos/fbdump-png.py). */
			static int at = -1, done;
			if (at < 0) {
				at = 0;
				PE_parse_boot_argn("sweetfbdump", &at, sizeof(at));
			}
			uint64_t up = 0;
			absolutetime_to_nanoseconds(mach_absolute_time(), &up);
			/* up to 3 dumps: the first full-screen present after N, N + 60 and N + 120 s (a still
			 * screen presents nothing, so one late dump often never came) */
			if (at > 0 && done < 3 && src && bpe == 4 && s->width >= 256 && s->height >= 256 &&
			    up / 1000000000ULL >= (uint64_t)at + 60ULL * (uint64_t)done) {
				done++;
				uint32_t W = s->width / 6, H = s->height / 6;
				static const char hx[] = "0123456789abcdef";
				char line[69 * 3 + 1];
				for (uint32_t y = 0; y < H; y++) {
					for (uint32_t x0 = 0; x0 < W; x0 += 69) {
						uint32_t n = 0;
						for (uint32_t x = x0; x < W && x < x0 + 69; x++) {
							uint32_t v = *(const volatile uint32_t *)(src + (size_t)(y * 6 + 3) * s->bytesPerRow + (x * 6 + 3) * 4);
							line[n++] = hx[(v >> 20) & 0xf];
							line[n++] = hx[(v >> 12) & 0xf];
							line[n++] = hx[(v >> 4) & 0xf];
						}
						line[n] = 0;
						IOLog("SWEET FBDUMP %u %u %u %u %s\n", W, H, y, x0, line);
					}
				}
				IOLog("SWEET FBDUMP end %d at %llu s\n", done, up / 1000000000ULL);
				/* sweetfbcrop=X,Y,W,H (0391): with each dump, that rectangle of the layer at full
				 * resolution, "SWEET FBCROP W H y x0 hex" (12-bit colour, 69 pixels a line) */
				char crop[64] = "";
				if (PE_parse_boot_argn("sweetfbcrop", crop, sizeof(crop)) && crop[0]) {
					uint32_t v[4] = { 0, 0, 0, 0 }, k = 0;
					for (const char *c = crop; *c && k < 4; c++) {
						if (*c >= '0' && *c <= '9') {
							v[k] = v[k] * 10 + (uint32_t)(*c - '0');
						} else if (*c == ',') {
							k++;
						}
					}
					uint32_t cx = v[0], cy = v[1], cw = v[2], ch = v[3];
					if (cx < s->width && cy < s->height) {
						if (cx + cw > s->width) {
							cw = s->width - cx;
						}
						if (cy + ch > s->height) {
							ch = s->height - cy;
						}
						for (uint32_t y = 0; y < ch; y++) {
							for (uint32_t x0 = 0; x0 < cw; x0 += 69) {
								uint32_t n = 0;
								for (uint32_t x = x0; x < cw && x < x0 + 69; x++) {
									uint32_t px = *(const volatile uint32_t *)(src + (size_t)(cy + y) * s->bytesPerRow + (cx + x) * 4);
									line[n++] = hx[(px >> 20) & 0xf];
									line[n++] = hx[(px >> 12) & 0xf];
									line[n++] = hx[(px >> 4) & 0xf];
								}
								line[n] = 0;
								IOLog("SWEET FBCROP %u %u %u %u %s\n", cw, ch, y, x0, line);
							}
						}
						IOLog("SWEET FBCROP end %d\n", done);
					}
				}
			}
		}
#endif
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		/* Scaled, dx/dy/w/h stay logical: clip to the logical display. */
		int32_t limitW = (int32_t)(fScaled ? fLogicalW : fWidth);
		int32_t limitH = (int32_t)(fScaled ? fLogicalH : fHeight);
		if (w > limitW - dx) {
			w = limitW - dx;
		}
		if (h > limitH - dy) {
			h = limitH - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		if (sweet_fb_dp.attached && !(src != 0 && bpe == 4 && fGpu && dx == 0 && dy == 0 &&
		    w == (int32_t)fLogicalW && h == (int32_t)fLogicalH)) {
			dppLeave("a frame of a part of the display, or of another size or format", true, SFDPP_LEAVE_FRAME);
		}
#endif
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
		if (src != 0 && bpe == 4 && fGpu && dx == 0 && dy == 0 &&
		    w == (int32_t)fLogicalW && h == (int32_t)fLogicalH && gpuPresent(s, sx, sy, w, h)) {
			copied += (uint64_t)fWidth * fHeight * 4;
			s->release();
			continue;
		}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		if (layer > 0 && src != 0) {
			/* where the pointer layer goes (does touch move it?): each new position, up to 400 */
			static int32_t lastX = -1, lastY = -1;
			static uint32_t moves;
			if ((dx != lastX || dy != lastY) && moves < 400) {
				moves++;
				lastX = dx;
				lastY = dy;
				IOLog("SWEET FB: layer %u surface %u at %d,%d %dx%d (swap %u)\n", layer, id, dx, dy, w, h,
				    get32(rec, 0x50 + sh));
			}
		}
		sweet_fb_blend = layer > 0;
		/*
		 * Pointer save-under (0396, replaces 0392's restore from the last layer 0, which WindowServer's
		 * double buffering left stale: trails for ~30 s). Before the pointer layer is blended in, the
		 * panel pixels under it are saved; a pointer-only swap first puts them back. A swap with layer 0
		 * covers everything, so the saved copy is dropped.
		 */
		if (layer > 0 && src != 0 && w <= 256 && h <= 256) {	/* the pointer: whichever upper layer holds it */
			/* 0397: where the pointer layer is drawn (logical), for the touch driver's direct touch */
			sweet_fb_cur_x = dx - sx;      /* unclipped origin: sx grew by what the left edge cut */
			sweet_fb_cur_y = dy - sy;
			__atomic_fetch_add(&sweet_fb_cur_seq, 1, __ATOMIC_RELEASE);
		}
		if (layer > 0 && src != 0 && fScaled && bpe == 4) {
			bool l0 = (mask & 1u) && get32(rec, 0x54 + sh) != 0;
			if (sweet_su_have && !l0) {
				sweetSaveUnder(false);
			}
			sweetSaveUnderRect(dx, dy, w, h);
			sweetSaveUnder(true);
		}
#endif
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
		if (src != 0 && bpe == 4) {
			sweet_gpu_fresh(src + s->offset + (uint64_t)sy * s->bytesPerRow + (uint64_t)sx * 4, (uint64_t)w * 4, s->bytesPerRow, h);
		}
#endif
		if (src != 0 && bpe == 4 && fScaled) {
			copied += scaledCopy(src + s->offset + (uint64_t)sy * s->bytesPerRow + (uint64_t)sx * 4,
			    s->bytesPerRow, dx, dy, w, h);
		} else if (src != 0 && bpe == 4) {
			copied += (uint64_t)w * (uint64_t)h * 4;
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
			sweet_fb_copy_rows(fPixels + (uint64_t)dy * fRowBytes + (uint64_t)dx * 4, fRowBytes,
			    src + s->offset + (uint64_t)sy * s->bytesPerRow + (uint64_t)sx * 4, s->bytesPerRow,
			    (size_t)w * 4, h);
			if (w == (int32_t)fWidth && h == (int32_t)fHeight) {
				__atomic_store_n(&sweet_fb_last_surface_id, s->id, __ATOMIC_RELEASE);
			}
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
			sweet_damage_copy(fPixels, fPixels + (uint64_t)dy * fRowBytes + (uint64_t)dx * 4, fRowBytes,
			    src + s->offset + (uint64_t)sy * s->bytesPerRow + (uint64_t)sx * 4, s->bytesPerRow, (uint32_t)dy, (uint32_t)h,
			    (uint32_t)w * 4, w == (int32_t)fWidth);
#else
			for (int32_t y = 0; y < h; y++) {
				memcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
				    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (size_t)w * 4);
			}
#endif
		}
		s->release();
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	{
		bool l0 = (mask & 1u) && get32(rec, 0x54 + sh) != 0;
		bool l1 = (mask & 2u) && get32(rec, 0x58 + sh) != 0;
		if (l0 && !l1) {
			sweet_su_have = false;          /* the new frame has no pointer on it */
		} else if (!l0 && !l1 && sweet_su_have) {
			sweetSaveUnder(false);          /* pointer hidden: put the frame back */
			sweet_su_have = false;
		}
	}
#endif
	if (copied != 0 && sweet_fb_first_present == 0) {
		sweet_fb_first_present = mach_absolute_time();
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (copied != 0) {
		hakios_exynos_cpufreq_frame();  /* the governor's frame boost; nothing without cpufreq_gov=1 */
	}
#endif
	return copied;
}

#if defined(ARM64_BOARD_CONFIG_FRANKEL)
/* what became of a surface handed to the display (SweetFramebufferScanout.h). From the display core's thread */
void
AppleCLCD::scanTold(uint32_t what, uint32_t swapId, SweetSurface *surface)
{
	AppleCLCD *fb = sweet_fb_panel_service;

	if (what == HAKIOS_DISP_SCAN_REFUSED) {
		/* never shown: the newest frame is copied */
		IOLockLock(fb->fLock);
		fb->fDirty = true;
		IOLockUnlock(fb->fLock);
	} else if (what == HAKIOS_DISP_SCAN_SHOWN) {
		uint64_t now = mach_continuous_time();

		sweet_fb_scan_rowbytes = surface->bytesPerRow;
		sweet_fb_scan_base = surface->kernelAddress();  /* (of the pool's memory: it stays) */
		sweet_fb_frames_shown++;
		if (sweet_fb_fi) {
			fb->frameInfo(swapId, now, now);
		}
		if (sweet_fb_relbuf) {
			fb->relbuf(swapId);     /* as for a copied frame; that nothing draws into it too early is the swap's wait */
		}
	}
}

/* the glass shows a surface: from here on one of the display's own buffers, with that picture in it if `base`. Was it so? */
bool
AppleCLCD::scanLeave(bool base)
{
	bool was = sweet_scan.on;
	uintptr_t now = was ? sweet_scan_leave(fLock, base, fWidth, fHeight, fRowBytes) : 0;

	if (now != 0) {
		fPixels = now;
	}
	if (was) {
		sweet_fb_scan_base = fPixels;
		sweet_fb_scan_rowbytes = fRowBytes;
	}
	return was;
}

/* a frame into the buffer that is not shown, and that one shown; or, when that cannot be, into the one that is */
uint64_t
AppleCLCD::presentToPanel(const uint8_t *rec)
{
	bool left = scanLeave(!sweet_scan.on || !sweet_scan_covers(rec, fWidth, fHeight));
	uintptr_t shown = fPixels;
	uint64_t bytes;

	fPixels = sweet_flip_back(shown);
	uint64_t from = mach_absolute_time();
	bytes = present(rec);
	if (bytes >= (uint64_t)fWidth * fHeight * 4 &&
	    (sweet_fb_prof || sweet_damage.rows != NULL || sweet_scan.mode != HAKIOS_DISP_SCAN_OFF)) {
		sweet_copy_took(from);
	}
	if (fPixels != shown && bytes >= sweet_flip.whole && sweet_damage_same(fHeight) && !left) {
		fPixels = shown;
		return bytes;
	}
	if (fPixels != shown && bytes != 0) {
		uintptr_t now = sweet_flip_show(bytes);
		if (now != 0) {
			fPixels = now;
			sweet_fb_scan_base = now;
			return bytes;
		}
		fPixels = shown;
		bytes = present(rec);
	}
	fPixels = shown;
	if (bytes != 0) {
		sweet_panel_presented();
	}
	return bytes;
}
#endif

#if defined(ARM64_BOARD_CONFIG_HEROLTE)
/*
 * sweetfb_gpu: the Mali draws the whole (logical) frame scaled to the panel.
 * The surface is mapped into a GPU slot the first time it is shown (its
 * pages; a slot is keyed by id and first page). The Mali is not IO-coherent,
 * so the frame is cleaned to the point of coherency first. Called only from
 * present(), which the vsync timer serializes. False: use the CPU copy.
 */
bool
AppleCLCD::gpuPresent(SweetSurface *s, int32_t sx, int32_t sy, int32_t w, int32_t h)
{
	static uint64_t pages[SWEET_FB_GPU_MAX_PAGES];
	static uint32_t failures;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* Until the G72 is up (about 8 s into boot) the CPU copies, uncounted. */
	if (!starlte_gpu_present_ready()) {
		return false;
	}
#endif
	if (failures >= 8 || s->memory == NULL) {
		return false;
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* (before the surface's slot is looked up: the DPP's buffers take the last two slots' tables when first set up) */
	bool dpp = dppWanted() && dppSetup();
#endif
	IOByteCount len = 0;
	addr64_t pa0 = s->memory->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
	int slot = pa0 ? herolte_gpu_present_slot(s->id, pa0 & ~0xfffULL) : -1;
	if (slot < 0 && pa0 != 0) {
		unsigned n = (unsigned)((s->memory->getLength() + 0xfff) / 0x1000);
		bool ok = n <= SWEET_FB_GPU_MAX_PAGES;
		for (unsigned i = 0; ok && i < n; i++) {
			addr64_t pa = s->memory->getPhysicalSegment((IOByteCount)i * 0x1000, &len,
			    kIOMemoryMapperNone);
			ok = pa != 0;
			pages[i] = pa & ~0xfffULL;
		}
		slot = ok ? herolte_gpu_present_map(s->id, pages, n) : -1;
	}
	if (slot < 0) {
		/* (eight of these and the CPU copies for good: say why, as it used to happen silently) */
		IOLog("SWEET FB: GPU present: surface %u (%llu bytes, first page %#llx) not mapped (%u of 8)\n", s->id,
		    (unsigned long long)s->memory->getLength(), (unsigned long long)pa0, ++failures);
		return false;
	}
	uint64_t off = (uint64_t)s->offset + (uint64_t)sy * s->bytesPerRow + (uint64_t)sx * 4;
	uintptr_t start = s->kernelAddress() + (uintptr_t)off;
	uintptr_t end = start + (uintptr_t)(h - 1) * s->bytesPerRow + (uintptr_t)w * 4;
	bool clean = true;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/*
	 * sweetspeed&524288: the clean (6 MiB of DC CVAC a frame, on the vsync thread) only when a CPU may have written
	 * the surface: the first time it is shown, and whenever its seed moved (every CPU writer unlocks with a seed
	 * bump). A frame the GPU rendered (CoreAnimation on GL or Metal) has nothing in the CPU's caches to clean.
	 */
	if ((sweet_fb_sbx & 524288) != 0 && s->state != NULL) {
		static struct { uint32_t id, seed; addr64_t pa; } seen[8];
		static unsigned next;
		static uint64_t skipped, cleaned;
		uint32_t seed = *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc);
		unsigned i;
		for (i = 0; i < 8 && !(seen[i].id == s->id && seen[i].pa == pa0); i++) {
		}
		if (i < 8 && seen[i].seed == seed) {
			clean = false;
			skipped++;
		} else {
			if (i == 8) {
				i = next++ % 8;
			}
			seen[i].id = s->id;
			seen[i].pa = pa0;
			seen[i].seed = seed;
			cleaned++;
		}
		if (((skipped + cleaned) % 3600) == 0) {
			IOLog("SWEET FB: GPU present: %llu frames cleaned first, %llu not (seed unchanged)\n", cleaned, skipped);
		}
	}
#endif
	if (clean) {
		for (uintptr_t p = start & ~(uintptr_t)63; p < end; p += 64) {
			__asm__ volatile ("dc cvac, %0" : : "r" (p) : "memory");
		}
		__asm__ volatile ("dsb sy" ::: "memory");
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (dpp && dppPresent(slot, (uint32_t)off, s->bytesPerRow, (uint32_t)w, (uint32_t)h)) {
		sweet_fb_dp.path = 2;
		return true;
	}
#endif
	bool drawn = herolte_gpu_present_draw(slot, (uint32_t)off, s->bytesPerRow, (uint32_t)w, (uint32_t)h);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (sweet_fb_dp.attached) {
		/* the DPP could not take this frame (dppPresent() says why): it is in the boot framebuffer now, shown from the
		 * next refresh on; if it is not, the shown buffer is drawn there first and the CPU copies the frame over it */
		dppLeave(sweet_fb_dp.why != NULL ? sweet_fb_dp.why : "the frame could not be taken", !drawn,
		    sweet_fb_dp.fail_kind);
	}
	if (drawn) {
		sweet_fb_dp.path = 1;
	}
#endif
	if (!drawn) {
		IOLog("SWEET FB: GPU present: %dx%d stride %u not drawn (%u of 8)\n", w, h, s->bytesPerRow, ++failures);
		return false;
	}
	return true;
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* sweetfb_dpp asked for, not given up, and (after a frame it could not take) enough frames it can take since */
bool
AppleCLCD::dppWanted(void)
{
	return sfdpp_retry_tick_wanted(&sweet_fb_dp.retry,
	    __atomic_load_n(&sweet_fb_dpp_want, __ATOMIC_ACQUIRE) != 0, sweet_fb_dp.attached) != 0;
}

/*
 * Once: the DECON probed (as expected: one window on, reading the boot framebuffer at 1440 x 2960 in command mode),
 * three buffers of the frame's size from the display's carve-out, mapped for the GPU (AS0) and for the CPU. False and
 * given up if any of it is not had; the DPU driver's lines say why.
 */
bool
AppleCLCD::dppSetup(void)
{
	if (sweet_fb_dp.ready) {
		return true;
	}
	if (sweet_fb_dp.tried) {
		return false;
	}
	sweet_fb_dp.tried = true;
	sweet_fb_dp.w = fLogicalW;
	sweet_fb_dp.h = fLogicalH;
	sweet_fb_dp.rowbytes = (fLogicalW * 4 + 63) & ~63u;
	uint64_t bytes = (uint64_t)sweet_fb_dp.rowbytes * fLogicalH;
	sweet_fb_dp.step = (bytes + 0xFFFFULL) & ~0xFFFFULL;   /* as hakios_scanout_memory() lays them out */
	const char *why = NULL;
	if (hakios_scanout_probe(fPhys, fWidth, fHeight, fRowBytes) != 0) {
		why = "the DECON is not as expected (exynos_dpu's lines)";
	} else if (hakios_scanout_memory(bytes, SWEET_FB_DPP_BUFFERS, sweet_fb_dp.phys) != 0) {
		why = "no buffers in the display's carve-out (exynos_dpu's lines)";
	} else if (sweet_fb_dp.phys[1] - sweet_fb_dp.phys[0] != sweet_fb_dp.step ||
	    sweet_fb_dp.phys[2] - sweet_fb_dp.phys[1] != sweet_fb_dp.step) {
		why = "the buffers are not laid out one step apart";
	} else if (starlte_gpu_present_scan_map(sweet_fb_dp.phys[0], 2 * sweet_fb_dp.step + bytes) != 0) {
		why = "the buffers not mapped for the GPU";
	} else if ((sweet_fb_dp.kva = ml_io_map_wcomb((vm_offset_t)sweet_fb_dp.phys[0],
	    (vm_size_t)(2 * sweet_fb_dp.step + bytes))) == 0) {
		why = "the buffers not mapped for the CPU";
	}
	if (why != NULL) {
		sweet_fb_dp.retry.given_up = 1;
		sweet_fb_dp.why = why;
		IOLog("A5XELTE FB dpp: not set up: %s; frames go as before\n", why);
		return false;
	}
	sweet_fb_dp.ready = true;
	sweet_fb_dp.refreshes_at = hakios_scanout_refreshes();
	IOLog("A5XELTE FB dpp: 3 buffers of %ux%u, %u bytes a row, at %#llx %#llx %#llx; the first frame copied into one is "
	    "handed to VGF0\n", sweet_fb_dp.w, sweet_fb_dp.h, sweet_fb_dp.rowbytes, sweet_fb_dp.phys[0], sweet_fb_dp.phys[1],
	    sweet_fb_dp.phys[2]);
	return true;
}

/*
 * The frame (slot, offset, stride, w x h: the whole swap surface) copied into the buffer that is neither shown nor
 * waiting to be, and flipped to once the flip before has been taken. The first time, the window is handed to VGF0.
 * False: not taken (sweet_fb_dp.why says why; bounded retries with backoff on transient copy/attach/flip errors).
 */
bool
AppleCLCD::dppPresent(int slot, uint32_t off, uint32_t stride, uint32_t w, uint32_t h)
{
	if (w != sweet_fb_dp.w || h != sweet_fb_dp.h) {
		sweet_fb_dp.why = "a frame of another size";
		sweet_fb_dp.fail_kind = SFDPP_LEAVE_FRAME;
		if (!sweet_fb_dp.attached) {
			(void)sfdpp_retry_on_leave(&sweet_fb_dp.retry, SFDPP_LEAVE_FRAME);
		}
		return false;
	}
	if (sweet_fb_dp.attached && sweet_fb_dp.pending >= 0 && hakios_scanout_latched()) {
		sweet_fb_dp.front = sweet_fb_dp.pending;
		sweet_fb_dp.pending = -1;
	}
	int t = 0;
	while (t == sweet_fb_dp.front || t == sweet_fb_dp.pending) {
		t++;
	}
	if (!starlte_gpu_present_copy(slot, off, stride, w, h, sweet_fb_dp.step * (uint64_t)t, sweet_fb_dp.rowbytes)) {
		sweet_fb_dp.why = "the copy job failed (STARLTE GPU PRESENT's line)";
		sweet_fb_dp.fail_kind = SFDPP_LEAVE_ERROR;
		if (!sweet_fb_dp.attached) {
			sweet_fb_dp.err_failures++;
			int gave_up = sfdpp_retry_on_leave(&sweet_fb_dp.retry, SFDPP_LEAVE_ERROR);
			IOLog("A5XELTE FB dpp: %s; %s\n", sweet_fb_dp.why,
			    gave_up ? "given up until kern.hakios.sweetfb_dpp=1" : "backing off to retry");
		}
		return false;
	}
	if (!sweet_fb_dp.attached) {
		if (hakios_scanout_attach(2, sweet_fb_dp.phys, SWEET_FB_DPP_BUFFERS, w, h, sweet_fb_dp.rowbytes, (unsigned)t) != 0) {
			sweet_fb_dp.why = "VGF0's scaler not taken (exynos_dpu's lines)";
			sweet_fb_dp.fail_kind = SFDPP_LEAVE_ERROR;
			sweet_fb_dp.err_failures++;
			int gave_up = sfdpp_retry_on_leave(&sweet_fb_dp.retry, SFDPP_LEAVE_ERROR);
			IOLog("A5XELTE FB dpp: %s (retry %u/%u, next in %u frames%s)\n", sweet_fb_dp.why,
			    sweet_fb_dp.retry.err_retries, SFDPP_MAX_ERR_RETRIES, sweet_fb_dp.retry.quiet_need,
			    gave_up ? "; given up until kern.hakios.sweetfb_dpp=1" : "");
			return false;
		}
		sfdpp_retry_on_attached(&sweet_fb_dp.retry);
		sfdpp_retry_on_frame(&sweet_fb_dp.retry);
		sweet_fb_dp.attached = true;
		sweet_fb_dp.front = t;
		sweet_fb_dp.pending = -1;
		sweet_fb_dp.attaches++;
		IOLog("A5XELTE FB dpp: VGF0 scales %ux%u to the panel from buffer %d on\n", w, h, t);
		return true;
	}
	if (sweet_fb_dp.pending >= 0 && !hakios_scanout_latched()) {
		/* the flip before not taken yet: a flip now would replace it, its frame never shown; it is taken at the coming
		 * refresh (at most SWEET_FB_DPP_WAIT_MS: then flipped over as before) */
		uint64_t w0 = mach_absolute_time(), lim = sweet_fb_pl_abs(SWEET_FB_DPP_WAIT_MS * 1000000ULL);
		while (!hakios_scanout_latched() && mach_absolute_time() - w0 < lim) {
			IODelay(20);
		}
		uint64_t w = mach_absolute_time() - w0;
		sweet_fb_dp.waited++;
		sweet_fb_dp.wait_abs += w;
		if (w > sweet_fb_dp.wait_max) {
			sweet_fb_dp.wait_max = w;
		}
	}
	if (sweet_fb_dp.pending >= 0 && hakios_scanout_latched()) {
		sweet_fb_dp.front = sweet_fb_dp.pending;
		sweet_fb_dp.pending = -1;
	}
	if (hakios_scanout_flip((unsigned)t) != 0) {
		sweet_fb_dp.why = "the flip refused";
		sweet_fb_dp.fail_kind = SFDPP_LEAVE_ERROR;
		return false;
	}
	sfdpp_retry_on_frame(&sweet_fb_dp.retry);
	sweet_fb_dp.pending = t;
	sweet_fb_dp.flips++;
	sweet_fb_pl_flipped();
	return true;
}

/*
 * Back to today's present: the DECON reads the boot framebuffer again on the boot loader's channel from the next
 * refresh on. `restore`: the picture VGF0 shows drawn scaled into the boot framebuffer first (the GPU's present of
 * that buffer, or the CPU's scaled copy if the GPU cannot), so that what the DECON reads there is the frame on the
 * panel, not an old one. `how`: SWEET_FB_DPP_LEAVE_*, when it is asked for again.
 */
/*
 * sweetfb_fadeoff's actions on the panel, from the vsync tick with fLock let go: the brightness, the display off (28) and
 * only then the buffer black (nobody sees it; if the DSIM did not take the 28, one write-only pass, no read), the display
 * on (29, after the brightness of the same tick). A 29 the DSIM did not take is tried again at the next ticks (3 times).
 */
void
AppleCLCD::fadeoffApply(unsigned act, int level)
{
	uint64_t now_ns = 0, press_ns = 0, press = __atomic_load_n(&sweet_hid_power_down_at, __ATOMIC_RELAXED);
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	if (press != 0) {
		absolutetime_to_nanoseconds(press, &press_ns);
	}
	/* ms since the last Power key down (the press that locked or woke it), -1 if none or later */
	long long since_press = press_ns != 0 && press_ns <= now_ns ? (long long)((now_ns - press_ns) / 1000000ULL) : -1;
	if (act & SFO_ACT_LEVEL) {
		(void)hakios_panel_brightness(level);
		sweet_fb_fo_steps++;
	}
	if (act & SFO_ACT_OFF) {
		int rc = hakios_s6e3ha8_display(false);
		if (sweet_fb_dp.attached) {
			dppLeave("the display off", true, SFDPP_LEAVE_AGAIN);  /* (the boot framebuffer again, unseen) */
		}
		for (uint32_t y = 0; y < fHeight; y++) {
			volatile uint32_t *row = (volatile uint32_t *)(fPixels + (uint64_t)y * fRowBytes);
			for (uint32_t x = 0; x < fWidth; x++) {
				row[x] = 0;
			}
		}
		IOLog("SWEET FB: fade-off: display off (28) %s %llu ms after the off (%lld ms after the Power press), %u brightness "
		    "steps before it (to %d); the buffer drawn black %s\n", rc == 0 ? "sent" : rc == EIO ? "NOT SENT (EIO)" : rc == EBUSY ? "left to panel_sleep" :
		    "not sent (no panel)", (now_ns - sweet_fb_fo.off_at) / 1000000ULL, since_press, sweet_fb_fo_steps, sweet_fb_fo.level,
		    rc == 0 ? "behind it" : "in one write-only pass");
		if (sweet_fb_fadeoff & 2) {
			IOLog("SWEET FB: fade-off: the panel's power mode (0A) after the display off: %#x\n",
			    hakios_s6e3ha8_power_mode());
		}
	}
	if ((act & SFO_ACT_ON) || sweet_fb_fo_on_retry != 0) {
		int rc = hakios_s6e3ha8_display(true);
		uint64_t on_ns = 0;
		absolutetime_to_nanoseconds(sweet_fb_fo_on_at, &on_ns);
		bool fresh = sweet_fb_shown_swap_at > sweet_fb_fo_on_at;
		IOLog("SWEET FB: fade-off: display on (29) %s %llu ms after the on (%lld ms after the Power press), %s, brightness %d "
		    "(%u offs, %u ons, %u lit without a new frame)\n", rc == 0 ? "sent" : rc == EIO ? "NOT SENT (EIO)" :
		    "not ours (panel_sleep or no panel)", now_ns > on_ns ? (now_ns - on_ns) / 1000000ULL : 0, since_press, fresh ? "iOS's new frame on the panel" :
		    "no new frame yet (lit anyway)", sweet_fb_fo.level, sweet_fb_fo.offs, sweet_fb_fo.ons, sweet_fb_fo.late_ons);
		sweet_fb_fo_on_retry = rc == EIO && sweet_fb_fo_on_retry < 3 ? sweet_fb_fo_on_retry + 1 : 0;
		if ((sweet_fb_fadeoff & 2) && rc == 0) {
			IOLog("SWEET FB: fade-off: the panel's power mode (0A) after the display on: %#x\n",
			    hakios_s6e3ha8_power_mode());
			IOLog("SWEET FB: fade-off: the panel's colour block after the display on: %d (1 as sent)\n",
			    hakios_s6e3ha8_color_check());
		}
	}
}

void
AppleCLCD::dppLeave(const char *why, bool restore, int how)
{
	if (!sweet_fb_dp.attached) {
		return;
	}
	int shown = sweet_fb_dp.front;
	if (sweet_fb_dp.pending >= 0) {
		for (unsigned ms = 0; ms < SWEET_FB_DPP_STUCK_MS && !hakios_scanout_latched(); ms++) {
			IOSleep(1);
		}
		if (hakios_scanout_latched()) {
			shown = sweet_fb_dp.pending;
		}
	}
	if (restore && shown >= 0) {
		uint64_t at = sweet_fb_dp.step * (uint64_t)shown;
		if (!starlte_gpu_present_from_scan(at, sweet_fb_dp.rowbytes, sweet_fb_dp.w, sweet_fb_dp.h)) {
			bool blend = sweet_fb_blend;
			sweet_fb_blend = false;
			(void)scaledCopy(sweet_fb_dp.kva + (uintptr_t)at, sweet_fb_dp.rowbytes, 0, 0, (int32_t)sweet_fb_dp.w,
			    (int32_t)sweet_fb_dp.h);
			sweet_fb_blend = blend;
		}
	}
	hakios_scanout_detach(why);
	sweet_fb_dp.attached = false;
	sweet_fb_dp.front = sweet_fb_dp.pending = -1;
	sweet_fb_dp.why = why;
	sweet_fb_dp.left++;
	if (how == SFDPP_LEAVE_ERROR) {
		sweet_fb_dp.err_failures++;
	}
	int gave_up = sfdpp_retry_on_leave(&sweet_fb_dp.retry, how);
	if (gave_up && how == SFDPP_LEAVE_ERROR) {
		sweet_fb_dp.why = "too many transient failures";
	}
	IOLog("A5XELTE FB dpp: back to the boot framebuffer (%s)%s\n", why,
	    sweet_fb_dp.retry.given_up ? "; given up until kern.hakios.sweetfb_dpp=1" : "");
}
#endif

/*
 * For the GPU copy test (bsd/dev/herolte_gpu.c): the 4 KiB physical pages
 * of the last full-screen iOS surface, its layout and kernel address. The
 * surface stays alive in the id table while iOS uses it; the test runs once.
 */
bool
sweet_fb_last_surface(uint64_t *pages, unsigned max_pages, unsigned *npages,
    uint32_t *offset, uint32_t *stride, uint32_t *width, uint32_t *height, uintptr_t *kva)
{
	uint32_t id = __atomic_load_n(&sweet_fb_last_surface_id, __ATOMIC_ACQUIRE);
	SweetSurface *s = id ? sweet_surface_copy(id) : NULL;
	if (s == NULL) {
		return false;
	}
	bool ok = s->memory != NULL && s->bytesPerElement == 4 && s->elementWidth == 1 &&
	    s->elementHeight == 1;
	unsigned n = ok ? (unsigned)((s->memory->getLength() + 0xfff) / 0x1000) : 0;
	if (ok && n <= max_pages) {
		for (unsigned i = 0; i < n; i++) {
			IOByteCount len = 0;
			addr64_t pa = s->memory->getPhysicalSegment((IOByteCount)i * 0x1000, &len,
			    kIOMemoryMapperNone);
			if (pa == 0) {
				ok = false;
				break;
			}
			pages[i] = pa & ~0xfffULL;
		}
	} else {
		ok = false;
	}
	if (ok) {
		*npages = n;
		*offset = s->offset;
		*stride = s->bytesPerRow;
		*width = s->width;
		*height = s->height;
		*kva = s->kernelAddress();
	}
	s->release();
	return ok && *kva != 0;
}
#endif

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
	char who[24];
	proc_selfname(who, sizeof(who));
	fOpenedAt = mach_absolute_time();
	fBackboardd = strcmp(who, "backboardd") == 0;
	fPid = proc_selfpid();
#endif
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
	if (fBackboardd && !fGone) {
		uint64_t lived = 0;
		fGone = true;
		absolutetime_to_nanoseconds(mach_absolute_time() - fOpenedAt, &lived);
		sweet_bl_backboardd_gone(fPid, lived);
	}
#endif
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t sweet_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;
	char fiName[SFI_NAME_BYTES];
	bool fiNamed = false;

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
		out[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kSweetFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_MAX];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		/* iOS 27.3 (24C69) moved the record's fields: sfr_normalise() gives swap() 27.2's shape for every build */
		uint32_t size = (uint32_t)args->structureInputSize;
		if (sfr_normalise(rec, sizeof(rec), (const uint8_t *)args->structureInput, size) == SFR_REBUILT) {
			size = SFR_SIZE_24B156;
		}
		if (size > sizeof(rec)) {
			size = sizeof(rec);
		}
		fFB->swap(rec, size);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBSupportedFrameInfo:
		/* in: the key's index; out: the number of keys, the mode (0: notifications), the name (64 bytes) */
		if (sfi_supported(sweet_fb_fi, args->scalarInputCount > 0 ? args->scalarInput[0] : 0, &out[0], &out[1],
		    fiName) != 0 && sweet_fb_fi != 0) {
			ret = kIOReturnBadArgument;
		}
		outCount = 2;
		fiNamed = sweet_fb_fi != 0;
		break;
	case kSweetFBChangeFrameInfo:
		/* in: 3 (the notification type) and the mask of the keys' indices */
		if (sweet_fb_fi != 0 && args->scalarInputCount >= 2) {
			fFIMask = sfi_mask(sweet_fb_fi, args->scalarInput[1]);
			IOLog("SWEET FB: frame info mask %#x (asked %#llx %#llx)\n", fFIMask, args->scalarInput[0],
			    args->scalarInput[1]);
		}
		break;
	case kSweetFBGetDotPitch:
		out[0] = SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3) {
			static uint32_t logged_notify;
			if (logged_notify++ < 40) {
				char who[32];
				proc_selfname(who, sizeof(who));
				IOLog("SWEET FB: %s sel 72 type %llu func %#llx refcon %#llx\n", who,
				    args->scalarInput[2], args->scalarInput[0], args->scalarInput[1]);
			}
		}
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			if (sweet_fb_cav) {
				uint64_t up = 0;
				absolutetime_to_nanoseconds(mach_absolute_time(), &up);
				sweet_fb_cav_power = off ? 0 : 1;
				IOLog("SWEET FB CAV: RequestPowerChange(%llu) at %llu ms: CA renders %s\n", args->scalarInput[0],
				    up / 1000000ULL, off ? "at most 10 Hz from now on (display off)" : "on vsync");
			}
#if defined(ARM64_BOARD_CONFIG_STARLTE) || defined(ARM64_BOARD_CONFIG_FRANKEL)
			int keep_on = 0;
			if (!off && fFirstOn == 0) {
				fFirstOn = mach_absolute_time();
			}
			if (off && PE_parse_boot_argn("a5fb_keep_on", &keep_on, sizeof(keep_on)) && keep_on) {
				/* backboardd's own off after it starts must not blank the phone; the user's lock (a Power
				 * press just before) and auto-lock (the display on for 30 s and more) do (hakios.sweetbl_policy.h) */
				uint64_t now_ns = 0, press_ns = 0, first_ns = 0;
				uint64_t press = __atomic_load_n(&sweet_hid_power_down_at, __ATOMIC_RELAXED);
				absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
				if (press != 0) {
					absolutetime_to_nanoseconds(press, &press_ns);
				}
				if (fFirstOn != 0) {
					absolutetime_to_nanoseconds(fFirstOn, &first_ns);
				}
				if (!sbl_off_allowed(now_ns, press_ns, first_ns)) {
					IOLog("A5XELTE FB: display-off request ignored (a5fb_keep_on: no Power press in 3 s, on %llu s)\n",
					    first_ns ? (now_ns - first_ns) / 1000000000ULL : 0);
					break;
				}
				IOLog("A5XELTE FB: display-off %s\n", press_ns && now_ns - press_ns <= SBL_OFF_PRESS_NS ?
				    "after Power press" : "after 30 s on (auto-lock)");
			}
#elif defined(ARM64_BOARD_CONFIG_A5XELTE)
			int keep_on = 0;
			if (off && PE_parse_boot_argn("a5fb_keep_on", &keep_on, sizeof(keep_on)) && keep_on) {
				/* backboardd also asks for off on its own (right after the
				 * first swap, idle); only a Power press just before is the
				 * user locking the phone (bsd/dev/a5xelte_keys.c). */
				uint64_t pressed = a5xelte_power_pressed_at, since_ns = UINT64_MAX;
				if (pressed) {
					absolutetime_to_nanoseconds(mach_absolute_time() - pressed, &since_ns);
				}
				if (since_ns > 3 * NSEC_PER_SEC) {
					IOLog("A5XELTE FB: display-off request ignored (a5fb_keep_on)\n");
					break;
				}
				IOLog("A5XELTE FB: display-off after Power press\n");
			}
#endif
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
				if (sweet_fb_nowait) {
					sfp_redraw(&fFB->fPres);
				}
#endif
			}
			IOLockUnlock(fFB->fLock);
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
#if defined(ARM64_BOARD_CONFIG_STARLTE)
			starlte_display_power_set(!off);        /* for the drivers that do less while it is off; the panel with panel_sleep=1 */
#elif defined(ARM64_BOARD_CONFIG_FRANKEL)
			(void)sweet_panel_power(!off);
#endif
		}
		break;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	case kSweetFBSwapWait:
		if (sweet_fb_dpp_want || sweet_fb_dp.tried) {
			/*
			 * sweetfb_dpp's evidence for a scan-out of the swap surfaces themselves (docs/ios27/PRESENT.md, stage B):
			 * what iOS 27's CoreAnimation asks SwapWait for. Answered at once, as before; the first 12 calls' scalars
			 * logged, the first compared with the swap ids of the SwapEnds.
			 */
			uint32_t last = __atomic_load_n(&sweet_fb_dp.last_swap, __ATOMIC_RELAXED);
			uint64_t a0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;
			sweet_fb_dp.sw_calls++;
			if (a0 == last) {
				sweet_fb_dp.sw_last++;
			} else if (a0 + 1 == last) {
				sweet_fb_dp.sw_before++;
			} else {
				sweet_fb_dp.sw_other++;
			}
			if (sweet_fb_dp.sw_logged < 12) {
				sweet_fb_dp.sw_logged++;
				IOLog("A5XELTE FB dpp: SwapWait %u scalars %#llx %#llx %#llx, the last SwapEnd's swap %u\n",
				    args->scalarInputCount, a0, args->scalarInputCount > 1 ? args->scalarInput[1] : 0ULL,
				    args->scalarInputCount > 2 ? args->scalarInput[2] : 0ULL, last);
			}
		}
		break;
#else
	case kSweetFBSwapWait:
#endif
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
		if (fiNamed) {
			memcpy(args->structureOutput, fiName,
			    args->structureOutputSize < SFI_NAME_BYTES ? args->structureOutputSize : SFI_NAME_BYTES);
		}
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* (sweetspeed&512) every call of the rarer selectors with its scalar inputs when they change (300 lines in all):
	 * to see which one carries brightness etc. on iOS 27 */
	if ((sweet_fb_sbx & 512) != 0 && selector != 3 && selector != 4 && selector != 5 && selector != 6 && selector < 128) {
		static uint64_t last[128][2];
		static unsigned left = 300;
		uint64_t a0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;
		uint64_t a1 = args->scalarInputCount > 1 ? args->scalarInput[1] : 0;
		if (left > 0 && (a0 != last[selector][0] || a1 != last[selector][1])) {
			char who[32];
			left--;
			last[selector][0] = a0;
			last[selector][1] = a1;
			proc_selfname(who, sizeof(who));
			IOLog("SWEET FB ARGS: %s sel %u n %u: %#llx %#llx %#llx %#llx struct %u\n", who, selector,
			    args->scalarInputCount, a0, a1, args->scalarInputCount > 2 ? args->scalarInput[2] : 0ULL,
			    args->scalarInputCount > 3 ? args->scalarInput[3] : 0ULL, args->structureInputSize);
		}
	}
#endif
	if (selector >= 64 || !(sweet_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			sweet_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* brightness by property (sweetspeed&512) (IOConnectSetCFProperties / IORegistryEntrySetCFProperties): every key logged
 * (first 64); a number under a key starting with "brightness" (0-1 or 0-255) goes to the panel. */
static IOReturn
sweet_fb_set_properties(const char *where, OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	static unsigned said;
	bool taken = false;
	char who[32] = "?";
	if ((sweet_fb_sbx & 512) == 0) {
		return kIOReturnUnsupported;    /* as IOService::setProperties */
	}
	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	OSCollectionIterator *keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	OSObject *next;
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol *key = OSDynamicCast(OSSymbol, next);
		if (key == NULL) {
			continue;
		}
		OSNumber *number = OSDynamicCast(OSNumber, dict->getObject(key));
		if (said < 64) {
			said++;
			if (number != NULL) {
				IOLog("SWEET FB: %s %s sets %s = %llu\n", who, where, key->getCStringNoCopy(), number->unsigned64BitValue());
			} else {
				IOLog("SWEET FB: %s %s sets %s (%s)\n", who, where, key->getCStringNoCopy(),
				    dict->getObject(key) ? dict->getObject(key)->getMetaClass()->getClassName() : "?");
			}
		}
		if (number != NULL && sweet_fb_is_brightness(key->getCStringNoCopy())) {
			uint64_t v = number->unsigned64BitValue();
			taken = hakios_panel_brightness(v <= 1 ? (int)(v * 255) : v > 255 ? 255 : (int)v) == 0;
		}
	}
	keys->release();
	return taken ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn
AppleCLCD::setProperties(OSObject *properties)
{
	return sweet_fb_set_properties("service", properties);
}

IOReturn
IOMobileFramebufferUserClient::setProperties(OSObject *properties)
{
	return sweet_fb_set_properties("client", properties);
}
#endif
#endif /* SWEET || A5XELTE */
#if defined(ARM64_BOARD_CONFIG_FRANKEL)
/* FRANKEL: the first present's time, defined under HEROLTE above for the S9 */
uint64_t sweet_fb_first_present;
/* the pointer layer's position (SweetHID's steering reads it; set by the STARLTE present path only) */
volatile int32_t sweet_fb_cur_x, sweet_fb_cur_y;
volatile uint32_t sweet_fb_cur_seq;
/* no property is taken on this board yet (the S9's go to its panel's brightness): as IOService::setProperties */
IOReturn
AppleCLCD::setProperties(OSObject *properties)
{
	(void)properties;
	return kIOReturnUnsupported;
}
IOReturn
IOMobileFramebufferUserClient::setProperties(OSObject *properties)
{
	(void)properties;
	return kIOReturnUnsupported;
}
#endif
