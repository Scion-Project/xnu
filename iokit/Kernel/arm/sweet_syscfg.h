/*
 * An empty system configuration ("syscfg") for /chosen "syscfg-v2-data": the one MobileGestalt reads, with no keys.
 *
 * Why. On an iPhone the factory's system configuration (colours, serial numbers, region...) is in /chosen
 * "syscfg-v2-data", or is read from the AppleDiagnosticDataAccessReadOnly service. The S9 has neither. MobileGestalt
 * (24B156, sysconfig.c) then waits up to 5 s for that service to appear, and does it again for each question that
 * comes from the syscfg. That covers the glass colour CoreBrightness asks when the light sensor's service opens, on
 * backboardd's main thread before the first display comes on (DeviceRGBColor: the "DClr" key). Unless the process is
 * in a VM (kern.hv_vmm_present), nothing else stops that wait. Holding the main thread that long makes chronod's display
 * query time out and abort (20 Dec 2026).
 *
 * A configuration with no keys is the truth for this phone: there is none of Apple's. MobileGestalt reads it at once
 * and finds no value for any key, so each such question gets its "no answer" without the wait.
 *
 * The format, as MobileGestalt checks it: a 24-byte little-endian header of six 32-bit words (magic 'SCfg'
 * = 0x53436667, size, maximum size, version, big-endian flag, number of keys), then 20 bytes a key. The data must
 * be at least 24 bytes, start with the magic, and hold 24 + 20 * keys bytes.
 *
 * SPDX-License-Identifier: MIT-0
 */
#ifndef SWEET_SYSCFG_H
#define SWEET_SYSCFG_H

#include <stddef.h>
#include <stdint.h>

#define SWEET_SYSCFG_MAGIC      0x53436667u     /* 'SCfg' */
#define SWEET_SYSCFG_HEADER     24u
#define SWEET_SYSCFG_ENTRY      20u

static inline void
sweet_syscfg_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t
sweet_syscfg_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* the empty configuration into OUT (SIZE bytes); its length, or 0 when OUT is too small */
static inline size_t
sweet_syscfg_empty(uint8_t *out, size_t size)
{
	if (out == NULL || size < SWEET_SYSCFG_HEADER) {
		return 0;
	}
	sweet_syscfg_put32(out + 0, SWEET_SYSCFG_MAGIC);
	sweet_syscfg_put32(out + 4, SWEET_SYSCFG_HEADER);       /* size */
	sweet_syscfg_put32(out + 8, SWEET_SYSCFG_HEADER);       /* maximum size */
	sweet_syscfg_put32(out + 12, 0);                        /* version */
	sweet_syscfg_put32(out + 16, 0);                        /* little-endian */
	sweet_syscfg_put32(out + 20, 0);                        /* no keys */
	return SWEET_SYSCFG_HEADER;
}

/* what MobileGestalt checks before it reads the keys: 1 when DATA (LENGTH bytes) passes, with the number of keys */
static inline int
sweet_syscfg_acceptable(const uint8_t *data, size_t length, uint32_t *keys)
{
	uint32_t n;

	if (data == NULL || length < SWEET_SYSCFG_HEADER || sweet_syscfg_get32(data) != SWEET_SYSCFG_MAGIC) {
		return 0;
	}
	n = sweet_syscfg_get32(data + 20);
	if (length < (uint64_t)n * SWEET_SYSCFG_ENTRY + SWEET_SYSCFG_HEADER) {
		return 0;
	}
	if (keys != NULL) {
		*keys = n;
	}
	return 1;
}

#endif
