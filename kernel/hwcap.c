/**
 * Novus OS - hardware capability matrix.
 *
 * Runtime status is the release capability when the corresponding hardware
 * is present; absent hardware reports HWCAP_MISSING. Unevaluated entries
 * stay HWCAP_UNEVALUATED so the report never guesses.
 */
#include "hwcap.h"

static const hwcap_item_t g_items[HWCAP_ITEM_COUNT] = {
  {101u, 1u, 3u, "x86-64 CPU", "CPUID and kernel entry identify the architecture."},
  {102u, 1u, 3u, "multicore", "AP online count proves more than one logical processor."},
  {103u, 1u, 2u, "hyperthreading", "CPUID reports HTT; topology-aware scheduling is not implemented."},
  {104u, 1u, 4u, "NUMA", "SRAT topology is not consumed by the allocator or scheduler."},
  {105u, 1u, 2u, "CPU power states", "ACPI S5 is used; P/C states have no governor."},
  {106u, 1u, 2u, "frequency scaling", "CPUID reports a base frequency; no P-state driver changes it."},
  {107u, 1u, 2u, "memory controller", "PCI host bridge is enumerated; ECC and channels are not."},
  {108u, 1u, 2u, "chipset / SoC", "PCI host bridges and system peripherals are visible to the bus scan."},
  {109u, 1u, 3u, "RAM capacity", "Firmware memory map publishes usable bytes and RAM top."},
  {110u, 1u, 4u, "ECC", "Firmware handoff does not expose an ECC state."},
  {111u, 1u, 4u, "memory frequency", "DRAM timings are not read from SPD."},
  {112u, 1u, 3u, "page tables", "4-level paging, NX and SMAP/SMEP are active in the kernel."},
  {113u, 1u, 3u, "UEFI boot", "Boot services hand off the memory map and ACPI tables."},
  {114u, 1u, 2u, "ACPI", "FADT/MADT are used for sleep, timers and APIC; full ACPI is not implemented."},
  {115u, 1u, 4u, "Secure Boot", "The boot handoff does not report a Secure Boot state."},
  {116u, 1u, 4u, "Intel ME / AMD PSP", "Management-engine state is not queried."},
  {117u, 1u, 0u, "platform monitoring", "No platform controller hub sensor driver."},
  {118u, 1u, 0u, "temperature", "No thermal zone or CPU temperature reader."},
  {119u, 1u, 0u, "fan", "No fan controller or tachometer driver."},
  {120u, 1u, 2u, "I2C", "SMBus and I2C HID touchpad paths are enumerated."},
  {121u, 1u, 0u, "SPI", "No SPI bus driver."},
  {122u, 1u, 0u, "GPIO", "No GPIO controller driver."},
  {123u, 1u, 3u, "UART", "16550-compatible serial console is driven."},
  {124u, 1u, 0u, "TPM 1.2 / 2.0", "No TPM driver."},
  {125u, 1u, 0u, "board LED / RGB", "No LED or RGB controller driver."},
  {201u, 2u, 3u, "PCI / PCIe", "PCI enumeration, ECAM when available and BAR sizing are active."},
  {202u, 2u, 2u, "USB 1.1", "UHCI controllers and boot HID are driven."},
  {203u, 2u, 1u, "USB 2.0", "EHCI controllers are enumerated only; no EHCI driver."},
  {204u, 2u, 2u, "USB 3.x", "xHCI storage and HID are driven; hubs and streams are limited."},
  {205u, 2u, 0u, "USB4", "No USB4 router or alternate-mode driver."},
  {206u, 2u, 1u, "EHCI", "PCI class 0c/03/20 is reported but not driven."},
  {207u, 2u, 2u, "xHCI", "Host controller, mass storage and boot HID are active."},
  {208u, 2u, 2u, "M.2 SATA", "AHCI disks are driven; M.2 form factor is not reported by the bus."},
  {209u, 2u, 3u, "M.2 NVMe", "NVMe namespaces are driven; M.2 form factor is inferred from the controller."},
  {210u, 2u, 2u, "IDE", "Legacy IDE channels are driven."},
  {211u, 2u, 1u, "IEEE 1394", "FireWire controllers are enumerated only."},
  {212u, 2u, 1u, "Thunderbolt", "Thunderbolt-class peripherals are enumerated only."},
  {213u, 2u, 2u, "I2C", "SMBus and I2C HID touchpad paths are enumerated."},
  {214u, 2u, 0u, "SPI", "No SPI bus driver."},
  {215u, 2u, 3u, "UART", "Serial console is available."},
  {216u, 2u, 1u, "SMBus", "PCI SMBus controllers are visible; no SMBus client protocol."},
  {217u, 2u, 1u, "ISA", "ISA bridges are visible to PCI enumeration."},
  {301u, 3u, 2u, "HDD", "AHCI/IDE block devices are driven; rotational media is not distinguished."},
  {302u, 3u, 2u, "SATA SSD", "AHCI disks are driven; NAND media is not distinguished."},
  {303u, 3u, 3u, "NVMe SSD", "NVMe namespaces, admin queues and I/O queues are driven."},
  {304u, 3u, 3u, "USB mass storage", "USB BOT disks are registered as block devices."},
  {305u, 3u, 2u, "external HDD", "USB disks are driven; enclosure type is not reported."},
  {306u, 3u, 3u, "CD / DVD", "ISO9660 mount path is implemented."},
  {307u, 3u, 0u, "Blu-ray", "No UDF or BD driver."},
  {308u, 3u, 2u, "card reader", "USB mass storage is driven; reader slots are not distinguished."},
  {309u, 3u, 1u, "RAID controller", "RAID PCI class is enumerated only."},
  {310u, 3u, 0u, "soft RAID", "No software RAID layer."},
  {311u, 3u, 1u, "SAS", "SAS controllers are enumerated only."},
  {312u, 3u, 1u, "Fibre Channel", "FC controllers are enumerated only."},
  {313u, 3u, 3u, "partition tables", "GPT parsing is implemented for installed disks."},
  {314u, 3u, 3u, "filesystems", "NovusFS, ext4, NTFS, FAT, exFAT and ISO9660 are present."},
  {315u, 3u, 3u, "TRIM", "NovusFS trim releases blocks through the WAL."},
  {316u, 3u, 3u, "SMART", "ATA/IDE SMART and NVMe Health log are read; USB bridges not supported."},
  {401u, 4u, 2u, "Intel UHD / Iris", "PCI display class is detected; GOP framebuffer is the usable output."},
  {402u, 4u, 1u, "AMD integrated GPU", "PCI display class is detected; GOP framebuffer is the usable output."},
  {403u, 4u, 1u, "NVIDIA discrete GPU", "PCI display class is detected; GOP framebuffer is the usable output."},
  {404u, 4u, 1u, "AMD discrete GPU", "PCI display class is detected; GOP framebuffer is the usable output."},
  {405u, 4u, 1u, "Intel Arc", "PCI display class is detected; GOP framebuffer is the usable output."},
  {406u, 4u, 4u, "VGA", "Connector type is not exposed by the firmware framebuffer."},
  {407u, 4u, 4u, "DVI", "Connector type is not exposed by the firmware framebuffer."},
  {408u, 4u, 4u, "HDMI", "Connector type is not exposed by the firmware framebuffer."},
  {409u, 4u, 4u, "DisplayPort", "Connector type is not exposed by the firmware framebuffer."},
  {410u, 4u, 4u, "USB-C display", "Connector type is not exposed by the firmware framebuffer."},
  {411u, 4u, 3u, "resolution", "Active output width and height are reported by CRTC."},
  {412u, 4u, 0u, "refresh rate", "No EDID or mode-setting timing reader."},
  {413u, 4u, 2u, "multi-monitor", "Multiple outputs are enumerated; clone/extend is limited."},
  {414u, 4u, 2u, "2D acceleration", "GPU 2D blit path is present; coverage is partial."},
  {415u, 4u, 0u, "OpenGL", "No user-space graphics or video API."},
  {416u, 4u, 0u, "Vulkan", "No user-space graphics or video API."},
  {417u, 4u, 0u, "video decode", "No user-space graphics or video API."},
  {418u, 4u, 4u, "laptop panel", "Panel type is not distinguished from an external output."},
  {419u, 4u, 0u, "backlight", "No backlight driver."},
  {420u, 4u, 0u, "brightness", "No brightness control."},
  {421u, 4u, 4u, "projector", "Projector type is not detected."},
  {422u, 4u, 4u, "portable monitor", "Portable monitor type is not detected."},
  {501u, 5u, 3u, "Fast Ethernet", "100 Mbit links are driven by e1000/rtl8139."},
  {502u, 5u, 3u, "Gigabit Ethernet", "1 Gbit links are driven by e1000/rtl8139."},
  {503u, 5u, 1u, "2.5G Ethernet", "2.5 Gbit link speed is visible; no dedicated driver."},
  {504u, 5u, 1u, "10G Ethernet", "10 Gbit link speed is visible; no dedicated driver."},
  {505u, 5u, 2u, "Wi-Fi 2.4 / 5 GHz", "802.11 link class is visible; association is not implemented."},
  {506u, 5u, 2u, "Wi-Fi 6", "AX adapter name is visible; 802.11ax association is not implemented."},
  {507u, 5u, 0u, "Wi-Fi 6E", "No 6 GHz band support."},
  {508u, 5u, 0u, "Wi-Fi 7", "No 802.11be support."},
  {509u, 5u, 0u, "Bluetooth 4.x", "No Bluetooth stack."},
  {510u, 5u, 0u, "Bluetooth 5.x", "No Bluetooth stack."},
  {511u, 5u, 0u, "4G module", "No cellular WWAN driver."},
  {512u, 5u, 0u, "5G module", "No cellular WWAN driver."},
  {513u, 5u, 0u, "InfiniBand", "No InfiniBand driver."},
  {514u, 5u, 2u, "high-speed NIC", "High link speeds are visible; vendor throughput paths are limited."},
  {515u, 5u, 0u, "Wake on LAN", "No WOL programming."},
  {601u, 6u, 2u, "onboard audio", "HDA codec is enumerated and one playback stream is driven."},
  {602u, 6u, 1u, "discrete sound card", "Multimedia PCI class is enumerated only."},
  {603u, 6u, 0u, "HDMI audio", "No HDMI audio device driver."},
  {604u, 6u, 0u, "DisplayPort audio", "No DisplayPort audio device driver."},
  {605u, 6u, 0u, "microphone", "No capture stream."},
  {606u, 6u, 0u, "line input", "No capture stream."},
  {607u, 6u, 2u, "speaker", "HDA output stream is available."},
  {608u, 6u, 2u, "headphone", "HDA output stream is available; jack routing is limited."},
  {609u, 6u, 0u, "microphone array", "No array processing."},
  {610u, 6u, 0u, "USB audio", "No USB audio class driver."},
  {611u, 6u, 0u, "Bluetooth audio", "No Bluetooth stack."},
  {701u, 7u, 2u, "PS/2 keyboard", "Legacy input node is present; scan-code set selection is limited."},
  {702u, 7u, 2u, "USB keyboard", "Boot-protocol USB keyboards are driven."},
  {703u, 7u, 0u, "Bluetooth keyboard", "No Bluetooth stack."},
  {704u, 7u, 2u, "mouse", "PS/2 and USB mouse reports are decoded."},
  {705u, 7u, 2u, "touchpad", "I2C HID touchpad is enumerated with pressure and click handling."},
  {706u, 7u, 0u, "pointing stick", "No TrackPoint driver."},
  {707u, 7u, 2u, "touchscreen", "HID touch descriptors are parsed when a touch device is present."},
  {708u, 7u, 0u, "digitizer", "No pen digitizer driver."},
  {709u, 7u, 0u, "gamepad", "No HID gamepad mapping."},
  {710u, 7u, 0u, "joystick", "No joystick driver."},
  {711u, 7u, 0u, "remote control", "No consumer-control mapping."},
  {712u, 7u, 2u, "function keys", "Keyboard scan codes are available; vendor Fn handling is limited."},
  {801u, 8u, 0u, "battery", "No ACPI battery/camera/sensor backlight driver."},
  {802u, 8u, 0u, "power adapter", "No ACPI battery/camera/sensor backlight driver."},
  {803u, 8u, 0u, "lid switch", "No ACPI battery/camera/sensor backlight driver."},
  {804u, 8u, 0u, "camera", "No ACPI battery/camera/sensor backlight driver."},
  {805u, 8u, 0u, "fingerprint", "No ACPI battery/camera/sensor backlight driver."},
  {806u, 8u, 0u, "face camera", "No ACPI battery/camera/sensor backlight driver."},
  {807u, 8u, 0u, "accelerometer / gyroscope", "No ACPI battery/camera/sensor backlight driver."},
  {808u, 8u, 0u, "ambient light sensor", "No ACPI battery/camera/sensor backlight driver."},
  {809u, 8u, 0u, "fan control", "No ACPI battery/camera/sensor backlight driver."},
  {810u, 8u, 0u, "keyboard backlight", "No ACPI battery/camera/sensor backlight driver."},
  {811u, 8u, 0u, "touchpad gestures", "No multi-finger gesture layer."},
  {812u, 8u, 2u, "hotkeys", "Keyboard events are available; only built-in key sequences act on them."},
  {901u, 9u, 0u, "printer", "No class driver for this peripheral."},
  {902u, 9u, 0u, "scanner", "No class driver for this peripheral."},
  {903u, 9u, 0u, "camera", "No class driver for this peripheral."},
  {904u, 9u, 0u, "microphone", "No class driver for this peripheral."},
  {905u, 9u, 0u, "Bluetooth speaker", "No class driver for this peripheral."},
  {906u, 9u, 0u, "gamepad", "No class driver for this peripheral."},
  {907u, 9u, 0u, "USB dongle", "No class driver for this peripheral."},
  {908u, 9u, 0u, "industrial capture", "No class driver for this peripheral."},
  {909u, 9u, 0u, "audio capture", "No class driver for this peripheral."},
  {910u, 9u, 0u, "video capture", "No class driver for this peripheral."},
  {911u, 9u, 2u, "external drive enclosure", "USB mass storage is driven; enclosure type is not reported."},
  {912u, 9u, 0u, "dock", "No class driver for this peripheral."},
  {913u, 9u, 3u, "serial port", "16550-compatible serial driver is present."},
  {914u, 9u, 0u, "parallel port", "No class driver for this peripheral."},
  {915u, 9u, 0u, "smart card", "No class driver for this peripheral."},
  {1001u, 10u, 2u, "multiple CPUs", "APs are started; the scheduler remains on the BSP."},
  {1002u, 10u, 2u, "large memory", "Large RAM maps are accepted; NUMA optimization is absent."},
  {1003u, 10u, 2u, "multiple GPUs", "Multiple display controllers are enumerated."},
  {1004u, 10u, 2u, "high-speed NIC", "High-speed links are visible; driver coverage is partial."},
  {1005u, 10u, 2u, "SAS / RAID", "SAS and RAID controllers are enumerated only."},
  {1006u, 10u, 0u, "IPMI / BMC", "No IPMI or BMC driver."},
  {1007u, 10u, 0u, "temperature / fan / redundant PSU", "No server health monitoring driver."},
  {1008u, 10u, 3u, "serial console", "Serial console is available."},
};

_Static_assert(sizeof(g_items) / sizeof(g_items[0]) == HWCAP_ITEM_COUNT,
               "hardware matrix item count drift");

static const char *const g_groups[HWCAP_GROUP_COUNT + 1u] = {
  "?", "motherboard", "bus", "storage", "display", "network",
  "audio", "input", "laptop", "peripheral", "server",
};

static const char *const g_status[5u] = {
  "missing", "detected", "partial", "supported", "unevaluated",
};

const char *hwcap_status_name(UINT8 status) {
  return status < 5u ? g_status[status] : g_status[0];
}

const char *hwcap_group_name(UINT8 group) {
  return group <= HWCAP_GROUP_COUNT ? g_groups[group] : g_groups[0];
}

const hwcap_item_t *hwcap_item_at(UINT32 index) {
  return index < HWCAP_ITEM_COUNT ? &g_items[index] : 0;
}

static UINT8 runtime_status(const hwcap_item_t *item, const hwcap_facts_t *f) {
  switch (item->id) {
  case 101u: return (f->cpu_cores >= 1u ? 3u : 0u);
  case 102u: return (f->cpu_cores >= 2u ? 3u : 0u);
  case 103u: return (f->cpu_ht >= 1u ? 2u : 0u);
  case 104u: return 4;
  case 105u: return (f->acpi >= 1u ? 2u : 0u);
  case 106u: return (f->cpu_freq_mhz >= 1u ? 2u : 0u);
  case 107u: return (f->pci_bridge != 0u || f->pci_system != 0u ? 2u : 0u);
  case 108u: return (f->pci_bridge != 0u || f->pci_system != 0u ? 2u : 0u);
  case 109u: return (f->ram_bytes >= 1u ? 3u : 0u);
  case 110u: return 4;
  case 111u: return 4;
  case 112u: return 3;
  case 113u: return 3;
  case 114u: return (f->acpi >= 1u ? 2u : 0u);
  case 115u: return 4;
  case 116u: return 4;
  case 117u: return 0;
  case 118u: return 0;
  case 119u: return 0;
  case 120u: return (f->smbus != 0u || f->touchpad != 0u ? 2u : 0u);
  case 121u: return 0;
  case 122u: return 0;
  case 123u: return 3;
  case 124u: return 0;
  case 125u: return 0;
  case 201u: return (f->pci_count >= 1u ? 3u : 0u);
  case 202u: return (f->usb_uhci >= 1u ? 2u : 0u);
  case 203u: return (f->usb_ehci >= 1u ? 1u : 0u);
  case 204u: return (f->usb_xhci >= 1u ? 2u : 0u);
  case 205u: return 0;
  case 206u: return (f->usb_ehci >= 1u ? 1u : 0u);
  case 207u: return (f->usb_xhci >= 1u ? 2u : 0u);
  case 208u: return (f->blk_ahci >= 1u ? 2u : 0u);
  case 209u: return (f->blk_nvme >= 1u ? 3u : 0u);
  case 210u: return (f->blk_ide >= 1u ? 2u : 0u);
  case 211u: return (f->firewire >= 1u ? 1u : 0u);
  case 212u: return (f->thunderbolt >= 1u ? 1u : 0u);
  case 213u: return (f->smbus != 0u || f->touchpad != 0u ? 2u : 0u);
  case 214u: return 0;
  case 215u: return 3;
  case 216u: return (f->smbus >= 1u ? 1u : 0u);
  case 217u: return (f->isa >= 1u ? 1u : 0u);
  case 301u: return (f->blk_ahci != 0u || f->blk_ide != 0u ? 2u : 0u);
  case 302u: return (f->blk_ahci >= 1u ? 2u : 0u);
  case 303u: return (f->blk_nvme >= 1u ? 3u : 0u);
  case 304u: return (f->blk_usb >= 1u ? 3u : 0u);
  case 305u: return (f->blk_usb >= 1u ? 2u : 0u);
  case 306u: return (f->blk_optical != 0u || f->fs_iso9660 != 0u ? 3u : 0u);
  case 307u: return 0;
  case 308u: return (f->blk_card >= 1u ? 2u : 0u);
  case 309u: return (f->raid >= 1u ? 1u : 0u);
  case 310u: return 0;
  case 311u: return (f->sas >= 1u ? 1u : 0u);
  case 312u: return (f->fc >= 1u ? 1u : 0u);
  case 313u: return 3;
  case 314u: return 3;
  case 315u: return 3;
  case 316u: return (f->blk_ahci != 0u || f->blk_nvme != 0u || f->blk_ide != 0u ? 3u : 0u);
  case 401u: return (f->gpu_intel >= 1u ? 2u : 0u);
  case 402u: return (f->gpu_amd >= 1u ? 1u : 0u);
  case 403u: return (f->gpu_nvidia >= 1u ? 1u : 0u);
  case 404u: return (f->gpu_amd >= 1u ? 1u : 0u);
  case 405u: return (f->gpu_arc >= 1u ? 1u : 0u);
  case 406u: return 4;
  case 407u: return 4;
  case 408u: return 4;
  case 409u: return 4;
  case 410u: return 4;
  case 411u: return (f->outputs >= 1u ? 3u : 0u);
  case 412u: return 0;
  case 413u: return (f->multi_output >= 1u ? 2u : 0u);
  case 414u: return (f->gfx2d >= 1u ? 2u : 0u);
  case 415u: return 0;
  case 416u: return 0;
  case 417u: return 0;
  case 418u: return 4;
  case 419u: return (f->backlight >= 1u ? 3u : 0u);
  case 420u: return (f->brightness >= 1u ? 3u : 0u);
  case 421u: return 4;
  case 422u: return 4;
  case 501u: return (f->net_100 >= 1u ? 3u : 0u);
  case 502u: return (f->net_1000 >= 1u ? 3u : 0u);
  case 503u: return (f->net_2500 >= 1u ? 1u : 0u);
  case 504u: return (f->net_10000 >= 1u ? 1u : 0u);
  case 505u: return (f->net_wifi >= 1u ? 2u : 0u);
  case 506u: return (f->net_wifi6 >= 1u ? 2u : 0u);
  case 507u: return 0;
  case 508u: return 0;
  case 509u: return 0;
  case 510u: return 0;
  case 511u: return 0;
  case 512u: return 0;
  case 513u: return 0;
  case 514u: return (f->net_10000 >= 1u ? 2u : 0u);
  case 515u: return 0;
  case 601u: return (f->hda >= 1u ? 2u : 0u);
  case 602u: return (f->pci_multimedia >= 1u ? 1u : 0u);
  case 603u: return 0;
  case 604u: return 0;
  case 605u: return 0;
  case 606u: return 0;
  case 607u: return (f->hda >= 1u ? 2u : 0u);
  case 608u: return (f->hda >= 1u ? 2u : 0u);
  case 609u: return 0;
  case 610u: return 0;
  case 611u: return 0;
  case 701u: return (f->ps2_kbd >= 1u ? 2u : 0u);
  case 702u: return (f->usb_kbd >= 1u ? 2u : 0u);
  case 703u: return 0;
  case 704u: return (f->usb_mouse != 0u || f->ps2_mouse != 0u ? 2u : 0u);
  case 705u: return (f->touchpad >= 1u ? 2u : 0u);
  case 706u: return 0;
  case 707u: return (f->touch >= 1u ? 2u : 0u);
  case 708u: return 0;
  case 709u: return 0;
  case 710u: return 0;
  case 711u: return 0;
  case 712u: return (f->ps2_kbd != 0u || f->usb_kbd != 0u ? 2u : 0u);
  case 801u: return 0;
  case 802u: return 0;
  case 803u: return 0;
  case 804u: return 0;
  case 805u: return 0;
  case 806u: return 0;
  case 807u: return 0;
  case 808u: return 0;
  case 809u: return 0;
  case 810u: return 0;
  case 811u: return 0;
  case 812u: return (f->ps2_kbd != 0u || f->usb_kbd != 0u ? 2u : 0u);
  case 901u: return 0;
  case 902u: return 0;
  case 903u: return 0;
  case 904u: return 0;
  case 905u: return 0;
  case 906u: return 0;
  case 907u: return 0;
  case 908u: return 0;
  case 909u: return 0;
  case 910u: return 0;
  case 911u: return (f->blk_usb >= 1u ? 2u : 0u);
  case 912u: return 0;
  case 913u: return 3;
  case 914u: return 0;
  case 915u: return 0;
  case 1001u: return (f->ap_online >= 2u ? 2u : 0u);
  case 1002u: return (f->ram_bytes >= 34359738368u ? 2u : 0u);
  case 1003u: return (f->pci_display >= 2u ? 2u : 0u);
  case 1004u: return (f->net_10000 >= 1u ? 2u : 0u);
  case 1005u: return (f->sas != 0u || f->raid != 0u ? 2u : 0u);
  case 1006u: return 0;
  case 1007u: return 0;
  case 1008u: return 3;
  default: return item->status;
  }
}

static void append_str(char **out, UINTN *left, const char *s) {
  while (*s != 0 && *left > 1u) {
    **out = *s++;
    (*out)++;
    (*left)--;
  }
}

static void append_dec(char **out, UINTN *left, UINT32 v) {
  char tmp[12];
  UINTN n = 0u;

  if (*left <= 1u) return;
  do {
    tmp[n++] = (char)('0' + v % 10u);
    v /= 10u;
  } while (v != 0u && n < sizeof(tmp));
  while (n != 0u && *left > 1u) {
    **out = tmp[--n];
    (*out)++;
    (*left)--;
  }
}

UINT32 hwcap_build(const hwcap_facts_t *facts, char *dst, UINT32 cap) {
  char *out = dst;
  UINTN left = cap;

  if (facts == 0 || dst == 0 || cap == 0u) return 0u;
  for (UINT32 i = 0u; i < HWCAP_ITEM_COUNT; i++) {
    UINT8 status = runtime_status(&g_items[i], facts);

    append_dec(&out, &left, g_items[i].id);
    append_str(&out, &left, "|");
    append_dec(&out, &left, g_items[i].group);
    append_str(&out, &left, "|");
    append_str(&out, &left, hwcap_status_name(status));
    append_str(&out, &left, "|");
    append_str(&out, &left, g_items[i].name);
    append_str(&out, &left, "|");
    append_str(&out, &left, g_items[i].note);
    append_str(&out, &left, "\n");
  }
  *out = 0;
  return (UINT32)(out - dst);
}
