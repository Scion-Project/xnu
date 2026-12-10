/*
 * Galaxy S9 (STARLTE) MAX77705 charger, MUIC bus, and fuel-gauge interface:
 * shared between bsd/dev/starlte_charger.c, bsd/dev/starlte_muic.c,
 * bsd/dev/hakios.exynos_tmu.c, and iokit/Kernel/arm/SweetBattery.cpp.
 */
#ifndef _SYS_HAKIOS_CHARGER_H_
#define _SYS_HAKIOS_CHARGER_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct hakios_hsi2c;

/* bsd/dev/starlte_charger.c (sweetchg=1 or 2): the charger's own state, its type and the battery's thermistor */
struct starlte_chg_report {
	bool valid;
	int type;                       /* enum chg_type: 0 none, 1 SDP, 2 CDP, 3 DCP, 4 AFC 9 V, 5 unknown */
	bool external, charging, full;
	int32_t temp_centi;             /* the battery, hundredths of a degree (iOS's unit) */
	uint32_t input_ma, vbus_mv;
	const char *type_name;
};

int starlte_chg_report(struct starlte_chg_report *r);
int32_t starlte_charger_battery_dc(void);
bool starlte_chg_afc_owns_switch(uint8_t bc);

/* bsd/dev/starlte_muic.c: shared I2C bus lock and MAX77705 fuel gauge */
struct hakios_hsi2c *starlte_muic_bus_take(void);
void starlte_muic_bus_give(void);
int starlte_fg_read(unsigned *percent, unsigned *mv, int *ma, unsigned *rem_mah, unsigned *full_mah, bool *vbus);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_HAKIOS_CHARGER_H_ */
