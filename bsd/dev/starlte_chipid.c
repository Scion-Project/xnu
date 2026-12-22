/*
 * SPDX-License-Identifier: MIT-0
 *
 * The chip ID of the Galaxy S9's Exynos 9810, for the key store (iokit/Kernel/arm/SweetKeyStoreBoard.cpp) and for nothing
 * else: the 64 bits the CHIPID block has at +4 and +8 (Samsung's GPL kernel: drivers/soc/samsung/exynos-chipid.c), read
 * after the block's product ID says it is a 9810. Never logged and in no sysctl; the key store hashes it.
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/startup.h>
#include <sys/hakios.xnu.h>
#include "../../iokit/Kernel/arm/SweetKeyStoreBoard.h"

#define EXYNOS_CHIPID_PA        0x10000000UL
#define EXYNOS9810_PRODUCT      0xe9810000u
#define EXYNOS_PRODUCT_MASK     0xfffff000u

static size_t
starlte_chipid_read(uint8_t *out, size_t capacity)
{
	static volatile const uint32_t *chipid;
	uint32_t id[2];

	if (chipid == NULL) {
		chipid = (volatile const uint32_t *)ml_io_map(EXYNOS_CHIPID_PA, PAGE_SIZE);
	}
	if (chipid == NULL || capacity < sizeof(id) || (chipid[0] & EXYNOS_PRODUCT_MASK) != EXYNOS9810_PRODUCT) {
		return 0;
	}
	id[0] = chipid[1];
	id[1] = chipid[2];
	memcpy(out, id, sizeof(id));
	return sizeof(id);
}

__startup_func
static void
starlte_chipid_register(void)
{
	sweet_aks_register_hardware_number(starlte_chipid_read);
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, starlte_chipid_register);
#endif
