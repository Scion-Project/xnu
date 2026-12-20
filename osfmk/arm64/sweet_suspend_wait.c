/*
 * SWEET SUSPEND: the boot CPU's wait for a wake source in a system sleep (sweetsleep= bit 0), from
 * sweet_suspend_quiesce() in osfmk/arm64/sweet_suspend.c. The wake sources and their order are
 * hakios.sweet_suspend_hw.h's (scion-kernel drivers/power/exynos/).
 *
 * Interrupts are masked (DAIF.I) on this CPU; the virtual timer, enabled and unmasked at the timer itself, still ends a
 * WFI, so each turn reads the pins and the GIC's pending bits and sets the next turn. Nothing here takes a lock or
 * prints. WDT1 is fed on every turn: the tick that feeds it awake cannot run here, and a wait that stops turning is
 * reset 80 s later.
 */
#include <arm64/sweet_suspend.h>

#if SWEET_SUSPEND
#include <mach/mach_types.h>
#include <machine/atomic.h>               /* ISB_SY */
#include <arm64/proc_reg.h>
#include <arm64/sweet_suspend_priv.h>
#include <pexpert/arm64/sweet_gic.h>

/* bsd/dev/starlte_reboot.c (sys/hakios.starlte_reboot.h) */
extern void starlte_hwdog_sleep_feed(void);

static uint32_t
sws_collect_wake_spis(void)
{
	static const uint32_t ids[] = {
		SWS_INTID_POWER, SWS_INTID_BIXBY, SWS_INTID_PMIC, SWS_INTID_RTC_ALARM,
		SWS_INTID_WLAN_WAKE, SWS_INTID_PCIE_WAKE, SWS_INTID_PCIE_RC,
		SWS_INTID_MODEM_IPC, SWS_INTID_MODEM_ACTIVE, SWS_INTID_MODEM_FAIL,
		SWS_INTID_MCT_G0
	};
	uint32_t mask = 0u;
	for (unsigned int i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		if (starlte_gic_spi_is_pending(ids[i])) {
			mask |= sws_intid_to_wspi_bit(ids[i]);
		}
	}
	return mask;
}

enum sws_wake_reason
sws_wait_for_wake(const struct sws_wait *w)
{
	/* Snapshot GPA0 at entry so an unserviced pre-existing low PMIC_IRQB (GPA0-1) never loops wakeups. */
	uint32_t gpa0_entry = w->alive != 0 ? sws_rd(w->alive, SWS_GPA0_DAT) : 0xffu;
	/* USB (bit 7): the controller's event count at entry; only events added while asleep wake it. */
	uint32_t usb_entry = w->dwc3 != 0 ? sws_rd(w->dwc3, SWS_DWC3_GEVNTCOUNT) : 0xffffffffu;

	__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
	__builtin_arm_wsr64("CNTP_CTL_EL0", 0ULL);
	__builtin_arm_isb(ISB_SY);
	sws_bc_mark_locked(SWS_BC_WFI_ENTER, w->cpu);

	enum sws_wake_reason reason = SWS_WAKE_NONE;
	uint32_t wfi_ticks = 0u;
	for (;;) {
		starlte_hwdog_sleep_feed();     /* WDT1 (80 s): fed while this loop turns, every 50 ms at most */
		uint64_t now_cnt = __builtin_arm_rsr64("CNTVCT_EL0");
		uint32_t gpa0 = w->alive != 0 ?
		    (sws_rd(w->alive, SWS_GPA0_DAT) | (~gpa0_entry & SWS_PIN_PMIC_GPA0)) : 0xffu;
		uint32_t gpa2 = w->alive != 0 ? sws_rd(w->alive, SWS_GPA2_DAT) : 0xffu;
		uint32_t wspi = sws_collect_wake_spis();
		if (w->dwc3 != 0 && sws_usb_events_new(usb_entry, sws_rd(w->dwc3, SWS_DWC3_GEVNTCOUNT))) {
			wspi |= SWS_WSPI_USB;
		}
		bool auto_exp = (w->auto_deadline != 0ULL && now_cnt >= w->auto_deadline);
		reason = sws_decode_wake_reason(gpa0, gpa2, wspi, auto_exp);
		if (reason != SWS_WAKE_NONE) {
			break;
		}
		if (++wfi_ticks >= 20u) {
			wfi_ticks = 0u;
			sws_bc_mark_locked(SWS_BC_WFI_TICK, w->cpu);
		}
		uint64_t next = now_cnt + w->tick;
		if (w->auto_deadline != 0ULL && w->auto_deadline < next) {
			next = w->auto_deadline;
		}
		__builtin_arm_wsr64("CNTV_CVAL_EL0", next);
		__builtin_arm_wsr64("CNTV_CTL_EL0", 1ULL);     /* ENABLE=1, IMASK=0: wakes WFI with DAIF.I=1 */
		__builtin_arm_isb(ISB_SY);
		__builtin_arm_wfi();
		__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
		__builtin_arm_isb(ISB_SY);
	}
	return reason;
}
#endif /* SWEET_SUSPEND */
