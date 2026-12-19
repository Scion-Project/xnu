/*
 * STARLTE (Galaxy S9) iOS 27 line: the Exynos 9810's video codec block, stage 2: H.264 decoded. bsd/dev/starlte_mfc.c
 * (stage 1) switches the block on and starts its firmware; with boot-arg mfc=4 or 5 it then hands the block to this
 * file. Off without them: mfc absent, or 1 to 3, and nothing here runs.
 *
 *   mfc=4  a self-test and nothing else: the 16.5 line's test stream (six frames of H.264 baseline, 176 x 144, x264 over
 *          ffmpeg's test pattern; drivers/media/mfc/hakios.exynos_mfc_test.h of scion-kernel) decoded twice and each
 *          frame's CRC compared with what ffmpeg decodes: once with the frames in the block's own memory window, once
 *          with the frames in XNU's memory (one piece each, below 4 GB), which is where a client's frames are. iOS is
 *          told of no decoder.
 *   mfc=5  4, and when both passes are right, /dev/hakios-mfc (drivers/media/mfc/hakios.mfc_dev.h): one client at a
 *          time, the decoder library in videocodecd (tools/ios27/video/mfc27.c). Also: the IOSurface service gives
 *          surfaces made with the property HakiosMFCFrame memory the block can address (SweetSurface.cpp).
 *
 * What is decoded here and what is not. The stream's parameter sets are read by hakios.mfc_stream.h before the block
 * sees a byte; only what that reader takes (8-bit 4:2:0 H.264 frames, no crop at the top or left, a session that fits
 * the window, frames that fit the allowance of XNU's memory) is opened. Everything else gets a verdict and stays in
 * iOS's software decoder. The session itself is hakios.mfc_session.h (host-tested: tools/mfc-session-test.sh): the
 * firmware's numbers are checked against the reader's, a frame the firmware flags or that follows an error is marked
 * damaged and never shown, and a block that answers what the protocol does not have is "dead": stopped, and not used
 * again this boot.
 *
 * Frames. The block writes decoded pictures straight into the client's IOSurfaces (nothing is copied), at their
 * physical addresses. The driver holds every surface the block has (sweet_mfc_frame) for as long as the block may
 * read or write it, whatever the client does; when the block is dead those holds are kept for good, because nothing
 * then says it has stopped writing. A frame's memory is ordinary cached RAM, unlike the window (mapped write-combined):
 * its cache lines are written back and dropped before the block gets it and dropped again after the block wrote it.
 *
 * Not here: the interrupt (answers are polled, a millisecond apart, by the thread that asked), HEVC (stage 3), any
 * clock rate or voltage (the block runs at what the boot chain left). The SysMMUs pass addresses through, as on the 16.5
 * line: what confines the block's writes is the firmware and the checks above, not page tables (docs/ios27/VIDEO.md).
 * Log lines start with "STARLTE MFC:".
 *
 * SPDX-License-Identifier: MIT-0
 */
#include <stdint.h>
#include <stdbool.h>
#include <kern/locks.h>
#include "hakios.mfc_session.h"
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/crc.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/hakios.starlte_mfc.h>
#include <sys/hakios.xnu.h>
#include "hakios.mfc_stream.h"
#include "hakios.mfc_session.h"
#include "hakios.mfc_dev.h"

#define RISC_ON                 0x0000
#define RISC2HOST_INT           0x003C
#define MFC_RESET               0x1070
#define SCRATCH_ALLOWED         (4u << 20)      /* for the firmware's scratch, before it has said its size */
#define HEADER_MAX              4096u           /* parameter sets: a few dozen bytes; a client's larger than this is refused */
#define FORMAT_420V             0x34323076u     /* '420v': 8-bit 4:2:0, two planes, video range */
#define FORMAT_420F             0x34323066u     /* '420f': the same, full range */


static LCK_GRP_DECLARE(mfc_grp, "starlte_mfc");
static LCK_MTX_DECLARE(mfc_lock, &mfc_grp);     /* everything below, and every register of the block after stage 1 */
static struct starlte_mfc_block B;
static struct mfc_session S;
static bool dead;                               /* the block is not understood: left alone until the next boot */
static bool opened;                             /* the device has its one client */
static struct sweet_mfc_frame slot_frame[MFC_SESSION_MAX_DPB];
static uint32_t slot_has;                       /* slots whose slot_frame is held */

static int mfc_say(const char *format, ...) __printflike(1, 2);

static int
mfc_say(const char *format, ...)
{
	char line[420];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	return printf("STARLTE MFC: %s", line);
}

/* ---- what the session reaches the block through ---- */

static uint32_t
io_rd(void *ctx __unused, uint32_t reg)
{
	return *(volatile uint32_t *)((uintptr_t)B.regs + reg);
}

static void
io_wr(void *ctx __unused, uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)((uintptr_t)B.regs + reg) = value;
	__builtin_arm_dsb(15);
}

static uint32_t
io_answer(void *ctx __unused, uint32_t ms, bool patient, uint32_t *error)
{
	uint64_t now, end;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
	for (uint32_t i = 0;; i++) {
		if (io_rd(NULL, RISC2HOST_INT) != 0) {
			uint32_t answer = io_rd(NULL, MFC_R_RISC2HOST_CMD) & 0x1FFFF;

			*error = io_rd(NULL, MFC_R_ERROR_CODE);
			io_wr(NULL, MFC_R_RISC2HOST_CMD, 0);
			io_wr(NULL, RISC2HOST_INT, 0);
			return answer;
		}
		clock_get_uptime(&now);
		if (now > end) {
			break;
		}
		if (i < (patient ? 10u : 100u)) {
			IODelay(200);
		} else {
			IOSleep(1);
		}
	}
	*error = io_rd(NULL, MFC_R_ERROR_CODE);
	return 0;
}

static bool
in_window(uint64_t at, uint64_t bytes)
{
	return at >= B.window_at && at <= B.window_at + B.window_bytes && bytes <= B.window_at + B.window_bytes - at;
}

static void
io_clear(void *ctx __unused, uint32_t at, uint32_t bytes)
{
	if (in_window(at, bytes)) {
		bzero(B.window + (at - B.window_at), bytes);
		__builtin_arm_dsb(15);
	}
}

static void
io_say(void *ctx __unused, const char *text)
{
	mfc_say("%s\n", text);
}

static const struct mfc_io io = { .ctx = NULL, .rd = io_rd, .wr = io_wr, .answer = io_answer, .clear = io_clear, .say = io_say };

/* the block answered what the protocol does not have, or nothing: its processor stopped, and nothing more this boot */
static void
block_dead(const char *when)
{
	if (!dead) {
		dead = true;
		io_wr(NULL, RISC_ON, 0);
		mfc_say("%s: THE BLOCK IS NOT UNDERSTOOD (state %d, ERROR_CODE %#x): its processor is stopped, video stays in software until "
		    "the next boot\n", when, S.state, io_rd(NULL, MFC_R_ERROR_CODE));
	}
}

/* `bytes` of stream at the start of the session's stream buffer, zeros after them for the firmware's reads ahead */
static uint8_t *
stream_at(void)
{
	return B.window + (S.cpb_at - B.window_at);
}

static void
stream_end(uint32_t bytes)
{
	bzero(stream_at() + bytes, MFC_STREAM_PAD);
	__builtin_arm_dsb(15);
}

/*
 * A frame in cached memory, before the block gets it and after the block wrote it: every line of it written back (the
 * zeros it was made of, anything a client wrote) and dropped from the caches, so that the block's bytes are what is read
 * next. By address through the kernel's mapping: the caches are indexed by physical address past the first level, and
 * the operation reaches the other cores.
 */
static void
frame_uncache(const uint8_t *memory, uint32_t bytes)
{
	uintptr_t line = 4u << ((__builtin_arm_rsr64("CTR_EL0") >> 16) & 0xf);
	uintptr_t end = (uintptr_t)memory + bytes;

	for (uintptr_t at = (uintptr_t)memory & ~(line - 1); at < end; at += line) {
		__asm__ volatile ("dc civac, %0" : : "r" (at) : "memory");
	}
	__builtin_arm_dsb(15);
}

/* ---- 4: the self-test ---- */

static const uint8_t test_stream[] = {
#include "hakios.exynos_mfc_test.h"
};
/* where its six access units start, and each frame's CRC as ffmpeg decodes it (tags 100 to 105) */
static const uint32_t test_units[] = { 0, 2629, 3245, 4002, 4640, 5258, sizeof(test_stream) };
static const uint32_t test_crc[6] = { 0xd1ffb670, 0xc0a84809, 0x4c045182, 0xbbd7939f, 0x82230b84, 0xcd52fb70 };

#define TEST_FRAMES     (MFC_SESSION_MAX_DPB + 2)

struct test_frame {
	uint8_t *memory;        /* plane 0, then plane 1 at `second` */
	uint32_t y, uv, second, bytes;
	void *handle;           /* XNU's memory: to give back */
	int slot;
};

/* CRC-32 over the shown luma rows, then the shown chroma rows */
static uint32_t
frame_crc(const struct test_frame *f)
{
	uint32_t crc = 0;

	for (uint32_t i = 0; i < S.crop_h; i++) {
		crc = crc32(crc, f->memory + (uint64_t)(i + S.crop_y) * S.stride + S.crop_x, S.crop_w);
	}
	for (uint32_t i = 0; i < S.crop_h / 2; i++) {
		crc = crc32(crc, f->memory + f->second + (uint64_t)(i + S.crop_y / 2) * S.stride + (S.crop_x & ~1u), S.crop_w);
	}
	return crc;
}

/* the parameter sets at the start of the test stream: the bytes before the first unit that is neither SPS nor PPS */
static uint32_t
test_header_bytes(void)
{
	for (uint32_t i = 0; i + 4 < test_units[1]; i++) {
		if (test_stream[i] == 0 && test_stream[i + 1] == 0 && test_stream[i + 2] == 1) {
			uint32_t type = test_stream[i + 3] & 0x1f;

			if (type != 7 && type != 8) {
				return i > 0 && test_stream[i - 1] == 0 ? i - 1 : i;
			}
		}
	}
	return 0;
}

static bool
self_test(bool xnus)
{
	const char *where = xnus ? "frames in XNU's memory" : "frames in the window";
	struct test_frame *frames;
	struct mfc_stream_info probe = { 0 };
	struct mfc_frame_result r;
	uint32_t header = test_header_bytes(), nframes = 0, shown = 0, right = 0, below = 0, each;
	uint64_t begun, ended, ns, next;
	int e;

	if (header == 0 || mfc_stream_probe(MFC_STREAM_H264, test_stream, header, &probe) != 0 ||
	    mfc_stream_verdict_zc(&probe, B.sessions_bytes, SCRATCH_ALLOWED) != MFC_TAKE) {
		mfc_say("4: the test stream's own header is not taken (%u bytes): a build error\n", header);
		return false;
	}
	frames = kalloc_data(TEST_FRAMES * sizeof(*frames), Z_WAITOK | Z_ZERO);
	if (frames == NULL) {
		return false;
	}
	e = mfc_session_open(&S, &io, MFC_STREAM_H264, B.sessions, B.sessions_bytes, mfc_stream_buffer_bytes(&probe));
	if (e == 0) {
		memcpy(stream_at(), test_stream, header);
		stream_end(header);
		e = mfc_session_header(&S, &io, header, &probe);
	}
	if (e == 0) {
		e = mfc_session_buffers(&S, &io);
	}
	if (e != 0) {
		mfc_say("4 (%s): the instance, the header and the buffers: errno %d, ERROR_CODE %#x\n", where, e, io_rd(NULL, MFC_R_ERROR_CODE));
		goto out;
	}
	mfc_say("4 (%s): instance %u: %ux%u shown of %ux%u, %u bytes a row, planes of %u and %u bytes, %u slots; the session has "
	    "%#x-%#x of the window\n", where, S.inst, S.crop_w, S.crop_h, S.width, S.height, S.stride, S.plane0, S.plane1, S.slots, S.base,
	    S.codec_at + S.codec_bytes);
	/* the frames: two more than the block may hold */
	each = (uint32_t)(round_page(S.plane0) + round_page(S.plane1));
	next = round_page((uint64_t)S.codec_at + S.codec_bytes);
	for (nframes = 0; nframes < S.slots + 2 && nframes < TEST_FRAMES; nframes++) {
		struct test_frame *f = &frames[nframes];
		uint64_t at = 0;

		f->slot = -1;
		f->bytes = each;
		f->second = (uint32_t)round_page(S.plane0);
		if (xnus) {
			f->handle = sweet_mfc_test_memory(each, &f->memory, &at);
			if (f->handle == NULL) {
				mfc_say("4 (%s): no piece of %u bytes below 4 GB for frame %u (the VM gives memory below 4 GB on this "
				    "phone only with lowmem=1 on the line)\n", where, each, nframes);
				e = ENOMEM;
				goto out;
			}
			below += at < B.window_at;
		} else {
			if (!in_window(next, each) || next + each > S.end) {
				mfc_say("4 (%s): the window has no room for frame %u\n", where, nframes);
				e = ENOMEM;
				goto out;
			}
			at = next;
			next += each;
			f->memory = B.window + (at - B.window_at);
		}
		f->y = (uint32_t)at;
		f->uv = (uint32_t)at + f->second;
	}
	if (xnus) {
		mfc_say("4 (%s): %u frames of %u bytes, the first at %#x, %u of them below the firmware's own address %#llx\n", where, nframes,
		    each, frames[0].y, below, B.window_at);
	}
	clock_get_uptime(&begun);
	for (uint32_t unit = 0; unit < 6 + 8 && e == 0; unit++) {
		bool drain = unit >= 6;
		uint32_t offset = drain ? 0 : unit == 0 ? header : test_units[unit], bytes = drain ? 0 : test_units[unit + 1] - offset;
		struct test_frame *f = NULL;

		for (uint32_t i = 0; i < nframes && f == NULL; i++) {
			if (frames[i].slot < 0 || !((S.used | S.pending) & (1u << frames[i].slot))) {
				f = &frames[i];
			}
		}
		if (f == NULL) {
			e = ENOSPC;
			break;
		}
		f->slot = -1;
		if (!drain) {
			memcpy(stream_at(), test_stream + offset, bytes);
			stream_end(bytes);
		}
		if (xnus) {
			frame_uncache(f->memory, f->bytes);
		}
		e = mfc_session_frame(&S, &io, bytes, 100 + unit, drain ? MFC_FRAME_LAST : unit == 0 ? MFC_FRAME_SYNC : 0, f->y, f->uv, &r);
		if (e != 0) {
			mfc_say("4 (%s): unit %u: errno %d, ERROR_CODE %#x\n", where, unit, e, r.error_code);
			break;
		}
		for (uint32_t i = 0; i < nframes; i++) {
			if (frames[i].slot == r.slot) {
				frames[i].slot = -1;    /* a frame that had this slot before: the block let go of it */
			}
		}
		f->slot = r.slot;
		if (xnus) {
			frame_uncache(f->memory, f->bytes);
		}
		if (r.shown) {
			const struct test_frame *out = NULL;
			uint32_t crc = 0, expected = r.shown_tag >= 100 && r.shown_tag < 106 ? test_crc[r.shown_tag - 100] : 0;

			for (uint32_t i = 0; i < nframes; i++) {
				if (r.shown_slot >= 0 && frames[i].slot == r.shown_slot) {
					out = &frames[i];
				}
			}
			if (out != NULL && !r.shown_damaged) {
				crc = frame_crc(out);
				right += crc == expected;
			}
			shown++;
			mfc_say("4 (%s): frame tag %u%s: CRC %#x, %s\n", where, r.shown_tag, drain ? " (drained)" : "", crc,
			    out == NULL ? "FROM NO FRAME OF OURS" : r.shown_damaged ? "MARKED DAMAGED" : crc == expected ? "right" : "WRONG");
		}
		if (r.finished) {
			break;
		}
	}
	clock_get_uptime(&ended);
	absolutetime_to_nanoseconds(ended - begun, &ns);
	mfc_say("4 (%s): %u frames shown, %u with the right CRC, of 6, in %llu us (errno %d; %u errors, %u odd answers)\n", where, shown,
	    right, ns / 1000, e, S.n_errors, S.n_odd);
out:
	if (mfc_session_close(&S, &io) != 0 || mfc_session_dead(&S)) {
		block_dead("4");
	}
	/* XNU's memory goes back only when the block has let go of it for certain */
	for (uint32_t i = 0; i < nframes && !dead; i++) {
		if (frames[i].handle != NULL) {
			sweet_mfc_test_memory_free(frames[i].handle);
		}
	}
	kfree_data(frames, TEST_FRAMES * sizeof(*frames));
	bzero(&S, sizeof(S));
	return !dead && e == 0 && right == 6 && shown == 6;
}

/* ---- 5: the device ---- */

/* the session over: closed, and every frame let go; or, when the block will not close it, the frames kept for good */
static void
session_end(const char *when)
{
	if (S.state != MFC_S_CLOSED && (mfc_session_close(&S, &io) != 0 || mfc_session_dead(&S))) {
		block_dead(when);
	}
	for (uint32_t i = 0; i < MFC_SESSION_MAX_DPB; i++) {
		if ((slot_has & (1u << i)) && !dead) {
			sweet_mfc_frame_done(slot_frame[i].hold);
		}
	}
	slot_has = 0;
	bzero(&S, sizeof(S));
}

/* would the surface do as a frame of the open session? HAKIOS_MFC_WHY_*; held in *f when it would */
static uint32_t
frame_for_session(uint32_t surface, struct sweet_mfc_frame *f)
{
	int e = sweet_mfc_frame(surface, f);

	if (e != 0) {
		return e == ENOENT ? HAKIOS_MFC_WHY_ABSENT : e == ENOMEM ? HAKIOS_MFC_WHY_MEMORY : HAKIOS_MFC_WHY_KIND;
	}
	if (f->format != FORMAT_420V && f->format != FORMAT_420F) {
		sweet_mfc_frame_done(f->hold);
		return HAKIOS_MFC_WHY_KIND;
	}
	if (f->y_stride != S.stride || f->uv_stride != S.stride || f->y_room < S.plane0 || f->uv_room < S.plane1 || (f->y & 0xff) != 0 ||
	    (f->uv & 0xff) != 0 || f->width < S.crop_w || f->height < S.crop_h) {
		sweet_mfc_frame_done(f->hold);
		return HAKIOS_MFC_WHY_SHAPE;
	}
	return HAKIOS_MFC_WHY_OK;
}

static int
dev_session_open(struct hakios_mfc27_open *o)
{
	struct mfc_stream_info probe = { 0 };
	uint8_t *header;
	int e;

	if (o->abi != HAKIOS_MFC_ABI || o->codec != MFC_STREAM_H264 || o->header_bytes == 0 || o->header_bytes > HEADER_MAX) {
		return EINVAL;
	}
	if (S.state != MFC_S_CLOSED) {
		return EBUSY;
	}
	header = kalloc_data(HEADER_MAX, Z_WAITOK);
	if (header == NULL) {
		return ENOMEM;
	}
	e = copyin((user_addr_t)o->header, header, o->header_bytes);
	if (e == 0 && mfc_stream_probe(MFC_STREAM_H264, header, o->header_bytes, &probe) != 0) {
		e = EINVAL;
	}
	if (e != 0) {
		kfree_data(header, HEADER_MAX);
		return e;
	}
	o->verdict = mfc_stream_verdict_zc(&probe, B.sessions_bytes, SCRATCH_ALLOWED);
	if (o->verdict != MFC_TAKE) {
		mfc_say("5: %ux%u, profile %u, level %u: %s\n", probe.shown_width, probe.shown_height, probe.profile, probe.level,
		    mfc_verdict_name((enum mfc_verdict)o->verdict));
		kfree_data(header, HEADER_MAX);
		return 0;               /* no session: the verdict says why, and the client leaves the stream to software */
	}
	e = mfc_session_open(&S, &io, MFC_STREAM_H264, B.sessions, B.sessions_bytes, mfc_stream_buffer_bytes(&probe));
	if (e == 0) {
		/*
		 * A client's session shows each picture at the call that decoded it (decoding order), as a VideoToolbox decoder
		 * is to: nothing is held back, so "finish the delayed frames" in mid-stream (AVPlayer's, after a film's first
		 * picture) needs no drain, which would end the firmware's instance. The self-test keeps the firmware's order.
		 */
		e = mfc_session_decode_order(&S);
	}
	if (e == 0) {
		memcpy(stream_at(), header, o->header_bytes);
		stream_end(o->header_bytes);
		e = mfc_session_header(&S, &io, o->header_bytes, &probe);
	}
	if (e == 0) {
		e = mfc_session_buffers(&S, &io);
	}
	kfree_data(header, HEADER_MAX);
	if (e != 0) {
		mfc_say("5: %ux%u, profile %u, level %u: taken by the reader, but the session did not start (errno %d, ERROR_CODE %#x)\n",
		    probe.shown_width, probe.shown_height, probe.profile, probe.level, e, io_rd(NULL, MFC_R_ERROR_CODE));
		session_end("5 (open)");
		return dead ? EIO : e;
	}
	o->width = S.crop_w;
	o->height = S.crop_h;
	o->stride = S.stride;
	o->rows = S.rows;
	o->plane0 = S.plane0;
	o->plane1 = S.plane1;
	o->slots = S.slots;
	o->stream_room = mfc_session_stream_room(&S);
	mfc_say("5: a session: %ux%u, profile %u, level %u, %u slots, frames of %u bytes a row and %u + %u bytes; %u KB of the window\n",
	    S.crop_w, S.crop_h, probe.profile, probe.level, S.slots, S.stride, S.plane0, S.plane1, (S.codec_at + S.codec_bytes - S.base) >> 10);
	return 0;
}

static int
dev_decode(struct hakios_mfc27_decode *d)
{
	bool drain = (d->flags & HAKIOS_MFC_DRAIN) != 0;
	struct sweet_mfc_frame f;
	struct mfc_frame_result r;
	int e;

	d->slot = d->shown_slot = -1;
	d->shown = d->shown_tag = d->shown_damaged = d->finished = d->error_code = 0;
	d->held = S.used | S.pending;
	if (S.state != MFC_S_RUNNING) {
		return ENXIO;
	}
	if ((d->flags & ~(HAKIOS_MFC_SYNC | HAKIOS_MFC_DRAIN)) != 0 || (drain && d->bytes != 0) || (!drain && d->bytes == 0)) {
		return EINVAL;
	}
	if (frame_for_session(d->surface, &f) != HAKIOS_MFC_WHY_OK) {
		return ENXIO;
	}
	/* an access unit too large is not copied in: the session answers EFBIG for it and marks what follows */
	if (!drain && d->bytes <= mfc_session_stream_room(&S)) {
		e = copyin((user_addr_t)d->stream, stream_at(), d->bytes);
		if (e != 0) {
			sweet_mfc_frame_done(f.hold);
			return e;
		}
		stream_end(d->bytes);
	}
	frame_uncache(f.memory, f.bytes);
	e = mfc_session_frame(&S, &io, d->bytes, d->tag, (drain ? MFC_FRAME_LAST : 0) | ((d->flags & HAKIOS_MFC_SYNC) ? MFC_FRAME_SYNC : 0),
	    (uint32_t)f.y, (uint32_t)f.uv, &r);
	d->error_code = r.error_code;
	d->held = r.held;
	if (mfc_session_dead(&S)) {
		block_dead("5 (a frame)");      /* the surface stays held: the block may have it */
		return EIO;
	}
	if (r.slot < 0) {
		sweet_mfc_frame_done(f.hold);   /* not taken: the client's again */
		return e != 0 ? e : EIO;
	}
	if (!drain) {
		/* the block may have written a picture into it: nobody's cache has it, and its readers make their copies again */
		frame_uncache(f.memory, f.bytes);
		if (e == 0) {
			sweet_mfc_frame_written(f.hold);
		}
	}
	/* the block has the frame under r.slot (a slot it had let go of: what was held there is the client's again) */
	if (slot_has & (1u << r.slot)) {
		sweet_mfc_frame_done(slot_frame[r.slot].hold);
	}
	slot_frame[r.slot] = f;
	slot_has |= 1u << r.slot;
	/* and after a call that went well, so is what is held under every slot the block no longer has; else all is kept until the close */
	for (uint32_t i = 0; e == 0 && i < MFC_SESSION_MAX_DPB; i++) {
		if ((slot_has & (1u << i)) && !(r.held & (1u << i))) {
			sweet_mfc_frame_done(slot_frame[i].hold);
			slot_has &= ~(1u << i);
		}
	}
	d->slot = r.slot;
	d->finished = r.finished;
	if (r.shown) {
		d->shown = 1;
		d->shown_slot = r.shown_slot;
		d->shown_tag = r.shown_tag;
		d->shown_damaged = r.shown_damaged;
	}
	return e;
}

static int
dev_open(dev_t dev __unused, int flags __unused, int devtype __unused, proc_t p __unused)
{
	char name[32] = "";
	int e = 0;

	/* the decoder library's host and the test tool; not a lock on the door (a name is anyone's to take), a guard against chance */
	proc_selfname(name, sizeof(name));
	if (strncmp(name, "videocodecd", sizeof(name)) != 0 && strncmp(name, "mfc27test", sizeof(name)) != 0) {
		return EPERM;
	}
	lck_mtx_lock(&mfc_lock);
	if (dead) {
		e = ENXIO;
	} else if (opened) {
		e = EBUSY;
	} else {
		opened = true;
	}
	lck_mtx_unlock(&mfc_lock);
	return e;
}

static int
dev_close(dev_t dev __unused, int flags __unused, int devtype __unused, proc_t p __unused)
{
	lck_mtx_lock(&mfc_lock);
	if (S.state != MFC_S_CLOSED) {
		mfc_say("5: the session ends: %u access units in, %u frames out, %u of them damaged and dropped, %u errors\n", S.n_in, S.n_out,
		    S.n_damaged, S.n_errors);
	}
	session_end("5 (close)");
	opened = false;
	lck_mtx_unlock(&mfc_lock);
	return 0;
}

static int
dev_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int flag __unused, proc_t p __unused)
{
	int e;

	lck_mtx_lock(&mfc_lock);
	if (dead) {
		e = EIO;
	} else if (cmd == HAKIOS_MFC27_OPEN) {
		e = dev_session_open((struct hakios_mfc27_open *)(void *)data);
	} else if (cmd == HAKIOS_MFC27_CHECK) {
		struct hakios_mfc27_check *c = (struct hakios_mfc27_check *)(void *)data;
		struct sweet_mfc_frame f;

		if (S.state != MFC_S_RUNNING) {
			e = ENXIO;
		} else {
			c->why = frame_for_session(c->surface, &f);
			if (c->why == HAKIOS_MFC_WHY_OK) {
				sweet_mfc_frame_done(f.hold);
			}
			e = 0;
		}
	} else if (cmd == HAKIOS_MFC27_DECODE) {
		e = dev_decode((struct hakios_mfc27_decode *)(void *)data);
	} else if (cmd == HAKIOS_MFC27_CLOSE) {
		session_end("5 (the client's close)");
		e = dead ? EIO : 0;
	} else {
		e = ENOTTY;
	}
	lck_mtx_unlock(&mfc_lock);
	return e;
}

static const struct cdevsw mfc_cdevsw = {
	.d_open       = dev_open,
	.d_close      = dev_close,
	.d_read       = eno_rdwrt,
	.d_write      = eno_rdwrt,
	.d_ioctl      = dev_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

/* called once by stage 1's thread when the firmware runs and mfc is 4 or 5 */
void
starlte_mfc_decoder(const struct starlte_mfc_block *block, uint32_t steps)
{
	bool window, xnus;
	int major;

	B = *block;
	lck_mtx_lock(&mfc_lock);
	window = self_test(false);
	xnus = window && self_test(true);
	lck_mtx_unlock(&mfc_lock);
	if (!window) {
		mfc_say("4: NOT what ffmpeg decodes: nothing is offered to iOS\n");
		return;
	}
	if (!xnus) {
		mfc_say("4: right with the frames in the window, NOT with them in XNU's memory: a client's frames are there, so nothing is "
		    "offered to iOS\n");
		return;
	}
	mfc_say("4: the self-test passed both ways\n");
	if (steps < 5) {
		return;
	}
	major = cdevsw_add(-1, &mfc_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mfc") == NULL) {
		mfc_say("5: /dev/hakios-mfc could not be made\n");
		return;
	}
	mfc_say("5: /dev/hakios-mfc is there (H.264, 8-bit 4:2:0 frames; anything else is left to software)\n");
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */

/* The frames' pool (hakios.mfc_session.h), for the surfaces' driver (iokit/Kernel/arm/SweetSurface.cpp), under its lock. */
static struct mfc_pool mfc_frames_pool;

uint32_t
starlte_mfc_pool_piece(uint32_t *pieces)
{
	*pieces = MFC_POOL_PIECES;
	return MFC_POOL_PIECE;
}

void
starlte_mfc_pool_set(uint32_t pieces)
{
	mfc_pool_set(&mfc_frames_pool, pieces);
}

int
starlte_mfc_pool_take(uint32_t bytes)
{
	return mfc_pool_take(&mfc_frames_pool, bytes);
}

int
starlte_mfc_pool_give(uint32_t piece, int still_mapped)
{
	return mfc_pool_give(&mfc_frames_pool, piece, still_mapped != 0);
}

uint32_t
starlte_mfc_pool_free(void)
{
	return mfc_pool_free(&mfc_frames_pool);
}
