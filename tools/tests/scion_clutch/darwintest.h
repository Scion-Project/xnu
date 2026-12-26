/* The few names of darwintest that sched_runqueue_harness.c uses, for run.sh. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>
#include <sys/param.h>
#define T_NAME "clutch"
#define T_QUIET
#define T_WITH_ERRNO
#define T_LOG(...) ((void)0)
#define T_ATEND(f) atexit(f)
#define T_ASSERT_FAIL(...) (printf(__VA_ARGS__), abort())
#define T_CHECK(c) ((c) ? (void)0 : abort())
#define T_ASSERT_MACH_SUCCESS(a, ...) T_CHECK((a) == 0)
#define T_ASSERT_NE(a, b, ...) T_CHECK((a) != (b))
#define T_ASSERT_NOTNULL(a, ...) T_CHECK((a) != NULL)
#define dt_resultfile(path, size) snprintf(path, size, "/dev/null")
