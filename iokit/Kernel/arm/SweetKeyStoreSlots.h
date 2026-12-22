/*
 * SPDX-License-Identifier: MIT-0
 *
 * What is looked at in the keybag's two slots (NativeKeyStoreKeybag.h) before the engine gets them. Host-tested.
 */
#ifndef _SWEET_KEYSTORE_SLOTS_H
#define _SWEET_KEYSTORE_SLOTS_H

#include "NativeKeyStoreKeybag.h"

/*
 * The first write of a new keybag, cut short: one slot was never written and the other holds no record. The engine would call
 * that damage and keep the phone shut. But setting a first passcode writes two records, a bag without a passcode and then,
 * in the other slot, the one with it: while a slot is empty no passcode has been set, so this is a new keybag. Both are cleared.
 */
static inline void
sweet_aks_slots_mend(uint8_t *slot0, uint8_t *slot1)
{
	unixnu::aks_keybag::SlotImage record;
	uint8_t any0 = 0, any1 = 0;
	bool valid;

	for (size_t i = 0; i < unixnu::aks_keybag::kSlotSize; i++) {
		any0 |= slot0[i];
		any1 |= slot1[i];
	}
	if ((any0 == 0) == (any1 == 0)) {
		return;
	}
	valid = record.decode(any0 != 0 ? slot0 : slot1);
	record.clear();
	if (!valid) {
		memset(slot0, 0, unixnu::aks_keybag::kSlotSize);
		memset(slot1, 0, unixnu::aks_keybag::kSlotSize);
	}
}

/*
 * The clock of the waits after wrong passcodes. A record keeps the second at which its wait ends, and the kernel's seconds
 * start again at every boot: compared with those, a wait of a minute would last, after a restart, as long as the phone had
 * been up. So the clock starts each boot where the record's wait began: a restart makes the phone wait that one delay again from
 * its start, never longer and never less.
 */
static inline uint64_t
sweet_aks_clock_base_of(const uint8_t *slot0, const uint8_t *slot1)
{
	unixnu::aks_keybag::SlotImage a, b;
	bool ok_a = a.decode(slot0), ok_b = b.decode(slot1);
	uint64_t until = 0, wait = 0;

	/* the slot the engine takes (KeybagEngine::loadFromSlots) */
	if (ok_a && (!ok_b || a.generation >= b.generation)) {
		until = a.blockedUntilSec;
		wait = unixnu::aks_keybag::backoffSecondsForFailures(a.failedAttempts);
	} else if (ok_b) {
		until = b.blockedUntilSec;
		wait = unixnu::aks_keybag::backoffSecondsForFailures(b.failedAttempts);
	}
	a.clear();
	b.clear();
	return until > wait ? until - wait : 0;
}

#endif /* _SWEET_KEYSTORE_SLOTS_H */
