/*
 * SWEET SUSPEND: Galaxy S9 (STARLTE, Exynos 9810) Stage A PSCI probe and Stage B suspend-to-idle (s2idle).
 * Gated off by default (sweetsleep=0); policy and state machine live in scion-kernel
 * drivers/power/exynos/hakios.sweet_suspend.h (copied to osfmk/arm64/hakios.sweet_suspend.h by profiles/ios-27.copy).
 */
#ifndef _ARM64_SWEET_SUSPEND_H_
#define _ARM64_SWEET_SUSPEND_H_

#include <pexpert/arm64/board_config.h>

#if defined(STARLTE)
#define SWEET_SUSPEND 1
#else
#define SWEET_SUSPEND 0
#endif

#if !defined(__ASSEMBLER__)
#include <sys/cdefs.h>
#include <stdint.h>
__BEGIN_DECLS
/*
 * The reason of the last system-sleep wake (enum sws_wake_reason: 1 power key, 2 Bixby key, ...), once: 0 after it has
 * been taken, and always 0 on boards without SWEET_SUSPEND. The keys driver (bsd/dev/hakios.exynos_keys.c) takes it.
 */
uint32_t sweet_suspend_take_wake(void);
__END_DECLS
#endif

#if SWEET_SUSPEND && !defined(__ASSEMBLER__)
#include <sys/cdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

__BEGIN_DECLS

/* Override Stage B auto-wake timer seconds (0 = use boot-arg sweetsleep default; 1..3600 = override). */
extern uint32_t sweet_suspend_wake_secs;

/* SweetCPU::startAll(), before sweet_c2_start(): parses sweetsleep=, maps PMU/ALIVE, runs optional PSCI probe. */
void sweet_suspend_init(void);

/* Parsed sweetsleep= bitmask (0 when absent/off). */
uint32_t sweet_suspend_mode(void);

/* True when sweetsleep= enables Stage B s2idle (bit 0 set). */
bool sweet_suspend_s2idle_enabled(void);

/* IOCPUSleepKernel() lifecycle hooks (STARLTE). */
void sweet_suspend_pre_sleep(void);
void sweet_suspend_halt_secondary(unsigned int cpu);
void sweet_suspend_console_suspended(void);
void sweet_suspend_console_resumed(void);
void sweet_suspend_post_resume(void);

/* SweetCPU::quiesceCPU() during system sleep (interrupts masked, intstack): never returns (boot resumes via arm_init_cpu). */
void sweet_suspend_quiesce(void) __dead2;

/* SweetCPU::startCPU() on resume: true if this CPU was stopped by system sleep. */
bool sweet_suspend_may_start(unsigned int cpu);

/* SweetCPU::startCPU(): wakes a WFE-parked secondary (returns true = done) or waits for CPU_OFF (returns false = run CPU_ON). */
bool sweet_suspend_wake_secondary(unsigned int cpu);

/* SweetCPU::initCPU(false): handles boot CPU resume and secondary CPU resume after Stage B sleep. */
bool sweet_suspend_cpu_back(unsigned int cpu);

/* Format telemetry for sysctl kern.hakios.suspend.stats; returns bytes written. */
size_t sweet_suspend_format(char *buf, size_t len);

__END_DECLS
#endif

#endif /* _ARM64_SWEET_SUSPEND_H_ */
