/*
 * sweetcntfrq= : trap-and-emulate EL0 reads of the ARM generic-timer registers
 * on the Galaxy S9 (STARLTE), where the firmware leaves CNTFRQ_EL0 reading 0.
 *
 * On this SoC the firmware never programmes CNTFRQ_EL0 and EL1 cannot write it,
 * so a user-space `mrs xN, CNTFRQ_EL0` reads 0. The counter itself is correct
 * (CNTVCT_EL0 ticks at 26 MHz), but any EL0 code that reads the frequency and
 * divides by it gets +inf (floating point) or 0 (integer) -- e.g. WebKit's WTF
 * monotonic clock, which caches 1e9/CNTFRQ as ns-per-tick and sends Safari into
 * a relaunch loop. The shared-cache patch pass (scion-kernel
 * tools/ios27/speed/cntfrq-fix.py) fixes the readers that are present in the
 * cache ahead of time; this is the run-time fallback for everything else
 * (JIT-compiled code, on-disk binaries with an unusual shape), behind a
 * boot-arg and OFF by default.
 *
 * The classify step below is pure (no kernel state) so it can be unit-tested on
 * the host; the kernel-only glue is declared under #ifdef KERNEL.
 */
#ifndef _ARM64_SWEET_CNTFRQ_H_
#define _ARM64_SWEET_CNTFRQ_H_

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The S9's generic counter runs at 26 MHz (mach_timebase_info 500/13). This is
 * what CNTFRQ_EL0 should report; the firmware never set it. One named constant,
 * matching the frequency baked by tools/ios27/speed/cntfrq-fix.py.
 */
#define SWEET_CNTFRQ_HZ   26000000u

/* Which EL0 timer register an MSR/MRS trap (ESR EC 0x18) names, if any. */
typedef enum {
	SWEET_CNTFRQ_REG_NONE = 0,  /* not one of ours, or not a read: pass through  */
	SWEET_CNTFRQ_REG_FRQ,       /* CNTFRQ_EL0   S3_3_C14_C0_0                     */
	SWEET_CNTFRQ_REG_PCT,       /* CNTPCT_EL0   S3_3_C14_C0_1                     */
	SWEET_CNTFRQ_REG_VCT,       /* CNTVCT_EL0   S3_3_C14_C0_2                     */
} sweet_cntfrq_reg_t;

/*
 * ISS (ESR_EL1[24:0]) field layout for EC 0x18, an AArch64 MSR/MRS of a system
 * register:
 *   [21:20] Op0   [19:17] Op2   [16:14] Op1   [13:10] CRn
 *   [9:5]   Rt    [4:1]   CRm    [0] Direction (0 = write/MSR, 1 = read/MRS)
 */
#define SWEET_CNTFRQ_ISS_OP0(iss)   (((iss) >> 20) & 0x3u)
#define SWEET_CNTFRQ_ISS_OP2(iss)   (((iss) >> 17) & 0x7u)
#define SWEET_CNTFRQ_ISS_OP1(iss)   (((iss) >> 14) & 0x7u)
#define SWEET_CNTFRQ_ISS_CRN(iss)   (((iss) >> 10) & 0xfu)
#define SWEET_CNTFRQ_ISS_RT(iss)    (((iss) >>  5) & 0x1fu)
#define SWEET_CNTFRQ_ISS_CRM(iss)   (((iss) >>  1) & 0xfu)
#define SWEET_CNTFRQ_ISS_READ(iss)  ((iss) & 0x1u)

/*
 * Classify an EC-0x18 ISS. When the trap is a *read* (MRS) of
 * CNTFRQ/CNTPCT/CNTVCT_EL0, return the register and write the destination GPR
 * number (0-31, where 31 is XZR) to *rt_out. For a write, any other system
 * register, or a malformed encoding, return SWEET_CNTFRQ_REG_NONE and leave
 * *rt_out untouched. Pure -- no kernel state -- so it unit-tests on the host.
 *
 * The three registers share Op0=3, Op1=3, CRn=14, CRm=0 and differ only in Op2
 * (0/1/2); every other Op2 under C14_C0 (CTL/TVAL/CVAL and the EL1 phys timer)
 * is deliberately not ours and falls through to the kernel's normal handler.
 */
static inline sweet_cntfrq_reg_t
sweet_cntfrq_classify(uint32_t iss, unsigned int *rt_out)
{
	if (!SWEET_CNTFRQ_ISS_READ(iss)) {
		return SWEET_CNTFRQ_REG_NONE;           /* MSR write: never ours */
	}
	if (SWEET_CNTFRQ_ISS_OP0(iss) != 3u ||
	    SWEET_CNTFRQ_ISS_OP1(iss) != 3u ||
	    SWEET_CNTFRQ_ISS_CRN(iss) != 14u ||
	    SWEET_CNTFRQ_ISS_CRM(iss) != 0u) {
		return SWEET_CNTFRQ_REG_NONE;
	}

	sweet_cntfrq_reg_t reg;
	switch (SWEET_CNTFRQ_ISS_OP2(iss)) {
	case 0: reg = SWEET_CNTFRQ_REG_FRQ; break;
	case 1: reg = SWEET_CNTFRQ_REG_PCT; break;
	case 2: reg = SWEET_CNTFRQ_REG_VCT; break;
	default: return SWEET_CNTFRQ_REG_NONE;      /* CTL/TVAL/CVAL etc.: not ours */
	}

	*rt_out = SWEET_CNTFRQ_ISS_RT(iss);
	return reg;
}

#ifdef KERNEL

#include <mach/arm/thread_status.h>

/* True when boot-args carry sweetcntfrq=1 (parsed once, cached). Default off. */
bool sweet_cntfrq_enabled(void);

/*
 * True when EL0 timer reads should be made to trap: this returns the same
 * value as sweet_cntfrq_enabled(). user_timebase_type() consults it so that,
 * when on, it reports USER_TIMEBASE_NONE and _enable_timebase_event_stream()
 * leaves CNTKCTL_EL1.PL0PCTEN/PL0VCTEN cleared -- which is what makes an EL0
 * `mrs ..., CNTFRQ/CNTPCT/CNTVCT_EL0` trap in the first place.
 */
bool sweet_cntfrq_force_trap(void);

/*
 * Handle one EL0 EC-0x18 trap. Returns true when it was a read of one of our
 * three registers: the value is written to the destination GPR, the PC is
 * advanced past the instruction, a counter is bumped, and the caller must
 * return without raising an exception. Returns false otherwise (feature off,
 * or some other trapped system register) so the caller falls through to the
 * normal MSR-trap path. Safe to call on every EC-0x18 trap.
 */
bool sweet_cntfrq_try_emulate(arm_saved_state_t *state, uint64_t esr);

/* How many EL0 reads of each register were emulated (sweet_cntfrq.c); bsd/dev/starlte_cntfrq.c shows them as
 * kern.sweet_cnt_{frq,vct,pct}. */
extern uint64_t sweet_cnt_frq, sweet_cnt_vct, sweet_cnt_pct;

#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _ARM64_SWEET_CNTFRQ_H_ */
