/*
 * Host test for osfmk/arm64/sweet_cntfrq.h: the ISS the hardware reports for a
 * trapped EL0 MRS of CNTFRQ/CNTPCT/CNTVCT_EL0 is classified to the right
 * register and destination GPR, and everything else (a write, another timer
 * register, another system register, a malformed field) is left alone.
 *   cc -I osfmk -o /tmp/cntfrq_decode_test tools/tests/sweet_cntfrq/cntfrq_decode_test.c && /tmp/cntfrq_decode_test
 */
#include <stdio.h>
#include <stdint.h>
#include "arm64/sweet_cntfrq.h"

/* Build the 25-bit ISS of an EC-0x18 MSR/MRS: Op0 [21:20], Op2 [19:17],
 * Op1 [16:14], CRn [13:10], Rt [9:5], CRm [4:1], Direction [0] (1 = read). */
static uint32_t
iss_for(unsigned op0, unsigned op1, unsigned crn, unsigned crm, unsigned op2, unsigned rt, unsigned dir)
{
	return (op0 << 20) | (op2 << 17) | (op1 << 14) | (crn << 10) | (rt << 5) | (crm << 1) | dir;
}

static int fails;

static void
expect(const char *what, uint32_t iss, sweet_cntfrq_reg_t want_reg, unsigned want_rt)
{
	unsigned got_rt = 99;
	sweet_cntfrq_reg_t got = sweet_cntfrq_classify(iss, &got_rt);
	if (got != want_reg || (want_reg != SWEET_CNTFRQ_REG_NONE && got_rt != want_rt)) {
		printf("FAIL %s: iss 0x%07x -> reg %d rt %u, want reg %d rt %u\n",
		    what, iss, (int)got, got_rt, (int)want_reg, want_rt);
		fails++;
	}
}

int
main(void)
{
	/* Every GPR, each of the three readable registers, direction = read. */
	for (unsigned rt = 0; rt < 32; rt++) {
		expect("mrs cntfrq_el0", iss_for(3, 3, 14, 0, 0, rt, 1), SWEET_CNTFRQ_REG_FRQ, rt);
		expect("mrs cntpct_el0", iss_for(3, 3, 14, 0, 1, rt, 1), SWEET_CNTFRQ_REG_PCT, rt);
		expect("mrs cntvct_el0", iss_for(3, 3, 14, 0, 2, rt, 1), SWEET_CNTFRQ_REG_VCT, rt);
	}

	/* A write (MSR) of the same encodings is never ours. */
	expect("msr cntfrq_el0 (write)", iss_for(3, 3, 14, 0, 0, 8, 0), SWEET_CNTFRQ_REG_NONE, 0);
	expect("msr cntvct_el0 (write)", iss_for(3, 3, 14, 0, 2, 8, 0), SWEET_CNTFRQ_REG_NONE, 0);

	/* Other Op2 under C14_C0: CNTVCTSS (op2=6), and the undefined 3/4/5/7 slots. */
	expect("c14_c0 op2=3", iss_for(3, 3, 14, 0, 3, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);
	expect("c14_c0 op2=6 (cntvctss)", iss_for(3, 3, 14, 0, 6, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);
	expect("c14_c0 op2=7", iss_for(3, 3, 14, 0, 7, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);

	/* The physical/virtual timer control & compare registers live at C14 with
	 * CRm != 0 (CNTP_* at C14_C2, CNTV_* at C14_C3): not ours. */
	expect("cntp_ctl_el0", iss_for(3, 3, 14, 2, 1, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);
	expect("cntv_ctl_el0", iss_for(3, 3, 14, 3, 1, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);

	/* Wrong Op0 / Op1 with an otherwise-matching shape. */
	expect("op0=2 near-miss", iss_for(2, 3, 14, 0, 0, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);
	expect("op1=0 near-miss", iss_for(3, 0, 14, 0, 0, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);

	/* A different system register that also traps EC 0x18: CTR_EL0 (3,3,C0,C0,1). */
	expect("mrs ctr_el0", iss_for(3, 3, 0, 0, 1, 5, 1), SWEET_CNTFRQ_REG_NONE, 0);

	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
