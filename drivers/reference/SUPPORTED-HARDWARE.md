# 支持的硬件清单（参考驱动）

> 适用范围：`drivers/reference/` 下的**独立参考实现**（未链接进 `NOVUS.EFI`）。
> 「内核现状」列指 Novus 内核当前实际生效的驱动，见 `drivers/` 与 `docs/硬件适配矩阵.md`。
> 「宿主验证」列指 `bash drivers/reference/tests/run-all.sh` 中的用例名。
>
> 支持程度定义：**完整** = 该协议在本目录中有可运行的实现并被用例覆盖；
> **部分** = 只覆盖子集或只做适配层；**框架** = 有接口但无功能路径；
> **未实现** = 明确拒绝并说明原因。

## 1. 输入设备（鼠标 / 键盘）

| 设备 / 控制器 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| PS/2 键盘 | i8042 端口 0x60/0x64，扫描码集 1 | **完整** | 控制器自检与端口探测、键盘流、中断源分流、字母/数字/符号、Caps/Num/Scroll、Shift/Ctrl/Alt 修饰键、E0 扩展键（方向、Home/End、Insert/Delete、Enter）、E1 Pause、LED 回写 | `input.ps2-keyboard` | 已有（`graphics/nd_input.c`） |
| PS/2 鼠标 | 3 字节标准包 / 4 字节 IntelliMouse | **完整** | 左中右键事件、相对位移（8 位符号扩展 + 9 位有效位）、滚轮、溢出包丢弃与重同步、采样率与滚轮使能序列 | `input.ps2-mouse` | 已有 |
| USB HID 键盘（boot 协议） | HID 报告描述符 + 8 字节 boot 报告 | **完整** | 短项遍历（Usage Page/Report Size/Count/Report ID/Push/Pop/Collection）、键码到 Unicode 与 `ND_KEY_*` 映射、多键同时按下、修饰键位图 | `input.hid-boot` | 已有（`drivers/usb/hid/`） |
| USB HID 鼠标（boot 协议） | 3/4 字节 boot 报告 | **完整** | 按键位图、相对位移、滚轮 | `input.hid-boot` | 已有 |
| I2C HID / 触摸板 | I2C HID over I2C | **部分** | 本目录未重写；内核已有独立驱动 | — | 已有（`drivers/usb/hid/i2c_hid.c`） |
| USB HID 复合设备（键盘+鼠标）、Push/Pop 嵌套 | HID 集合与全局状态栈 | **部分** | 参考实现支持 Push/Pop 栈与集合深度，但未做复合设备仲裁 | `input.hid-boot`（描述符栈） | 已有（`scripts/hid-pushpop-selftest.sh`） |
| 串口 / 蓝牙 / 无线 HID | — | **未实现** | 无对应传输层 | — | 缺失 |

## 2. 显示（显示器）

| 设备 / 能力 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| UEFI GOP 线性帧缓冲 | `EFI_GRAPHICS_OUTPUT_PROTOCOL`（Novus `uefi.h`） | **完整** | 模式枚举与最接近分辨率选择、模式设置、像素格式（RGBX8 / BGRX8）与真实步长绑定、越界保护 | `display.gop-fb` | 已有（引导阶段 + `drivers/gpu/drm/`） |
| 软件绘制原语 | 纯软件 | **完整** | 填充、边框、RGB24 位块拷贝、行滚屏、8×16 字模绘制、矩形裁剪 | `display.surface` | 已有（`graphics/`） |
| VGA 文本模式 80×25 | 0xB8000 + CRTC 0x3D4/0x3D5 | **完整** | 属性字节、行回卷、退格、滚屏、光标定位 | `display.vga-console` | 部分（内核主要走 GOP） |
| GOP BitMask / BltOnly 像素格式 | UEFI 规范 | **未实现** | 显式返回 `REF_ERR_NODEV`，避免错误解释像素序 | — | 引导阶段有兜底 |
| VGA 图形模式 / 调色板模式 | — | **未实现** | 无调色板与模式切换路径 | — | 缺失 |
| 硬件加速（2D blit、3D ring） | PCI display class | **框架** | 本目录不含加速引擎；内核现有实现见 `drivers/gpu/drm/gpu2d.c`、`gfx3d.c` | — | 部分 |

## 3. 存储（硬盘）

| 控制器 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| AHCI SATA | AHCI 规范（命令列表、PRDT、ATA FIS） | **完整** | HBA 复位、端口存在性/签名检测、命令列表与命令表建立、IDENTIFY DEVICE、LBA48 读写（DMA 扩展）、PRDT 分片、完成轮询与错误判定 | `block.ahci` | 已有（`drivers/storage/ahci/`） |
| NVMe | NVMe 规范（管理/IO 队列、SQE/CQE、PRP） | **完整** | 控制器使能与就绪等待、创建 IO CQ/SQ、Identify 命名空间（NSZE、LBA 格式）、单队列对读写、PRP 列表、完成相位处理 | `block.nvme` | 已有（`drivers/storage/nvme/`） |
| ATA / IDE（PIO） | ATA/ATAPI 任务文件寄存器 | **完整** | 设备选择、IDENTIFY（型号串、LBA28/48 容量）、LBA28 与 LBA48 读写、FLUSH 缓存 | `block.ide-pio` | 已有（`drivers/storage/ahci/ide.c`） |
| USB 大容量存储（BOT） | USB Mass Storage Bulk-Only Transport | **部分** | 本目录未重写；内核现有驱动完整 | — | 已有（`drivers/usb/xhci/`） |
| NCQ（多命令队列）、多命名空间、TRIM/DSM、RAID、virtio-blk、SCSI | — | **未实现** | 单队列单命令模型，队列管理留待后续 | — | 缺失/部分 |

## 4. CPU 与芯片组

| 能力 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| ACPI 表发现（RSDP → XSDT/RSDT → MADT） | ACPI 规范 | **完整** | 校验和验证、32/64 位根表遍历、表签名匹配 | `cpu.acpi-madt` | 已有（`kernel/acpi.c`） |
| Local APIC / x2APIC 枚举 | MADT 条目类型 0 / 9 | **完整** | CPU 号、APIC ID、启用与在线标志去重 | `cpu.acpi-madt` | 已有 |
| IO APIC 与中断源覆盖 | MADT 条目类型 1 / 2 / 5 | **部分** | 能解析并统计 IO APIC 与中断覆盖，但未实现完整中断路由 | `cpu.acpi-madt` | 已有（`kernel/irq.c`） |
| AP 启动（INIT + 两次 SIPI） | x86 APIC 协议 | **完整** | 向量页写入、逐 AP 栈分配、ICR 高低地址与忙等待、就绪位判定、有界超时 | `cpu.smp-ap` | 已有（`kernel/smp.c`） |
| 微码更新、频率调节、NUMA、热管理 | — | **未实现** | 无固件/驱动路径 | — | 缺失 |

## 5. 内存

| 能力 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| 物理页分配（buddy） | EFI 内存映射 | **完整** | 4 KiB 页、order 0..16、区域裁剪与保留、按需分裂与精确合并、可用页统计、调用方自持 free-list 索引（不写未托管内存） | `memory.pmm-buddy` | 已有（`kernel/pmm.c`） |
| 2 MiB/1 GiB 大页、内存热插拔、ECC、NUMA 节点 | — | **未实现** | 仅按 4 KiB 页管理 | — | 缺失/部分 |
| 页表与地址空间 | — | **未实现** | 本目录只管物理页，不含虚拟内存 | — | 已有（`kernel/vmm.c`、`kernel/vm.c`） |

## 6. 总线与中断（Wave 2）

| 能力 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| PCI 配置空间枚举 | 0xCF8/0xCFC 与 PCIe ECAM | **完整** | 最多 8 条总线、按 vendor/device/class 查找、命令与状态寄存器、IRQ line/pin | `bus.pci` | 已有（`kernel/pci.c`） |
| BAR 尺寸探测 | PCI 规范 | **完整** | 32/64 位内存 BAR 与 I/O BAR 的 all-ones 探测与上限保护 | `bus.pci` | 已有 |
| 能力链 | MSI / MSI-X / PCIe | **部分** | 遍历有界能力链并标记 MSI/MSI-X/PCIe 存在性；未编程 MSI 向量 | `bus.pci` | 部分 |
| IOAPIC 中断路由 | IOREGSEL/IOREDTBL 窗口 | **完整** | 读取版本与条目数、ISA/PCI 路由、电平/低有效、屏蔽、LAPIC EOI | `irq.ioapic` | 已有（`kernel/irq.c`） |
| MSI / MSI-X 中断投递 | PCI 能力 | **未实现** | 仅识别能力，未建立消息地址/数据 | — | 部分 |

## 7. 网络（Wave 2）

| 设备 / 控制器 | 接口与依据 | 支持程度 | 覆盖范围 | 宿主验证 | 内核现状 |
|---|---|---|---|---|---|
| Intel 82540EM / e1000 | PCI BAR0 MMIO + TX/RX 描述符环 | **完整** | 控制器复位、链路检测、MAC 解码、32 项 TX/RX 环、轮询收发、中断确认、统计 | `net.e1000` | 已有（`drivers/net/net_e1000.c`） |
| e1000e / igb / rtl8139 / virtio-net | PCI NIC | **部分** | 本目录未重写；内核现有实现完整 | — | 已有（`drivers/net/`） |
| 中断模式收发、TSO、RSS、多队列 | — | **未实现** | 当前为单队列轮询模式 | — | 部分 |

## 8. 建议的真机 / 模拟机验证组合

| 目的 | QEMU 参数或机型 | 预期现象 |
|---|---|---|
| 键盘鼠标 | 默认 `pc` 机型（i8042 PS/2） | 串口出现键盘事件与指针移动 |
| USB 键鼠 | `-device qemu-xhci -device usb-kbd -device usb-mouse` | `[USB]` 端口连接与 HID 接口就绪 |
| AHCI | `-device ahci,id=ahci -device ide-hd,bus=ahci.0` | 控制器识别、磁盘可读 |
| NVMe | `-device nvme,drive=nv,serial=test` | 命名空间识别、读写成功 |
| e1000 网卡 | `-device e1000,netdev=net0 -netdev user,id=net0` | PCI 枚举到 8086:100e，链路 up，收发环工作 |
| GOP 显示 | 任意带 OVMF 的 UEFI 启动 | 线性帧缓冲绑定成功并进入桌面 |

真机验收按 [`tests/hardware/driver-checklist.md`](../../tests/hardware/driver-checklist.md)
逐类登记；QEMU 结果不外推为物理硬件支持。
