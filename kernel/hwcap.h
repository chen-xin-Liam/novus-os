/**
 * Novus OS - hardware capability matrix and runtime detection.
 *
 * The matrix is a fixed, wire-visible table: one stable id per checklist
 * entry, one category, one status and one short explanation. The runtime
 * probe fills a facts structure from the machine's own device tables; the
 * formatter turns facts plus the table into bounded, address-free text for
 * SYS_HWCAP and `nsh hwinfo`.
 *
 * Status 4 means "not evaluated by this release", not "present". It keeps a
 * device that firmware simply does not expose distinct from a known missing
 * driver.
 */
#ifndef NOVUS_HWCAP_H
#define NOVUS_HWCAP_H

#include "kernel.h"
#include "svc.h"

#define HWCAP_GROUP_COUNT 10u
#define HWCAP_ITEM_COUNT  153u
#define HWCAP_LINE_MAX    128u

#define HWCAP_MISSING     0u
#define HWCAP_DETECTED    1u
#define HWCAP_PARTIAL     2u
#define HWCAP_SUPPORTED   3u
#define HWCAP_UNEVALUATED 4u

typedef struct {
  UINT32 cpu_cores;
  UINT32 ap_online;
  UINT32 cpu_ht;
  UINT32 cpu_freq_mhz;
  UINT64 ram_bytes;
  UINT64 ram_top;
  UINT32 numa;
  UINT32 acpi;
  UINT32 secureboot;
  UINT32 me_psp;
  UINT32 smbus;
  UINT32 pci_count;
  UINT32 pci_storage;
  UINT32 pci_display;
  UINT32 pci_network;
  UINT32 pci_multimedia;
  UINT32 pci_serial;
  UINT32 pci_bridge;
  UINT32 pci_system;
  UINT32 usb_uhci;
  UINT32 usb_ohci;
  UINT32 usb_ehci;
  UINT32 usb_xhci;
  UINT32 usb4;
  UINT32 firewire;
  UINT32 thunderbolt;
  UINT32 isa;
  UINT32 sas;
  UINT32 fc;
  UINT32 raid;
  UINT32 blk_ahci;
  UINT32 blk_nvme;
  UINT32 blk_ide;
  UINT32 blk_usb;
  UINT32 blk_optical;
  UINT32 blk_card;
  UINT32 fs_novusfs;
  UINT32 fs_ext4;
  UINT32 fs_ntfs;
  UINT32 fs_fat;
  UINT32 fs_exfat;
  UINT32 fs_iso9660;
  UINT32 gpu_present;
  UINT32 gpu_intel;
  UINT32 gpu_amd;
  UINT32 gpu_nvidia;
  UINT32 gpu_arc;
  UINT32 outputs;
  UINT32 width;
  UINT32 height;
  UINT32 multi_output;
  UINT32 gfx2d;
  UINT32 net_count;
  UINT32 net_wifi;
  UINT32 net_wifi6;
  UINT32 net_100;
  UINT32 net_1000;
  UINT32 net_2500;
  UINT32 net_10000;
  UINT32 net_fiber;
  UINT32 hda;
  UINT32 usb_kbd;
  UINT32 usb_mouse;
  UINT32 ps2_kbd;
  UINT32 ps2_mouse;
  UINT32 touchpad;
  UINT32 touch;
  UINT32 serial;
  UINT32 rtc;
  UINT32 tpm;
  UINT32 battery;
  UINT32 lid;
  UINT32 camera;
  UINT32 fingerprint;
  UINT32 face;
  UINT32 imu;
  UINT32 als;
  UINT32 fan;
  UINT32 backlight;
  UINT32 brightness;
} hwcap_facts_t;

typedef struct {
  UINT16 id;
  UINT8  group;
  UINT8  status;
  char   name[48];
  char   note[80];
} hwcap_item_t;

const char *hwcap_status_name(UINT8 status);
const char *hwcap_group_name(UINT8 group);
const hwcap_item_t *hwcap_item_at(UINT32 index);
UINT32 hwcap_build(const hwcap_facts_t *facts, char *dst, UINT32 cap);
void   hwcap_probe(hwcap_facts_t *facts);
UINT32 hwcap_snapshot(char *dst, UINT32 cap);

#endif /* NOVUS_HWCAP_H */
