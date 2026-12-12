/*
 * The persistent console log ("herolog") of the UFS root (S7 HEROLTE and S9 STARLTE), and the way back to the loader:
 * every 10 s the console ring (bsd/dev/a5xelte_emmc.c) is copied to the end of the root partition through the UFS
 * driver (bsd/dev/herolte_ufs.c); on sweetreboot=, a launchd crash (kern_exit.c) or the USB console's "return" the
 * log is flushed at once, the sweetdumpfile= file is printed first, and the phone resets into recovery
 * (bsd/dev/starlte_reboot.c).
 *
 * Contract: <sys/hakios.herolte_ufs.h> for herolte_log_flush_now() and starlte_return_to_recovery(), from thread
 * context; herolte_ufs_priv.h towards the UFS driver, whose lock is held for every write; starlte_reboot_priv.h towards
 * the resets, which read herolte_log_is_started() and call starlte_dump_file().
 * (Split out of bsd/dev/herolte_ufs.c.)
 */
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/fcntl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <sys/hakios.a5xelte_emmc.h>
#include <sys/hakios.herolte_ufs.h>
#include <sys/hakios.sweet_sample.h>
#include <sys/hakios.xnu.h>
#include "herolte_ufs_priv.h"
#include "starlte_reboot_priv.h"
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/hakios.starlte_display_power.h>
#include "hakios.quiet_diag.h"          /* scion-kernel drivers/power/exynos, profiles/ios-27.copy */
#endif

/*
 * Persistent console log ("herolog"): the console ring (a5xelte_emmc.c) is
 * copied every 10 s to the last 4 MiB + 4 KiB of the root partition, beyond
 * the HFSX volume, and the device cache is flushed. Block 0 of that area:
 *   "HEROLOG1" | u32 version 1 | u32 ring size | u64 total bytes | u64 seq
 * ring offset of byte n = n % ring size. Read it from TWRP with
 * tools/herolte-log-pull.py. Needs ufsrw=1; boot-arg herolog=0 disables it.
 */
struct herolte_log_header {
	char magic[8];
	uint32_t version, size;
	uint64_t total, seq;
};

static int herolte_log_chan;
static uint64_t herolte_log_first, herolte_log_flushed, herolte_log_seq;
static bool herolte_log_started;      /* herolte_log_start() decided to log */

bool
herolte_log_is_started(void)
{
	return herolte_log_started;
}

/* Copy what the console ring gained since the last flush, then the header. */
static int
herolte_log_write(void)
{
	const char *ring;
	uint32_t rsize;
	uint64_t total;
	uint8_t *bounce = herolte_ufs_bounce();
	a5xelte_log_snapshot(&ring, &rsize, &total);
	if (total == herolte_log_flushed) {
		return 0;
	}
	uint64_t first = herolte_log_first;
	uint64_t pos = total - herolte_log_flushed >= rsize ? total - rsize : herolte_log_flushed;
	uint64_t left = total - pos;
	int error = 0;
	lck_mtx_lock(&herolte_ufs_lock);
	while (left && !error) {
		uint32_t blk = (uint32_t)((pos % rsize) / UFS_BLOCK);
		uint32_t skip = (uint32_t)(pos % UFS_BLOCK);
		uint32_t n = (uint32_t)MIN((uint64_t)(BOUNCE_SIZE / UFS_BLOCK),
		    MIN((uint64_t)(rsize / UFS_BLOCK - blk), (left + skip + UFS_BLOCK - 1) / UFS_BLOCK));
		memcpy(bounce, ring + (size_t)blk * UFS_BLOCK, (size_t)n * UFS_BLOCK);
		error = herolte_ufs_write_blocks(first + 1 + blk, n);
		uint64_t adv = (uint64_t)n * UFS_BLOCK - skip;
		pos += adv;
		left -= MIN(adv, left);
	}
	if (!error) {
		struct herolte_log_header h = {
			.magic = { 'H', 'E', 'R', 'O', 'L', 'O', 'G', '1' },
			.version = 1, .size = rsize, .total = total, .seq = ++herolte_log_seq,
		};
		bzero(bounce, UFS_BLOCK);
		memcpy(bounce, &h, sizeof(h));
		error = herolte_ufs_write_blocks(first, 1);
	}
	if (!error) {
		error = herolte_ufs_sync_cache();
	}
	lck_mtx_unlock(&herolte_ufs_lock);
	if (!error) {
		herolte_log_flushed = total;
	}
	return error;
}

/*
 * Synchronous flush for proc_handle_critical_exit (kern_exit.c): launchd's
 * death panics within ~30 s of boot, before the 10 s thread's first flush
 * landed (xnu-11417 bring-up). Thread context, before the panic.
 */
static void
herolte_log_setup(void)
{
	const char *ring;
	uint32_t rsize;
	uint64_t total;
	a5xelte_log_snapshot(&ring, &rsize, &total);
	uint64_t part_first = 0, nblocks = 0;
	(void)herolte_ufs_root_part(&part_first, &nblocks);
	herolte_log_first = part_first + nblocks - (1 + rsize / UFS_BLOCK);
}

void
herolte_log_flush_now(void)
{
	/* An init that dies within moments of the root mount can beat the log
	 * thread's start: set the area up here then (needs the writable root). */
	if (herolte_log_first == 0 && herolte_ufs_root_part(NULL, NULL) && herolte_log_started) {
		herolte_log_setup();
	}
	if (herolte_log_first == 0) {
		printf("HEROLTE LOG: no flash log to flush\n");
		return;
	}
	int error = herolte_log_write();
	printf("HEROLTE LOG: flushed before the critical-exit panic (%d)\n", error);
	(void)herolte_log_write();      /* the line above */
}

/*
 * Boot-arg sweetdumpfile=<path>: right before the sweetreboot reset, print
 * the last 128 KiB of that file line by line into the console (and so the
 * persistent log).  Daemons whose os_log is mirrored to a file with
 * ACTIVITY_LOG_STDERR=1 + StandardErrorPath become readable this way.
 */
void
starlte_dump_file(void)
{
	static char path[128];
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	off_t size = 0, off;
	char *buf, line[400];
	size_t ln = 0;

	if (!PE_parse_boot_argn("sweetdumpfile", path, sizeof(path))) {
		return;
	}
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) != 0) {
		printf("SWEET DUMP: cannot open %s\n", path);
		return;
	}
	(void)vnode_size(vp, &size, ctx);
	off = size > 131072 ? size - 131072 : 0;
	printf("SWEET DUMP: %s, %lld bytes, from offset %lld\n", path, size, off);
	buf = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	for (; buf != NULL && off < size; off += 4096) {
		int resid = 0;
		int n = (int)MIN(4096, size - off);
		if (vn_rdwr(UIO_READ, vp, buf, n, off, UIO_SYSSPACE, 0,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) != 0) {
			break;
		}
		for (int i = 0; i < n - resid; i++) {
			char c = buf[i];
			if (c == '\n' || ln == sizeof(line) - 1) {
				line[ln] = '\0';
				printf("DUMP| %s\n", line);
				ln = 0;
				if (c == '\n') {
					continue;
				}
			}
			line[ln++] = (c >= 0x20 && c < 0x7f) ? c : '.';
		}
	}
	if (ln) {
		line[ln] = '\0';
		printf("DUMP| %s\n", line);
	}
	if (buf) {
		kfree_data(buf, 4096);
	}
	(void)vnode_close(vp, FREAD, ctx);
	printf("SWEET DUMP: end\n");
}

/* sweetreboot=, sweethalt=, sweetwdog=, scionup= and the pmsg ring: bsd/dev/starlte_reboot.c */
#if !defined(ARM64_BOARD_CONFIG_STARLTE)
static void
starlte_reboot_recovery(void)
{
	printf("HEROLTE LOG: sweetreboot is STARLTE only\n");
}
#endif

/* iOS 27 on STARLTE: the USB console's "return" (bsd/dev/starlte_usbcon.c loader_return):
 * the dump file, the log flushed, then the reset into TWRP, as sweetreboot does. */
void
starlte_return_to_recovery(void)
{
	printf("HEROLTE LOG: return asked on the USB console: flushing and rebooting to recovery\n");
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	starlte_dump_file();
#endif
	herolte_log_flush_now();
	starlte_reboot_recovery();
}

static void
herolte_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	const char *ring;
	uint32_t rsize;
	uint64_t total;
	uint32_t ticks = 0;
	a5xelte_log_snapshot(&ring, &rsize, &total);
	uint64_t part_first = 0;
	(void)herolte_ufs_root_part(&part_first, NULL);
	if (herolte_log_first == 0) {
		herolte_log_setup();
	}
	printf("HEROLTE LOG: %u KiB ring at partition block %llu\n",
	    rsize >> 10, herolte_log_first - part_first);
	uint32_t reboot_s = 0;
	PE_parse_boot_argn("sweetreboot", &reboot_s, sizeof(reboot_s));
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (reboot_s != 0 && !starlte_reboot_pmu_mapped()) {
		starlte_reboot_setup();
	}
#endif
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* herolog_off_s= (hakios.quiet_diag.h; 0, or none: a write at every tick as before): with the screen off the ring is
	 * written every that many seconds, and at once when a quarter of it is waiting. The tick, the heartbeat and
	 * sweetreboot's count stay as they are. */
	uint32_t off_s = 0, since_write_s = 0, skipped = 0;
	bool quiet = false;
	PE_parse_boot_argn("herolog_off_s", &off_s, sizeof(off_s));
	if (off_s != 0) {
		printf("HEROLTE LOG: herolog_off_s=%u: with the screen off the ring is written every %u s, or when %u KiB wait\n",
		    off_s, off_s > QDIAG_LOG_OFF_S_MOST ? QDIAG_LOG_OFF_S_MOST : off_s, (rsize / QDIAG_LOG_RING_PART) >> 10);
	}
#endif
	for (;;) {
		(void)tsleep(&herolte_log_chan, PZERO, "herolog", hz * 10);
		/* Heartbeat: gaps between these lines show CPU starvation. */
		if (++ticks % 6 == 0) {
			printf("HEROLTE LOG: alive %u s\n", ticks * 10);
		}
		if (reboot_s != 0 && ticks * 10 >= reboot_s) {
			printf("HEROLTE LOG: sweetreboot=%u reached, flushing and rebooting to recovery\n", reboot_s);
			starlte_dump_file();
			(void)herolte_log_write();
			starlte_reboot_recovery();
		}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		since_write_s += 10;
		if (off_s != 0) {
			bool off = starlte_display_is_off();

			a5xelte_log_snapshot(&ring, &rsize, &total);
			if (!qdiag_log_write_now(off_s, off, starlte_display_off_ms(), since_write_s, total - herolte_log_flushed, rsize)) {
				skipped++;
				quiet = true;
				continue;
			}
			if (quiet && !off) {
				quiet = false;
				printf("HEROLTE LOG: the screen on: a write every 10 s again (%u writes left out so far)\n", skipped);
			}
		}
		since_write_s = 0;
#endif
		int error = herolte_log_write();
		if (error) {
			printf("HEROLTE LOG: write failed (%d), stopping\n", error);
			herolte_log_first = 0;
			return;
		}
	}
}


void
herolte_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (!herolte_ufs_root_part(NULL, NULL)) {
		/* Read-only root: no flash log, but sample the processes named
		 * in boot-arg sweetsample (bsd/dev/sweet_sample.c). */
		sweet_sample_start();
		return;
	}
#endif
	PE_parse_boot_argn("herolog", &on, sizeof(on));
	uint64_t nblocks = 0;
	bool writable = herolte_ufs_root_part(NULL, &nblocks);
	if (!on || !writable || nblocks < 2 * (1 + (4u << 20) / UFS_BLOCK)) {
		return;
	}
	herolte_log_started = true;
	if (kernel_thread_start(herolte_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	/* Thread backtraces of SpringBoard/backboardd (bsd/dev/sweet_sample.c). */
	sweet_sample_start();
}

#endif /* ARM64_BOARD_CONFIG_HEROLTE */
