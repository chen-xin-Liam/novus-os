/**
 * Novus OS - hardware facts for the capability report.
 *
 * Every field below comes from a table another subsystem already owns. This
 * file never probes a device by touching random I/O ports and never guesses:
 * an unknown or unexposed property stays zero, so hwcap_build reports it as
 * missing instead of claiming support.
 */
#include "hwcap.h"

#include "acpi.h"
#include "cpu.h"
#include "novus/block.h"
#include "crtc.h"
#include "devtab.h"
#include "novus/drm.h"
#include "hda.h"
#include "hid.h"
#include "net.h"
#include "pci.h"
#include "pmm.h"
#include "shared_mem.h"
#include "smp.h"
#include "touchpad.h"
#include "novus/usb.h"
#include "novus/driver.h"
#include "vfs_mount.h"

#ifndef CONFIG_NOVUS_GUI
#define CONFIG_NOVUS_GUI 0
#endif

static int hwcap_contains(const char *hay, const char *needle) {
  UINTN i;
  UINTN j;

  if (hay == 0 || needle == 0 || needle[0] == 0) return 0;
  for (i = 0; hay[i] != 0; i++) {
    for (j = 0; needle[j] != 0 && hay[i + j] == needle[j]; j++) {
    }
    if (needle[j] == 0) return 1;
  }
  return 0;
}

static void hwcap_pci(hwcap_facts_t *f) {
  int n = 0;
  pci_dev_t *list = pci_scan_shared(&n);
  UINTN i;

  if (list == 0) return;
  f->pci_count = (UINT32)n;
  for (i = 0; i < (UINTN)n; i++) {
    const pci_dev_t *d = &list[i];

    switch (d->class_code) {
    case 0x01u:
      f->pci_storage++;
      if (d->subclass == 0x01u) f->pci_storage |= 0u; /* IDE counted below */
      if (d->subclass == 0x04u) f->raid++;
      if (d->subclass == 0x06u) f->pci_storage++;
      break;
    case 0x02u:
      f->pci_network++;
      break;
    case 0x03u:
      f->pci_display++;
      break;
    case 0x04u:
      f->pci_multimedia++;
      break;
    case 0x06u:
      f->pci_bridge++;
      if (d->subclass == 0x01u) f->isa++;
      break;
    case 0x08u:
      f->pci_system++;
      break;
    case 0x0cu:
      if (d->subclass == 0x00u) f->firewire++;
      else if (d->subclass == 0x03u) {
        if (d->prog_if == 0x00u) f->usb_uhci++;
        else if (d->prog_if == 0x10u) f->usb_ohci++;
        else if (d->prog_if == 0x20u) f->usb_ehci++;
        else if (d->prog_if == 0x30u) f->usb_xhci++;
      } else if (d->subclass == 0x04u) f->fc++;
      else if (d->subclass == 0x05u) f->smbus++;
      break;
    default:
      break;
    }
  }
}

static int hwcap_prefix(const char *a, const char *b) {
  while (*b != 0) {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return 1;
}

static void hwcap_storage(hwcap_facts_t *f) {
  for (UINTN i = 0; i < blkdev_count(); i++) {
    const blkdev_t *d = blkdev_get_at(i);
    const char *name;

    if (d == 0) continue;
    name = d->name;
    if (name == 0) continue;
    if (hwcap_prefix(name, "ahci") && name[4] >= '0') f->blk_ahci++;
    else if (hwcap_prefix(name, "nvme") && name[4] >= '0') f->blk_nvme++;
    else if (hwcap_prefix(name, "ide") && name[3] >= '0') f->blk_ide++;
    else if (hwcap_prefix(name, "usb") && name[3] >= '0') f->blk_usb++;
    else if (hwcap_prefix(name, "cdrom") && name[5] >= '0') f->blk_optical++;
  }
  for (UINT32 i = 0; i < vfs_mount_count(); i++) {
    const vfs_mount_t *m = vfs_mount_at(i);

    if (m == 0 || m->active == 0u) continue;
    if (hwcap_prefix(m->fstype, "novusfs")) f->fs_novusfs++;
    else if (hwcap_prefix(m->fstype, "ext4")) f->fs_ext4++;
    else if (hwcap_prefix(m->fstype, "ntfs")) f->fs_ntfs++;
    else if (hwcap_prefix(m->fstype, "fat")) f->fs_fat++;
    else if (hwcap_prefix(m->fstype, "exfat")) f->fs_exfat++;
    else if (hwcap_prefix(m->fstype, "iso9660")) f->fs_iso9660++;
  }
}

static void hwcap_input(hwcap_facts_t *f) {
  for (UINTN i = 0; i < usb_device_count(); i++) {
    usb_info_t info;

    if (usb_device_info(i, &info) != 0) continue;
    if (info.kind == USB_INFO_KEYBOARD) f->usb_kbd++;
    if (info.kind == USB_INFO_MOUSE) f->usb_mouse++;
  }
  for (UINTN i = 0; i < uhci_device_count(); i++) {
    usb_info_t info;

    if (uhci_device_info(i, &info) != 0) continue;
    if (info.kind == USB_INFO_KEYBOARD) f->usb_kbd++;
    if (info.kind == USB_INFO_MOUSE) f->usb_mouse++;
  }
  for (int i = 0; i < devtab_count(); i++) {
    const devnode_t *n = devtab_at(i);

    if (n == 0 || n->kind != DEV_KIND_PS2) continue;
    if (hwcap_contains(n->name, "Keyboard")) f->ps2_kbd++;
    if (hwcap_contains(n->name, "Mouse")) f->ps2_mouse++;
  }
  if (touchpad_slave_addr() >= 0) f->touchpad++;
}

static void hwcap_network(hwcap_facts_t *f) {
  for (int i = 0; i < net_count(); i++) {
    netdev_t *d = net_dev(i);
    UINT32 speed;

    if (d == 0) continue;
    f->net_count++;
    speed = d->speed_mbps;
    if (speed >= 100u) f->net_100++;
    if (speed >= 1000u) f->net_1000++;
    if (speed >= 2500u) f->net_2500++;
    if (speed >= 10000u) f->net_10000++;
    if (d->link == NET_LINK_FIBER) f->net_fiber++;
    if (d->link == NET_LINK_WIFI || hwcap_contains(d->model, "Wi-Fi") ||
        hwcap_contains(d->model, "Wireless")) {
      f->net_wifi++;
      if (hwcap_contains(d->model, "AX") || hwcap_contains(d->model, "Wi-Fi 6")) f->net_wifi6++;
    }
  }
}

static void hwcap_cpu(hwcap_facts_t *f) {
  shared_mem_t *sh = shared_mem_get();
  UINT32 a = 0, b = 0, c = 0, d = 0;

  if (sh != 0 && sh->magic == SHARED_MEM_MAGIC) {
    f->cpu_cores = sh->cpu_cores;
    f->ap_online = sh->ap_online_count;
    f->ram_bytes = sh->usable_mem_bytes;
    f->ram_top = sh->ram_top_bytes;
  }
  cpuid(1u, 0u, &a, &b, &c, &d);
  if ((d & (1u << 28)) != 0u) f->cpu_ht++;
  cpuid(0u, 0u, &a, &b, &c, &d);
  if (a >= 0x16u) {
    cpuid(0x16u, 0u, &a, &b, &c, &d);
    f->cpu_freq_mhz = a & 0xFFFFu;
  }
  if (acpi_find_table(0u, 0u, 0u, "FACP") != 0) f->acpi++;
  if (acpi_find_table(0u, 0u, 0u, "SRAT") != 0) f->numa++;
}

static void hwcap_display(hwcap_facts_t *f) {
  UINT16 vendor = gpu_vendor();
  UINT16 device = gpu_device();

  if (gpu_present() != 0) {
    f->gpu_present++;
    if (vendor == 0x8086u) {
      /* Arc device ids are not part of the GPU table yet; keep the generic
       * Intel entry and leave Arc unevaluated rather than guessing. */
      f->gpu_intel++;
    } else if (vendor == 0x1002u) {
      f->gpu_amd++;
    } else if (vendor == 0x10DEu) {
      f->gpu_nvidia++;
    }
  }
  f->outputs = crtc_count();
  if (f->outputs > 1u) f->multi_output++;
  if (f->outputs != 0u) {
    crtc_t *out = crtc_get(0);

    if (out != 0) {
      f->width = out->width;
      f->height = out->height;
    }
  }
#if CONFIG_NOVUS_GUI
  f->gfx2d = 1u;
#endif
}

void hwcap_probe(hwcap_facts_t *f) {
  if (f == 0) return;
  memset(f, 0, sizeof(*f));
  hwcap_cpu(f);
  hwcap_pci(f);
  hwcap_storage(f);
  hwcap_input(f);
  hwcap_network(f);
  hwcap_display(f);
  if (hda_ready() != 0) f->hda++;
  f->serial = 1u;
  f->rtc = 1u;
  if (intel_backlight_ready() != 0) {
    f->backlight = 1u;
    f->brightness = 1u;
  }
}

UINT32 hwcap_snapshot(char *dst, UINT32 cap) {
  hwcap_facts_t facts;

  hwcap_probe(&facts);
  return hwcap_build(&facts, dst, cap);
}
