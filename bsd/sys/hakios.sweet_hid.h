/*
 * SweetHID, iokit/Kernel/arm/hid/SweetHID.cpp: the C entry points through which the board drivers
 * (touch screens, keys, the USB console) feed the HID services.
 */
#ifndef _SYS_HAKIOS_SWEET_HID_H_
#define _SYS_HAKIOS_SWEET_HID_H_

#include <sys/cdefs.h>
#include <stdint.h>

__BEGIN_DECLS

void sweet_hid_key(int key, int down);          /* key: 0 power, 1 volume up, 2 volume down, 3 home */
void sweet_hid_touch(int finger, int down, int x, int y);       /* x, y in panel pixels */

/* the last press of the Power key (key 0 down), mach_absolute_time; SweetFramebuffer.cpp reads it */
extern uint64_t sweet_hid_power_down_at;
/* the last finger event (sweet_hid_touch, the panel's or the console's), mach_absolute_time; the CPU governor reads it */
extern uint64_t sweet_hid_touch_at;

__END_DECLS

#endif /* _SYS_HAKIOS_SWEET_HID_H_ */
