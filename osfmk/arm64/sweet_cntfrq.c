/*
 * sweetcntfrq= : trap-and-emulate EL0 reads of the ARM generic-timer registers
 * on the Galaxy S9, where the firmware leaves CNTFRQ_EL0 reading 0.
 * See osfmk/arm64/sweet_cntfrq.h for the why. Off by default.
 *
 * When on, user_timebase_type() (machine_routines.c) reports USER_TIMEBASE_NONE,
 * so _enable_timebase_event_stream() leaves CNTKCTL_EL1.PL0PCTEN/PL0VCTEN
 * cleared and an EL0 `mrs ..., CNTFRQ/CNTPCT/CNTVCT_EL0` traps as EC 0x18.
 * sleh_synchronous() calls sweet_cntfrq_try_emulate() at the MSR-trap case
 * before the normal handler, and we return the right value, advance the PC and
 * count the read.
 */
#include <arm64/sweet_cntfrq.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)

#include <mach/mach_types.h>
#include <mach/arm/thread_status.h>
#include <arm64/proc_reg.h>
#include <arm/thread.h>
#include <pexpert/pexpert.h>
#include <os/atomic_private.h>

/* kern.sweet_cnt_{frq,vct,pct}: how many EL0 reads of each we emulated
 * (surfaced as sysctls in bsd/dev/starlte_cntfrq.c). */
uint64_t sweet_cnt_frq, sweet_cnt_vct, sweet_cnt_pct;

/* -1 = not yet parsed, 0 = off, 1 = on. Parsed once from boot-args. */
static int sweet_cntfrq_state = -1;

bool
sweet_cntfrq_enabled(void)
{
	int s = os_atomic_load(&sweet_cntfrq_state, acquire);
	if (__improbable(s < 0)) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("sweetcntfrq", &v, sizeof(v));
		s = v ? 1 : 0;
		os_atomic_store(&sweet_cntfrq_state, s, release);
	}
	return s != 0;
}

bool
sweet_cntfrq_force_trap(void)
{
	return sweet_cntfrq_enabled();
}

/* The frequency CNTFRQ_EL0 should have reported: the counter's real rate. */
static uint64_t
sweet_cntfrq_hz(void)
{
	uint64_t hz = gPEClockFrequencyInfo.timebase_frequency_hz;
	return hz ? hz : (uint64_t)SWEET_CNTFRQ_HZ;
}

/* Write a result into the destination GPR; r == 31 is XZR (discarded). */
static void
sweet_cntfrq_reg_put(arm_saved_state_t *state, unsigned int r, uint64_t v)
{
	arm_saved_state64_t *s = saved_state64(state);
	if (r < 29) {
		s->x[r] = v;
	} else if (r == 29) {
		s->fp = v;
	} else if (r == 30) {
		s->lr = v;
	}
	/* r == 31: XZR, result discarded */
}

bool
sweet_cntfrq_try_emulate(arm_saved_state_t *state, uint64_t esr)
{
	if (__probable(!sweet_cntfrq_enabled())) {
		return false;
	}
	if (!is_saved_state64(state)) {
		return false;
	}

	unsigned int rt = 0;
	sweet_cntfrq_reg_t reg = sweet_cntfrq_classify((uint32_t)ESR_ISS(esr), &rt);
	uint64_t value;

	switch (reg) {
	case SWEET_CNTFRQ_REG_FRQ:
		value = sweet_cntfrq_hz();
		os_atomic_inc(&sweet_cnt_frq, relaxed);
		break;
	case SWEET_CNTFRQ_REG_PCT:
		value = __builtin_arm_rsr64("CNTPCT_EL0");
		os_atomic_inc(&sweet_cnt_pct, relaxed);
		break;
	case SWEET_CNTFRQ_REG_VCT:
		value = __builtin_arm_rsr64("CNTVCT_EL0");
		os_atomic_inc(&sweet_cnt_vct, relaxed);
		break;
	default:
		return false;                   /* some other trapped system register */
	}

	sweet_cntfrq_reg_put(state, rt, value);
	set_saved_state_pc(state, get_saved_state_pc(state) + 4);
	return true;
}

#endif /* SWEET || A5XELTE */
