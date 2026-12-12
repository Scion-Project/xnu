/*
 * Copyright (c) 2026 Scion Project. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Scion (Darwin 27 interface): the iOS 27 "inner queue owner" workloop event, and what xnu-12377 does with it.
 *
 * Measured in iOS 27's libdispatch (24B156, _dispatch_lane_push_waiter and _dispatch_event_loop_wait_for_ownership):
 * when a dispatch_sync() caller W queues behind an inner (non-base) serial queue Q that another thread T holds in
 * "uncontended sync", libdispatch keeps Q's state word and its address in W's sync context. Before W parks in
 * NOTE_WL_SYNC_WAIT on the base workloop, it sends one more EVFILT_WORKLOOP change in the same kevent_id() call:
 *
 *     ident  = T's thread port name (Q's drain owner | 3)      flags = EV_ADD | EV_DISABLE
 *     fflags = NOTE_WL_SYNC_WAKE | NOTE_WL_DISCOVER_OWNER | NOTE_WL_IGNORE_ESTALE | 0x200          (= 0x388)
 *     ext[WL_ADDR] = &Q->dq_state   ext[WL_MASK] = 0x30fffffffe   ext[WL_VALUE] = the state W saw
 *
 * It exists to push W's priority onto T. libdispatch-1542 (iOS 26) does not send it. Bit 0x200 is not defined in
 * xnu-12377, and filt_wl ignores modifier bits it does not know, so this kernel takes the change for an ordinary
 * SYNC_WAKE of knote "T" on the base workloop:
 *   - T parked in NOTE_WL_SYNC_WAIT on that workloop (it holds Q and waits for the base): filt_wltouch accepts the
 *     SYNC_WAKE and wakes T with THREAD_AWAKENED; T's kevent_id() returns no event, which libdispatch reads as "the
 *     base is yours now". T runs its block while another thread still drains the base, returns, and leaves its
 *     stack-allocated sync context queued on the base. The drainer later pops that dead frame.
 *   - T not parked yet: the change creates knote "T" already marked SYNC_WAKE, so T's next NOTE_WL_SYNC_WAIT on that
 *     workloop returns at once, with the same result.
 *
 * wlinner= boot-arg (default 1: consume, after phone test WL1 passed: 0 Cohort:0 crashes over 5 boots with wlinner=3,
 * where stock wedged within 5 s; wlinner=0 is stock xnu-12377 behaviour):
 *   bit 0 (1)  consume the change: no knote is created or touched and nothing is returned to user space. W's priority
 *              is then not pushed onto T, which is what iOS 26 does (its libdispatch never sends the change).
 *   bit 1 (2)  log each such change (the first SCION_WL_INNER_LOG_MAX per boot) with what stock 12377 does with it.
 *
 * Pure: no kernel headers, so tools/tests/scion_wl_inner/ can test it on a Mac. kern_event.c checks the constants
 * below against <sys/event_private.h> at compile time.
 */
#ifndef _SCION_WL_INNER_H_
#define _SCION_WL_INNER_H_

#include <stdbool.h>
#include <stdint.h>

#define SCION_WL_EVFILT_WORKLOOP        (-17)
#define SCION_WL_EV_DELETE              0x0002u
#define SCION_WL_NOTE_SYNC_WAIT         0x00000004u
#define SCION_WL_NOTE_SYNC_WAKE         0x00000008u
#define SCION_WL_NOTE_COMMANDS_MASK     0x8000000fu
#define SCION_WL_NOTE_DISCOVER_OWNER    0x00000080u
#define SCION_WL_NOTE_IGNORE_ESTALE     0x00000100u
#define SCION_WL_NOTE_IOS27_INNER_OWNER 0x00000200u     /* iOS 27 only; not in xnu-12377 */

#define SCION_WLINNER_CONSUME           0x1u
#define SCION_WLINNER_LOG               0x2u
#define SCION_WL_INNER_LOG_MAX          64u

/* Is this change the iOS 27 inner-owner discovery (and nothing else)? */
static inline bool
scion_wl_is_inner_owner_event(int16_t filter, uint16_t flags, uint32_t fflags)
{
	return filter == SCION_WL_EVFILT_WORKLOOP &&
	       (fflags & SCION_WL_NOTE_IOS27_INNER_OWNER) != 0 &&
	       (fflags & SCION_WL_NOTE_COMMANDS_MASK) == SCION_WL_NOTE_SYNC_WAKE &&
	       (fflags & SCION_WL_NOTE_DISCOVER_OWNER) != 0 &&
	       (flags & SCION_WL_EV_DELETE) == 0;
}

/* What stock xnu-12377 does with that change, given the knote it finds under the same ident (for the log). */
enum scion_wl_inner_effect {
	SCION_WL_INNER_CREATES_WOKEN_KNOTE = 1,  /* no knote: makes one marked SYNC_WAKE (T's next SYNC_WAIT won't park) */
	SCION_WL_INNER_WAKES_PARKED_WAITER = 2,  /* T's own SYNC_WAIT knote with T parked on it: T is woken */
	SCION_WL_INNER_TOUCHES_KNOTE       = 3,  /* some other knote state: touched, nobody woken now */
};

static inline enum scion_wl_inner_effect
scion_wl_inner_stock_effect(bool knote_found, uint32_t knote_sfflags, bool knote_has_thread)
{
	if (!knote_found) {
		return SCION_WL_INNER_CREATES_WOKEN_KNOTE;
	}
	if ((knote_sfflags & SCION_WL_NOTE_SYNC_WAIT) && !(knote_sfflags & SCION_WL_NOTE_SYNC_WAKE) && knote_has_thread) {
		return SCION_WL_INNER_WAKES_PARKED_WAITER;
	}
	return SCION_WL_INNER_TOUCHES_KNOTE;
}

static inline const char *
scion_wl_inner_effect_name(enum scion_wl_inner_effect e)
{
	switch (e) {
	case SCION_WL_INNER_CREATES_WOKEN_KNOTE: return "creates a pre-woken knote";
	case SCION_WL_INNER_WAKES_PARKED_WAITER: return "WAKES that thread's parked dispatch_sync";
	case SCION_WL_INNER_TOUCHES_KNOTE:       return "touches an existing knote";
	}
	return "?";
}

#endif /* _SCION_WL_INNER_H_ */
