/*
 * Host test for iokit/Kernel/arm/sweet_syscfg.h: the empty system configuration passes MobileGestalt's checks with no
 * keys, and the checks refuse what MobileGestalt refuses (a short buffer, a wrong magic, keys the data does not hold).
 *   cc -Wall -Wextra -Werror -I iokit/Kernel/arm -o /tmp/syscfg_test tools/tests/sweet_syscfg/syscfg_test.c && /tmp/syscfg_test
 * SPDX-License-Identifier: MIT-0
 */
#include <stdio.h>
#include <string.h>
#include "sweet_syscfg.h"

static int fails;

static void
expect(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		fails++;
	}
}

int
main(void)
{
	static const uint8_t want[24] = { 0x67, 0x66, 0x43, 0x53, 24, 0, 0, 0, 24, 0, 0, 0 };
	uint8_t buf[64], copy[64];
	uint32_t keys = 99;
	size_t n;

	memset(buf, 0xa5, sizeof(buf));
	n = sweet_syscfg_empty(buf, sizeof(buf));
	expect(n == 24, "the empty configuration is 24 bytes");
	expect(memcmp(buf, want, sizeof(want)) == 0, "the bytes: 'gfCS' (0x53436667 little-endian), size 24, max 24, the rest 0");
	expect(buf[24] == 0xa5, "nothing written past the header");
	expect(sweet_syscfg_acceptable(buf, n, &keys) && keys == 0, "MobileGestalt's checks pass, with no keys");
	expect(sweet_syscfg_empty(buf, 23) == 0, "a 23-byte buffer is refused");
	expect(sweet_syscfg_empty(NULL, 64) == 0, "no buffer is refused");

	/* the checks refuse what MobileGestalt refuses */
	expect(!sweet_syscfg_acceptable(buf, 23, NULL), "23 bytes accepted");
	memcpy(copy, buf, n);
	copy[0] = 'S';
	expect(!sweet_syscfg_acceptable(copy, n, NULL), "a wrong magic accepted");
	memcpy(copy, buf, n);
	sweet_syscfg_put32(copy, 0x67664353u);
	expect(!sweet_syscfg_acceptable(copy, n, NULL), "the magic in the wrong byte order accepted");
	memcpy(copy, buf, n);
	copy[20] = 1;
	expect(!sweet_syscfg_acceptable(copy, n, NULL), "one key with no room for it accepted");
	expect(sweet_syscfg_acceptable(copy, n + SWEET_SYSCFG_ENTRY, &keys) && keys == 1, "one key with its 20 bytes refused");
	memcpy(copy, buf, n);
	sweet_syscfg_put32(copy + 20, 0xffffffffu);
	expect(!sweet_syscfg_acceptable(copy, sizeof(copy), NULL), "4 billion keys accepted (overflow)");

	if (fails) {
		printf("syscfg_test: %d failed\n", fails);
		return 1;
	}
	printf("syscfg_test: all good\n");
	return 0;
}
