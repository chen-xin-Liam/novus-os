/**
 * Novus OS - EHCI (USB 2.0) host controller.
 *
 * PCI class 0C/03/20 (Intel 7 Series/C216 1e26/1e2d on ThinkPad L430).
 * Drives high-speed root devices and high-speed devices behind USB 2.0
 * hubs. Mass-storage Bulk-Only Transport devices register as blkdev_t and
 * boot-protocol HID devices feed nd_input. Transfers are polled with a
 * bounded timeout; the async and periodic schedules are rebuilt per call.
 */

#ifndef NOVUS_EHCI_H
#define NOVUS_EHCI_H

#include "novus/usb.h"

int   ehci_init(void);
void  ehci_hid_poll(void);
int   ehci_kbd_set_leds(hid_kbd_led_t *led);
UINTN ehci_device_count(void);
int   ehci_device_info(UINTN index, usb_info_t *out);

#endif /* NOVUS_EHCI_H */
