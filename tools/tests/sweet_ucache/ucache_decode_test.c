/*
 * Host test for osfmk/arm64/sweet_ucache.h: the ESRs the hardware reports for trapped EL0 system instructions
 * are decoded to the right cache operation and register, and everything else is left alone.
 *   cc -I osfmk -o /tmp/ucache_decode_test tools/tests/sweet_ucache/ucache_decode_test.c && /tmp/ucache_decode_test
 */
#include <stdio.h>
#include <stdint.h>
#include "arm64/sweet_ucache.h"

/* the ESR (EC 0x18, IL 1) for "SYS #op1, Cn, Cm, #op2, Xt" (dir 0) or "MRS Xt, S<op0>_<op1>_Cn_Cm_<op2>" (dir 1) */
static uint64_t
esr_for(unsigned op0, unsigned op1, unsigned crn, unsigned crm, unsigned op2, unsigned rt, unsigned dir)
{
	uint32_t iss = (op0 << 20) | (op2 << 17) | (op1 << 14) | (crn << 10) | (rt << 5) | (crm << 1) | dir;
	return (0x18ull << 26) | (1ull << 25) | iss;
}

static int fails;
static void
expect(const char *what, uint64_t esr, int op, unsigned rt)
{
	unsigned got_rt = 99;
	int got = sweet_ucache_decode(esr, &got_rt);
	if (got != op || (op != SWEET_UCACHE_NONE && got_rt != rt)) {
		printf("FAIL %s: esr 0x%llx -> op %d rt %u, want op %d rt %u\n", what, (unsigned long long)esr, got, got_rt, op, rt);
		fails++;
	}
}

int
main(void)
{
	for (unsigned rt = 0; rt < 32; rt++) {
		expect("ic ivau", esr_for(1, 3, 7, 5, 1, rt, 0), SWEET_UCACHE_IC_IVAU, rt);
		expect("dc cvau", esr_for(1, 3, 7, 11, 1, rt, 0), SWEET_UCACHE_DC_CVAU, rt);
		expect("dc cvac", esr_for(1, 3, 7, 10, 1, rt, 0), SWEET_UCACHE_DC_CVAC, rt);
		expect("dc civac", esr_for(1, 3, 7, 14, 1, rt, 0), SWEET_UCACHE_DC_CIVAC, rt);
	}
	expect("dc zva (DZE, not ours)", esr_for(1, 3, 7, 4, 1, 3, 0), SWEET_UCACHE_NONE, 0);
	expect("dc cvap", esr_for(1, 3, 7, 12, 1, 3, 0), SWEET_UCACHE_NONE, 0);
	expect("dc cvadp", esr_for(1, 3, 7, 13, 1, 3, 0), SWEET_UCACHE_NONE, 0);
	expect("ic iallu (EL1 only, op1 0)", esr_for(1, 0, 7, 5, 0, 31, 0), SWEET_UCACHE_NONE, 0);
	expect("dc ivac (op1 0)", esr_for(1, 0, 7, 6, 1, 3, 0), SWEET_UCACHE_NONE, 0);
	expect("mrs ctr_el0 (UCT)", esr_for(3, 3, 0, 0, 1, 3, 1), SWEET_UCACHE_NONE, 0);
	expect("msr dit", esr_for(3, 3, 4, 2, 5, 3, 0), SWEET_UCACHE_NONE, 0);
	expect("ic ivau with the read bit", esr_for(1, 3, 7, 5, 1, 3, 1), SWEET_UCACHE_NONE, 0);
	uint64_t not_msr = (0x20ull << 26) | (esr_for(1, 3, 7, 5, 1, 3, 0) & 0x1ffffff);
	expect("ic ivau's ISS under another EC", not_msr, SWEET_UCACHE_NONE, 0);

	/* CTR_EL0: IminLine [3:0], DminLine [19:16], log2 of 4-byte words */
	struct { uint64_t ctr, step; } c[] = {
		{ 0x84448004ull, 64 },  /* Cortex-A55: 64-byte lines */
		{ (4ull << 16) | 3, 32 },  /* a 32-byte I line: the smaller */
		{ (3ull << 16) | 4, 32 },
		{ (6ull << 16) | 6, 64 },  /* 256-byte lines: one step covers the 64-byte granule */
		{ 0, 4 },
	};
	for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		if (sweet_ucache_step(c[i].ctr) != c[i].step) {
			printf("FAIL step for CTR 0x%llx: %llu, want %llu\n", (unsigned long long)c[i].ctr,
			    (unsigned long long)sweet_ucache_step(c[i].ctr), (unsigned long long)c[i].step);
			fails++;
		}
	}
	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
