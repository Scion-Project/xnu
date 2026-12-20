/*
 * sweet: user-mode cache maintenance for code written at run time on the Galaxy S9's Mongoose M3 cores.
 *
 * iOS's sys_icache_invalidate() (libsystem_platform) issues only IC IVAU over the range: Apple's cores, and the
 * S9's Cortex-A55s, fetch instructions coherently with their data caches. The M3s do not (CLIDR LoUU 1): code a
 * JIT has just written can sit in the writing core's L1 data cache while an M3 fetches the old bytes from L2, so
 * JavaScriptCore's and WebKit's freshly compiled code can run stale. iOS 16.5 on this phone hit it (every
 * WebContent process died at its first JIT page) and fixed it with HakiOS's ucache_trap.
 *
 * Boot-arg sweetucache=1 clears SCTLR_EL1.UCI on the M3 cores (=2: on every core), so EL0's cache maintenance
 * by VA traps (EC 0x18), and the kernel does it on the thread's behalf: IC IVAU becomes DC CVAU + DSB + IC IVAU +
 * DSB over the 64 bytes around the address; DC CVAU, DC CVAC and DC CIVAC are done as asked over the same 64
 * bytes. A fault becomes EXC_BAD_ACCESS, as the instruction's own fault would. Off by default (each trapped
 * line costs a trip into the kernel, about 0.65 us, and the Metal driver's DC CIVAC over each GPU buffer traps with
 * the rest: sweet_a64e.c has the measurement); kern.sweet_ucache_ic_ivau and its siblings count the operations done.
 *
 * The decoding below is plain C so a host test can check it (tools/tests/sweet_ucache/).
 */
#ifndef _ARM64_SWEET_UCACHE_H_
#define _ARM64_SWEET_UCACHE_H_

#include <stdint.h>

#define SWEET_UCACHE_NONE       (-1)
#define SWEET_UCACHE_IC_IVAU    0
#define SWEET_UCACHE_DC_CVAU    1
#define SWEET_UCACHE_DC_CVAC    2
#define SWEET_UCACHE_DC_CIVAC   3
#define SWEET_UCACHE_OPS        4
#define SWEET_UCACHE_GRANULE    64      /* bytes done per trapped instruction (iOS's loops step by 64) */

/*
 * ESR_EL1 of a trapped MSR/MRS/system instruction (EC 0x18) -> SWEET_UCACHE_* and the register holding the
 * address, or SWEET_UCACHE_NONE for anything else. ISS: Op0 [21:20], Op2 [19:17], Op1 [16:14], CRn [13:10],
 * Rt [9:5], CRm [4:1], direction [0] (0: a write/system instruction). The four are SYS #3, C7, CRm, #1.
 */
static inline int
sweet_ucache_decode(uint64_t esr, unsigned *rt)
{
	uint32_t iss = (uint32_t)(esr & 0x1ffffff);
	if (((esr >> 26) & 0x3f) != 0x18 || (iss & 1) != 0) {
		return SWEET_UCACHE_NONE;
	}
	unsigned op0 = (iss >> 20) & 3, op2 = (iss >> 17) & 7, op1 = (iss >> 14) & 7, crn = (iss >> 10) & 15;
	unsigned crm = (iss >> 1) & 15;
	if (op0 != 1 || op1 != 3 || crn != 7 || op2 != 1) {
		return SWEET_UCACHE_NONE;
	}
	*rt = (iss >> 5) & 31;
	switch (crm) {
	case 5:  return SWEET_UCACHE_IC_IVAU;
	case 11: return SWEET_UCACHE_DC_CVAU;
	case 10: return SWEET_UCACHE_DC_CVAC;
	case 14: return SWEET_UCACHE_DC_CIVAC;
	default: return SWEET_UCACHE_NONE;     /* DC ZVA (CRm 4: DZE, not UCI), DC CVAP/CVADP: left as they were */
	}
}

/* The step over the granule: the smaller of the minimum data and instruction cache lines in CTR_EL0, in bytes. */
static inline uint64_t
sweet_ucache_step(uint64_t ctr)
{
	uint64_t d = 4ull << ((ctr >> 16) & 15), i = 4ull << (ctr & 15);
	uint64_t s = d < i ? d : i;
	return s > SWEET_UCACHE_GRANULE ? SWEET_UCACHE_GRANULE : s;
}

/*
 * machine_routines_asm.s: one EL0 cache maintenance instruction (op: SWEET_UCACHE_*) over the granule at addr, a user
 * address copyio has checked, in steps of step bytes; 0 or an errno.  addr is a user_addr_t (64 bits on arm64).
 */
int _sweet_ucache_op(uint64_t addr, uint64_t op, uint64_t step);

#endif /* _ARM64_SWEET_UCACHE_H_ */
