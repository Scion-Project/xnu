/*
 * The Galaxy S9's two kinds of core for XNU's Edge scheduler: the four Cortex-A55s the efficiency cluster, the four
 * Mongoose M3s the performance cluster, and which QoS prefers which (kern.hakios.amp, boot-arg amp=). The rule is
 * scion-kernel's drivers/power/exynos/hakios.amp_policy.h; osfmk/arm64/starlte_amp.c applies it.
 */
#ifndef _ARM64_STARLTE_AMP_H_
#define _ARM64_STARLTE_AMP_H_

#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_STARLTE) && !defined(__ASSEMBLER__)
#include <stdint.h>
#include <stdbool.h>

__BEGIN_DECLS
/* ml_cpu_init_completed(), once every core has registered: reads amp= and gives the policy to the scheduler */
void starlte_amp_init(void);
/* the mode in force (AMP_MODE_*) */
uint32_t starlte_amp_mode(void);
/* kern.hakios.amp: another mode at run time; false for a mode that does not exist */
bool starlte_amp_set(uint32_t mode);
/* the tuning (hakios.amp_policy.h struct amp_tune): kern.hakios.amp_e_from, amp_ui_e_from, amp_spill, amp_down */
#define STARLTE_AMP_TUNE_E_FROM         0u
#define STARLTE_AMP_TUNE_UI_E_FROM      1u
#define STARLTE_AMP_TUNE_SPILL          2u
#define STARLTE_AMP_TUNE_DOWN           3u
#define STARLTE_AMP_TUNE_MODE           0xFFFFFFFFu     /* the field left to the mode (hakios.amp_policy.h AMP_TUNE_MODE) */
uint32_t starlte_amp_tune_get(uint32_t field);
/* false for a value the field does not take; the mode in force given again */
bool starlte_amp_tune_set(uint32_t field, uint32_t value);
/* thread groups given the mode in force (kern.hakios.amp_tgs) */
uint32_t starlte_amp_thread_groups(void);
/* the governor's offer to the scheduler by the mode (hakios.amp_policy.h amp_offer, amp_ui_cpu0) */
uint32_t starlte_amp_offer(uint32_t parked, uint32_t boot);
uint32_t starlte_amp_ui_cpu0(uint32_t ui_cpu0);
#ifdef XNU_KERNEL_PRIVATE
/* sched_clutch.c, a new thread group's bucket: the processor set it prefers (fallback until the policy is given) */
uint8_t starlte_amp_home_pset(uint32_t bucket, uint8_t fallback);
/* machine_thread_group_flags_update(): a thread group's flags changed (the focal app's THREAD_GROUP_FLAGS_UI_APP) */
struct thread_group;
void starlte_amp_tg_flags(struct thread_group *tg, uint32_t flags);
#endif
__END_DECLS

#endif /* ARM64_BOARD_CONFIG_STARLTE && !__ASSEMBLER__ */
#endif /* _ARM64_STARLTE_AMP_H_ */
