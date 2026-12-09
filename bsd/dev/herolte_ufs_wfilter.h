/*
 * Which writes the UFS root driver (herolte_ufs.c) sends to the flash, and which partition may take them, in plain C with
 * no kernel headers, so that tools/tests/herolte_ufs_wfilter/ checks it on a computer against a real Galaxy S9 partition
 * table and hostile requests. Nothing in here touches hardware, keeps state or says anything.
 *
 *   herolte_ufs_wf_allows()       every WRITE(10) of ufs_write_blocks(): writable, inside the partition's window, one
 *                                 bounce buffer at most, addressable by WRITE(10). ufs_write_blocks()'s decisions of
 *                                 before, unchanged (the test compares the two over a sweep), with one exception: a
 *                                 window whose end wraps 64 bits let lba + count - 1 wrap under UINT32_MAX and pass.
 *   herolte_ufs_wf_gpt_ok()       the GPT's entry array fits the bounce buffer (nent * esz was a 32-bit product that
 *                                 wrapped: a GPT saying 2^25 entries passed, and the loop read far past the buffer).
 *   herolte_ufs_wf_window_ok()    the window ufsroot= names (and ufsrootoff=/ufsrootlen= cut): not empty, its end does
 *                                 not wrap, inside the LUN when the GPT says how large the LUN is.
 *   herolte_ufs_wf_protected()    a partition name this driver never writes, whatever ufsroot= says: EFS, RADIO, BOOT ...
 *                                 (the list of Scion's other UFS driver, drivers/storage/ufs/hakios.ufs_wfilter.h).
 *   herolte_ufs_wf_overlap()      two ranges of blocks share one.
 *
 *   herolte_ufs_wf_shares_protected()  the protected GPT entry, if any, that shares blocks with the window.
 *
 * strncasecmp(), strlen() and memcpy() are the includer's (the kernel's libkern; <strings.h>/<string.h> on a computer).
 */
#ifndef _HEROLTE_UFS_WFILTER_H_
#define _HEROLTE_UFS_WFILTER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A WRITE(10) of count blocks at lba (both in device blocks), into the window [first, first + nblocks), at most max_count
 * blocks (the bounce buffer's).
 */
static inline bool
herolte_ufs_wf_allows(bool writable, uint64_t first, uint64_t nblocks, uint64_t lba, uint32_t count, uint32_t max_count)
{
	if (!writable || !nblocks || count == 0 || count > max_count ||
	    lba < first || lba - first >= nblocks ||
	    count > nblocks - (lba - first) || lba + count - 1 > UINT32_MAX) {
		return false;
	}
	/* (new, 9 Dec 2026) lba + count - 1 must not wrap: only a window whose end wraps lets it get here */
	if (lba > UINT64_MAX - (count - 1)) {
		return false;
	}
	return true;
}

/* The GPT's entries: esz bytes each (128 only), nent of them, all in one bounce buffer of bounce bytes */
static inline bool
herolte_ufs_wf_gpt_ok(uint32_t nent, uint32_t esz, uint32_t bounce)
{
	return esz == 128 && nent != 0 && nent <= bounce / esz;
}

/* The window writes go into: blocks [first, first + nblocks) of a LUN of disk_blocks blocks (0: not known) */
static inline bool
herolte_ufs_wf_window_ok(uint64_t first, uint64_t nblocks, uint64_t disk_blocks)
{
	if (nblocks == 0 || first > UINT64_MAX - nblocks) {
		return false;
	}
	return disk_blocks == 0 || first + nblocks <= disk_blocks;
}

/* [a, a + an) and [b, b + bn) share a block (either range wrapping counts as sharing) */
static inline bool
herolte_ufs_wf_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
	if (an == 0 || bn == 0) {
		return false;
	}
	if (a > UINT64_MAX - an || b > UINT64_MAX - bn) {
		return true;
	}
	return a < b + bn && b < a + an;
}

/* the names, compared without case; a slot suffix (_a, _b) does not make a name another; "efs" anywhere in a name too */
static const char *const herolte_ufs_never_written[] = {
	"EFS", "SEC_EFS", "CPEFS", "BOOT", "RECOVERY", "PARAM", "UP_PARAM", "BOTA0", "BOTA1", "BOTA2", "RADIO", "CP_DEBUG",
	"PERSISTENT", "STEADY", "KEYSTORAGE", "KEYREFUGE", "DNT", "NAD_REFER", "DQMDBG", "VBMETA", "DTBO", "DTB", "OMR",
	"HIDDEN",
};

static inline bool
herolte_ufs_wf_protected(const char *name)
{
	for (unsigned i = 0; i < sizeof(herolte_ufs_never_written) / sizeof(herolte_ufs_never_written[0]); i++) {
		const char *ref = herolte_ufs_never_written[i];
		size_t n = strlen(ref);

		if (strncasecmp(name, ref, n) == 0 && (name[n] == 0 ||
		    (name[n] == '_' && (name[n + 1] == 'a' || name[n + 1] == 'b') && name[n + 2] == 0))) {
			return true;
		}
	}
	for (const char *c = name; *c != 0; c++) {
		if (strncasecmp(c, "efs", 3) == 0) {
			return true;
		}
	}
	return false;
}

/* A GPT entry's name (UTF-16LE, ASCII only, at most 36 characters) into out[37] */
static inline void
herolte_ufs_wf_entry_name(const uint8_t *e, char out[37])
{
	unsigned c;

	for (c = 0; c < 36; c++) {
		uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
		if (ch == 0 || ch > 0x7f) {
			break;
		}
		out[c] = (char)ch;
	}
	out[c] = 0;
}

/*
 * The first entry of the GPT's array (nent entries of esz bytes at b) other than entry self whose name is protected and
 * whose blocks share one with [first, first + nblocks), or whose own range is bent (last before first, or wrapping);
 * -1 when there is none.
 */
static inline int
herolte_ufs_wf_shares_protected(const uint8_t *b, uint32_t nent, uint32_t esz, uint32_t self, uint64_t first,
    uint64_t nblocks)
{
	for (uint32_t j = 0; j < nent; j++) {
		const uint8_t *o = b + (size_t)j * esz;
		char name[37];
		uint64_t ofirst, olast;

		herolte_ufs_wf_entry_name(o, name);
		if (j == self || name[0] == 0 || !herolte_ufs_wf_protected(name)) {
			continue;
		}
		memcpy(&ofirst, o + 32, 8);
		memcpy(&olast, o + 40, 8);
		if (olast < ofirst || herolte_ufs_wf_overlap(first, nblocks, ofirst, olast - ofirst + 1)) {
			return (int)j;
		}
	}
	return -1;
}

#endif /* _HEROLTE_UFS_WFILTER_H_ */
