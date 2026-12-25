/*
 * bsd/dev/hakios.mfc_enc.h: /dev/hakios-enc, the video codec block as an H.264 encoder. Part of starlte_mfc_dec.c, which
 * includes it: the same block, lock and memory window. The session itself is hakios.mfc_encode.h's; here are the device, the
 * copies in and out, and the memory: the encoder has the tail of the sessions' part of the window while its session is open,
 * and a decode session begun meanwhile has what is left (sessions_left()). Not made with mfc_enc=0 on the boot line.
 *
 * From danstronics' tree (https://github.com/danstronics/ios27-s9plus-exynos, 25 December 2026).
 */
#include "hakios.mfc_encode.h"
#include "hakios.mfc_enc_dev.h"

static struct mfc_encode E;
static struct {
	bool opened;                    /* the device has its one client */
	uint32_t tail;                  /* bytes at the end of the sessions' memory that are the encoder's */
	uint64_t pictures, bytes, ns;   /* of the session, for the log */
} enc;

static uint32_t
sessions_left(void)
{
	return B.sessions_bytes - enc.tail;
}

static uint8_t *
enc_at(uint32_t at)
{
	return B.window + (at - B.window_at);
}

/* an error of the session's: the client's errno, and the block given up when it is not understood */
static int
enc_error(int e, const char *what)
{
	mfc_say("encoder: %s: errno %d, ERROR_CODE %#x\n", what, e, E.error_code);
	if (E.state == MFC_S_DEAD) {
		block_dead("encoder");
	}
	return e;
}

static void
enc_end(void)
{
	if (E.state == MFC_S_RUNNING) {
		if (dead) {
			E.state = MFC_S_DEAD;   /* a decode session's error stopped the block: nobody answers a close */
		} else if (mfc_encode_close(&E, &io) != 0) {
			(void)enc_error(EIO, "the close");
		}
		mfc_say("encoder: the session ends: %llu pictures, %llu bytes, %llu us each in the block\n", enc.pictures, enc.bytes,
		    enc.pictures != 0 ? enc.ns / enc.pictures / 1000 : 0);
	}
	if (!dead) {
		enc.tail = 0;                   /* (what a dead block was given stays its own) */
	}
}

static int
enc_session(struct hakios_enc_open *o)
{
	const struct mfc_encode_parameters p = { .width = o->width, .height = o->height, .fps = o->fps, .bitrate = o->bitrate, .gop = o->gop,
		.profile = o->profile, .level = o->level, .signal = o->signal };
	uint32_t bytes, base;
	int e;

	o->header_bytes = 0;
	if (E.state != MFC_S_CLOSED) {
		return EBUSY;
	}
	if (!mfc_encode_takes(&p)) {
		return EINVAL;
	}
	bytes = mfc_encode_bytes(&p);
	if (bytes > B.sessions_bytes) {
		return ENOMEM;
	}
	base = B.sessions + B.sessions_bytes - bytes;
	if (S.state != MFC_S_CLOSED && (uint64_t)S.codec_at + S.codec_bytes > base) {
		return EBUSY;                   /* a film being played has the memory */
	}
	enc.tail = bytes;
	enc.pictures = enc.bytes = enc.ns = 0;
	if ((e = mfc_encode_open(&E, &io, &p, base, bytes)) != 0) {
		e = enc_error(e, "no session");
		enc_end();
		return e;
	}
	mfc_say("encoder: %ux%u at %u, %u bits a second, profile %u: instance %u, a header of %u bytes, %u reference pictures, %u bytes of scratch; "
	    "%u KB of the window\n", p.width, p.height, p.fps, p.bitrate, p.profile, E.inst, E.header_bytes, E.dpbs, E.scratch, bytes >> 10);
	if ((e = copyout(enc_at(E.stream_at), (user_addr_t)o->header, E.header_bytes)) != 0) {
		enc_end();
		return e;
	}
	o->header_bytes = E.header_bytes;
	return 0;
}

static int
enc_plane(user_addr_t from, uint32_t from_stride, uint32_t to, uint32_t rows)
{
	int e = 0;

	if (from_stride < E.width) {
		return EINVAL;
	}
	if (from_stride == E.stride) {
		return copyin(from, enc_at(to), (vm_size_t)E.stride * (rows - 1) + E.width);
	}
	for (uint32_t i = 0; i < rows && e == 0; i++) {
		e = copyin(from + (uint64_t)i * from_stride, enc_at(to + i * E.stride), E.width);
	}
	return e;
}

static int
enc_picture(struct hakios_enc_frame *f)
{
	struct mfc_encode_result r;
	uint64_t begun, copied, done, ns;
	int e;

	f->bytes = f->type = f->us_copy = f->us_block = 0;
	if (E.state != MFC_S_RUNNING) {
		return ENXIO;
	}
	clock_get_uptime(&begun);
	if ((e = enc_plane((user_addr_t)f->y, f->y_stride, E.y_at, E.height)) != 0 ||
	    (e = enc_plane((user_addr_t)f->uv, f->uv_stride, E.uv_at, E.height / 2)) != 0) {
		return e;
	}
	__builtin_arm_dsb(15);
	clock_get_uptime(&copied);
	if ((e = mfc_encode_picture(&E, &io, f->force_idr != 0, f->bitrate, &r)) != 0) {
		return enc_error(e, "a picture");
	}
	clock_get_uptime(&done);
	absolutetime_to_nanoseconds(copied - begun, &ns);
	f->us_copy = (uint32_t)(ns / NSEC_PER_USEC);
	absolutetime_to_nanoseconds(done - copied, &ns);
	f->us_block = (uint32_t)(ns / NSEC_PER_USEC);
	enc.ns += ns;
	enc.pictures++;
	enc.bytes += r.bytes;
	if (r.bytes > f->room) {
		return EFBIG;
	}
	if (r.bytes != 0 && (e = copyout(enc_at(E.stream_at), (user_addr_t)f->out, r.bytes)) != 0) {
		return e;
	}
	f->bytes = r.bytes;
	f->type = r.type;
	return 0;
}

static int
encdev_open(dev_t dev __unused, int flags __unused, int devtype __unused, proc_t p __unused)
{
	char name[32] = "";
	int e;

	/* the camera's daemon, where the encoder is registered; as /dev/hakios-mfc's: a guard against chance */
	proc_selfname(name, sizeof(name));
	if (strncmp(name, "cameracaptured", sizeof(name)) != 0) {
		return EPERM;
	}
	lck_mtx_lock(&mfc_lock);
	if (dead) {
		e = ENXIO;
	} else if (enc.opened) {
		e = EBUSY;
	} else if ((e = block_ready()) == 0) {
		enc.opened = true;
	}
	lck_mtx_unlock(&mfc_lock);
	return e;
}

static int
encdev_close(dev_t dev __unused, int flags __unused, int devtype __unused, proc_t p __unused)
{
	lck_mtx_lock(&mfc_lock);
	enc_end();
	enc.opened = false;
	lck_mtx_unlock(&mfc_lock);
	return 0;
}

static int
encdev_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int flag __unused, proc_t p __unused)
{
	int e = 0;

	lck_mtx_lock(&mfc_lock);
	if (dead) {
		e = EIO;
	} else if (cmd == HAKIOS_ENC_OPEN) {
		e = enc_session((struct hakios_enc_open *)(void *)data);
	} else if (cmd == HAKIOS_ENC_FRAME) {
		e = enc_picture((struct hakios_enc_frame *)(void *)data);
	} else if (cmd == HAKIOS_ENC_CLOSE) {
		enc_end();
		e = dead ? EIO : 0;
	} else {
		e = ENOTTY;
	}
	lck_mtx_unlock(&mfc_lock);
	return e;
}

static const struct cdevsw enc_cdevsw = {
	.d_open       = encdev_open,
	.d_close      = encdev_close,
	.d_read       = eno_rdwrt,
	.d_write      = eno_rdwrt,
	.d_ioctl      = encdev_ioctl,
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

/* at boot, beside /dev/hakios-mfc */
static void
enc_device(void)
{
	uint32_t on = 1;
	int major;

	PE_parse_boot_argn("mfc_enc", &on, sizeof(on));
	if (on == 0) {
		return;
	}
	major = cdevsw_add(-1, &enc_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-enc") == NULL) {
		mfc_say("/dev/hakios-enc could not be made: films are encoded in software\n");
	}
}
