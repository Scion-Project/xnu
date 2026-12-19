/*
 * The framebuffer, iokit/Kernel/arm/SweetFramebuffer.cpp: what the C drivers and the other IOKit classes use of it, and
 * the words its sysctls keep (bsd/dev/starlte_gpu.c holds those sysctls). Declarations only.
 */
#ifndef _SYS_HAKIOS_SWEET_FB_H_
#define _SYS_HAKIOS_SWEET_FB_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

/* the event ring (boot-arg sweetfb_trace, kern.hakios.sweetfb_trace_go): the letters are listed above the ring */
void sweet_fb_trace_event(char what, uint32_t arg);
bool sweet_fb_trace_active(void);               /* whether the ring takes events now */
void sweet_fb_trace_go(uint32_t s);             /* start the ring now, print it s seconds later (0: stop) */

extern unsigned long long sweet_fb_frames_shown;        /* every frame presented since boot (one thread counts) */
extern uint64_t sweet_fb_first_present;         /* mach_absolute_time() of the first swap that put pixels on the panel, 0 before */
extern uint64_t sweet_fb_hold_until;            /* no CPU copies to the panel before this mach time (the GPUs' tests) */

/* where the pointer layer was last drawn (its unclipped origin, logical), and a count of the frames that drew it: read
 * by the touch driver's steering (iokit/Kernel/arm/hid/SweetHID.cpp) */
extern volatile int32_t sweet_fb_cur_x, sweet_fb_cur_y;
extern volatile uint32_t sweet_fb_cur_seq;

/* For the GPU copy test (bsd/dev/herolte_gpu.c): the 4 KiB physical pages of the last full-screen iOS surface, its layout
 * and kernel address. false: no such surface, or more pages than max_pages. */
bool sweet_fb_last_surface(uint64_t *pages, unsigned max_pages, unsigned *npages,
    uint32_t *offset, uint32_t *stride, uint32_t *width, uint32_t *height, uintptr_t *kva);

/* The memory the panel shows now, for a screenshot (the USB console's "shot", scion-kernel drivers/usb/hakios.dwc3.c). */
int hakios_fb_scanned(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes, unsigned *index);

/* kern.hakios.sweetfb_dpp, sweetfb_hold and sweetfb_lock (STARLTE; defined beside their sysctls in bsd/dev/starlte_gpu.c) */
extern uint32_t sweet_fb_dpp_want;              /* 1: the present by the DPP asked for */
extern uint32_t sweet_fb_dpp_rearm;             /* one more for every write of 1 */
extern uint32_t sweet_fb_hold_us;               /* a swap waits at most this long for the tick to take the frame before it */
extern uint64_t sweet_fb_hold_n, sweet_fb_hold_timeouts, sweet_fb_hold_ns, sweet_fb_hold_max_ns;
extern uint32_t sweet_fb_lock_us;               /* the tick this long after the DECON takes a flip (0: a free 60 Hz grid) */

__END_DECLS

#endif /* _SYS_HAKIOS_SWEET_FB_H_ */
