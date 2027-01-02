/**
 * Novus OS - USB storage (M11).
 *
 * One xHCI controller, one bulk-only-transport mass-storage device, one
 * LUN: enough for the installer to see a USB stick as an ordinary
 * blkdev_t. Hot-plug, hubs, UAS and USB 3 streams are out of scope.
 */

#ifndef NOVUS_USB_H
#define NOVUS_USB_H

#include "uefi.h"
#include "novus/usb_class.h"

/* Probe PCI for an xHCI controller, enumerate mass-storage devices and
 * register them in the block layer. Never fatal: a failure leaves the
 * boot exactly as it was before USB existed. Returns the number of disks
 * registered. */
int usb_init(void);

/* Enumerate the root ports: reset each one and walk the descriptor chain of
 * whatever sits on it. usb_init() only initialises the controller and takes
 * one look at every port (the way Linux's xhci_pci_probe does); this pass
 * carries the per-device work and runs after the first frame, so a port that
 * will not answer costs nobody a boot. Idempotent: the second call returns
 * immediately. */
void usb_hub_probe_all(void);

/* Slow USB work: hot-plug scans, hub child ports and log-medium retries.
 * These can wait for a device for hundreds of milliseconds, so they never run
 * from the input tick. Safe to call from any loop - the kernel idle loop, the
 * desktop frame, the text console's read path - because the function enforces
 * its own cadence on the scheduler tick (hot-plug once a second, hub children
 * every three seconds, log retry every two seconds for the first 16 tries),
 * and never runs the whole pass twice inside 200 ms. */
void usb_housekeeping(void);

/* Advance the port pass for at most budget_ms (0 = unbounded) and return 1
 * while ports remain, 0 when the pass is finished. The input tick feeds it
 * with a small budget, which is the single-threaded stand-in for the
 * workqueue Linux runs hub_event on. */
int usb_hub_step(UINT32 budget_ms);

/* Poll attached USB HID devices (keyboard/mouse) for new reports. Non-blocking:
 * call it from the input tick. A no-op build provides an empty stub. */
void usb_hid_poll(void);

/* B-89: install the xHCI interrupt handlers and turn INTE on. Must be called
 * after irq_init(): before that there is no vector for the line to land in,
 * so the controllers are programmed with interrupts off. A controller whose
 * line cannot be registered keeps the polling path. Idempotent. */
void usb_irq_start(void);

/* Pointer diagnosis: how many HID mice are enumerated right now and how many
 * mouse reports the interrupt-IN polling has delivered so far. */
void usb_hid_stats(UINT32 *mice, UINT32 *reports);

/* ---- enumeration for the device manager (M12) ------------------------- */

#define USB_INFO_STORAGE  1u
#define USB_INFO_KEYBOARD 2u
#define USB_INFO_MOUSE    3u
#define USB_INFO_HUB      4u
#define USB_INFO_SERIAL   5u
#define USB_INFO_HID      6u   /* generic HID: tablet/gamepad/consumer/other */
#define USB_INFO_AUDIO    7u
#define USB_INFO_VIDEO    8u
#define USB_INFO_PRINTER  9u
#define USB_INFO_NETWORK  10u
#define USB_INFO_WIRELESS 11u
#define USB_INFO_IMAGE    12u
#define USB_INFO_COMPOSITE 13u
#define USB_INFO_VENDOR   14u
#define USB_INFO_OTHER    15u

/* HID interface protocols from the HID class spec, plus the generic
 * subtypes recognised from the report descriptor's application usage. */
#define USB_HID_KEYBOARD 1u
#define USB_HID_MOUSE    2u
#define USB_HID_OTHER    3u
#define USB_HID_TOUCH    4u
#define USB_HID_GAMEPAD  5u
#define USB_HID_CONSUMER 6u
#define USB_HID_TABLET   7u

typedef struct {
  UINT8  kind;       /* USB_INFO_*, 0 when the device is not one of them */
  UINT8  speed;      /* 1 low, 2 full, 3 high, 4 super */
  UINT8  port;       /* xHCI root port the device is behind */
  UINT8  controller; /* index into the controller table */
  UINT64 sectors;    /* storage only */
  /* Classification details (append-only; older fields keep their layout). */
  UINT8  category;      /* USB_CAT_* */
  UINT8  dev_class;     /* bDeviceClass from the device descriptor */
  UINT8  dev_subclass;
  UINT8  dev_protocol;
  UINT8  iface_class;   /* matched interface class/subclass/protocol */
  UINT8  iface_subclass;
  UINT8  iface_protocol;
  UINT8  hid_kind;      /* USB_HID_* when kind is KEYBOARD/MOUSE/HID */
  UINT8  serial_kind;   /* USB_SERIAL_* when kind is SERIAL */
  UINT8  pad;
  UINT16 vendor;
  UINT16 product;
} usb_info_t;

/* Read-only: the number of attached devices and one snapshot of a device.
 * usb_device_info() returns 0 on success, -1 for a bad index. */
/* Compact xHCI chain report for the boot strip: see usb.c. */
void usb_banner(char *out, UINT32 cap);
/* Multi-line raw dump (scan count, per-controller id/hcc, per-port PORTSC
 * low 16 bits) for the boot diagnostic page. Contains '\n' between lines. */
void usb_port_dump(char *out, UINT32 cap);
UINTN usb_device_count(void);
int   usb_device_info(UINTN index, usb_info_t *out);

/* ---- keyboard LED state (boot protocol) ------------------------------- */

typedef struct {
  UINT8 num_lock;    /* 1 when Num Lock is on */
  UINT8 cap_lock;    /* 1 when Caps Lock is on */
  UINT8 scroll_lock; /* 1 when Scroll Lock is on */
} hid_kbd_led_t;

/* Send led_state back to the keyboard so its hardware LEDs track the OS
 * indicator state.  Returns 0 on success; callers must not assume failure
 * is fatal — old keyboards simply ignore the command. */
int hid_kbd_set_leds(hid_kbd_led_t *led);

/* ---- shared configuration-descriptor parser -------------------------- */

typedef struct {
  UINT8  iface;     /* bInterfaceNumber */
  UINT8  subclass;  /* HID boot subclass (1) when present */
  UINT8  protocol;  /* 1 keyboard, 2 mouse */
  UINT8  ep_num;    /* interrupt IN endpoint number */
  UINT16 mps;       /* its wMaxPacketSize */
} usb_hid_iface_t;

/* Find the HID interface with the requested protocol (1 keyboard, 2 mouse;
 * 0 accepts either). Returns 0 on success. Used by both host controllers so
 * descriptor parsing is not duplicated in uhci.c. */
int usb_find_hid_iface(const UINT8 *cfg, UINT32 len, UINT8 want_protocol,
                       usb_hid_iface_t *out);

/* ---- UHCI host controller (class 0C/03/00) ---------------------------- */

/* Bring up every UHCI controller found on PCI and enumerate the devices on
 * its root ports. Never fatal; returns the number of disks registered.
 * The other entry points are called from the shared USB poll / device
 * manager paths in usb.c. */
int   ehci_init(void);
void  ehci_hid_poll(void);
int   ehci_kbd_set_leds(hid_kbd_led_t *led);
UINTN ehci_device_count(void);
int   ehci_device_info(UINTN index, usb_info_t *out);

int   uhci_init(void);
void  uhci_hid_poll(void);
int   uhci_kbd_set_leds(hid_kbd_led_t *led);
UINTN uhci_device_count(void);
int   uhci_device_info(UINTN index, usb_info_t *out);

#endif /* NOVUS_USB_H */
