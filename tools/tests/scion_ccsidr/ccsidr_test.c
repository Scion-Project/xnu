/*
 * Host test for osfmk/arm64/scion_ccsidr.h: both formats of CCSIDR_EL1, with register values built here from the
 * geometry wanted, and what the 32-bit reading of a 64-bit value gives (the fault this replaces).
 *   cc -I osfmk -o /tmp/ccsidr_test tools/tests/scion_ccsidr/ccsidr_test.c && /tmp/ccsidr_test
 */
#include <stdio.h>
#include "arm64/scion_ccsidr.h"

#define CCIDX   (1ull << 20)
/* the neighbours of CCIDX in ID_AA64MMFR2_EL1, all set: VARange [19:16] and NV [27:24] must not be taken for it */
#define OTHERS  0xffffffffff0fffffull

static int fails;

static uint32_t
log2u(uint32_t v)
{
	uint32_t n = 0;
	while (v >>= 1) {
		n++;
	}
	return n;
}

static uint64_t
reg32(uint32_t linesz, uint32_t assoc, uint32_t sets, uint32_t type)
{
	return (log2u(linesz) - 4) | ((uint64_t)(assoc - 1) << 3) | ((uint64_t)(sets - 1) << 13) | ((uint64_t)type << 28);
}

static uint64_t
reg64(uint32_t linesz, uint32_t assoc, uint32_t sets)
{
	return (log2u(linesz) - 4) | ((uint64_t)(assoc - 1) << 3) | ((uint64_t)(sets - 1) << 32);
}

static void
expect(const char *what, scion_ccsidr_t c, uint32_t linesz, uint32_t assoc, uint32_t sets, uint32_t type, uint32_t size)
{
	if (c.linesz != linesz || c.assoc != assoc || c.numsets != sets || c.c_type != type || scion_ccsidr_size(c) != size) {
		printf("FAIL %s: line %u ways %u sets %u type %u size %u, want %u %u %u %u %u\n", what, c.linesz, c.assoc,
		    c.numsets, c.c_type, scion_ccsidr_size(c), linesz, assoc, sets, type, size);
		fails++;
	}
}

int
main(void)
{
	static const struct { uint32_t linesz, assoc, sets; } g[] = {
		{ 64, 4, 128 },         /* 32 KB */
		{ 64, 4, 256 },         /* 64 KB */
		{ 64, 8, 1024 },        /* 512 KB */
		{ 64, 12, 2048 },       /* 1.5 MB, ways not a power of two */
		{ 64, 16, 4096 },       /* 4 MB */
		{ 128, 16, 8192 },      /* 16 MB */
		{ 16, 1, 1 },
		{ 32, 1024, 32768 },    /* the 32-bit format's largest associativity and sets */
	};

	for (unsigned i = 0; i < sizeof(g) / sizeof(g[0]); i++) {
		uint32_t size = g[i].linesz * g[i].assoc * g[i].sets;
		expect("32-bit", scion_ccsidr_decode(reg32(g[i].linesz, g[i].assoc, g[i].sets, 7), 0),
		    g[i].linesz, g[i].assoc, g[i].sets, 7, size);
		expect("32-bit, other fields set", scion_ccsidr_decode(reg32(g[i].linesz, g[i].assoc, g[i].sets, 7), OTHERS),
		    g[i].linesz, g[i].assoc, g[i].sets, 7, size);
		expect("64-bit", scion_ccsidr_decode(reg64(g[i].linesz, g[i].assoc, g[i].sets), CCIDX),
		    g[i].linesz, g[i].assoc, g[i].sets, 4, size);
	}
	/* only the 64-bit format reaches these */
	expect("64-bit, 65536 sets", scion_ccsidr_decode(reg64(64, 16, 65536), CCIDX), 64, 16, 65536, 4, 64u << 20);
	expect("64-bit, 2048 ways", scion_ccsidr_decode(reg64(64, 2048, 16), CCIDX), 64, 2048, 16, 4, 2u << 20);
	/* the fault: an 8 MB cache read in the wrong format is 1 KB */
	expect("64-bit value in the 32-bit format", scion_ccsidr_decode(reg64(64, 16, 8192), 0), 64, 16, 1, 0, 1024);

	printf("%s\n", fails ? "ccsidr_test: FAIL" : "ccsidr_test: ok");
	return fails != 0;
}
