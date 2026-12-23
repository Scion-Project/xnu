/*
 * The last report a fuel gauge's driver made, in SweetBattery's units, on a board whose gauge is one of scion-kernel's
 * drivers (FRANKEL: the MAX77779, drivers/power/max77779): scion-kernel's drivers/power/hakios.battery_latest.c keeps it
 * and decides whether it can be a battery's and whether it is still fresh; SweetBattery asks when it polls.
 */
#ifndef _SYS_HAKIOS_BATTERY_SHOWN_H_
#define _SYS_HAKIOS_BATTERY_SHOWN_H_

#include <sys/cdefs.h>

/* struct hakios_battery_shown has the adapter's fields: scion-kernel's side also builds against trees without them */
#define HAKIOS_BATTERY_SHOWN_ADAPTER 1

struct hakios_battery_shown {
	unsigned percent, mv;
	int ma;                         /* more than 0 while the battery takes charge */
	unsigned charge_mah, full_mah;  /* 0 when not known */
	int temperature_centi;
	int external, charging, full;
	int adapter;                    /* what is on the cable, as SweetBattery::publishAdapter() takes it: 0 nothing, 1 SDP,
	                                 * 2 CDP, 3 DCP, else not known */
	unsigned adapter_ma, adapter_mv;        /* what it offers, not what is taken; 0 when not known */
};

__BEGIN_DECLS
/* 1 and *shown filled, or 0: no report yet, none believable, or the last one is stale */
int hakios_battery_latest(struct hakios_battery_shown *shown);
__END_DECLS

#endif /* _SYS_HAKIOS_BATTERY_SHOWN_H_ */
