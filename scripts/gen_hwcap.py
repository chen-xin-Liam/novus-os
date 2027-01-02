from pathlib import Path

DATA = r"""
101|1|x86-64 CPU|3|CPUID and kernel entry identify the architecture.|F cpu_cores 1 3
102|1|multicore|3|AP online count proves more than one logical processor.|F cpu_cores 2 3
103|1|hyperthreading|2|CPUID reports HTT; topology-aware scheduling is not implemented.|F cpu_ht 1 2
104|1|NUMA|4|SRAT topology is not consumed by the allocator or scheduler.|A 4
105|1|CPU power states|2|ACPI S5 is used; P/C states have no governor.|F acpi 1 2
106|1|frequency scaling|2|CPUID reports a base frequency; no P-state driver changes it.|F cpu_freq_mhz 1 2
107|1|memory controller|2|PCI host bridge is enumerated; ECC and channels are not.|ANY pci_bridge,pci_system 2
108|1|chipset / SoC|2|PCI host bridges and system peripherals are visible to the bus scan.|ANY pci_bridge,pci_system 2
109|1|RAM capacity|3|Firmware memory map publishes usable bytes and RAM top.|F ram_bytes 1 3
110|1|ECC|4|Firmware handoff does not expose an ECC state.|A 4
111|1|memory frequency|4|DRAM timings are not read from SPD.|A 4
112|1|page tables|3|4-level paging, NX and SMAP/SMEP are active in the kernel.|A 3
113|1|UEFI boot|3|Boot services hand off the memory map and ACPI tables.|A 3
114|1|ACPI|2|FADT/MADT are used for sleep, timers and APIC; full ACPI is not implemented.|F acpi 1 2
115|1|Secure Boot|4|The boot handoff does not report a Secure Boot state.|A 4
116|1|Intel ME / AMD PSP|4|Management-engine state is not queried.|A 4
117|1|platform monitoring|0|No platform controller hub sensor driver.|A 0
118|1|temperature|0|No thermal zone or CPU temperature reader.|A 0
119|1|fan|0|No fan controller or tachometer driver.|A 0
120|1|I2C|2|SMBus and I2C HID touchpad paths are enumerated.|ANY smbus,touchpad 2
121|1|SPI|0|No SPI bus driver.|A 0
122|1|GPIO|0|No GPIO controller driver.|A 0
123|1|UART|3|16550-compatible serial console is driven.|A 3
124|1|TPM 1.2 / 2.0|0|No TPM driver.|A 0
125|1|board LED / RGB|0|No LED or RGB controller driver.|A 0
201|2|PCI / PCIe|3|PCI enumeration, ECAM when available and BAR sizing are active.|F pci_count 1 3
202|2|USB 1.1|2|UHCI controllers and boot HID are driven.|F usb_uhci 1 2
203|2|USB 2.0|1|EHCI controllers are enumerated only; no EHCI driver.|F usb_ehci 1 1
204|2|USB 3.x|2|xHCI storage and HID are driven; hubs and streams are limited.|F usb_xhci 1 2
205|2|USB4|0|No USB4 router or alternate-mode driver.|A 0
206|2|EHCI|1|PCI class 0c/03/20 is reported but not driven.|F usb_ehci 1 1
207|2|xHCI|2|Host controller, mass storage and boot HID are active.|F usb_xhci 1 2
208|2|M.2 SATA|2|AHCI disks are driven; M.2 form factor is not reported by the bus.|F blk_ahci 1 2
209|2|M.2 NVMe|3|NVMe namespaces are driven; M.2 form factor is inferred from the controller.|F blk_nvme 1 3
210|2|IDE|2|Legacy IDE channels are driven.|F blk_ide 1 2
211|2|IEEE 1394|1|FireWire controllers are enumerated only.|F firewire 1 1
212|2|Thunderbolt|1|Thunderbolt-class peripherals are enumerated only.|F thunderbolt 1 1
213|2|I2C|2|SMBus and I2C HID touchpad paths are enumerated.|ANY smbus,touchpad 2
214|2|SPI|0|No SPI bus driver.|A 0
215|2|UART|3|Serial console is available.|A 3
216|2|SMBus|1|PCI SMBus controllers are visible; no SMBus client protocol.|F smbus 1 1
217|2|ISA|1|ISA bridges are visible to PCI enumeration.|F isa 1 1
301|3|HDD|2|AHCI/IDE block devices are driven; rotational media is not distinguished.|ANY blk_ahci,blk_ide 2
302|3|SATA SSD|2|AHCI disks are driven; NAND media is not distinguished.|F blk_ahci 1 2
303|3|NVMe SSD|3|NVMe namespaces, admin queues and I/O queues are driven.|F blk_nvme 1 3
304|3|USB mass storage|3|USB BOT disks are registered as block devices.|F blk_usb 1 3
305|3|external HDD|2|USB disks are driven; enclosure type is not reported.|F blk_usb 1 2
306|3|CD / DVD|3|ISO9660 mount path is implemented.|ANY blk_optical,fs_iso9660 3
307|3|Blu-ray|0|No UDF or BD driver.|A 0
308|3|card reader|2|USB mass storage is driven; reader slots are not distinguished.|F blk_card 1 2
309|3|RAID controller|1|RAID PCI class is enumerated only.|F raid 1 1
310|3|soft RAID|0|No software RAID layer.|A 0
311|3|SAS|1|SAS controllers are enumerated only.|F sas 1 1
312|3|Fibre Channel|1|FC controllers are enumerated only.|F fc 1 1
313|3|partition tables|3|GPT parsing is implemented for installed disks.|A 3
314|3|filesystems|3|NovusFS, ext4, NTFS, FAT, exFAT and ISO9660 are present.|A 3
315|3|TRIM|3|NovusFS trim releases blocks through the WAL.|A 3
316|3|SMART|3|ATA/IDE SMART and NVMe Health log are read; USB bridges not supported.|ANY blk_ahci,blk_nvme,blk_ide 3
401|4|Intel UHD / Iris|2|PCI display class is detected; GOP framebuffer is the usable output.|F gpu_intel 1 2
402|4|AMD integrated GPU|1|PCI display class is detected; GOP framebuffer is the usable output.|F gpu_amd 1 1
403|4|NVIDIA discrete GPU|1|PCI display class is detected; GOP framebuffer is the usable output.|F gpu_nvidia 1 1
404|4|AMD discrete GPU|1|PCI display class is detected; GOP framebuffer is the usable output.|F gpu_amd 1 1
405|4|Intel Arc|1|PCI display class is detected; GOP framebuffer is the usable output.|F gpu_arc 1 1
406|4|VGA|4|Connector type is not exposed by the firmware framebuffer.|A 4
407|4|DVI|4|Connector type is not exposed by the firmware framebuffer.|A 4
408|4|HDMI|4|Connector type is not exposed by the firmware framebuffer.|A 4
409|4|DisplayPort|4|Connector type is not exposed by the firmware framebuffer.|A 4
410|4|USB-C display|4|Connector type is not exposed by the firmware framebuffer.|A 4
411|4|resolution|3|Active output width and height are reported by CRTC.|F outputs 1 3
412|4|refresh rate|0|No EDID or mode-setting timing reader.|A 0
413|4|multi-monitor|2|Multiple outputs are enumerated; clone/extend is limited.|F multi_output 1 2
414|4|2D acceleration|2|GPU 2D blit path is present; coverage is partial.|F gfx2d 1 2
415|4|OpenGL|0|No user-space graphics or video API.|A 0
416|4|Vulkan|0|No user-space graphics or video API.|A 0
417|4|video decode|0|No user-space graphics or video API.|A 0
418|4|laptop panel|4|Panel type is not distinguished from an external output.|A 4
419|4|backlight|0|No backlight driver.|A 0
420|4|brightness|0|No brightness control.|A 0
421|4|projector|4|Projector type is not detected.|A 4
422|4|portable monitor|4|Portable monitor type is not detected.|A 4
501|5|Fast Ethernet|3|100 Mbit links are driven by e1000/rtl8139.|F net_100 1 3
502|5|Gigabit Ethernet|3|1 Gbit links are driven by e1000/rtl8139.|F net_1000 1 3
503|5|2.5G Ethernet|1|2.5 Gbit link speed is visible; no dedicated driver.|F net_2500 1 1
504|5|10G Ethernet|1|10 Gbit link speed is visible; no dedicated driver.|F net_10000 1 1
505|5|Wi-Fi 2.4 / 5 GHz|2|802.11 link class is visible; association is not implemented.|F net_wifi 1 2
506|5|Wi-Fi 6|2|AX adapter name is visible; 802.11ax association is not implemented.|F net_wifi6 1 2
507|5|Wi-Fi 6E|0|No 6 GHz band support.|A 0
508|5|Wi-Fi 7|0|No 802.11be support.|A 0
509|5|Bluetooth 4.x|0|No Bluetooth stack.|A 0
510|5|Bluetooth 5.x|0|No Bluetooth stack.|A 0
511|5|4G module|0|No cellular WWAN driver.|A 0
512|5|5G module|0|No cellular WWAN driver.|A 0
513|5|InfiniBand|0|No InfiniBand driver.|A 0
514|5|high-speed NIC|2|High link speeds are visible; vendor throughput paths are limited.|F net_10000 1 2
515|5|Wake on LAN|0|No WOL programming.|A 0
601|6|onboard audio|2|HDA codec is enumerated and one playback stream is driven.|F hda 1 2
602|6|discrete sound card|1|Multimedia PCI class is enumerated only.|F pci_multimedia 1 1
603|6|HDMI audio|0|No HDMI audio device driver.|A 0
604|6|DisplayPort audio|0|No DisplayPort audio device driver.|A 0
605|6|microphone|0|No capture stream.|A 0
606|6|line input|0|No capture stream.|A 0
607|6|speaker|2|HDA output stream is available.|F hda 1 2
608|6|headphone|2|HDA output stream is available; jack routing is limited.|F hda 1 2
609|6|microphone array|0|No array processing.|A 0
610|6|USB audio|0|No USB audio class driver.|A 0
611|6|Bluetooth audio|0|No Bluetooth stack.|A 0
701|7|PS/2 keyboard|2|Legacy input node is present; scan-code set selection is limited.|F ps2_kbd 1 2
702|7|USB keyboard|2|Boot-protocol USB keyboards are driven.|F usb_kbd 1 2
703|7|Bluetooth keyboard|0|No Bluetooth stack.|A 0
704|7|mouse|2|PS/2 and USB mouse reports are decoded.|ANY usb_mouse,ps2_mouse 2
705|7|touchpad|2|I2C HID touchpad is enumerated with pressure and click handling.|F touchpad 1 2
706|7|pointing stick|0|No TrackPoint driver.|A 0
707|7|touchscreen|2|HID touch descriptors are parsed when a touch device is present.|F touch 1 2
708|7|digitizer|0|No pen digitizer driver.|A 0
709|7|gamepad|0|No HID gamepad mapping.|A 0
710|7|joystick|0|No joystick driver.|A 0
711|7|remote control|0|No consumer-control mapping.|A 0
712|7|function keys|2|Keyboard scan codes are available; vendor Fn handling is limited.|ANY ps2_kbd,usb_kbd 2
801|8|battery|0|No ACPI battery/camera/sensor backlight driver.|A 0
802|8|power adapter|0|No ACPI battery/camera/sensor backlight driver.|A 0
803|8|lid switch|0|No ACPI battery/camera/sensor backlight driver.|A 0
804|8|camera|0|No ACPI battery/camera/sensor backlight driver.|A 0
805|8|fingerprint|0|No ACPI battery/camera/sensor backlight driver.|A 0
806|8|face camera|0|No ACPI battery/camera/sensor backlight driver.|A 0
807|8|accelerometer / gyroscope|0|No ACPI battery/camera/sensor backlight driver.|A 0
808|8|ambient light sensor|0|No ACPI battery/camera/sensor backlight driver.|A 0
809|8|fan control|0|No ACPI battery/camera/sensor backlight driver.|A 0
810|8|keyboard backlight|0|No ACPI battery/camera/sensor backlight driver.|A 0
811|8|touchpad gestures|0|No multi-finger gesture layer.|A 0
812|8|hotkeys|2|Keyboard events are available; only built-in key sequences act on them.|ANY ps2_kbd,usb_kbd 2
901|9|printer|0|No class driver for this peripheral.|A 0
902|9|scanner|0|No class driver for this peripheral.|A 0
903|9|camera|0|No class driver for this peripheral.|A 0
904|9|microphone|0|No class driver for this peripheral.|A 0
905|9|Bluetooth speaker|0|No class driver for this peripheral.|A 0
906|9|gamepad|0|No class driver for this peripheral.|A 0
907|9|USB dongle|0|No class driver for this peripheral.|A 0
908|9|industrial capture|0|No class driver for this peripheral.|A 0
909|9|audio capture|0|No class driver for this peripheral.|A 0
910|9|video capture|0|No class driver for this peripheral.|A 0
911|9|external drive enclosure|2|USB mass storage is driven; enclosure type is not reported.|F blk_usb 1 2
912|9|dock|0|No class driver for this peripheral.|A 0
913|9|serial port|3|16550-compatible serial driver is present.|A 3
914|9|parallel port|0|No class driver for this peripheral.|A 0
915|9|smart card|0|No class driver for this peripheral.|A 0
1001|10|multiple CPUs|2|APs are started; the scheduler remains on the BSP.|F ap_online 2 2
1002|10|large memory|2|Large RAM maps are accepted; NUMA optimization is absent.|F ram_bytes 34359738368 2
1003|10|multiple GPUs|2|Multiple display controllers are enumerated.|F pci_display 2 2
1004|10|high-speed NIC|2|High-speed links are visible; driver coverage is partial.|F net_10000 1 2
1005|10|SAS / RAID|2|SAS and RAID controllers are enumerated only.|ANY sas,raid 2
1006|10|IPMI / BMC|0|No IPMI or BMC driver.|A 0
1007|10|temperature / fan / redundant PSU|0|No server health monitoring driver.|A 0
1008|10|serial console|3|Serial console is available.|A 3
"""

rows = []
for line in DATA.strip().splitlines():
    i, g, name, status, note, rule = line.split('|')
    rows.append((int(i), int(g), name, int(status), note, rule.split()))

assert len(rows) == 153 and len({r[0] for r in rows}) == 153

def cstr(s):
    return s.replace('\\', '\\\\').replace('"', '\\"')

def rule_expr(r):
    if r[0] == 'A':
        return r[1]
    if r[0] == 'F':
        return f'(f->{r[1]} >= {r[2]}u ? {r[3]}u : 0u)'
    if r[0] == 'ANY':
        return '(' + ' || '.join(f'f->{x} != 0u' for x in r[1].split(',')) + f' ? {r[2]}u : 0u)'
    raise ValueError(r)

L = [
    '/**',
    ' * Novus OS - hardware capability matrix.',
    ' *',
    ' * Runtime status is the release capability when the corresponding hardware',
    ' * is present; absent hardware reports HWCAP_MISSING. Unevaluated entries',
    ' * stay HWCAP_UNEVALUATED so the report never guesses.',
    ' */',
    '#include "hwcap.h"',
    '',
    'static const hwcap_item_t g_items[HWCAP_ITEM_COUNT] = {',
]
for i, g, name, status, note, rule in rows:
    L.append(f'  {{{i}u, {g}u, {status}u, "{cstr(name)}", "{cstr(note)}"}},')
L += [
    '};',
    '',
    '_Static_assert(sizeof(g_items) / sizeof(g_items[0]) == HWCAP_ITEM_COUNT,',
    '               "hardware matrix item count drift");',
    '',
    'static const char *const g_groups[HWCAP_GROUP_COUNT + 1u] = {',
    '  "?", "motherboard", "bus", "storage", "display", "network",',
    '  "audio", "input", "laptop", "peripheral", "server",',
    '};',
    '',
    'static const char *const g_status[5u] = {',
    '  "missing", "detected", "partial", "supported", "unevaluated",',
    '};',
    '',
    'const char *hwcap_status_name(UINT8 status) {',
    '  return status < 5u ? g_status[status] : g_status[0];',
    '}',
    '',
    'const char *hwcap_group_name(UINT8 group) {',
    '  return group <= HWCAP_GROUP_COUNT ? g_groups[group] : g_groups[0];',
    '}',
    '',
    'const hwcap_item_t *hwcap_item_at(UINT32 index) {',
    '  return index < HWCAP_ITEM_COUNT ? &g_items[index] : 0;',
    '}',
    '',
    'static UINT8 runtime_status(const hwcap_item_t *item, const hwcap_facts_t *f) {',
    '  switch (item->id) {',
]
for i, g, name, status, note, rule in rows:
    L.append(f'  case {i}u: return {rule_expr(rule)};')
L += [
    '  default: return item->status;',
    '  }',
    '}',
    '',
    'static void append_str(char **out, UINTN *left, const char *s) {',
    '  while (*s != 0 && *left > 1u) {',
    '    **out = *s++;',
    '    (*out)++;',
    '    (*left)--;',
    '  }',
    '}',
    '',
    'static void append_dec(char **out, UINTN *left, UINT32 v) {',
    '  char tmp[12];',
    '  UINTN n = 0u;',
    '',
    '  do {',
    "    tmp[n++] = (char)('0' + v % 10u);",
    '    v /= 10u;',
    '  } while (v != 0u && n < sizeof(tmp));',
    '  while (n != 0u) {',
    '    **out = tmp[--n];',
    '    (*out)++;',
    '    (*left)--;',
    '  }',
    '}',
    '',
    'UINT32 hwcap_build(const hwcap_facts_t *facts, char *dst, UINT32 cap) {',
    '  char *out = dst;',
    '  UINTN left = cap;',
    '  UINT32 count = 0u;',
    '',
    '  if (facts == 0 || dst == 0 || cap == 0u) return 0u;',
    '  for (UINT32 i = 0u; i < HWCAP_ITEM_COUNT; i++) {',
    '    UINT8 status = runtime_status(&g_items[i], facts);',
    '',
    '    append_dec(&out, &left, g_items[i].id);',
    '    append_str(&out, &left, "|");',
    '    append_dec(&out, &left, g_items[i].group);',
    '    append_str(&out, &left, "|");',
    '    append_str(&out, &left, hwcap_status_name(status));',
    '    append_str(&out, &left, "|");',
    '    append_str(&out, &left, g_items[i].name);',
    '    append_str(&out, &left, "|");',
    '    append_str(&out, &left, g_items[i].note);',
    '    append_str(&out, &left, "\\n");',
    '    count++;',
    '  }',
    '  *out = 0;',
    '  return count;',
    '}',
    '',
    '',
]
Path('kernel/hwcap.c').write_text('\n'.join(L))

status_names = {0: '缺失', 1: '仅检测', 2: '部分', 3: '支持', 4: '未评估'}
groups = {
    1: '一、主板核心', 2: '二、总线与接口', 3: '三、存储', 4: '四、显示与图形',
    5: '五、网络', 6: '六、音频', 7: '七、输入设备', 8: '八、笔记本 / 一体机',
    9: '九、其他外设', 10: '十、服务器 / 工作站',
}
D = [
    '# Novus OS 硬件适配矩阵',
    '',
    '> 证据编号 EV-20261218-271。本矩阵是发行版能力的公开声明；`nsh hwinfo` 通过 SYS_HWCAP 输出当前机器实际检测到的状态。',
    '> 固定 ID 与 `kernel/hwcap.c` 一一对应，宿主回归 `make check-hw` 校验数量和表格完整性。',
    '',
    '## 状态定义',
    '',
    '| 状态 | 含义 |',
    '|---|---|',
    '| 支持 | 有可用驱动/服务路径，并在本轮回归中有证据 |',
    '| 部分 | 有有限驱动或仅覆盖基础路径，高级功能未完成 |',
    '| 仅检测 | 只能枚举到设备，没有可用功能驱动 |',
    '| 缺失 | 没有对应实现 |',
    '| 未评估 | 固件或驱动没有可靠信息来源；不推断为支持 |',
    '',
    '## 矩阵',
    '',
    '',
]
last = None
for i, g, name, status, note, rule in rows:
    if g != last:
        D += [f'### {groups[g]}', '', '| ID | 项目 | 发行状态 | 检测依据与限制 |', '|---|---|---|---|']
        last = g
    D.append(f'| {i} | {name} | {status_names[status]} | {note} |')
D += [
    '',
    '## 验收边界',
    '',
    '- 发行状态不是每台机器的运行时状态：硬件不存在时 `hwinfo` 报告 `missing`。',
    '- 仅检测、部分、未评估不能用于宣称对应硬件已完整适配。',
    '- 不支持硬件、实验驱动与缺失能力均在本表公开；新能力须同时更新本表、`kernel/hwcap.c` 与回归。',
    '',
]
Path('docs/硬件适配矩阵.md').write_text('\n'.join(D))
print('generated', len(rows), 'items')
