# 驱动分层与公共接口规范（driver-layout）

> 状态：实现规范（与当前工作树一致）；配套：[硬件适配矩阵](../硬件适配矩阵.md)、
> [docs/compatibility.md](../compatibility.md)、[tests/unit/driver-layout.sh](../../tests/unit/driver-layout.sh)。

## 1. 目标

把硬件驱动从 `kernel/` 中分离为独立构建模块，使内核其余部分只依赖
`include/novus/` 下的公共头，不再引用驱动私有的 `.c` / `.h` 路径。
分离仅改变源码组织与头文件依赖，不改变 EFI 映像的链接顺序和硬件行为。

## 2. 目录骨架

```text
drivers/
  usb/
    xhci/          xHCI 控制器、UHCI、USB BOT、延迟扫描与日志
    hid/           HID 报告解析、boot 协议键鼠、I2C HID
  storage/
    ahci/          AHCI 与 IDE(PIO)
    nvme/          NVMe 管理/IO 队列
  net/             网络协议栈与 PCI NIC
  gpu/
    drm/           显示控制器、CRTC、VGA、2D/3D、显存与 fbcon
  audio/           Intel HD Audio
include/
  novus/
    driver.h       驱动类常量与全部 probe 入口的公共声明
    block.h        blkdev_t 块设备抽象
    usb.h          USB 存储/HID 公共接口
    drm.h          显示控制器与帧缓冲公共接口
tests/
  unit/            分层契约宿主门禁
  qemu/            多控制器启动矩阵
  hardware/        真机验证清单
docs/
  specs/           分层规范
  compatibility.md 驱动兼容性矩阵
```

## 3. 公共头契约

| 头文件 | 消费者 | 约定 |
|---|---|---|
| `novus/driver.h` | `kernel/kmain.c` | 汇总 `block.h` / `drm.h` / `usb.h`，定义 `NOVUS_DRIVER_*` 类编号，声明 `ahci_init`、`nvme_init`、`ide_init`、`net_init`、`vga_init`、`crtc_init`、`intel_gpu_init`、`hda_init` |
| `novus/block.h` | 块层、VFS、各文件系统、启动阶段 | 512 B 扇区粒度；`blkdev_register()` 是存储驱动唯一的注册入口 |
| `novus/usb.h` | 输入、控制台、内核主循环 | USB 枚举、延迟扫描与 HID 轮询 |
| `novus/drm.h` | 硬件能力探测、系统信息 | GPU 识别、帧缓冲与显示控制器信息 |

禁止在 `kernel/` 保留 `blkdev.h` / `gpu.h` / `usb.h` 转发头；所有包含一律写成
`#include "novus/block.h"` 等长路径形式，避免与宿主 C 库的 `<usb.h>` 等冲突。
驱动内部的私有头（如 `xhci_fields.h`、`usb_defer.h`、`hid_boot.h`）仍留在各自
`drivers/` 子目录，通过 `-I` 为该驱动与宿主自检提供。

## 4. 构建接线

- `tools/modules.mk` 的 `NOVUS_MODULES` 包含 `drivers`，对应 `ENABLE_drivers`；
  模块目标 `make module-drivers` 可单独编译所有驱动对象。
- `Makefile` 的 `SRC` 明确列出 `drivers/` 下每个 `.c`；`INC` 包含 `-Iinclude`
  及每个驱动子目录。链接顺序保持与分离前一致，因此模块启用/禁用开关与生成
  的 EFI 布局不变。
- `tools/tools.mk` 的 `HOST_INC` 包含 `-Iinclude`，宿主工具链与镜像生成工具
  直接包含公共头。

## 5. Probe 契约

所有 probe 都是非致命的：控制器不存在或初始化失败时只留下未填充的子系统，
不中断启动。例如 `ahci_init()` / `nvme_init()` / `ide_init()` 返回发现的磁盘数，
`net_init()` 失败返回 `-1`，`usb_init()` 返回注册的磁盘数；`vga_init()`、
`crtc_init()`、`intel_gpu_init()` 返回 `void`。调用顺序由 `kernel/kmain.c` 持有，
驱动目录不自行决定启动时机。

## 6. 验证门禁

| 层次 | 入口 | 检查内容 |
|---|---|---|
| 分层契约 | `bash tests/unit/driver-layout.sh` | 目录骨架、公共头、`Makefile SRC`/`NOVUS_MODULES` 接线、probe 声明、旧路径清零、公共头独立编译 |
| 驱动逻辑 | `scripts/*-selftest.sh`（`make check-host`） | AHCI CFIS、xHCI 字段/物理/复合设备、USB defer、HID、网络协议栈等宿主回归 |
| 启动矩阵 | `bash tests/qemu/driver-boot.sh` | IDE / AHCI / NVMe / xHCI USB 四控制器的挂载、桌面与 fatal 标记 |
| 真机 | `tests/hardware/driver-checklist.md` | 按驱动类记录串口、`nsh hwinfo` 与现场证据 |

新增驱动时：在对应 `drivers/<class>/<device>/` 放源码与私有头，在 `Makefile SRC`
与 `INC` 登记，在 `include/novus/driver.h` 声明 probe（如需被内核直接调用），
在 `kernel/kmain.c` 以非致命方式调用，并补上对应宿主/QEMU 回归。
