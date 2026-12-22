/*
 * CCSIDR_EL1, the geometry of one cache, in both its formats:
 *
 *   32-bit (ID_AA64MMFR2_EL1.CCIDX == 0): LineSize [2:0], Associativity [12:3], NumSets [27:13], type [31:28]
 *   64-bit (CCIDX != 0, FEAT_CCIDX):      LineSize [2:0], Associativity [23:3], NumSets [55:32], no type
 *
 * LineSize is log2(bytes) - 4, the other two are the number less one (Arm ARM, DDI 0487, CCSIDR_EL1). Read in the 32-bit
 * format, a 64-bit value has one set, so a cache of megabytes comes out as line size x ways, about a kilobyte. That size is
 * cache_info()->c_bulksize_op, from which osfmk/arm/caches.c cleans the whole cache by set and way instead of the range.
 *
 * Pure (no kernel state): tested on the host by tools/tests/scion_ccsidr/ccsidr_test.c. osfmk/arm64/caches_asm.s
 * (GET_CACHE_CONFIG) reads the same two formats.
 *
 * After UniXNU's arm64-ccidx-cache-info.patch (github.com/UniXNU/UniXNU at 6281515), which is
 *   Copyright (c) 2026, UniXNU contributors. All rights reserved.
 *   SPDX-License-Identifier: BSD-2-Clause-Patent
 * (the text: LICENSES/BSD-2-Clause-Patent-UniXNU.txt of Scion-Project/scion-kernel).
 */
#ifndef _ARM64_SCION_CCSIDR_H_
#define _ARM64_SCION_CCSIDR_H_

#include <stdint.h>

typedef struct {
	uint32_t linesz;        /* bytes */
	uint32_t assoc;
	uint32_t numsets;
	uint32_t c_type;        /* the 32-bit format's [31:28]; 0x4 (write-back) for the 64-bit one, which has none */
} scion_ccsidr_t;

static inline scion_ccsidr_t
scion_ccsidr_decode(uint64_t ccsidr, uint64_t mmfr2)
{
	scion_ccsidr_t c;

	c.linesz = 1u << ((ccsidr & 0x7) + 4);
	if ((mmfr2 >> 20) & 0xf) {
		c.assoc = (uint32_t)((ccsidr >> 3) & 0x1fffff) + 1;
		c.numsets = (uint32_t)((ccsidr >> 32) & 0xffffff) + 1;
		c.c_type = 0x4;
	} else {
		c.assoc = (uint32_t)((ccsidr >> 3) & 0x3ff) + 1;
		c.numsets = (uint32_t)((ccsidr >> 13) & 0x7fff) + 1;
		c.c_type = (uint32_t)((ccsidr >> 28) & 0xf);
	}
	return c;
}

/* bytes */
static inline uint32_t
scion_ccsidr_size(scion_ccsidr_t c)
{
	return (uint32_t)((uint64_t)c.numsets * c.linesz * c.assoc);
}

#endif /* _ARM64_SCION_CCSIDR_H_ */
