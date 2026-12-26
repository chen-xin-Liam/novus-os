# Linux 核心驱动重写路线图（drivers/reference）

> 目标：以 Linux `drivers/` 的**分层与抽象思路**为参照，为 Novus 逐步补齐
> 独立原创（clean-room）的驱动实现。任何阶段都不复制 Linux 或其他第三方
> 源码、注释或结构体定义；协议常量来自公开硬件规范。
>
> 现实边界：Linux `drivers/` 有 120 余个顶层类别、数千个具体设备驱动。
> 「全部重写」按**波次（wave）**推进，每波只落地与 x86_64 PC / Novus 平台
> 相关、且能提供完整实现与宿主回归的子系统；未覆盖项明确写「未开始」。

## 波次与状态

| 波次 | Linux 参考类别 | 本目录实现 | 状态 | 验证 |
|---|---|---|---|---|
| Wave 1（PR #75） | `input/`、`hid/`、`gpu/`、`video/`、`ata/`、`nvme/`、`block/`、`acpi/`、`memory/` | `input/`（PS/2 + HID boot）、`display/`（GOP + VGA）、`block/`（IDE/AHCI/NVMe）、`cpu/`（ACPI MADT + SMP AP）、`memory/`（buddy PMM） | **已合并** | `test_input` / `test_display` / `test_block` / `test_cpu_mem` |
| Wave 2（本波） | `pci/`、`irqchip/`、`net/` | `bus/`（PCI/ECAM + BAR + capabilities）、`irq/`（IOAPIC 重定向）、`net/`（Intel 82540EM e1000） | **已完成** | `test_bus_irq` / `test_net_e1000` |
| Wave 3（下一波） | `usb/`、`sound/`、`tty/` | xHCI 主机控制器命令/事件环、HDA CORB/RIRB 与 PCM、16550 串口 | 计划中 | 待补 |
| Wave 4 | `rtc/`、`clocksource/`、`i2c/`、`spi/`、`gpio/`、`hwmon/`、`watchdog/` | RTC/时钟源、I2C/SPI 主机、GPIO 与 hwmon 传感器框架 | 计划中 | 待补 |
| Wave 5 | `virtio/`、`crypto/`、`thermal/`、`regulator/`、`dma/` | virtio-blk/net/console、DMA 引擎、加密与热管理 | 计划中 | 待补 |
| 后续 | `scsi/`、`media/`、`bluetooth/`、`wifi/`、`mmc/`、`iio/`、`fpga/` 等 | 按 Novus 实际硬件需求逐项评估 | 未开始 | — |

## 选择原则

1. **先平台后外设**：先完成总线（PCI）、中断（IOAPIC/LAPIC）、内存与 CPU 拓扑，
   再在其上实现块、网络、显示、输入、音频等具体控制器。
2. **完整实现优先于铺开数量**：每个子系统必须给出 probe、核心数据路径与
   完成/错误处理，并配可重复运行的宿主模拟测试，不提交纯空壳。
3. **不链接进 `NOVUS.EFI`**：所有参考实现保持独立，通过 `ref_io_t` 与 Novus
   既有类型对接；集成进内核时另行完成 ABI 绑定与真机/QEMU 回归。
4. **清单同步**：每波新增已验证能力时同步更新
   [`SUPPORTED-HARDWARE.md`](SUPPORTED-HARDWARE.md)，避免把 QEMU 或宿主结果
   写成物理硬件支持结论。

## 与内核现有实现的对应

Novus 内核已有一套在 `NOVUS.EFI` 中实际生效的驱动（`drivers/usb/xhci`、
`drivers/storage/*`、`drivers/net/*`、`drivers/gpu/drm/*`、`kernel/*`）。
本路线图是**并行参考实现**，两者按 `docs/specs/driver-layout.md` 的公共头
契约独立维护；参考实现成熟后再逐块评估替换或合并。
