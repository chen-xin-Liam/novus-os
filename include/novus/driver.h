/**
 * Novus OS - public driver interface.
 *
 * Hardware drivers live under drivers/<class>/<device>/ and are linked into
 * the kernel image as a separate build module. This header is the public
 * contract between those drivers and the rest of the kernel: it gathers the
 * shared block/USB/DRM interfaces and declares the controller probe entry
 * points called from kernel/kmain.c.
 *
 * A probe is always non-fatal: a controller that is absent or fails to
 * initialise simply leaves the corresponding subsystem unpopulated, and
 * returns 0 (or -1 for the network stack) without bringing down the boot.
 */

#ifndef NOVUS_DRIVER_H
#define NOVUS_DRIVER_H

#include "uefi.h"
#include "novus/block.h"
#include "novus/drm.h"
#include "novus/usb.h"

/* Driver classes, matching the directories under drivers/. */
#define NOVUS_DRIVER_USB_XHCI 1u
#define NOVUS_DRIVER_USB_HID 2u
#define NOVUS_DRIVER_STORAGE 3u
#define NOVUS_DRIVER_NET 4u
#define NOVUS_DRIVER_GPU_DRM 5u
#define NOVUS_DRIVER_AUDIO 6u

/* Storage controllers (drivers/storage/). Each registers blkdev_t slots
 * through the public block layer and returns the number of disks found. */
int ahci_init(void);
int nvme_init(void);
int ide_init(void);

/* Network stack and PCI NICs (drivers/net/). */
int net_init(void);

/* Display controllers and framebuffer console (drivers/gpu/drm/). */
void vga_init(void);
void crtc_init(void);
void intel_gpu_init(void);
void intel_backlight_init(void);
int  intel_backlight_ready(void);
int  intel_backlight_set(UINT32 percent);
int  intel_backlight_get(void);
UINT32 intel_backlight_percent(void);
UINT32 intel_backlight_max(void);

/* Intel HD Audio (drivers/audio/). */
int hda_init(void);

#endif /* NOVUS_DRIVER_H */
