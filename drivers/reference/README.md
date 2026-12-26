# Novus 参考驱动（drivers/reference）

本目录是一套**独立实现**的 Novus 风格核心驱动参考实现，参照 Linux `drivers/`
目录的**分层思路**（probe / 中断 / 队列 / 传输层分离），但代码为独立编写，
未复制任何第三方源码、注释或数据结构定义。

## 定位与边界

| 项 | 说明 |
|---|---|
| 是否链接进 `NOVUS.EFI` | **否**。本目录不进 `Makefile` 的 `SRC`，不会影响现有机型启动与既有回归 |
| 目的 | 为 Novus 补齐“鼠标 / 键盘 / 显示器 / 硬盘 / 内存 / CPU”六大核心子系统的可评审实现，作为后续与内核现有实现对接的基线 |
| 适配目标 | 直接使用 Novus 已有类型与事件模型：`uefi.h` 的 `UINT8/16/32/64`、`graphics/nd_input.h` 的 `nd_event_t` / `ND_EV_*` / `ND_KEY_*`、512 字节扇区语义的 `ref_blkdev_t` |
| 硬件访问 | 统一经 `include/ref_io.h` 的 `ref_io_t` 回调（端口 I/O、MMIO、延时），因此同一份状态机既能在内核中绑到 UEFI/内核 I/O，也能在宿主测试中绑到模拟设备 |
| 内存 | 不做动态分配：DMA 缓冲、free-list 索引、页元数据全部由调用方提供 |

## 目录

```text
drivers/reference/
  include/        ref_io.h（硬件访问契约）、ref_blk.h、ref_display.h
  input/          ps2_ctrl / ps2_kbd / ps2_mouse / hid_boot
  display/        surface（软件绘制原语）、gop_fb、vga_console
  block/          blk_common、ide_pio、ahci、nvme
  cpu/            acpi_madt、smp_ap
  memory/         pmm_buddy
  bus/            pci（配置空间、BAR、capabilities）
  irq/            ioapic（重定向表、LAPIC EOI）
  net/            e1000（82540EM）
  tests/          test_input / test_display / test_block / test_cpu_mem /
                  test_bus_irq / test_net_e1000 + run-all.sh
  SUPPORTED-HARDWARE.md   支持的硬件清单
  ROADMAP.md              按波次推进的 Linux 类别重写路线图
```

## 覆盖的核心能力

- **鼠标 / 键盘**：i8042 控制器探测与中断源分流、Set 1 扫描码解码（修饰键、Caps/Num/Scroll、扩展键）、PS/2 3/4 字节鼠标包（含 IntelliMouse 滚轮与溢出重同步）、USB HID 报告描述符遍历与 boot 键盘/鼠标报告解码；统一产出 Novus `nd_event_t`。
- **显示器**：GOP 模式选择与线性帧缓冲绑定（含 BGRX/RGBX 像素格式与真实扫描线步长）、有界填充/矩形/位块拷贝/滚屏/字模绘制、80×25 VGA 文本控制台与 CRTC 光标控制。
- **硬盘**：ATA/IDE PIO（LBA28 与 LBA48 的 IDENTIFY/读写/flush）、AHCI（命令列表 + PRDT、PRP、ATA FIS、带超时的完成轮询）、NVMe（管理队列与 I/O 队列对、Identify 命名空间、PRP 列表、读/写提交与完成相位）。
- **CPU**：RSDP/XSDT/RSDT 遍历与校验和、MADT 解析（Local APIC、x2APIC、IO APIC、中断源覆盖、APIC 地址覆盖）、INIT + 两次 SIPI 的 AP 启动序列与逐 AP 栈分配。
- **内存**：基于固件内存映射的 buddy 物理页分配器（4 KiB 页、order 0..16、精确合并、可用页统计）。
- **总线与中断**：PCI/PCIe 配置空间枚举（0xCF8/CFC 与 ECAM、BAR 尺寸探测、MSI/MSI-X/PCIe 能力链）、IOAPIC 重定向表编程（ISA/PCI 路由、屏蔽、LAPIC EOI）。
- **网络**：Intel 82540EM（e1000）轮询模式网卡（复位、链路检测、MAC 解析、32 项 TX/RX 描述符环、中断确认与统计）。

## 构建与测试

参考驱动不进入固件构建，只在宿主上编译运行：

```bash
bash drivers/reference/tests/run-all.sh          # 全部 6 个测试程序、15 个用例
make check-reference                             # 等价入口
```

测试使用**模拟控制器**（伪 i8042、GOP 协议、AHCI/NVMe 寄存器与队列、合成 ACPI 表、
模拟 local APIC），驱动自身的状态机、命令构造与完成路径全部真实执行。

## 与内核现有实现的关系

Novus 内核已有等效实现（`drivers/usb/xhci`、`drivers/storage/*`、`drivers/gpu/drm`、
`kernel/pmm.c`、`kernel/smp.c` 等）。本目录是**并行的参考实现**，用于：

1. 给出各子系统的最小可评审形态，便于逐块比对行为差异；
2. 作为后续「参考实现 → 内核集成」的候选来源（集成时需按内核既有 ABI 重新适配，
   例如块设备改绑 `include/novus/block.h` 的 `blkdev_t`、事件改投 `nd_input_push()`）。

接入内核时必须自行完成：把 `ref_io_t` 绑到内核 I/O 与 DMA 分配、把
`ref_blkdev_t` 映射到 `blkdev_register()`、把 `nd_event_t` 送入 `nd_input_push()`，
并按 `docs/specs/driver-layout.md` 的规则登记源码、公共头与回归。

## 许可与出处

全部代码为 Novus 原创实现。协议层面的常量（PS/2 命令码、AHCI/NVMe/ATA 寄存器位、
ACPI 表结构）来自公开硬件与规范文档；未复制 Linux 或其他第三方项目的代码、注释
或表达式。
