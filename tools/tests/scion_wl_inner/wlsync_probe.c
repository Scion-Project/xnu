/*
 * Copyright (c) 2026 Scion Project. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * wlsync_probe: a user-space stress for the dispatch_sync hand-off on a workloop (scion_wl_inner.h, wlinner=).
 *
 * One base serial queue B (a workloop) and K inner serial queues that target it, the shape of locationd's silos on
 * "Cohort:0". A pump keeps B busy with short async blocks, so B is usually being drained by a workloop thread; S
 * plain threads dispatch_sync() onto random inner queues. That makes the case iOS 27's libdispatch reports to the
 * kernel with its inner-owner change: thread T holds inner queue Q and waits for B, thread W waits behind T on Q.
 *
 * Every block that runs anywhere in B's hierarchy (sync or async) must run alone: each one marks a shared word on
 * entry and checks nobody else had it. A second block inside the hierarchy at the same time ("overlap") is exactly a
 * dispatch_sync caller released before the queue was handed to it, the cause of the locationd/backboardd/bluetoothd
 * boot crashes on Cohort:0. If that caller also returns before B's drainer reaches its sync context, the probe itself
 * crashes in libdispatch (SIGSEGV/SIGBUS from _dispatch_workloop_worker_thread): that is also a FAIL.
 *
 *   wlsync [MODE [SECONDS [SYNC_THREADS [INNER_QUEUES]]]]     MODE n (default) | c ; exit 0 = no overlap
 *   n   the shape above: any overlap is a kernel/libdispatch hand-off failure
 *   c   control that MUST overlap: the inner queues are concurrent and target a concurrent queue (shows the detector
 *       sees an overlap; run it once per new build)
 *
 * Writes only to stdout. No sound, light or vibration. About SECONDS (default 30) of CPU on all cores.
 *   macOS:  cc -O2 -Wall -o wlsync wlsync_probe.c
 *   iOS:    xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0 -O2 -Wall -o wlsync-ios wlsync_probe.c
 *           && codesign -f -s - wlsync-ios
 */
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAXQ 16
#define MAXS 32

static dispatch_queue_t base_q, inner_q[MAXQ];
static int nq = 3, ns = 8, secs = 30;
static _Atomic int inside;
static _Atomic uint64_t overlaps, syncs, asyncs, pending;
static _Atomic int stop;

static uint64_t
now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static void
spin_ns(uint64_t ns_)
{
	uint64_t end = now_ns() + ns_;
	while (now_ns() < end) {
	}
}

/* the body of every block in B's hierarchy */
static void
exclusive(uint64_t hold_ns)
{
	if (atomic_exchange_explicit(&inside, 1, memory_order_acquire) != 0) {
		uint64_t n = atomic_fetch_add(&overlaps, 1) + 1;
		if (n <= 10) {
			printf("wlsync: OVERLAP %llu: two blocks of one serial hierarchy ran at once\n", (unsigned long long)n);
		}
	}
	spin_ns(hold_ns);
	atomic_store_explicit(&inside, 0, memory_order_release);
}

static void
async_body(void *ctx)
{
	(void)ctx;
	exclusive(20000 + (uint64_t)(arc4random_uniform(60000)));
	atomic_fetch_add(&asyncs, 1);
	atomic_fetch_sub(&pending, 1);
}

static void
sync_body(void *ctx)
{
	(void)ctx;
	exclusive(2000 + (uint64_t)(arc4random_uniform(20000)));
}

static void *
pump(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		if (atomic_load(&pending) < 4) {
			atomic_fetch_add(&pending, 1);
			dispatch_async_f(arc4random_uniform(4) ? base_q : inner_q[arc4random_uniform((uint32_t)nq)], NULL, async_body);
		} else {
			usleep(50);
		}
	}
	return NULL;
}

static void *
syncer(void *arg)
{
	uintptr_t idx = (uintptr_t)arg;
	pthread_set_qos_class_self_np(idx % 3 == 0 ? QOS_CLASS_USER_INITIATED : idx % 3 == 1 ? QOS_CLASS_DEFAULT :
	    QOS_CLASS_UTILITY, 0);
	while (!atomic_load(&stop)) {
		dispatch_sync_f(inner_q[arc4random_uniform((uint32_t)nq)], NULL, sync_body);
		atomic_fetch_add(&syncs, 1);
		if (arc4random_uniform(8) == 0) {
			usleep(arc4random_uniform(200));
		}
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	char mode = argc > 1 ? argv[1][0] : 'n';
	if (argc > 2) secs = atoi(argv[2]);
	if (argc > 3) ns = atoi(argv[3]);
	if (argc > 4) nq = atoi(argv[4]);
	if ((mode != 'n' && mode != 'c') || secs < 1 || ns < 2 || ns > MAXS || nq < 1 || nq > MAXQ) {
		fprintf(stderr, "usage: wlsync [n|c [SECONDS [SYNC_THREADS(2-%d) [INNER_QUEUES(1-%d)]]]]\n", MAXS, MAXQ);
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	dispatch_queue_attr_t a = mode == 'c' ? DISPATCH_QUEUE_CONCURRENT : DISPATCH_QUEUE_SERIAL;
	base_q = dispatch_queue_create("wlsync.base", a);
	for (int i = 0; i < nq; i++) {
		char name[32];
		snprintf(name, sizeof(name), "wlsync.inner.%d", i);
		inner_q[i] = dispatch_queue_create_with_target(name, a, base_q);
	}
	printf("wlsync: mode %c, %d s, %d sync threads, %d inner queues, %ld cpus\n", mode, secs, ns, nq,
	    sysconf(_SC_NPROCESSORS_ONLN));

	pthread_t th[MAXS + 1];
	pthread_create(&th[0], NULL, pump, NULL);
	for (int i = 0; i < ns; i++) {
		pthread_create(&th[i + 1], NULL, syncer, (void *)(uintptr_t)i);
	}
	for (int t = 1; t <= secs; t++) {
		sleep(1);
		if (t % 5 == 0 || t == secs) {
			printf("wlsync: t=%ds syncs=%llu asyncs=%llu overlaps=%llu\n", t, (unsigned long long)atomic_load(&syncs),
			    (unsigned long long)atomic_load(&asyncs), (unsigned long long)atomic_load(&overlaps));
		}
	}
	atomic_store(&stop, 1);
	for (int i = 0; i <= ns; i++) {
		pthread_join(th[i], NULL);
	}
	uint64_t o = atomic_load(&overlaps);
	if (mode == 'c') {
		printf("wlsync: control %s (overlaps=%llu; the detector %s)\n", o ? "PASS" : "FAIL", (unsigned long long)o,
		    o ? "sees an overlap" : "saw nothing: the probe proves nothing on this build");
		return o ? 0 : 1;
	}
	printf("wlsync: %s overlaps=%llu syncs=%llu asyncs=%llu\n", o ? "FAIL" : "PASS", (unsigned long long)o,
	    (unsigned long long)atomic_load(&syncs), (unsigned long long)atomic_load(&asyncs));
	return o ? 1 : 0;
}
