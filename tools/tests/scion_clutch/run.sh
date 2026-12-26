#!/bin/bash
# Builds clutch_starvation_test.c with the scheduler's own test harness (tests/sched/sched_test_harness) and runs it. macOS, arm64.
# The open source drop has neither the harness's Makefile nor its empty headers nor darwintest: this makes what is missing.
#   tools/tests/scion_clutch/run.sh
set -e
D=$(cd "$(dirname "$0")" && pwd); X=$(cd "$D/../../.." && pwd); H=$X/tests/sched/sched_test_harness
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
mkdir -p "$W"/{kern,mach,sys,arm,os}
touch "$W"/{mach/mach_types,kern/qsort,kern/spl,sys/kdebug_kernel,arm/machine_routines,darwintest_utils}.h
cp "$X"/libkern/os/atomic_private*.h "$W/os"; cp "$D/darwintest.h" "$W"
cat > "$W/pre.h" <<'E2'
#include <sys/cdefs.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/vm_prot.h>
#define __container_of(p, t, f) ((t *)((uintptr_t)(p) - offsetof(t, f)))
#define __improbable(x) __builtin_expect(!!(x), 0)
#define __probable(x) __builtin_expect(!!(x), 1)
E2
F="-O1 -w -DSCHED_TEST_HARNESS=1 -DCONFIG_CLUTCH=1 -DCONFIG_SCHED_CLUTCH=1 -DCONFIG_SCHED_EDGE_OPT_OUT=1 -DCONFIG_SCHED_TIMESHARE_CORE=1
 -DCONFIG_THREAD_GROUPS=1 -DARM64_BOARD_CONFIG_SWEET=1 -D__assert_only=__unused -I$W -I$H/shadow_headers -I$H -I$X/osfmk -idirafter $X/libkern"
clang -include "$W/pre.h" $F -c "$D/clutch_starvation_test.c" -o "$W/test.o"
clang -include "$W/pre.h" -include "$H/shadow_headers/misc_needed_defines.h" $F -c "$H/sched_runqueue_harness.c" -o "$W/harness.o"
clang++ -std=c++17 $F -c "$H/shadow_headers/priority_queue.cpp" -o "$W/pq.o"
clang++ "$W"/{test,harness,pq}.o -Wl,-undefined,dynamic_lookup -o "$W/t"
rc=0
"$W/t" stock || rc=1
"$W/t" fixed || rc=1
exit $rc
