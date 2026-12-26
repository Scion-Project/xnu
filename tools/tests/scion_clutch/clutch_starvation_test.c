/*
 * Test for clutch_pending_floor in osfmk/kern/sched_clutch.c, with the scheduler's code itself and a mock clock: run.sh.
 *
 * One CPU, 600 seconds. One thread group never blocks; N others use 2 ms of CPU and block for 8 ms, more than the CPU can give.
 * Before they come the first group had the CPU for itself for a while. "stock" switches the change off: from 3 seconds on, the group
 * has to starve (or this test shows nothing). "fixed": it never waits longer than MAX_WAIT.
 */
#include "sched_clutch_harness.c"

#define TURN            2               /* ms */
#define SPAN            600000          /* ms */
#define MAX_WAIT        5000            /* ms */

static void
use_cpu(test_thread_t t)
{
	uint64_t used;
	clock_interval_to_absolutetime_interval(TURN, 1000 * 1000, &used);
	sched_clutch_cpu_usage_update(t, used);
}

static void
wake(test_thread_t t)
{
	sched_clutch_thread_run_bucket_incr(t, ((thread_t)t)->th_sched_bucket);
	enqueue_thread(default_target, t);
}

/* what sched_clutch_thread_update_scan() does every 125 ms for a clutch bucket with runnable threads */
static void
tick(test_thread_t t)
{
	sched_clutch_bucket_t b = sched_clutch_bucket_for_thread(&sched_boot_pset->pset_clutch_root, t);
	if (b->scb_thr_count != 0) {
		sched_clutch_bucket_group_timeshare_update(b->scb_group, b, mach_absolute_time());
	}
}

static test_thread_t
new_group(void)
{
	return create_thread(TH_BUCKET_SHARE_DF, create_tg(INITIAL_INTERACTIVITY_SCORE), BASEPRI_DEFAULT);
}

/* the longest time the group that never blocks waited, in ms */
static int
longest_wait(int n, int alone)
{
	test_thread_t hog = new_group(), other[n];
	int wakes_at[n], last = 0, wait = 0, turns = 0, end = alone + SPAN;

	for (int i = 0; i < n; i++) {
		other[i] = new_group();
		wakes_at[i] = alone;
	}
	wake(hog);
	for (int ms = 0; ms < end; ms += TURN) {
		for (int i = 0; i < n; i++) {
			if (wakes_at[i] == ms) {
				wake(other[i]);
			}
			if (ms % 124 == 0) {
				tick(other[i]);
			}
		}
		if (ms % 124 == 0) {
			sched_tick++;
			tick(hog);
		}
		test_thread_t t = impl_cpu_dequeue_thread(0);
		increment_mock_time_us(TURN * 1000);
		use_cpu(t);
		if (t == hog) {
			wait = MAX(wait, ms - last);
			last = ms;
			turns += ms >= alone;
			enqueue_thread(default_target, t);
			continue;
		}
		for (int i = 0; i < n; i++) {
			if (t == other[i]) {
				sched_clutch_thread_run_bucket_decr(t, ((thread_t)t)->th_sched_bucket);
				wakes_at[i] = ms + 5 * TURN;
			}
		}
	}
	wait = MAX(wait, end - last);
	printf("%2d others, %5d ms alone before: %5.2f %% of the CPU, longest wait %5.1f s\n", n, alone, 100. * turns * TURN / SPAN, wait / 1000.);
	/* leave the run queue empty for the next one */
	while (impl_cpu_dequeue_thread(0) != NULL) {
	}
	return wait;
}

int
main(int argc, char **argv)
{
	int bad = 0;
	bool stock = argc > 1 && strcmp(argv[1], "stock") == 0;

	clutch_pending_floor = !stock;
	init_runqueue_harness();
	puts(stock ? "stock" : "fixed");
	for (int n = 6; n <= 24; n *= 2) {
		bad += longest_wait(n, 0) > MAX_WAIT;
		bad += (longest_wait(n, 3000) > MAX_WAIT) != stock;
		bad += (longest_wait(n, 10000) > MAX_WAIT) != stock;
	}
	puts(bad ? "FAIL" : "ok");
	return bad != 0;
}
