/*
 * The UFS root driver's write filter (bsd/dev/herolte_ufs_wfilter.h) on a computer: the window a Galaxy S9 boots with
 * (ufsroot=USERDATA ufsrw=1, a 64 GB SM-G960F's LUN 0 GPT: names and block ranges only, blocks of 4096), hostile writes,
 * hostile GPTs, and ufs_write_blocks()'s old decision (copied below) compared with the new one over a sweep.
 * Run by run.sh under the address and undefined-behaviour sanitizers.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../../../bsd/dev/herolte_ufs_wfilter.h"

static int fails, checks;
#define OK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MAXC (1048576u / 4096u)        /* BOUNCE_SIZE / UFS_BLOCK */

/* ufs_write_blocks()'s test before herolte_ufs_wfilter.h, as it was: true = the write is sent */
static bool
old_allows(bool writable, uint64_t first, uint64_t nblocks, uint64_t lba, uint32_t count)
{
	return !(!writable || !nblocks || count == 0 || count > MAXC ||
	       lba < first || lba - first >= nblocks ||
	       count > nblocks - (lba - first) || lba + count - 1 > UINT32_MAX);
}

/* the S9's LUN 0 (SM-G960F, 64 GB): name, first and last block */
static const struct { const char *name; uint64_t first, last; } s9[] = {
	{ "BOTA0", 1024, 2047 }, { "BOTA1", 2048, 4095 }, { "EFS", 4096, 9215 }, { "PARAM", 9216, 11263 },
	{ "UP_PARAM", 11264, 13311 }, { "KEYSTORAGE", 13312, 13313 }, { "BOTA2", 13314, 15361 }, { "DTB", 15362, 17409 },
	{ "DTBO", 17410, 19457 }, { "BOOT", 19458, 33537 }, { "RECOVERY", 33538, 50175 }, { "RADIO", 50176, 62975 },
	{ "NAD_REFER", 62976, 63231 }, { "PERSISTENT", 63232, 63359 }, { "MISC", 63360, 63615 },
	{ "STEADY", 63616, 64639 }, { "DQMDBG", 64640, 68735 }, { "SYSTEM", 68736, 1604735 },
	{ "VENDOR", 1604736, 1815679 }, { "ODM", 1815680, 1971839 }, { "CACHE", 1971840, 1984127 },
	{ "HIDDEN", 1984128, 1986687 }, { "OMR", 1986688, 1999487 }, { "CP_DEBUG", 1999488, 2000767 },
	{ "USERDATA", 2000768, 15615994 },
};
#define NS9 ((uint32_t)(sizeof(s9) / sizeof(s9[0])))
#define S9_DISK 15616000ULL             /* the LUN's blocks: the backup GPT header (its last block) + 1 */

static uint8_t gpt[128 * 128];
static uint32_t gpt_n;

static void
entry(uint32_t i, const char *name, uint64_t first, uint64_t last)
{
	uint8_t *e = gpt + (size_t)i * 128;

	memset(e, 0, 128);
	e[0] = 1;                               /* a type GUID that is not zero */
	memcpy(e + 32, &first, 8);
	memcpy(e + 40, &last, 8);
	for (unsigned c = 0; name[c] != 0 && c < 36; c++) {
		e[56 + 2 * c] = (uint8_t)name[c];
	}
}

static void
load_s9(void)
{
	memset(gpt, 0, sizeof(gpt));
	for (uint32_t i = 0; i < NS9; i++) {
		entry(i, s9[i].name, s9[i].first, s9[i].last);
	}
	gpt_n = 128;                            /* Samsung's GPT: 128 entries, the rest empty */
}

static uint32_t
find(const char *name)
{
	for (uint32_t i = 0; i < NS9; i++) {
		if (strcmp(s9[i].name, name) == 0) {
			return i;
		}
	}
	abort();
}

/* the boot's decision for ufsroot=want: may it be written (as ufs_find_partition + herolte_ufs_init do) */
static bool
boot_may_write(const char *want, uint32_t self, uint64_t first, uint64_t nblocks, uint64_t disk)
{
	return !herolte_ufs_wf_protected(want) && herolte_ufs_wf_window_ok(first, nblocks, disk) &&
	       herolte_ufs_wf_shares_protected(gpt, gpt_n, 128, self, first, nblocks) < 0;
}

static uint64_t rng = 0x9e3779b97f4a7c15ULL;
static uint64_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

int
main(void)
{
	const uint32_t ud = find("USERDATA");
	const uint64_t F = s9[ud].first, N = s9[ud].last - s9[ud].first + 1;
	char name[37];

	load_s9();
	herolte_ufs_wf_entry_name(gpt + (size_t)ud * 128, name);
	OK(strcmp(name, "USERDATA") == 0 && N == 13615227, "the S9's USERDATA: 13615227 blocks from 2000768 (%s)", name);
	OK(boot_may_write("USERDATA", ud, F, N, S9_DISK), "ufsroot=USERDATA ufsrw=1 on the S9: writable");
	OK(boot_may_write("USERDATA", ud, F, N, 0), "the same with the LUN's size not known");
	/* ufsrootoff=1024 ufsrootlen=32768 (a 32 GiB root 1 GiB in), and the 4 MiB log ring at a window's end */
	OK(boot_may_write("USERDATA", ud, F + 262144, 8388608, S9_DISK), "a window cut by ufsrootoff=/ufsrootlen=: writable");

	/* ---- every write of the S9's run ---- */
	struct { const char *what; uint64_t lba; uint32_t count; bool want; } w[] = {
		{ "USERDATA's first block", F, 1, true },
		{ "256 blocks (one bounce buffer)", F + 1000, MAXC, true },
		{ "257 blocks (more than a bounce buffer)", F + 1000, MAXC + 1, false },
		{ "the last allowed block", F + N - 1, 1, true },
		{ "the log ring's header and ring (the last 1025 blocks, in pieces)", F + N - 1025, 256, true },
		{ "the first block past USERDATA (past the GPT's last partition)", F + N, 1, false },
		{ "starts at the last block, runs one past", F + N - 1, 2, false },
		{ "starts inside, runs 255 past", F + N - 1, MAXC, false },
		{ "zero blocks", F, 0, false },
		{ "the block before USERDATA (CP_DEBUG's last, protected)", F - 1, 1, false },
		{ "starts in CP_DEBUG, runs into USERDATA", F - 1, 2, false },
		{ "EFS's first block", 4096, 1, false },
		{ "RADIO", 50176, 16, false },
		{ "BOOT", 19458, 1, false },
		{ "LBA 0 (the protective MBR)", 0, 1, false },
		{ "lba 2^32 (past WRITE(10))", 1ULL << 32, 1, false },
		{ "lba near 2^64", UINT64_MAX, 1, false },
		{ "count 2^32 - 1", F, UINT32_MAX, false },
	};
	for (size_t k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
		bool n = herolte_ufs_wf_allows(true, F, N, w[k].lba, w[k].count, MAXC);
		bool o = old_allows(true, F, N, w[k].lba, w[k].count);

		OK(n == w[k].want && o == n, "%s: new %d, old %d, want %d", w[k].what, n, o, w[k].want);
	}
	OK(!herolte_ufs_wf_allows(false, F, N, F, 1, MAXC), "read only (no ufsrw=1): nothing written");
	OK(!herolte_ufs_wf_allows(true, F, 0, F, 1, MAXC), "no window: nothing written");

	/* ---- the sweep: the same decisions as before, but for the windows whose end wraps ---- */
	static const uint64_t E[] = { 0, 1, 2, 255, 256, 257, 2000767, 2000768, 13615226, 13615227, 15615994, 15615995,
		0x7fffffffULL, 0xfffffffeULL, 0xffffffffULL, 0x100000000ULL, 0x100000001ULL, UINT64_MAX / 2, UINT64_MAX - 256,
		UINT64_MAX - 255, UINT64_MAX - 1, UINT64_MAX };
	static const uint32_t C[] = { 0, 1, 2, 255, 256, 257, 0x7fffffffu, 0xffffffffu };
	const size_t ne = sizeof(E) / sizeof(E[0]), nc = sizeof(C) / sizeof(C[0]);
	uint64_t same = 0, wrapped = 0, other = 0;

	for (size_t a = 0; a < ne; a++) {
		for (size_t b = 0; b < ne; b++) {
			for (size_t l = 0; l < ne; l++) {
				for (size_t c = 0; c < nc; c++) {
					for (int wr = 0; wr < 2; wr++) {
						uint64_t first = E[a], nb = E[b], lba = E[l];
						uint32_t cnt = C[c];
						bool n = herolte_ufs_wf_allows(wr, first, nb, lba, cnt, MAXC), o = old_allows(wr, first, nb, lba, cnt);

						if (n == o) {
							same++;
						} else if (o && !n && lba + cnt - 1 < lba && first > UINT64_MAX - nb) {
							wrapped++;      /* the hole: the old test let a wrapping write through */
						} else {
							other++;
						}
						if (n) {
							OK(lba >= first && lba - first < nb && cnt <= nb - (lba - first) && lba + cnt - 1 <= UINT32_MAX &&
							    lba + cnt - 1 >= lba, "an allowed write lies inside its window and WRITE(10)'s reach");
						}
					}
				}
			}
		}
	}
	for (int i = 0; i < 4000000; i++) {
		uint64_t first = rnd() >> (rnd() % 64), nb = rnd() >> (rnd() % 64), lba = (rnd() & 1) ? first + (rnd() >> (rnd() % 64)) : rnd();
		uint32_t cnt = (uint32_t)(rnd() >> (32 + rnd() % 32));
		bool n = herolte_ufs_wf_allows(true, first, nb, lba, cnt, MAXC), o = old_allows(true, first, nb, lba, cnt);

		if (n == o) {
			same++;
		} else if (o && !n && first > UINT64_MAX - nb) {
			wrapped++;
		} else {
			other++;
		}
	}
	OK(other == 0, "the sweep: %llu the same as before, %llu wrapping writes now refused, %llu other differences",
	    (unsigned long long)same, (unsigned long long)wrapped, (unsigned long long)other);
	OK(wrapped > 0, "the sweep reaches the wrapping case");
	/* the hole, by itself: a GPT entry from 2^64 - 10, 100 blocks long; a write at 2^64 - 5 of 10 blocks */
	OK(old_allows(true, UINT64_MAX - 9, 100, UINT64_MAX - 4, 10) &&
	    !herolte_ufs_wf_allows(true, UINT64_MAX - 9, 100, UINT64_MAX - 4, 10, MAXC),
	    "FINDING: a window whose end wraps: the old test sent a write whose last blocks wrap to LBA 0..4 (the GPT), the new refuses");
	OK(!herolte_ufs_wf_window_ok(UINT64_MAX - 9, 100, 0) && !herolte_ufs_wf_window_ok(UINT64_MAX - 9, 100, S9_DISK),
	    "such a window is refused at boot too");

	/* ---- boot: what ufsroot= may name ---- */
	static const char *const prot[] = { "EFS", "efs", "SEC_EFS", "CPEFS", "RADIO", "BOOT", "RECOVERY", "PARAM", "UP_PARAM",
		"CP_DEBUG", "PERSISTENT", "STEADY", "KEYSTORAGE", "NAD_REFER", "BOTA0", "BOTA1", "BOTA2", "DTB", "DTBO", "OMR",
		"HIDDEN", "DQMDBG", "BOOT_a", "RADIO_b", "XEFSY" };
	for (size_t i = 0; i < sizeof(prot) / sizeof(prot[0]); i++) {
		OK(herolte_ufs_wf_protected(prot[i]), "ufsroot=%s ufsrw=1: never writable", prot[i]);
	}
	OK(!boot_may_write("EFS", find("EFS"), 4096, 5120, S9_DISK) && !boot_may_write("RADIO", find("RADIO"), 50176, 12800, S9_DISK),
	    "FINDING: ufsroot=EFS (or RADIO) with ufsrw=1: before, EFS was opened read-write and every block of it writable; now read only");
	static const char *const open_[] = { "USERDATA", "IOS14", "SYSTEM", "CACHE", "VENDOR", "BOOT_c", "BOOTX" };
	for (size_t i = 0; i < sizeof(open_) / sizeof(open_[0]); i++) {
		OK(!herolte_ufs_wf_protected(open_[i]), "ufsroot=%s may be written", open_[i]);
	}

	/* ---- hostile GPTs ---- */
	OK(herolte_ufs_wf_gpt_ok(128, 128, 1048576), "Samsung's 128 entries of 128 bytes");
	OK(!herolte_ufs_wf_gpt_ok(8193, 128, 1048576), "8193 entries: more than the bounce buffer");
	{ volatile uint32_t nent = 33554433u, esz = 128u;
	OK(!(nent * esz > 1048576u) && !herolte_ufs_wf_gpt_ok(33554433u, 128, 1048576),
	    "FINDING: 2^25 + 1 entries: the old 32-bit product wrapped to 128 and passed (the loop then read 4 GiB past the "
	    "buffer); refused now"); }
	OK(!herolte_ufs_wf_gpt_ok(0, 128, 1048576) && !herolte_ufs_wf_gpt_ok(4, 256, 1048576), "no entries, or another size");
	load_s9();
	entry(ud, "USERDATA", 4096, 15615994);          /* USERDATA's entry made to start at EFS */
	OK(!boot_may_write("USERDATA", ud, 4096, 15615994 - 4096 + 1, S9_DISK),
	    "FINDING: USERDATA's entry over EFS (a bent GPT): before, writable from EFS's first block; now read only");
	load_s9();
	entry(ud, "USERDATA", 1999000, 15615994);       /* over OMR's end and CP_DEBUG */
	OK(!boot_may_write("USERDATA", ud, 1999000, 15615994 - 1999000 + 1, S9_DISK), "USERDATA over CP_DEBUG: read only");
	load_s9();
	entry(ud, "USERDATA", 2000768, 15620000);       /* past the LUN's end */
	OK(!boot_may_write("USERDATA", ud, 2000768, 15620000 - 2000768 + 1, S9_DISK), "USERDATA past the LUN's end: read only");
	load_s9();
	entry(find("EFS"), "EFS", 9215, 4096);          /* a protected entry whose last block is before its first */
	OK(!boot_may_write("USERDATA", ud, F, N, S9_DISK), "a bent protected entry (last before first): read only, to be safe");
	load_s9();
	entry(find("MISC"), "", 0, 0);                  /* gaps: entries removed */
	entry(find("DQMDBG"), "", 0, 0);
	OK(boot_may_write("USERDATA", ud, F, N, S9_DISK), "a GPT with gaps: USERDATA writable");
	entry(find("CACHE"), "CACHE", 2000768, 2001000); /* an unprotected partition over USERDATA's start */
	OK(boot_may_write("USERDATA", ud, F, N, S9_DISK), "an unprotected partition over USERDATA: still writable (as before)");
	load_s9();
	entry(NS9, "EFS", 3000000, 3005119);            /* a second EFS inside USERDATA */
	OK(!boot_may_write("USERDATA", ud, F, N, S9_DISK), "a second EFS entry inside USERDATA: read only");
	/* a GPT that changed since boot: the window is read once at boot (su.first_block, su.nblocks); later writes are
	 * checked against it, not against the flash's GPT */
	OK(herolte_ufs_wf_allows(true, F, N, F + N - 1, 1, MAXC) && !herolte_ufs_wf_allows(true, F, N, F + N, 1, MAXC),
	    "the window of boot bounds every write, whatever the GPT on the flash says later");

	printf("herolte ufs write filter: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
