/* SPDX-License-Identifier: MIT-0 */
/* The battery's measured temperature as iOS's scheduler of background work asks for it (SweetBatteryPack.cpp). */
#ifndef SWEET_BATTERY_PACK_H
#define SWEET_BATTERY_PACK_H

#include <stdint.h>

class IOService;

/* centi: hundredths of a degree Celsius, measured. One caller at a time: SweetBattery's start and its timer. */
void sweet_battery_pack(IOService *battery, int32_t centi);

#endif /* SWEET_BATTERY_PACK_H */
