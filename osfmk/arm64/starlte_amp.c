/*
 * The Galaxy S9 (Exynos 9810) as an asymmetric machine for XNU's Edge scheduler.
 *
 * The board is built with two clusters (pexpert/pexpert/arm64/board_config.h: __ARM_AMP__, MAX_CPU_CLUSTERS 2) and its
 * cores are typed by their logical number (ml_parse_cpu_topology): 0-3, the Cortex-A55s, the efficiency (E) cluster and
 * the boot cluster; 4-7, the Mongoose M3s, the performance (P) cluster. So hw.nperflevels is 2, hw.perflevel0 the M3s
 * and hw.perflevel1 the A55s, and each cluster is a processor set with its own run queues.
 *
 * On an iPhone a performance controller tells the Edge scheduler which cluster each thread group's QoS buckets prefer
 * and when a thread may spill to the other cluster. There is none here: left alone, every bucket would prefer the boot
 * cluster (the A55s) and XNU's default edges never let E work move up. This file is that controller's static part: the
 * rule of scion-kernel's drivers/power/exynos/hakios.amp_policy.h (copied in as hakios.amp_policy.h), given
 *   - to every thread group when the cores have registered (ml_cpu_init_completed) and at each kern.hakios.amp change,
 *     threads already running or queued moved to their new cluster;
 *   - to every new thread group as it is made (sched_clutch.c, its buckets' first preferred processor set);
 *   - as the edge matrix (spill and steal per bucket, the weight) and the realtime matrix.
 * The modes (boot-arg amp=, kern.hakios.amp): 0 symmetric (the default), 1 by QoS, 2 by QoS with default QoS on the
 * A55s too, 3 by QoS but the interface's thread groups (the focal app's, flagged THREAD_GROUP_FLAGS_UI_APP while it is
 * focal, and SpringBoard's and backboardd's, found by process name) wholly on the M3s; hakios.amp_policy.h says what each does. A
 * group that gains or loses the flag is given its new preferences then (starlte_amp_tg_flags). The governor (bsd/dev/hakios.exynos_cpufreq.c) offers the
 * scheduler its cores through starlte_amp_offer(): in the QoS modes every A55, and kern.hakios.ui_cpu0 stands down.
 *
 * What does not change: the logical CPU numbers (TPIDR_EL0 bits 0-11, which the cache's LSE and FP16 dual-body stubs
 * test: bit 2 set on the M3s), the FP16 pins (sleh.c binds such a thread to an A55, which the Edge scheduler honours
 * as it does any bound thread), the M3s' offline path (sweet_m3off.c) and the governor's parking, which the Edge
 * scheduler sees as cores leaving its P processor set.
 *
 * The tuning (boot-args and sysctls amp_e_from, amp_ui_e_from, amp_spill, amp_down; struct amp_tune in hakios.amp_policy.h) moves
 * where the QoS modes draw the line between the clusters without a new kernel; a change gives the mode in force again.
 *
 * A thread group made while the mode changes may keep the old mode's preferences until the next change.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <kern/sched.h>
#if !CONFIG_SCHED_EDGE
#error "STARLTE is built for the Edge scheduler (board_config.h: __ARM_AMP__)"
#endif
#include <os/atomic_private.h>
#include <kern/kern_types.h>
#include <kern/locks.h>
#include <kern/processor.h>
#include <kern/sched_clutch.h>
#include <kern/sched_rt.h>
#include <kern/thread_group.h>
#include <kern/coalition.h>
#include <kern/task.h>
#include <string.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <arm64/starlte_amp.h>
#include "hakios.amp_policy.h"

extern char *proc_name_address(void *p);

_Static_assert(AMP_BUCKETS == TH_BUCKET_SCHED_MAX, "hakios.amp_policy.h's buckets are XNU's");
_Static_assert(AMP_BUCKET_FIXPRI == TH_BUCKET_FIXPRI && AMP_BUCKET_FG == TH_BUCKET_SHARE_FG &&
    AMP_BUCKET_IN == TH_BUCKET_SHARE_IN && AMP_BUCKET_DF == TH_BUCKET_SHARE_DF &&
    AMP_BUCKET_UT == TH_BUCKET_SHARE_UT && AMP_BUCKET_BG == TH_BUCKET_SHARE_BG, "the same order");

static LCK_GRP_DECLARE(starlte_amp_grp, "starlte_amp");
static LCK_MTX_DECLARE(starlte_amp_lock, &starlte_amp_grp);   /* one change at a time */

static uint32_t amp_mode = AMP_MODE_SYMMETRIC;  /* the mode in force */
static bool amp_ready;                          /* both clusters found and the policy given once */
static pset_id_t amp_pset[2] = { PSET_ID_INVALID, PSET_ID_INVALID };    /* [AMP_E], [AMP_P] */
static uint32_t amp_tgs;                        /* thread groups given the mode in force */
static uint32_t amp_ui_tgs;                     /* of which placed as the interface's (mode 3) */
static struct amp_tune amp_tune = AMP_TUNE_DEFAULT;     /* kern.hakios.amp_e_from, amp_ui_e_from, amp_spill, amp_down */

static uint32_t
amp_type_of(pset_id_t pset_id)
{
	return pset_for_id(pset_id)->pset_type == PSET_AMP_P ? AMP_P : AMP_E;
}

/* the spill and steal edges, and the realtime ones, of a mode */
static void
amp_give_matrices(uint32_t mode)
{
	const uint64_t n = sched_num_psets;
	sched_clutch_edge edges[MAX_PSETS * MAX_PSETS * TH_BUCKET_SCHED_MAX] = {};
	bool changed[MAX_PSETS * MAX_PSETS * TH_BUCKET_SCHED_MAX] = {};
	sched_clutch_edge rt[MAX_PSETS * MAX_PSETS] = {};
	bool rt_changed[MAX_PSETS * MAX_PSETS] = {};
	uint32_t i = 0;

	/* the layout sched_edge_matrix_set() walks: source, destination, bucket */
	for (pset_id_t src = 0; src < n; src++) {
		for (pset_id_t dst = 0; dst < n; dst++) {
			for (uint32_t bucket = 0; bucket < TH_BUCKET_SCHED_MAX; bucket++, i++) {
				struct amp_edge e = amp_edge_tuned(mode, bucket, amp_type_of(src), amp_type_of(dst), &amp_tune);
				edges[i].sce_migration_allowed = e.allowed;
				edges[i].sce_steal_allowed = e.steal;
				edges[i].sce_migration_weight = e.weight;
				changed[i] = src != dst;
			}
			struct amp_edge r = amp_rt_edge(mode, amp_type_of(src), amp_type_of(dst));
			rt[src * n + dst].sce_migration_allowed = r.allowed;
			rt[src * n + dst].sce_steal_allowed = r.steal;
			rt[src * n + dst].sce_migration_weight = r.weight;
			rt_changed[src * n + dst] = src != dst;
		}
	}
	sched_edge_matrix_set(edges, changed, 0, n);
	sched_rt_matrix_set(rt, rt_changed, n);
}

/*
 * SpringBoard's and backboardd's thread groups (their jetsam coalitions'), found by process name when a mode is given:
 * thread groups have no names of their own here. With starlte_amp_lock held.
 */
#define AMP_UI_DAEMONS 4
static uint64_t amp_ui_daemon_tg[AMP_UI_DAEMONS];

static void
amp_find_ui_daemons(void)
{
	task_t task;
	uint32_t n = 0;

	bzero(amp_ui_daemon_tg, sizeof(amp_ui_daemon_tg));
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		void *p = get_bsdtask_info(task);
		const char *name = p != NULL ? proc_name_address(p) : NULL;
		if (n < AMP_UI_DAEMONS && name != NULL &&
		    (strncmp(name, "SpringBoard", 12) == 0 || strncmp(name, "backboardd", 11) == 0)) {
			amp_ui_daemon_tg[n++] = thread_group_get_id(task_coalition_get_thread_group(task));
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
}

/* the interface's thread group: the focal app's (XNU flags it while focal), SpringBoard's or backboardd's */
static bool
amp_tg_is_ui(struct thread_group *tg, uint32_t flags)
{
	uint64_t id = thread_group_get_id(tg);

	if (flags & THREAD_GROUP_FLAGS_UI_APP) {
		return true;
	}
	for (uint32_t i = 0; i < AMP_UI_DAEMONS; i++) {
		if (amp_ui_daemon_tg[i] != 0 && amp_ui_daemon_tg[i] == id) {
			return true;
		}
	}
	return false;
}

/* with starlte_amp_lock held */
static void
amp_give_tg_flags(uint32_t mode, struct thread_group *tg, uint32_t flags)
{
	pset_id_t want[TH_BUCKET_SCHED_MAX];
	bool ui = amp_tg_is_ui(tg, flags);

	for (uint32_t bucket = 0; bucket < TH_BUCKET_SCHED_MAX; bucket++) {
		want[bucket] = amp_pset[amp_home_tuned(mode, ui, bucket, &amp_tune)];
	}
	sched_edge_tg_preferred_pset_change(tg, want,
	    SCHED_PERFCONTROL_PREFERRED_PSET_MIGRATE_RUNNING | SCHED_PERFCONTROL_PREFERRED_PSET_MIGRATE_RUNNABLE);
	if (ui && mode == AMP_MODE_QOS_UI_P) {
		amp_ui_tgs++;
	}
}

static void
amp_give_tg(void *arg, __unused int index, struct thread_group *tg)
{
	amp_give_tg_flags(*(uint32_t *)arg, tg, thread_group_get_flags(tg));
	amp_tgs++;
}

/* with starlte_amp_lock held */
static void
amp_give(uint32_t mode)
{
	os_atomic_store(&amp_mode, mode, release);
	amp_give_matrices(mode);
	amp_tgs = 0;
	amp_ui_tgs = 0;
	amp_find_ui_daemons();
	thread_group_foreach(amp_give_tg, &mode);
	printf("STARLTE AMP: mode %u (%s): E pset %u (cpus %#llx), P pset %u (cpus %#llx), %u thread groups (%u interface); "
	    "on the A55s from bucket %u, the interface's from %u, spill %u, down %u\n", mode, mode == AMP_MODE_QOS ? "by QoS" : mode == AMP_MODE_QOS_DEFAULT_E ? "by QoS, default on E" :
	    mode == AMP_MODE_QOS_UI_P ? "by QoS, interface on P" : "symmetric",
	    amp_pset[AMP_E], (unsigned long long)pset_for_id(amp_pset[AMP_E])->cpu_bitmask,
	    amp_pset[AMP_P], (unsigned long long)pset_for_id(amp_pset[AMP_P])->cpu_bitmask, amp_tgs, amp_ui_tgs,
	    amp_e_from(mode, false, &amp_tune), amp_e_from(mode, true, &amp_tune), amp_spill(&amp_tune), amp_down(&amp_tune));
}

void
starlte_amp_init(void)
{
	uint32_t mode = AMP_MODE_SYMMETRIC;

	for (pset_id_t id = 0; id < sched_num_psets; id++) {
		amp_pset[amp_type_of(id)] = id;
	}
	if (amp_pset[AMP_E] == PSET_ID_INVALID || amp_pset[AMP_P] == PSET_ID_INVALID) {
		/* cpus=4 and the like: one kind of core, one processor set; nothing to place */
		printf("STARLTE AMP: one cluster (%u processor sets): no policy\n", sched_num_psets);
		return;
	}
	if (PE_parse_boot_argn("amp", &mode, sizeof(mode)) && !amp_mode_valid(mode)) {
		printf("STARLTE AMP: amp=%u is no mode: symmetric\n", mode);
		mode = AMP_MODE_SYMMETRIC;
	}
	uint32_t v;
	if (PE_parse_boot_argn("amp_e_from", &v, sizeof(v)) && amp_tune_from_valid(v)) {
		amp_tune.e_from = v;
	}
	if (PE_parse_boot_argn("amp_ui_e_from", &v, sizeof(v)) && amp_tune_from_valid(v)) {
		amp_tune.ui_e_from = v;
	}
	if (PE_parse_boot_argn("amp_spill", &v, sizeof(v)) && amp_tune_spill_valid(v)) {
		amp_tune.spill = v;
	}
	if (PE_parse_boot_argn("amp_down", &v, sizeof(v)) && amp_tune_down_valid(v)) {
		amp_tune.down = v;
	}
	lck_mtx_lock(&starlte_amp_lock);
	os_atomic_store(&amp_ready, true, release);
	amp_give(mode);
	lck_mtx_unlock(&starlte_amp_lock);
}

uint32_t
starlte_amp_mode(void)
{
	return os_atomic_load(&amp_mode, acquire);
}

bool
starlte_amp_set(uint32_t mode)
{
	if (!amp_mode_valid(mode)) {
		return false;
	}
	if (!os_atomic_load(&amp_ready, acquire)) {
		return mode == AMP_MODE_SYMMETRIC;      /* one cluster: only symmetric exists */
	}
	lck_mtx_lock(&starlte_amp_lock);
	if (mode != amp_mode) {
		amp_give(mode);
	}
	lck_mtx_unlock(&starlte_amp_lock);
	return true;
}

uint32_t
starlte_amp_tune_get(uint32_t field)
{
	return field == STARLTE_AMP_TUNE_E_FROM ? amp_tune.e_from : field == STARLTE_AMP_TUNE_UI_E_FROM ? amp_tune.ui_e_from :
	       field == STARLTE_AMP_TUNE_SPILL ? amp_tune.spill : amp_tune.down;
}

bool
starlte_amp_tune_set(uint32_t field, uint32_t value)
{
	bool ok = field == STARLTE_AMP_TUNE_SPILL ? amp_tune_spill_valid(value) : field == STARLTE_AMP_TUNE_DOWN ?
	    amp_tune_down_valid(value) : amp_tune_from_valid(value);

	if (field > STARLTE_AMP_TUNE_DOWN || !ok) {
		return false;
	}
	lck_mtx_lock(&starlte_amp_lock);
	if (field == STARLTE_AMP_TUNE_E_FROM) {
		amp_tune.e_from = value;
	} else if (field == STARLTE_AMP_TUNE_UI_E_FROM) {
		amp_tune.ui_e_from = value;
	} else if (field == STARLTE_AMP_TUNE_SPILL) {
		amp_tune.spill = value;
	} else {
		amp_tune.down = value;
	}
	if (os_atomic_load(&amp_ready, acquire) && amp_mode != AMP_MODE_SYMMETRIC) {
		amp_give(amp_mode);     /* the mode in force again, with the new tuning */
	}
	lck_mtx_unlock(&starlte_amp_lock);
	return true;
}

uint32_t
starlte_amp_thread_groups(void)
{
	return amp_tgs;
}

uint32_t
starlte_amp_offer(uint32_t parked, uint32_t boot)
{
	return amp_offer(starlte_amp_mode(), parked, boot);
}

uint32_t
starlte_amp_ui_cpu0(uint32_t ui_cpu0)
{
	return amp_ui_cpu0(starlte_amp_mode(), ui_cpu0);
}

/*
 * Called with the thread group flags lock held (thread_group_set_flags_locked), from paths that may hold other locks
 * (tasks_threads_lock among them, which amp_give takes inside starlte_amp_lock): so only try. When a mode change holds
 * the lock, its walk gives this group the preferences its new flags call for, unless the walk has passed it already;
 * then the group keeps the previous ones until its next flag change.
 */
void
starlte_amp_tg_flags(struct thread_group *tg, uint32_t flags)
{
	if (!os_atomic_load(&amp_ready, acquire) || starlte_amp_mode() != AMP_MODE_QOS_UI_P) {
		return;
	}
	if (!lck_mtx_try_lock(&starlte_amp_lock)) {
		return;
	}
	if (amp_mode == AMP_MODE_QOS_UI_P) {
		amp_give_tg_flags(amp_mode, tg, flags);
	}
	lck_mtx_unlock(&starlte_amp_lock);
}

uint8_t
starlte_amp_home_pset(uint32_t bucket, uint8_t fallback)
{
	if (!os_atomic_load(&amp_ready, acquire) || bucket >= TH_BUCKET_SCHED_MAX) {
		return fallback;
	}
	return amp_pset[amp_home_tuned(starlte_amp_mode(), false, bucket, &amp_tune)];
}

#endif /* ARM64_BOARD_CONFIG_STARLTE */
