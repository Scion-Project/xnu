/*
 * HEROLTE (Galaxy S7, Exynos 8890) internal UFS root device.
 *
 * Derived from the SWEET driver (bsd/dev/sweet_ufs.c). S-Boot leaves the
 * UFSHCI host enabled with the link up after loading BOOT from it; this
 * driver reuses that state with polled SCSI commands on LUN 0, slot 0.
 * Exynos host quirks, from the Samsung kernel (ufs-exynos.c, ufshcd.c):
 *  - UTRD response UPIU and PRDT offsets/lengths are in bytes, not DWORDs
 *    (UFSHCI_QUIRK_BROKEN_DWORD_UTRD);
 *  - UTRLCLR takes a 1 to clear a slot (UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR);
 *  - the vendor HCI_UTRL_NEXUS_TYPE bit of the slot marks a SCSI command;
 *  - PRDT entries describe at most 4 KiB (PRDT_SET_SIZE(12)).
 *
 * Boot-arg ufsprobe=1 only reads: it prints host registers and the GPT of
 * LUN 0. rd=ufsroot0 exposes the GPT partition ufsroot= (default
 * "USERDATA") as ufsroot0; writes need ufsrw=1 and stay inside it.
 */
#if defined(ARM64_BOARD_CONFIG_HEROLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/msgbuf.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/fcntl.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>     /* 11417: kmem_alloc_contig, KMA_* */
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>
#include <sys/msgbuf.h>
#include <sys/hakios.input.h>
#include <sys/hakios.a5xelte_emmc.h>
#include <sys/hakios.herolte_ufs.h>
#include <sys/hakios.starlte_sd.h>
#include <sys/hakios.starlte_smp.h>
#include <sys/hakios.starlte_warm.h>
#include <sys/hakios.sweet_media.h>
#include <sys/hakios.sweet_sample.h>
#include <sys/hakios.xnu.h>
#include "herolte_ufs_wfilter.h"
#include "starlte_reboot_priv.h"

#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_IE          0x24
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60
#define REG_VER         0x08
/* Exynos vendor HCI registers, 0x100 above the standard block. */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* Exynos 9810: vendor HCI at 0x11121100 (+0x1100), same layout as 8890. */
#define VS_BASE                 0x1100
#define HEROLTE_UFS_MAP         0x1300
/* Multi-block commands: 16 entries (64 KiB) per command, the size the
 * exynos9810-woa Windows driver runs with on this controller. */
#define STARLTE_MULTI           16u
/* The 9810 vendor block (vs_hci) starts AT 0x11121100: TXPRDT +0x00,
 * RXPRDT +0x04, UTRL_NEXUS +0x40, DATA_REORDER +0x60, AXIDMA_RWDATA_BURST
 * +0x6C (Linux ufs-exynos.c, Exynos9810Ufs.h, Star2LteUfsHcDxe). The 8890
 * offsets below (+0x100) landed on unrelated registers at 0x11121200. */
#define VS_TXPRDT_ENTRY_SIZE    (VS_BASE + 0x00)
#define VS_RXPRDT_ENTRY_SIZE    (VS_BASE + 0x04)
#define VS_UTRL_NEXUS_TYPE      (VS_BASE + 0x40)
#define VS_DATA_REORDER         (VS_BASE + 0x60)
#define VS_AXIDMA_BURST         (VS_BASE + 0x6c)
#else
#define VS_BASE                 0x0
#define HEROLTE_UFS_MAP         0x300
#define VS_TXPRDT_ENTRY_SIZE    (VS_BASE + 0x100)
#define VS_RXPRDT_ENTRY_SIZE    (VS_BASE + 0x104)
#define VS_UTRL_NEXUS_TYPE      (VS_BASE + 0x140)
#endif

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)
#define CAP_64AS        (1u << 24)              /* 64-bit DMA addressing */

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (1u << 20)
#define PRDT_CHUNK      4096u                   /* Exynos PRDT_SET_SIZE(12) */
#define PRDT_MAX        (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS  (5ull * NSEC_PER_SEC)
#define CMD_SPIN_NS     (50ull * NSEC_PER_USEC)
#define CMD_SLEEP_NS    (200ull * NSEC_PER_USEC)

struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, BYTES */
	uint32_t prdt;          /* [31:16] PRDT offset, [15:0] PRDT length, BYTES */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
};

/* Layout of the contiguous DMA allocation. */
#define DMA_UTRL        0x0000                  /* 1 KiB aligned */
#define DMA_UCD         0x1000                  /* 128 byte aligned, 5 KiB */
#define DMA_BOUNCE      0x4000
#define DMA_SIZE        (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	vm_offset_t dma;                        /* kernel VA of the DMA allocation */
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t sense_key, asc, ascq;     /* last CHECK CONDITION */
	uint8_t tag;
	uint32_t bounce_off;                    /* data offset in the bounce buffer */
	uint32_t prdt_stride;                   /* STARLTE: 0 = one 4 KiB block per command */
	uint64_t ncmds, last_lba;               /* STARLTE heartbeat */
	uint32_t busy;                          /* a command is in flight */
	uint64_t first_block, nblocks;          /* partition, in 4 KiB device blocks */
	uint64_t disk_blocks;                   /* the whole LUN (GPT backup header's LBA + 1), 0 if unknown */
	const char *no_writes;                  /* why the partition may never be written (herolte_ufs_wfilter.h); NULL: it may */
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	bool writable;                          /* boot-arg ufsrw=1 */
	bool cache;                             /* boot-arg ufscache=1 */
	bool wait;                              /* boot-arg ufswait=1 */
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
} su;

static LCK_GRP_DECLARE(herolte_ufs_grp, "herolte_ufs");
static LCK_MTX_DECLARE(herolte_ufs_lock, &herolte_ufs_grp);

static inline uint32_t
ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(su.regs + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(su.regs + off) = v;
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

static void
dma_clean(uint32_t off, uint32_t len)
{
	clean_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

/*
 * One SCSI command in slot 0, data (if any) to/from the bounce buffer
 * (to the device when write is set). Returns 0 or an errno.
 */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE + su.bounce_off;

	assert(su.bounce_off + len <= BOUNCE_SIZE);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? (write ? 0x20 : 0x40) : 0x00;      /* W: data out, R: data in */
	ucd->cmd[2] = su.lun;
	ucd->cmd[3] = ++su.tag;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	/* DD: 1 = memory to device, 2 = device to memory. */
	utrd->dw0 = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = 512u << 16 | 512u;
	if (len) {
		uint32_t n = 0;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
		uint32_t stride = su.prdt_stride ? su.prdt_stride : (uint32_t)sizeof(ucd->prdt[0]);
		uint8_t *pt = (uint8_t *)ucd->prdt;
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			uint32_t *e = (uint32_t *)(pt + n * stride);
			memset(e, 0, stride);           /* FMP words 2, 4..31 = 0: bypass */
			e[0] = (uint32_t)(bounce_pa + done);
			e[1] = (uint32_t)((bounce_pa + done) >> 32);
			e[3] = (chunk - 1) & 0x3ffffu;
		}
		utrd->prdt = 1024u << 16 | (n * stride);
#else
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt = 1024u << 16 | (n * (uint32_t)sizeof(ucd->prdt[0]));
#endif
	}

	if (su.cache) {
		dma_clean(DMA_UTRL, sizeof(*utrd));
		dma_clean(DMA_UCD, 16 + cdb_len);
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
		if (len) {
			dma_clean(DMA_UCD + offsetof(struct ucd, prdt),
			    utrd->prdt & 0xffff);
		}
	} else {
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len) {
		if (su.cache && write) {
			dma_clean(DMA_BOUNCE + su.bounce_off, len);
		} else {
			dma_sync(DMA_BOUNCE + su.bounce_off, len);
		}
	}
	__builtin_arm_dsb(0xf);

	ufs_wr(VS_UTRL_NEXUS_TYPE, ufs_rd(VS_UTRL_NEXUS_TYPE) | 1u);   /* slot 0: SCSI */
	su.busy = cdb[0];
	if (cdb[0] == 0x28 || cdb[0] == 0x2a) {
		su.last_lba = (uint64_t)cdb[2] << 24 | cdb[3] << 16 | cdb[4] << 8 | cdb[5];
	}
	ufs_wr(REG_UTRLDBR, 1);
	uint64_t deadline;
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	bool sleepable = su.wait && su.ready && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t spin_until = 0, sleep_interval = 0;
	if (sleepable) {
		nanoseconds_to_absolutetime(CMD_SPIN_NS, &spin_until);
		spin_until += mach_absolute_time();
		nanoseconds_to_absolutetime(CMD_SLEEP_NS, &sleep_interval);
	}
	while (ufs_rd(REG_UTRLDBR) & 1) {
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			ufs_wr(REG_UTRLCLR, 1u);   /* BROKEN_REQ_LIST_CLR */
			printf("HEROLTE UFS: command 0x%02x timed out\n", cdb[0]);
			return ETIMEDOUT;
		}
		if (sleepable && now >= spin_until) {
			uint64_t wake = now + MIN(sleep_interval, deadline - now);
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&su.wait, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			delay(1);
		}
	}
	__builtin_arm_dsb(0xf);
	su.busy = 0;
	su.ncmds++;
	ufs_wr(REG_IS, ufs_rd(REG_IS));         /* acknowledge completion status */

	dma_sync(DMA_UTRL, sizeof(*utrd));
	if (su.cache) {
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len && !(su.cache && write)) {
		dma_sync(DMA_BOUNCE + su.bounce_off, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		const uint8_t *s = &ucd->resp[34];
		unsigned slen = (unsigned)ucd->resp[32] << 8 | ucd->resp[33];
		su.sense_key = slen >= 3 ? s[2] & 0xf : 0xff;
		su.asc = slen >= 13 ? s[12] : 0xff;
		su.ascq = slen >= 14 ? s[13] : 0xff;
		printf("HEROLTE UFS: lun %u cmd 0x%02x failed: ocs 0x%x upiu 0x%x resp 0x%x status 0x%x"
		    " sense len %u key 0x%x asc 0x%x ascq 0x%x\n",
		    su.lun, cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7],
		    slen, su.sense_key, su.asc, su.ascq);
		return EIO;
	}
	return 0;
}

/* READ(10) of count device blocks at lba into the bounce buffer. */
static int
ufs_read_blocks(uint64_t lba, uint32_t count)
{
	if (lba > UINT32_MAX || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (lba + count - 1 > UINT32_MAX) {
		return EINVAL;
	}
	int error = 0;
	uint32_t per = su.prdt_stride ? STARLTE_MULTI : 1u;
	for (uint32_t i = 0; i < count && !error; i += per) {
		uint64_t b = lba + i;
		uint32_t n = MIN(per, count - i);
		uint8_t cdb[10] = {
			0x28, 0,
			(uint8_t)(b >> 24), (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b,
			0, (uint8_t)(n >> 8), (uint8_t)n, 0
		};
		su.bounce_off = i * UFS_BLOCK;
		error = ufs_scsi(cdb, sizeof(cdb), n * UFS_BLOCK, false);
	}
	su.bounce_off = 0;
	return error;
#else
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, false);
#endif
}

/*
 * WRITE(10) of count device blocks from the bounce buffer to lba. The range
 * must lie inside the partition: this is the only place data goes out.
 */
static int
ufs_write_blocks(uint64_t lba, uint32_t count)
{
	/* the decision is herolte_ufs_wf_allows()'s (herolte_ufs_wfilter.h, host-tested in tools/tests/herolte_ufs_wfilter) */
	if (!herolte_ufs_wf_allows(su.writable, su.first_block, su.nblocks, lba, count, BOUNCE_SIZE / UFS_BLOCK)) {
		printf("HEROLTE UFS: refusing write of %u blocks at 0x%llx\n", count, lba);
		return EPERM;
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	int error = 0;
	uint32_t per = su.prdt_stride ? STARLTE_MULTI : 1u;
	for (uint32_t i = 0; i < count && !error; i += per) {
		uint64_t b = lba + i;
		uint32_t n = MIN(per, count - i);
		uint8_t cdb[10] = {
			0x2a, 0,
			(uint8_t)(b >> 24), (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b,
			0, (uint8_t)(n >> 8), (uint8_t)n, 0
		};
		su.bounce_off = i * UFS_BLOCK;
		error = ufs_scsi(cdb, sizeof(cdb), n * UFS_BLOCK, true);
	}
	su.bounce_off = 0;
	return error;
#else
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, true);
#endif
}

static int
ufs_sync_cache(void)
{
	static const uint8_t cdb[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10), whole LUN */
	return ufs_scsi(cdb, sizeof(cdb), 0, false);
}

static int
ufs_find_partition(const char *want)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	int error = ufs_read_blocks(1, 1);
	if (error) {
		return error;
	}
	if (memcmp(b, "EFI PART", 8) != 0) {
		printf("HEROLTE UFS: LUN %u has no GPT\n", su.lun);
		return ENXIO;
	}
	uint64_t entry_lba, alt_lba;
	uint32_t nent, esz;
	/* The backup GPT header sits on the LUN's last block: its LBA + 1 is the LUN's size (MobileGestalt's disk size, SweetMedia.cpp). */
	memcpy(&alt_lba, b + 32, 8);
	su.disk_blocks = (alt_lba != 0 && alt_lba < (1ULL << 40)) ? alt_lba + 1 : 0;
	memcpy(&entry_lba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	if (!herolte_ufs_wf_gpt_ok(nent, esz, BOUNCE_SIZE)) {
		printf("HEROLTE UFS: unsupported GPT entries %u x %u\n", nent, esz);
		return ENXIO;
	}
	error = ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK);
	if (error) {
		return error;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) {
			return ENXIO;
		}
		su.first_block = first;
		su.nblocks = last - first + 1;
		/* ufsrootoff=<MiB> [ufsrootlen=<MiB>] use only that window of the partition
		 * (root image at its start, the console log ring at its end), so another system's data before it survives */
		uint32_t off_mb = 0, len_mb = 0;
		PE_parse_boot_argn("ufsrootoff", &off_mb, sizeof(off_mb));
		PE_parse_boot_argn("ufsrootlen", &len_mb, sizeof(len_mb));
		uint64_t off = ((uint64_t)off_mb << 20) / UFS_BLOCK, len = ((uint64_t)len_mb << 20) / UFS_BLOCK;
		if (off && off < su.nblocks) {
			su.first_block += off;
			su.nblocks -= off;
		}
		if (len && len < su.nblocks) {
			su.nblocks = len;
		}
		if (off || len) {
			printf("HEROLTE UFS: window: %u MiB in, %llu MiB long (first block 0x%llx)\n",
			    off_mb, su.nblocks * UFS_BLOCK >> 20, su.first_block);
		}
		/*
		 * Whether this window may ever be written (herolte_ufs_wfilter.h): not a protected partition by name, its end
		 * not wrapping and inside the LUN, and none of its blocks a protected partition's in this GPT. A window that
		 * fails stays read only, whatever ufsrw= says.
		 */
		su.no_writes = NULL;
		if (herolte_ufs_wf_protected(want)) {
			su.no_writes = "it is a partition this driver never writes";
		} else if (!herolte_ufs_wf_window_ok(su.first_block, su.nblocks, su.disk_blocks)) {
			su.no_writes = "its blocks run past the end of the LUN";
		}
		if (su.no_writes == NULL) {
			int k = herolte_ufs_wf_shares_protected(b, nent, esz, i, su.first_block, su.nblocks);
			if (k >= 0) {
				char oname[37];
				uint64_t ofirst, olast;
				herolte_ufs_wf_entry_name(b + (size_t)k * esz, oname);
				memcpy(&ofirst, b + (size_t)k * esz + 32, 8);
				memcpy(&olast, b + (size_t)k * esz + 40, 8);
				printf("HEROLTE UFS: \"%s\" and the protected \"%s\" (blocks 0x%llx..0x%llx) share blocks\n",
				    want, oname, ofirst, olast);
				su.no_writes = "its blocks overlap a protected partition";
			}
		}
		return 0;
	}
	printf("HEROLTE UFS: no GPT partition named \"%s\"\n", want);
	return ENOENT;
}

/*
 * hakios_ufs_read_partition() (sys/hakios.input.h): a GPT partition of LUN 0 read by name, for Scion's shared drivers.
 * On this tree two names are given, and only ever READ (this function has no write path; the UFS write path checks every
 * write against the root partition's bounds, su.first_block/su.nblocks, which this does not touch):
 *   RADIO  the modem's image (bsd/dev/hakios.shannon.c, boot-arg cp=N)
 *   EFS    the modem's non-volatile data, /efs/nv_data.bin, read by the same driver with cp_nv=2 only (the owner's
 *          decision, 13 Nov 2026: read at boot, kept in RAM, never written, never mounted)
 *   BOOT, RECOVERY  the boot images, read by the warm restart (bsd/dev/starlte_warm.c, sweetwarm=, off by default) to
 *          start the loader and the next kernel again without a reset; read only, like the others
 * Every other name is refused. With dst NULL or len 0 it only gives the partition's size.
 */
int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);
int
hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes)
{
	static const char *const names[] = { "RADIO", "EFS", "BOOT", "RECOVERY" };
	static uint64_t firsts[4], counts[4];
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	uint64_t radio_first, radio_blocks;
	const char *want;
	unsigned which;
	int error = 0;

	for (which = 0; which < 4; which++) {
		if (name != NULL && strcmp(name, names[which]) == 0) {
			break;
		}
	}
	if (which == 4) {
		return EPERM;
	}
	want = names[which];
	if (!su.ready) {
		return ENXIO;
	}
	lck_mtx_lock(&herolte_ufs_lock);
	radio_first = firsts[which];
	radio_blocks = counts[which];
	if (radio_blocks == 0) {
		uint64_t entry_lba = 0;
		uint32_t nent = 0, esz = 0;

		error = ufs_read_blocks(1, 1);
		if (!error && memcmp(b, "EFI PART", 8) != 0) {
			error = ENXIO;
		}
		if (!error) {
			memcpy(&entry_lba, b + 72, 8);
			memcpy(&nent, b + 80, 4);
			memcpy(&esz, b + 84, 4);
			if (!herolte_ufs_wf_gpt_ok(nent, esz, BOUNCE_SIZE)) {
				error = ENXIO;
			}
		}
		if (!error) {
			error = ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK);
		}
		for (uint32_t i = 0; !error && i < nent && radio_blocks == 0; i++) {
			const uint8_t *e = b + i * esz;
			size_t wlen = strlen(want) + 1;
			uint64_t first, last;
			unsigned c;

			for (c = 0; c < wlen; c++) {    /* the name with its end, UTF-16 */
				if ((uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8) != (uint16_t)(uint8_t)want[c]) {
					break;
				}
			}
			if (c != wlen) {
				continue;
			}
			memcpy(&first, e + 32, 8);
			memcpy(&last, e + 40, 8);
			if (last >= first && last <= UINT32_MAX) {
				radio_first = first;
				radio_blocks = last - first + 1;
			}
		}
		if (!error && radio_blocks == 0) {
			error = ENOENT;
		}
		firsts[which] = radio_first;
		counts[which] = radio_blocks;
	}
	if (!error && bytes != NULL) {
		*bytes = radio_blocks * UFS_BLOCK;
	}
	if (!error && dst != NULL && len != 0) {
		if (offset > radio_blocks * UFS_BLOCK || len > radio_blocks * UFS_BLOCK - offset) {
			error = EINVAL;
		}
		for (uint64_t done = 0; !error && done < len;) {
			uint64_t pos = offset + done;
			uint32_t skip = (uint32_t)(pos % UFS_BLOCK);
			uint32_t want = (uint32_t)MIN(len - done, (uint64_t)(BOUNCE_SIZE - skip));
			uint32_t blocks = (skip + want + UFS_BLOCK - 1) / UFS_BLOCK;

			error = ufs_read_blocks(radio_first + pos / UFS_BLOCK, blocks);
			if (!error) {
				memcpy(dst + done, b + skip, want);
			}
			done += want;
		}
	}
	lck_mtx_unlock(&herolte_ufs_lock);
	return error;
}

/*
 * The warm restart (bsd/dev/starlte_warm.c), after its point of no return: no request to the flash after this one.
 * The driver's lock is taken and never given back (whoever waits for it waits for the next kernel), and the device's
 * write cache synced, so that what this kernel wrote is on the flash and the host has no command in flight when the
 * next kernel takes it over. 0, or EBUSY when the lock stays taken for 2 s (the caller then resets the phone).
 */
int
starlte_ufs_hold_for_handoff(void)
{
	for (int i = 0; i < 2000; i++) {
		if (lck_mtx_try_lock(&herolte_ufs_lock)) {
			if (su.ready && su.lun == 0) {
				(void)ufs_sync_cache();
			}
			return 0;
		}
		delay(1000);
	}
	return EBUSY;
}

/*
 * Bring the device to the Active power mode: clear the unit attention of the
 * UFS Device well-known LUN, then START STOP UNIT with power condition 1
 * (ACTIVE), as ufshcd_set_dev_pwr_mode() does. Leaves su.lun at 0.
 */
static int
ufs_wake_device(void)
{
	static const uint8_t tur[6] = { 0x00 };
	static const uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
	int error = 0;

	su.lun = 0xd0;                          /* UFS Device W-LUN */
	for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
	}
	printf("HEROLTE UFS: device W-LUN TEST UNIT READY %d\n", error);
	for (int i = 0; i < 3 && (error = ufs_scsi(ssu, sizeof(ssu), 0, false)); i++) {
	}
	printf("HEROLTE UFS: START STOP UNIT (ACTIVE) %d\n", error);
	su.lun = 0;
	return error;
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
#define STARLTE_UFSP_PA         0x11130000UL
static void
starlte_ufs_peek(const char *what, uint64_t lba)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	int error = ufs_read_blocks(lba, 1);
	printf("HEROLTE UFS: peek %s lba 0x%llx: %d [0] %02x%02x%02x%02x%02x%02x%02x%02x [1024] %02x%02x%02x%02x\n",
	    what, lba, error, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
	    b[1024], b[1025], b[1026], b[1027]);
}

static void
starlte_ufsp_open(void)
{
	static vm_offset_t ufsp;
	if (!ufsp) {
		ufsp = ml_io_map(STARLTE_UFSP_PA, PAGE_SIZE);
	}
	volatile uint32_t *r = (volatile uint32_t *)ufsp;
	printf("HEROLTE UFS: ufsp rctrl 0x%x rsecurity 0x%x\n", r[0x000 / 4], r[0x010 / 4]);
	for (unsigned n = 0; n < 8; n++) {
		unsigned o = (0x200 + n * 0x10) / 4;
		printf("HEROLTE UFS: ufsp region %u begin 0x%x end 0x%x lun 0x%x ctrl 0x%x\n",
		    n, r[o], r[o + 1], r[o + 2], r[o + 3]);
	}
	/* GPT: BOOT p10 at 19458, USERDATA p25 at 1698432 (4 KiB blocks). */
	starlte_ufs_peek("BOOT", 19458);
	starlte_ufs_peek("USERDATA", 1698432);
	for (unsigned n = 0; n < 8; n++) {
		unsigned o = (0x200 + n * 0x10) / 4;
		r[o] = 0;
		r[o + 1] = 0xffffffffu;
		r[o + 2] = 0xff;
		r[o + 3] = 0xf1;
	}
	__builtin_arm_dsb(0xf);
	printf("HEROLTE UFS: ufsp regions opened, region 0 ctrl now 0x%x\n", r[0x20c / 4]);
	/* SYSTEM p18 at 68736 (ext4: magic 53ef at 1024+56) as a known-good
	 * control, then USERDATA deeper in: is the whole root missing (erased /
	 * discarded) or only its start? HFSX root is 16 GiB = 4194304 blocks. */
	starlte_ufs_peek("SYSTEM", 68736);
	static const uint32_t off[] = { 1, 16, 256, 4096, 65536, 262144, 1048576, 2097152, 4194303 };
	for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		char what[24] = "USERDATA+";
		unsigned n = 9;
		for (uint32_t v = off[i], d = 1000000000u; d; d /= 10) {
			if (v >= d || n > 9 || d == 1) {
				what[n++] = (char)('0' + (v / d) % 10);
			}
		}
		what[n] = 0;
		starlte_ufs_peek(what, 1698432ull + off[i]);
	}
}
#endif

static int
ufs_take_over_host(void)
{
	uint32_t hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* Exynos 9810 after S-Boot: HCE reads 0 while HCS reports the device
	 * present and the lists ready, with S-Boot's list still running. Go by
	 * HCS; a host that is really off only times out the commands. */
	if (!(hce & 1)) {
		printf("HEROLTE UFS: HCE 0x%x with HCS 0x%x, trying anyway\n", hce, hcs);
	}
	if (!(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
#else
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
#endif
		printf("HEROLTE UFS: host not ready (hce 0x%x hcs 0x%x)\n", hce, hcs);
		return ENXIO;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("HEROLTE UFS: requests outstanding from the bootloader\n");
		return EBUSY;
	}
	/* With RAM above 4 GiB (mkadt.py --highmem) the DMA memory can be there too. */
	if (((su.dma_pa + DMA_SIZE - 1) >> 32) && !(ufs_rd(REG_CAP) & CAP_64AS)) {
		printf("HEROLTE UFS: DMA memory at 0x%llx but the host has no 64-bit addressing\n",
		    su.dma_pa);
		return ENXIO;
	}
	ufs_wr(REG_IE, 0);                      /* polled operation */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	/* Auto-hibernate drops completions after idle on Exynos 9810
	 * (exynos9810-woa Star2LteUfsHcDxe): AHIT (0x18) = 0. */
	ufs_wr(0x18, 0);
#endif
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	ufs_wr(REG_UTRLRSR, 0);
	uint64_t list = su.dma_pa + DMA_UTRL;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host uses our list. */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("HEROLTE UFS: host did not take our request list\n");
		return EIO;
	}
	return 0;
}

static int
herolte_ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!su.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !su.writable) ? EROFS : 0;
}

static int
herolte_ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
herolte_ufs_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp) * su.secsize;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = su.nblocks * UFS_BLOCK;

	bool rd = buf_flags(bp) & B_READ;

	buf_setresid(bp, count);
	if (!rd && !su.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if (buf_map(bp, &vaddr)) {
		error = EIO;
		goto done;
	}

	lck_mtx_lock(&herolte_ufs_lock);
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint64_t lba = pos / UFS_BLOCK;
		uint32_t skip = (uint32_t)(pos % UFS_BLOCK);
		uint32_t want = MIN(count - done, BOUNCE_SIZE - skip);
		uint32_t blocks = (skip + want + UFS_BLOCK - 1) / UFS_BLOCK;
		void *bounce = (void *)(su.dma + DMA_BOUNCE);
		if (rd) {
			error = ufs_read_blocks(su.first_block + lba, blocks);
			if (!error) {
				memcpy(vaddr + done, (const char *)bounce + skip, want);
			}
		} else {
			/* Partial device blocks at either end: read, merge, write back. */
			if (skip || (want % UFS_BLOCK)) {
				error = ufs_read_blocks(su.first_block + lba, blocks);
			}
			if (!error) {
				memcpy((char *)bounce + skip, vaddr + done, want);
				error = ufs_write_blocks(su.first_block + lba, blocks);
			}
		}
		if (error) {
			break;
		}
		done += want;
		buf_setresid(bp, count - done);
	}
	lck_mtx_unlock(&herolte_ufs_lock);
	buf_unmap(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
herolte_ufs_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = su.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > UFS_BLOCK || (*f & (*f - 1))) {
			return EINVAL;
		}
		su.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = UFS_BLOCK;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = su.nblocks * UFS_BLOCK / su.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = su.writable;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		if (!su.writable) {
			return 0;
		}
		lck_mtx_lock(&herolte_ufs_lock);
		int error = ufs_sync_cache();
		lck_mtx_unlock(&herolte_ufs_lock);
		return error;
	}
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = BOUNCE_SIZE / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = su.writable ? BOUNCE_SIZE / su.secsize : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
herolte_ufs_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return herolte_ufs_ioctl(dev, cmd, data, flag, p, 0);
}

static int
herolte_ufs_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return herolte_ufs_ioctl(dev, cmd, data, flag, p, 1);
}

static int
herolte_ufs_psize(__unused dev_t dev)
{
	return su.ready ? (int)MIN(su.nblocks * UFS_BLOCK / su.secsize, INT_MAX) : -1;
}

static int
herolte_ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(herolte_ufs_strategy, NULL, dev, B_READ, minphys, uio, (int)su.secsize);
}

static int
herolte_ufs_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (!su.writable) {
		return EROFS;
	}
	return physio(herolte_ufs_strategy, NULL, dev, B_WRITE, minphys, uio, (int)su.secsize);
}

static const struct bdevsw herolte_ufs_bdevsw = {
	.d_open     = herolte_ufs_open,
	.d_close    = herolte_ufs_close,
	.d_strategy = herolte_ufs_strategy,
	.d_ioctl    = herolte_ufs_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = herolte_ufs_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw herolte_ufs_cdevsw = {
	.d_open       = herolte_ufs_open,
	.d_close      = herolte_ufs_close,
	.d_read       = herolte_ufs_read,
	.d_write      = herolte_ufs_write,
	.d_ioctl      = herolte_ufs_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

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
	uint8_t *bounce = (uint8_t *)(su.dma + DMA_BOUNCE);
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
		error = ufs_write_blocks(first + 1 + blk, n);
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
		error = ufs_write_blocks(first, 1);
	}
	if (!error) {
		error = ufs_sync_cache();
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
	herolte_log_first = su.first_block + su.nblocks - (1 + rsize / UFS_BLOCK);
}

void
herolte_log_flush_now(void)
{
	/* An init that dies within moments of the root mount can beat the log
	 * thread's start: set the area up here then (needs the writable root). */
	if (herolte_log_first == 0 && su.writable && herolte_log_started) {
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
	if (herolte_log_first == 0) {
		herolte_log_setup();
	}
	printf("HEROLTE LOG: %u KiB ring at partition block %llu\n",
	    rsize >> 10, herolte_log_first - su.first_block);
	uint32_t reboot_s = 0;
	PE_parse_boot_argn("sweetreboot", &reboot_s, sizeof(reboot_s));
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (reboot_s != 0 && !starlte_reboot_pmu_mapped()) {
		starlte_reboot_setup();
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
		int error = herolte_log_write();
		if (error) {
			printf("HEROLTE LOG: write failed (%d), stopping\n", error);
			herolte_log_first = 0;
			return;
		}
	}
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/* Every 15 s for 10 minutes: is the root still being read? A diagnostic: only with boot-arg ufshb=1. */
static void
starlte_ufs_heartbeat(__unused void *arg, __unused wait_result_t wr)
{
	static int chan;
	for (int i = 0; i < 40; i++) {
		(void)tsleep(&chan, PZERO, "ufshb", 15 * hz);
		printf("HEROLTE UFS: hb %d: %llu cmds, last lba 0x%llx, busy 0x%x, dbr 0x%x\n",
		    i, su.ncmds, su.last_lba, su.busy, ufs_rd(REG_UTRLDBR));
		starlte_brand_banner(false);
	}
}
#endif

static void
herolte_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	uint32_t hb = 0;
	if (PE_parse_boot_argn("ufshb", &hb, sizeof(hb)) && hb != 0 &&
	    kernel_thread_start(starlte_ufs_heartbeat, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (!su.writable) {
		/* Read-only root: no flash log, but sample the processes named
		 * in boot-arg sweetsample (bsd/dev/sweet_sample.c). */
		sweet_sample_start();
		return;
	}
#endif
	PE_parse_boot_argn("herolog", &on, sizeof(on));
	if (!on || !su.writable || su.nblocks < 2 * (1 + (4u << 20) / UFS_BLOCK)) {
		return;
	}
	herolte_log_started = true;
	if (kernel_thread_start(herolte_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	/* Thread backtraces of SpringBoard/backboardd (bsd/dev/sweet_sample.c). */
	sweet_sample_start();
}

#if defined(ARM64_BOARD_CONFIG_STARLTE)
/*
 * Multi-block commands (boot-arg ufsmulti=1 only). Earlier tries wrote the
 * PRDT size registers at the 8890 offsets (+0x100 too high on the 9810) and
 * left DATA_REORDER / AXI DMA as S-Boot had them. This one programs the four
 * vendor registers exactly like Linux and the exynos9810-woa UEFI
 * (TXPRDT/RXPRDT = PRDT_PREFECT_EN | PRDT_SET_SIZE(12), DATA_REORDER = 0xa,
 * AXIDMA = WLU_EN | BURST_LEN(3)), checks a single-block read still returns
 * the same data, then compares one 16-entry read (one entry per 4 KiB) with
 * it. Entry size: the FMP descriptor type (UFSPRSECURITY DESCTYPE, secure
 * only) picks it. S-Boot leaves DESCTYPE 0 = standard 16-byte UFSHCI entries
 * (the woa UEFI ran 512 KiB multi-entry reads like that); Windows uses 128-byte
 * entries only after its UEFI set DESCTYPE 3. 128-byte entries on DESCTYPE 0
 * returned wrong data with OCS 0 and left the host failing every command
 * (2026-10-27). Reads only; any mismatch restores the registers and stays at
 * one block per command.
 */
static void
starlte_ufs_pick_stride(void)
{
	static const uint64_t probe = 1;                /* GPT header + entries */
	const uint32_t nb = STARLTE_MULTI;
	uint8_t *b = (uint8_t *)(su.dma + DMA_BOUNCE);
	const uint32_t ref = 512u << 10;                /* reference copy, upper half */
	uint32_t tx0 = ufs_rd(VS_TXPRDT_ENTRY_SIZE), rx0 = ufs_rd(VS_RXPRDT_ENTRY_SIZE);
	uint32_t ro0 = ufs_rd(VS_DATA_REORDER), ax0 = ufs_rd(VS_AXIDMA_BURST);

	printf("HEROLTE UFS: vs_hci tx 0x%x rx 0x%x nexus 0x%x reorder 0x%x axidma 0x%x\n",
	    tx0, rx0, ufs_rd(VS_UTRL_NEXUS_TYPE), ro0, ax0);
	su.prdt_stride = 0;
	int e0 = ufs_read_blocks(probe, nb);
	memcpy(b + ref, b, nb * UFS_BLOCK);
	ufs_wr(VS_TXPRDT_ENTRY_SIZE, 0x8000000cu);
	ufs_wr(VS_RXPRDT_ENTRY_SIZE, 0x8000000cu);
	ufs_wr(VS_DATA_REORDER, 0xau);
	ufs_wr(VS_AXIDMA_BURST, 0x98000003u);
	memset(b, 0xa5, nb * UFS_BLOCK);
	int e1 = ufs_read_blocks(probe, nb);
	bool single_ok = !e0 && !e1 && memcmp(b, b + ref, nb * UFS_BLOCK) == 0;
	printf("HEROLTE UFS: vs_hci now tx 0x%x rx 0x%x reorder 0x%x axidma 0x%x: single-block %d/%d %s\n",
	    ufs_rd(VS_TXPRDT_ENTRY_SIZE), ufs_rd(VS_RXPRDT_ENTRY_SIZE), ufs_rd(VS_DATA_REORDER),
	    ufs_rd(VS_AXIDMA_BURST), e0, e1, single_ok ? "same" : "DIFFERENT");
	if (!single_ok) {
		goto restore;
	}
	memset(b, 0xa5, nb * UFS_BLOCK);
	su.prdt_stride = 16;
	uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, (uint8_t)probe, 0, 0, (uint8_t)nb, 0 };
	int e2 = ufs_scsi(cdb, sizeof(cdb), nb * UFS_BLOCK, false);
	bool same = !e2 && memcmp(b, b + ref, nb * UFS_BLOCK) == 0;
	printf("HEROLTE UFS: %u x 16-byte entries: %d %s\n", nb, e2, same ? "MATCH" : "differ");
	if (same) {
		printf("HEROLTE UFS: multi-block commands on, %u blocks per command\n", STARLTE_MULTI);
		return;
	}
	su.prdt_stride = 0;
restore:
	ufs_wr(VS_TXPRDT_ENTRY_SIZE, tx0);
	ufs_wr(VS_RXPRDT_ENTRY_SIZE, rx0);
	ufs_wr(VS_DATA_REORDER, ro0);
	ufs_wr(VS_AXIDMA_BURST, ax0);
	printf("HEROLTE UFS: multi-block self-test failed, registers restored, one block per command\n");
}
#endif

static int
herolte_ufs_init(void)
{
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	char want[64] = "USERDATA";
	int error;

	if (SecureDTLookupEntry(NULL, "/herolte-ufs", &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("HEROLTE UFS: no /herolte-ufs node in the device tree\n");
		return ENXIO;
	}
	PE_parse_boot_argn("ufsroot", want, sizeof(want));
	uint32_t rw = 0;
	PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
	uint32_t cache = 0, wait = 0;
	PE_parse_boot_argn("ufscache", &cache, sizeof(cache));
	PE_parse_boot_argn("ufswait", &wait, sizeof(wait));
	su.cache = (cache == 1);
	su.wait = (wait == 1);

	su.regs = ml_io_map(reg[0], MAX(reg[1], (uintptr_t)HEROLTE_UFS_MAP));
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("HEROLTE UFS: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	if (!pn) {
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
	su.lun = 0;
	su.secsize = DEV_BSIZE;

	lck_mtx_lock(&herolte_ufs_lock);
	error = ufs_take_over_host();
	if (!error) {
		(void)ufs_wake_device();
	}
	if (!error) {
		static const uint8_t tur[6] = { 0x00 };
		/* The first command after the bootloader may report a unit attention. */
		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
	}
#if defined(ARM64_BOARD_CONFIG_STARLTE)
	if (!error) {
		starlte_ufsp_open();
		uint32_t multi = 0;     /* experimental: a failed test can stop the host */
		PE_parse_boot_argn("ufsmulti", &multi, sizeof(multi));
		if (multi) {
			starlte_ufs_pick_stride();
		}
	}
#endif
	if (!error) {
		error = ufs_find_partition(want);
	}
	lck_mtx_unlock(&herolte_ufs_lock);
	if (error) {
		return error;
	}

	su.bmajor = bdevsw_add(-1, &herolte_ufs_bdevsw);
	if (su.bmajor < 0) {
		return ENXIO;
	}
	su.cmajor = cdevsw_add_with_bdev(-1, &herolte_ufs_cdevsw, su.bmajor);
	if (su.cmajor < 0) {
		return ENXIO;
	}
	su.bdev = makedev(su.bmajor, 0);
	devfs_make_node(su.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
	devfs_make_node(makedev(su.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");
	/* Only now, with the partition bounds known, can writes be allowed. */
	if (rw != 0 && su.no_writes != NULL) {
		printf("HEROLTE UFS: ufsrw=1 refused for \"%s\": %s; read-only\n", want, su.no_writes);
		rw = 0;
	}
	su.writable = (rw != 0);
	su.ready = true;
	printf("HEROLTE UFS: \"%s\" on LUN %u: first block 0x%llx, %llu MiB, %s, DMA at 0x%llx\n",
	    want, su.lun, su.first_block, su.nblocks * UFS_BLOCK >> 20,
	    su.writable ? "read-write" : "read-only", su.dma_pa);
	herolte_log_start();
	/* "disk0" in the IORegistry: iOS 27's MobileGestalt reads the disk's size from there (Settings > General > About > Capacity). */
	if (su.disk_blocks) {
		sweet_media_publish(su.disk_blocks * UFS_BLOCK);
	}
	return 0;
}

/* Boot-arg ufsprobe=1: print the host state and the LUN 0 GPT. Read only. */
void
herolte_ufs_probe(void)
{
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;

	if (SecureDTLookupEntry(NULL, "/herolte-ufs", &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("HEROLTE UFS: probe: no /herolte-ufs node\n");
		return;
	}
	if (!su.regs) {
		su.regs = ml_io_map(reg[0], MAX(reg[1], (uintptr_t)HEROLTE_UFS_MAP));
	}
	printf("HEROLTE UFS: probe: cap 0x%x ver 0x%x hcs 0x%x hce 0x%x is 0x%x utrlba 0x%x:%x dbr 0x%x rsr 0x%x\n",
	    ufs_rd(REG_CAP), ufs_rd(REG_VER), ufs_rd(REG_HCS), ufs_rd(REG_HCE), ufs_rd(REG_IS),
	    ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLBA), ufs_rd(REG_UTRLDBR), ufs_rd(REG_UTRLRSR));
	printf("HEROLTE UFS: probe: txprdt 0x%x rxprdt 0x%x nexus 0x%x\n",
	    ufs_rd(VS_TXPRDT_ENTRY_SIZE), ufs_rd(VS_RXPRDT_ENTRY_SIZE), ufs_rd(VS_UTRL_NEXUS_TYPE));
	if (!su.dma && kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("HEROLTE UFS: probe: no contiguous DMA memory\n");
		return;
	}
	su.dma_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)su.dma));
	su.lun = 0;

	lck_mtx_lock(&herolte_ufs_lock);
	int error = ufs_take_over_host();
	if (!error) {
		(void)ufs_wake_device();
	}
	if (!error) {
		static const uint8_t tur[6] = { 0x00 };
		for (unsigned lun = 0; lun < 4; lun++) {
			int e = 0;
			su.lun = (uint8_t)lun;
			for (int i = 0; i < 3 && (e = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
			}
			printf("HEROLTE UFS: probe: lun %u TEST UNIT READY %d\n", lun, e);
		}
		su.lun = 0;
	}
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	if (!error) {
		error = ufs_read_blocks(1, 1);
		printf("HEROLTE UFS: probe: READ(10) LBA1 %d, signature %.8s\n", error,
		    error ? "-" : (const char *)b);
	}
	if (!error && memcmp(b, "EFI PART", 8) == 0) {
		uint64_t entry_lba;
		uint32_t nent, esz;
		memcpy(&entry_lba, b + 72, 8);
		memcpy(&nent, b + 80, 4);
		memcpy(&esz, b + 84, 4);
		printf("HEROLTE UFS: probe: GPT entries %u x %u at LBA %llu\n", nent, esz, entry_lba);
		if (herolte_ufs_wf_gpt_ok(nent, esz, BOUNCE_SIZE) &&
		    !ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK)) {
			for (uint32_t i = 0; i < nent; i++) {
				const uint8_t *e = b + i * esz;
				uint64_t first, last;
				char name[37];
				unsigned c;
				memcpy(&first, e + 32, 8);
				memcpy(&last, e + 40, 8);
				if (!first && !last) {
					continue;
				}
				for (c = 0; c < 36; c++) {
					uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
					if (ch == 0 || ch > 0x7f) {
						break;
					}
					name[c] = (char)ch;
				}
				name[c] = 0;
				printf("HEROLTE UFS: p%u %s %llu+%llu (%llu MiB)\n", i + 1, name,
				    first, last - first + 1, (last - first + 1) * UFS_BLOCK >> 20);
			}
		}
	}
	lck_mtx_unlock(&herolte_ufs_lock);
	printf("HEROLTE UFS: probe done (%d)\n", error);
}

/* Root device for rd=ufsroot0 (IOFindBSDRoot). */
int
herolte_ufs_rootdev(dev_t *dev)
{
	if (!su.ready) {
		int error = herolte_ufs_init();
		if (error) {
			return error;
		}
	}
	*dev = su.bdev;
	return 0;
}
#endif /* ARM64_BOARD_CONFIG_HEROLTE */
