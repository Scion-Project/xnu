/*
 * The user-instruction emulator, osfmk/arm64/sweet_a64e.c (SWEET and A5XELTE boards, so the Galaxy S9): what the S9's
 * Mongoose M3 cores lack (LSE, LRCPC, FP16, DotProd ...) emulated or sent to an A55, the arm64e PAC instructions emulated
 * everywhere, and the tables that count it all. The trap path (osfmk/arm64/sleh.c) calls in; the STARLTE TOP/A64E/LSE
 * reports (bsd/dev/starlte_smp.c) read and reset the tables, and the profiler (osfmk/arm64/sweet_prof.c) its retries.
 * The counts are racy on purpose: diagnostics only. The same file holds the hang watchdog's sign of life.
 */
#ifndef _ARM64_SWEET_A64E_H_
#define _ARM64_SWEET_A64E_H_

#include <stdbool.h>
#include <stdint.h>
#include <mach/mach_types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct arm_saved_state;

/* the trap path (sleh.c) */
bool sweet_a64e_emulate(struct arm_saved_state *state, uint32_t instr);     /* true: emulated, the PC moved on */
bool sweet_a55_retry_ok(uint32_t w, thread_t th, uint64_t pc);              /* an M3-only fault seen on an A55: retry it */
void sweet_m3_pin_note(thread_t th);                                        /* a thread pinned to an A55 */
void sweet_m3_unpin_check(thread_t th);                                     /* sweetm3unpin: release a soft pin */
void sweet_m3_residual_note(uint32_t w);                                    /* an instruction an M3 lacks, by class */

/* sweetucache (sweet_ucache.h): EL0 cache maintenance done by the kernel on the M3s */
void sweet_ucache_cpu_init(void);                                           /* each core, after its reset */
int sweet_ucache_emulate(struct arm_saved_state *state, uint64_t esr, uint64_t *fault_addr); /* 1 done, -1 fault, 0 not ours */
extern uint64_t sweet_ucache_ops[4], sweet_ucache_faults;
int sweet_copy_ucache(user_addr_t user_addr, int op, uint64_t step);      /* copyio.c: 0 or an errno */

/* the tables, for the reports (bsd/dev/starlte_smp.c) */
#define SWEET_A64E_PIDS         32
#define SWEET_A64E_SITES        512
#define SWEET_LSE_SITES         512
#define SWEET_M3_RESIDUAL_N     16
struct sweet_a64e_pid { int pid; uint64_t count; };
struct sweet_a64e_site { uint64_t pc, count; uint32_t insn; };
struct sweet_lse_site { uint64_t pc, count; int pid; };     /* pid: the last process that trapped there */
extern uint64_t sweet_a64e_counts[8];
extern struct sweet_a64e_pid sweet_a64e_pids[SWEET_A64E_PIDS];
extern struct sweet_a64e_site sweet_a64e_sites[SWEET_A64E_SITES];
extern uint64_t sweet_lse_counts[4];                        /* CAS, CASP, LD<op>/SWP, LDAPR */
extern struct sweet_lse_site sweet_lse_sites[SWEET_LSE_SITES];
extern uint64_t sweet_m3_pins, sweet_m3_unpins;
extern uint64_t sweet_m3_residual[SWEET_M3_RESIDUAL_N];
extern const char * const sweet_m3_residual_name[SWEET_M3_RESIDUAL_N];
extern uint64_t sweet_a55_retries;

/* 0 while the hang watchdog (boot-arg sweetwdog=) waits for a system call; the trap path sets it back to 1 */
extern volatile uint32_t sweet_wdog_mark;

/* user-memory compare-and-swap for the LSE emulation (copyio.c): 0 or an errno; *old (old[2]) = the value seen */
int sweet_copy_cas64(user_addr_t user_addr, uint64_t expected, uint64_t desired, uint64_t *old);
int sweet_copy_cas128(user_addr_t user_addr, const uint64_t expected[2], const uint64_t desired[2], uint64_t old[2]);

#ifdef __cplusplus
}
#endif

#endif /* _ARM64_SWEET_A64E_H_ */
