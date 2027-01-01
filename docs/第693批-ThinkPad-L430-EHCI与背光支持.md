# 第 693 批：ThinkPad L430 支持——EHCI USB2 驱动与 Intel PCH/CPU 背光

- 基线：`upstream/main=42e3e1e185098b96236b2eaf2e16b5a3dcddafb2`
- 分支：`feat/l430-support`
- 目标：补齐 ThinkPad L430（Intel 7 系列 HM76/QM77，Sandy/Ivy Bridge，2012）的 USB 2.0 与背光通路，并如实记录仍未覆盖的硬件。

## 本轮落地

### 1. EHCI USB 2.0 驱动（`drivers/usb/ehci/ehci.c`、`ehci.h`）

- 匹配 PCI class `0C/03/20`（EHCI），最多 2 个控制器（L430 EHCI #1 `8086:1e26`、EHCI #2 `8086:1e2d`），映射 BAR0 MMIO（UC）。
- 异步调度：每控制器 64 个 QH 槽 + 64 个 qTD 槽，支持控制传输（SETUP/DATA/STATUS）与 Bulk BOT；DTC、每 qTD toggle、CERR=3、ACTIVE/HALT/ERROR 处理。
- Bulk BOT 大容量存储：CBW/CSW、READ CAPACITY(10)、READ/WRITE(10/16)、SYNCHRONIZE CACHE(10)、GET_MAX_LUN；注册 `blkdev_t`（`usbNN`，可移动标记）。
- 周期性调度：1024 项 frame list + 中断 QH，boot HID 键盘/鼠标解码与键盘 LED 上报；`ehci_hid_poll()` 接入 `usb_hid_poll()`，`ehci_kbd_set_leds()` 接入 `hid_kbd_set_leds()`。
- Hub 支持：GET_DESCRIPTOR(0x29)、端口供电/复位/状态、清除 C_PORT_RESET/C_PORT_CONNECTION，高速下游设备枚举。
- 集成：`Makefile` 加入源文件与头路径；`include/novus/usb.h` 声明接口；`drivers/usb/xhci/usb.c` 在初始化/轮询/设备计数与信息/LED 路径中接入 EHCI。
- 已修复的实现问题：`ehci_init` 的 PCI 设备数组移到静态区（原栈上 4KB+ 导致早期栈溢出）；端口操作基址使用保存的 `hc->op`（原把 HCIVERSION 拼入偏移导致越界）；QEMU EHCI PORTSC 复位需写 1 再写 0 才置 PED。
- **未实现**：Hi-Speed Hub 下游全速/低速设备的 split 事务（siTD）与 ISO 传输；目前对全/低速下游设备记录不支持，不提交 split 事务。QEMU `usb-ehci` 模型也不提供 split siTD。

### 2. Intel PCH/CPU 背光（`drivers/gpu/drm/intel_backlight.c`）

- 仅在 Intel Gen6（Sandy Bridge）或 Gen7（Ivy Bridge）且 GPU MMIO 可读时启用。
- 读取/写入 `BLC_PWM_PCH_CTL1(0xC8250)`、`BLC_PWM_PCH_CTL2(0xC8254)`、`BLC_PWM_CPU_CTL(0x48254)`、`BLC_PWM_CPU_CTL2(0x48250)`。
- Gen7 走 LPT/PCH 路径：保留当前 duty，写 `max<<16|duty` 并置 `PCH_CTL1` override+enable；Gen6 走 CPU_CTL 路径：置 `CPU_CTL2` enable 并写 duty、置 `PCH_CTL1` enable。
- 提供 init/ready/set/get/percent/max；`kernel/kmain.c` 在 `intel_gpu_init()` 后初始化；hwcap 419/420 由探测事实置为支持；`include/novus/driver.h` 声明接口。
- **未实现**：ACPI EC / ThinkPad HKEY 事件、Fn 亮度热键、ThinkLight；没有在 L430 真机验证背光实际变化。

## 验证

- 构建：`make -j4 out/NOVUS.EFI iso` exit=0（Linux vm；本地缺 MinGW 工具链，`out/win32/cpp98test.exe`/`wowdemo32.exe` 为本地占位，不在提交内）。
- 宿主机：`HOSTCC=... bash tests/unit/driver-layout.sh` 全过；`python3 scripts/check_docs_links.py` 0 broken。
- QEMU EHCI 键盘：`-device usb-ehci,id=ehci0 -device usb-kbd,bus=ehci0.0`，OVMF 启动到 `[ND] demo desktop painted` 无 TRAP；QEMU trace 可见周期 QH 持续处理 keyboard interrupt packet，`sendkey` 后出现 packet free/writeback。
- QEMU EHCI 存储：`-device usb-ehci,id=ehci0 -drive if=none,id=u0,format=raw,file=/tmp/ehci-disk.img -device usb-storage,drive=u0,bus=ehci0.0`，日志显示 CBW/data/CSW 成功、`ehci storage registered`，内核块设备扫描反复读取成功。
- 背光驱动只经过编译与代码路径检查，QEMU 无 Intel PCH/CPU PWM 设备，未做真机验证。

## 仍未完成的 L430 部件（如实）

| 部件 | 原因 |
|---|---|
| 无线 Centrino 2200/2230 | 缺固件与完整 802.11/WPA2 协议栈 |
| USB2 Hub 后全/低速设备（蓝牙/摄像头/指纹） | EHCI 缺 split 事务；且分别缺 HCI/UVC/指纹协议 |
| Realtek RTS5229 读卡器 | 专有 `rtsx_pci` 协议，非标准 SDHCI；仓库无驱动 |
| ExpressCard / TPM | 无 PCIe 热插拔枚举、无 TPM 栈 |
| ACPI EC / Fn 热键 / ThinkLight | 当前 ACPI 仅表发现，无 AML/EC 解释器 |
| 背光真机验证 | 需在 L430 实机确认 PCH/CPU 寄存器路径与亮度变化 |
