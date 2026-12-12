/*
 * Copyright (c) 2026 Scion Project. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Host test for bsd/kern/scion_wl_inner.h (wlinner= boot-arg): run.sh in this directory builds it once as is (must
 * PASS) and three times with a deliberately broken predicate (each must FAIL).
 *
 * 1. The predicate picks out iOS 27's inner-owner change and nothing else: every EVFILT_WORKLOOP change that
 *    libdispatch 1542 (iOS 26) and 24B156 (iOS 27) send, with the fflags read from the binaries, other filters with
 *    the same fflags, and the change with EV_DELETE.
 * 2. A model of xnu-12377's sync knotes (filt_wlattach / filt_wltouch / filt_wlupdate, kevent_register_wait_prepare:
 *    one knote per ident; NOTE_WL_SYNC_WAIT parks unless the knote is already marked SYNC_WAKE; a SYNC_WAKE on a knote
 *    whose thread is parked wakes it; otherwise it marks / creates the knote). Scenarios:
 *      A  T holds inner queue Q, is parked in SYNC_WAIT on the base; W sends [inner-owner(T), SYNC_WAIT(W)].
 *         Stock: T is released with no handoff (the crash). Filtered: T stays parked.
 *      B  W's change comes before T parks. Stock: T's SYNC_WAIT returns at once. Filtered: T parks.
 *      C  the legitimate handoff (drainer: SYNC_WAKE | DISCOVER_OWNER, 0x88, ident T) still wakes T when filtered.
 *      D  pre-posted wake (SYNC_FAKE, 0x8) still makes T's SYNC_WAIT return at once when filtered.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../../bsd/kern/scion_wl_inner.h"

#ifndef BROKEN
#define BROKEN 0
#endif

static bool
pred(int16_t filter, uint16_t flags, uint32_t fflags)
{
#if BROKEN == 1     /* ignores bit 0x200: any SYNC_WAKE | DISCOVER_OWNER is consumed */
	return filter == SCION_WL_EVFILT_WORKLOOP && (fflags & SCION_WL_NOTE_COMMANDS_MASK) == SCION_WL_NOTE_SYNC_WAKE &&
	       (fflags & SCION_WL_NOTE_DISCOVER_OWNER) && !(flags & SCION_WL_EV_DELETE);
#elif BROKEN == 2   /* never matches: the stock kernel */
	(void)filter; (void)flags; (void)fflags;
	return false;
#elif BROKEN == 3   /* ignores the filter */
	(void)filter;
	return scion_wl_is_inner_owner_event(SCION_WL_EVFILT_WORKLOOP, flags, fflags);
#else
	return scion_wl_is_inner_owner_event(filter, flags, fflags);
#endif
}

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- 1. the predicate ---------------------------------------------------------------------------------------- */
#define EV_ADD_ 0x1
#define EV_DELETE_ 0x2
#define EV_ENABLE_ 0x4
#define EV_DISABLE_ 0x8
static const struct { const char *what; int16_t filter; uint16_t flags; uint32_t fflags; bool want; } table[] = {
	{ "iOS 27 inner-owner discover (wait_for_ownership, 0x388)", -17, EV_ADD_ | EV_DISABLE_, 0x388, true },
	{ "SYNC_WAIT (0x4)",                                         -17, EV_ADD_ | EV_DISABLE_, 0x004, false },
	{ "SYNC_WAKE | DISCOVER_OWNER, handoff (0x88)",              -17, EV_ADD_ | EV_DISABLE_, 0x088, false },
	{ "SYNC_DISCOVER of the base owner (0x188)",                 -17, EV_ADD_ | EV_DISABLE_, 0x188, false },
	{ "SYNC_FAKE, pre-posted wake (0x8)",                        -17, EV_ADD_ | EV_DISABLE_, 0x008, false },
	{ "SYNC_END (0x28, EV_DELETE|EV_ENABLE)",                    -17, EV_DELETE_ | EV_ENABLE_, 0x028, false },
	{ "THREAD_REQUEST (0x1)",                                    -17, EV_ADD_ | EV_ENABLE_, 0x001, false },
	{ "THREAD_REQUEST | IGNORE_ESTALE (0x101)",                  -17, EV_ADD_ | EV_ENABLE_, 0x101, false },
	{ "THREAD_REQUEST | UPDATE_QOS | IGNORE_ESTALE (0x111)",     -17, EV_ADD_ | EV_ENABLE_, 0x111, false },
	{ "THREAD_REQUEST | ... | DISCOVER_OWNER (0x191)",           -17, EV_ADD_ | EV_ENABLE_, 0x191, false },
	{ "SYNC_IPC | 0x200",                                        -17, EV_ADD_ | EV_DISABLE_, 0x80000200, false },
	{ "0x388 with EV_DELETE",                                    -17, EV_DELETE_, 0x388, false },
	{ "0x388 on EVFILT_MACHPORT",                                -8,  EV_ADD_ | EV_DISABLE_, 0x388, false },
	{ "0x388 on EVFILT_TIMER",                                   -7,  EV_ADD_, 0x388, false },
	{ "0x388 on EVFILT_USER",                                    -10, EV_ADD_, 0x388, false },
};

/* ---- 2. a model of xnu-12377's sync knotes on one workloop ---------------------------------------------------- */
struct knote_m { bool used; uint64_t ident; uint32_t sfflags; bool parked; };
static struct knote_m kq[8];
static bool use_filter;

static struct knote_m *
find(uint64_t ident)
{
	for (int i = 0; i < 8; i++) {
		if (kq[i].used && kq[i].ident == ident) return &kq[i];
	}
	return NULL;
}

/* kevent_register of one change; returns true if the calling thread parks (SYNC_WAIT that waits) */
static bool
reg(uint64_t ident, uint16_t flags, uint32_t fflags)
{
	if (use_filter && pred(-17, flags, fflags)) return false;      /* wlinner=1: consumed */
	uint32_t cmd = fflags & SCION_WL_NOTE_COMMANDS_MASK;
	struct knote_m *kn = find(ident);
	if (flags & EV_DELETE_) {
		if (kn) memset(kn, 0, sizeof(*kn));
		return false;
	}
	if (!kn) {                                                      /* filt_wlattach */
		for (int i = 0; i < 8 && !kn; i++) if (!kq[i].used) kn = &kq[i];
		*kn = (struct knote_m){ .used = true, .ident = ident, .sfflags = fflags };
		if (cmd == SCION_WL_NOTE_SYNC_WAIT) { kn->parked = true; return true; }
		return false;
	}
	/* filt_wltouch -> filt_wlupdate(FILT_WLTOUCH): accept the command, wake a parked thread on SYNC_WAKE */
	bool wake = (cmd == SCION_WL_NOTE_SYNC_WAKE) && kn->parked;
	kn->sfflags |= fflags;
	if (wake) kn->parked = false;
	if (cmd == SCION_WL_NOTE_SYNC_WAIT && !(kn->sfflags & SCION_WL_NOTE_SYNC_WAKE)) { kn->parked = true; return true; }
	return false;
}

static void reset(bool filt) { memset(kq, 0, sizeof(kq)); use_filter = filt; }

enum { T = 0x1503, W = 0x2703 };
#define INNER_OWNER(t)  reg((t), EV_ADD_ | EV_DISABLE_, 0x388)
#define SYNC_WAIT(t)    reg((t), EV_ADD_ | EV_DISABLE_, 0x004)

int
main(void)
{
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		bool got = pred(table[i].filter, table[i].flags, table[i].fflags);
		CHECK(got == table[i].want, "predicate: %s -> %d, want %d", table[i].what, got, table[i].want);
	}

	for (int filt = 0; filt <= 1; filt++) {
		const char *k = filt ? "wlinner=1" : "stock";
		/* A */
		reset(filt);
		CHECK(SYNC_WAIT(T), "A %s: T must park", k);
		INNER_OWNER(T);
		SYNC_WAIT(W);
		bool t_released = !find(T)->parked;
		if (filt) CHECK(!t_released, "A %s: T released by W's inner-owner change (no handoff)", k);
		else      CHECK(t_released, "A %s: model does not reproduce 12377 (T should be released)", k);
		/* B */
		reset(filt);
		INNER_OWNER(T);
		bool parks = SYNC_WAIT(T);
		if (filt) CHECK(parks, "B %s: T's SYNC_WAIT returned at once (pre-woken knote)", k);
		else      CHECK(!parks, "B %s: model does not reproduce 12377 (T should not park)", k);
		/* C: legitimate handoff */
		reset(filt);
		SYNC_WAIT(T);
		reg(T, EV_ADD_ | EV_DISABLE_, 0x088);
		CHECK(!find(T)->parked, "C %s: the drainer's handoff (0x88) no longer wakes T", k);
		/* D: SYNC_FAKE pre-post */
		reset(filt);
		reg(T, EV_ADD_ | EV_DISABLE_, 0x008);
		CHECK(!SYNC_WAIT(T), "D %s: SYNC_FAKE no longer pre-posts the wake", k);
	}

	printf("%s: %d failure(s)%s\n", fails ? "FAIL" : "PASS", fails, BROKEN ? " (broken variant)" : "");
	return fails ? 1 : 0;
}
