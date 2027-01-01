# Novus OS ARM64（AArch64）移植说明

> 状态：**ARM64 UEFI 桌面版与服务器版应用可构建、可校验、可引导执行**；
> ARM64 内核核心、内核驱动与 Rust 应用仍未移植。
>
> 本文说明 Novus OS 在 ARM64 上的现状、已经做到的兼容改造、构建产物、验证
> 门禁，以及继续推进完整 ARM64 系统所需的清单。所有结论都来自仓库源码与可
> 复现的构建/测试命令，未实现的能力不会被写成“已支持”。

## 1. 现状一览

| 层次 | 现状 | 证据 |
|---|---|---|
| UEFI 表面（`include/uefi/uefi.h`） | **可移植**。协议类型、状态码、引导服务、运行时服务（`GetTime`/`ResetSystem`）、GOP、Simple Text 与可选 SimplePointer 定义都在共享目录；`EFIAPI` 按目标选择调用约定（x64 `ms_abi`，AArch64 AAPCS64） | `include/uefi/uefi.h`、`arch/x86_64/include/uefi.h` |
| ARM64 bring-up 入口 | **可编译、可链接、可校验、可引导**。`arch/arm64/entry.c` 读取 EL/MIDR/PFR0，执行屏障与 TLB 失效，读取内存映射与 GOP 模式并返回 `EFI_SUCCESS` | `arch/arm64/entry.c`、`scripts/arm64-boot-test.sh` |
| ARM64 CPU 与异常向量 | **可编译、可链接、可校验**。`cpu.h` 提供屏障、TLB、`wfi`、系统寄存器与通用定时器（`CNTFRQ_EL0`/`CNTVCT_EL0`/`CNTPCT_EL0`）；`vectors.S` 提供 4×16 项、2048 字节对齐的 8192 字节向量表（当前为 `eret` 桩） | `arch/arm64/cpu.h`、`arch/arm64/cpu.c`、`arch/arm64/vectors.S`、`arch/arm64/link.ld` |
| 共享平台层 | **已实现**。`arch/arm64/port/platform.c` 封装 UEFI 控制台输出、CPU/内存/GOP 报告、GOP 模式选择与 `ref_surface_t` 绑定、键盘/指针轮询、固件时间、`ResetSystem` 重启/关机与 ARM64 通用定时器 uptime | `arch/arm64/port/platform.h`、`platform.c` |
| 图形绘制层 | **已实现**。基于 `drivers/reference` 的 `ref_surface_t`：填充、边框、圆角矩形、渐变、裁剪文本；内嵌从 `graphics/nd_font.c` 提取的 95×7 自研 ASCII 5×7 字模 | `arch/arm64/port/gfx.h`、`gfx.c`、`gfx_font.h` |
| 共享命令引擎 | **已实现**。桌面终端窗口与服务器控制台共用 `arm64_shell.c`，纯 C 无 UEFI 调用，可宿主机单测 | `arch/arm64/port/arm64_shell.h`、`arm64_shell.c` |
| 桌面版（Desktop Edition） | **已实现**。`NOVUS-ARM64-DESKTOP.EFI`：GOP 图形桌面（渐变壁纸、顶栏时钟、桌面图标、Dock、可拖动/关闭窗口、鼠标指针、主题/强调色、About/Terminal/Settings/System 窗口、电源确认弹窗、键盘快捷键），无 GOP 时回退文本 shell；`NOVUS_ARM64_SMOKE` 下自动执行并退出 | `arch/arm64/port/desktop_main.c` |
| 服务器版（Server Edition） | **已实现**。`NOVUS-ARM64-SERVER.EFI`：无 GOP 依赖的文本/串口 UEFI 应用，报告 CPU/内存/固件/控制台/服务，内置 `novusd/watchdog/netd/httpd` 服务监督与交互式管理 shell；`NOVUS_ARM64_SMOKE` 下自动执行并退出 | `arch/arm64/port/server_main.c` |
| 可移植驱动/UI 子集 | **可编译**：`drivers/reference/**`、`graphics/nvgui.c`、`graphics/nd_lang.c` 以及新增 `arch/arm64/port/*` 在 AArch64 下以 `-Werror` 通过 | `scripts/arm64-portability.sh` |
| 内核核心 | **未移植**。`kernel/` 仍含 x86 内联汇编（`cli/sti`、`rdmsr/wrmsr`）、x86 页表、SMP 唤醒与端口 I/O | `kernel/irq.h`、`kernel/msr.h`、`kernel/mm.c` |
| 内核驱动 | **未移植**。xHCI/AHCI/NVMe/网卡/显卡驱动直接使用 x86 端口 I/O 与 MMIO 布局 | `drivers/` |
| Rust 应用 | **未移植**。Rust 应用面向 `x86_64-unknown-none`，尚无 AArch64 目标与用户态运行环境 | `apps/`、`Cargo.toml` |

## 2. 已完成的兼容改造

### 2.1 共享 UEFI 与 CPU 层

- **共享 UEFI 头**：`include/uefi/uefi.h` 承载架构中立的 UEFI 定义，并补充
  `EFI_RUNTIME_SERVICES`（`GetTime`/`ResetSystem` 等）、`EFI_RESET_TYPE` 与
  `EFI_SIMPLE_POINTER_PROTOCOL`（相对位移与左右键）；`arch/x86_64/include/uefi.h`
  保持转发，x86 构建不受影响。
- **跨架构调用约定**：`EFIAPI` 在 x86_64 为 `ms_abi`，AArch64 为平台默认
  AAPCS64。
- **内存原语**：`arch/arm64/port/runtime_support.c` 为无 CRT 的 UEFI 应用提供
  `memset`/`memcpy`/`memmove`/`memcmp`，避免 lld-link 未定义符号。
- **bring-up 行为保留**：`entry.c` 仍返回 `EFI_SUCCESS` 并打印 CPU/内存/GOP
  报告，不破坏既有 AAVMF 引导门禁。

### 2.2 共享平台、图形与命令层

- `platform.c` 统一封装固件控制台、GOP 模式选择（`ref_gop_pick_mode` /
  `ref_gop_attach`）、内存映射统计、时间、`ResetSystem` 重启/关机，以及
  ARM64 通用定时器 uptime；键盘与指针协议按 UEFI 协议轮询，指针协议缺失时
  桌面版仍可用键盘操作。
- `gfx.c` 全部绘制都走 `ref_surface` 的像素格式转换与边界裁剪，支持 RGBX8 /
  BGRX8 / RGB8 等 GOP 格式；字模来自仓库自研 `graphics/nd_font.c` 的 95×7
  字符表，不引入外部字体。
- `arm64_shell.c` 提供两版共用的命令：`help`、`ver`/`version`、`uname`、
  `arch`、`cpu`、`mem`、`fb`、`time`、`uptime`、`hostname [name]`、`status`、
  `services`、`service <start|stop|restart|status> <name>`、`theme`、`accent`、
  `open <about|terminal|settings|system>`、`about`、`echo`、`clear`、`close`、
  `reboot`、`poweroff`/`shutdown`、`halt`。命令返回动作枚举，前端据此切换窗口、
  清除屏幕或请求电源操作。

### 2.3 桌面版（Desktop Edition）

`arch/arm64/port/desktop_main.c` 是完整的 UEFI GUI 前端：

- 通过 GOP 取得线性帧缓冲并优先尝试 1280×800，实际分辨率以固件返回为准；
  没有 GOP 时自动回退到文本控制台 shell，并保留 `theme`/`status` 等命令。
- 界面：渐变壁纸、顶栏（Novus OS 标识、时钟/uptime）、四个桌面图标
  （About / Terminal / Settings / System）、底部 Dock（含 Power）、窗口阴影/
  边框/标题栏/关闭按钮，活动窗口高亮。
- 交互：SimplePointer 相对位移（2× 加速以适配 1080p）+ 左键点击、双击桌面
  图标、窗口拖动、关闭按钮、Dock 切换、Settings 内主题开关与 5 个强调色块；
  键盘 F1–F4 直接打开 About/Terminal/Settings/System，Esc 关闭，方向/Tab/
  Enter 操作选中图标，`a/t/s/y/p` 快捷打开窗口或电源确认。
- Terminal 窗口：共享命令引擎执行命令，输出按 64 列折行存入 32 行环形缓冲，
  支持退格、上下键历史、`clear`、`echo`、`open` 等动作。
- 电源：Dock 电源按钮或 `poweroff`/`reboot` 弹出确认框；确认后调用 UEFI
  RuntimeServices `ResetSystem`（smoke 构建中不真正复位）。
- `NOVUS_ARM64_SMOKE` 构建（`NOVUS-ARM64-DESKTOP-SMOKE.EFI`）自动执行
  `ver`/`status`、打开 Terminal/Settings、绘制一帧后打印
  `[ARM64-SMOKE] desktop ok` 并返回 `EFI_SUCCESS`，供固件自动引导验证。

### 2.4 服务器版（Server Edition）

`arch/arm64/port/server_main.c` 是无 GOP 依赖的服务器控制台前端：

- 启动报告：版本/镜像标识、UEFI 修订、CPU（EL/MIDR/PFR0）、内存总量/可用量、
  控制台尺寸与指针存在性、内置服务列表。
- 服务监督：`novusd`、`watchdog`、`netd`、`httpd` 初始运行，每秒
  `arm64_shell_tick_services` 累积事件计数；`service stop/start/restart/status`
  可管理状态并记录启动次数。
- 交互式 shell 与桌面终端共用同一 `arm64_shell.c`；支持 `reboot`/`poweroff`/
  `halt`（smoke 构建中安全返回）。
- `NOVUS_ARM64_SMOKE` 构建（`NOVUS-ARM64-SERVER-SMOKE.EFI`）自动执行
  `status`、`services`、`service stop/start watchdog`、`uname`，随后打印
  `[ARM64-SMOKE] server ok` 并返回 `EFI_SUCCESS`。

### 2.5 串口输出与内存报告（三个非 x86 端口共用）

- **换行必须带 CR**：`uefi_con_put()` 统一把 `\n` 展开成 `\r\n`，避免串口
  日志呈阶梯状。
- **内存映射不能假设缓冲够大**：先取所需大小、`AllocatePool` 后再取，统计
  总量/可用量/描述符数量；`GetMemoryMap` 失败时报 `unavailable`。
- 分辨率用十进制打印。

## 3. 构建、产物与验证

```bash
make ARCH=arm64          # 默认目标切换为 ARM64 构建（无需 mingw-w64）
make arm64-efi           # 同上（不依赖 ARCH 变量）
make arm64-desktop       # 别名：构建全部 ARM64 镜像
make arm64-server        # 别名：构建全部 ARM64 镜像
make check-portability   # 只跑 AArch64 可移植性/镜像门禁
bash scripts/arm64-port-selftest.sh  # 宿主机单测（170 checks）
make arm64-boot          # QEMU virt + AAVMF 固件引导三个镜像
make arm64-iso           # 桌面 ISO + 服务器 ISO + 校验
make check-port-iso      # 同时构建并校验 ARM64 / RISC-V / LoongArch ISO
```

`scripts/arm64-portability.sh` 产出：

| 产物 | 说明 |
|---|---|
| `build/arm64/NOVUS-ARM64.EFI` | bring-up UEFI 应用（打印 CPU/内存/GOP 报告） |
| `build/arm64/NOVUS-ARM64-DESKTOP.EFI` | ARM64 Desktop Edition UEFI 图形应用 |
| `build/arm64/NOVUS-ARM64-SERVER.EFI` | ARM64 Server Edition 无头 UEFI 应用 |
| `build/arm64/NOVUS-ARM64-DESKTOP-SMOKE.EFI` | 桌面版自动退出冒烟镜像 |
| `build/arm64/NOVUS-ARM64-SERVER-SMOKE.EFI` | 服务器版自动退出冒烟镜像 |
| `build/arm64/NOVUS-ARM64.elf` | 含 8192 字节 `.vectors` 的 AArch64 ELF |

门禁细节：

1. **可移植子集**：`clang --target=aarch64-unknown-none-elf` 以 `-Werror
   -Wall -Wextra` 编译 20 个可移植源文件（`drivers/reference/**`、
   `arch/arm64/cpu.c`、`graphics/nvgui.c`、`graphics/nd_lang.c`）。
2. **UEFI 镜像**：`clang --target=aarch64-pc-windows-msvc` 编译共享平台/图形/
   命令层与两个前端，`lld-link /subsystem:efi_application /machine:arm64`
   链接五个 PE32+ 镜像；`scripts/check_arm64_image.py` 校验
   machine `0xAA64`、subsystem `10`、PE32+ 头、入口非零，并用 `--contains`
   检查镜像内嵌标识/冒烟标记。
3. **ELF 与向量表**：`ld.lld` 链接带 `.vectors` 的 ELF，校验 2048 字节对齐
   与 8192 字节大小。
4. **宿主机回归**：`scripts/arm64-port-selftest.sh` 在宿主编译
   `arm64_shell.c`、`gfx.c`、`surface.c`，覆盖两版服务模型、全部命令/动作、
   服务启停计数、主题/强调色、窗口动作、错误输入、帧缓冲裁剪/绘制/渐变/
   圆角/字模度量与居中（170 checks，已登记 `scripts/ci_host.py`）。
5. **固件引导**：`scripts/arm64-boot-test.sh` 使用 QEMU `virt` + AAVMF 分别
   引导 bring-up、桌面 smoke、服务器 smoke 三个镜像，检查横幅、内存报告、
   冒烟标记、无 `failed to start`、无换行阶梯；缺少 QEMU/AAVMF 时按约定 SKIP。

### ARM64 ISO 镜像

```bash
make arm64-iso         # out/novus-arm64.iso（Desktop）
                       # out/novus-arm64-server.iso（Server）
make arm64-server-iso  # 单独重建服务器 ISO
```

`scripts/port-iso.sh` 复用标准 `mkfat` + `mkiso`：24 MiB FAT16 ESP 内放
`EFI/BOOT/BOOTAA64.EFI`（桌面 ISO 为 `NOVUS-ARM64-DESKTOP.EFI`，服务器 ISO 为
`NOVUS-ARM64-SERVER.EFI`），ISO 带 El Torito UEFI 引导项与 isohybrid MBR；
`scripts/check_port_iso.py` 校验卷描述符、El Torito 平台 `0xEF`、内嵌 ESP 的
FAT 引导扇区与 `/EFI/BOOT/BOOTAA64.EFI` 的 PE 魔数。

> 说明：这两个 ISO 是 ARM64 桌面/服务器 UEFI 应用镜像，不是基于 Novus
> 内核的完整发行版安装盘；ARM64 内核与用户态仍未移植。

### CI

- `build-arm64` 作业安装 clang/lld/qemu-system-arm/qemu-efi-aarch64 后执行
  `make ARCH=arm64`、`make check-portability`、`make arm64-boot`、
  `make arm64-iso`，并上传五个 EFI 镜像、ELF 与两个 ISO。
- `build-port-isos` 作业构建并校验 `novus-arm64.iso`、
  `novus-arm64-server.iso`、`novus-riscv64.iso`、`novus-loongarch.iso`，统一
  生成 SHA256SUMS 上传。
- 宿主机回归由 `scripts/ci_host.py` 套件执行（包含
  `arm64-port-selftest.sh`）。

### 本机验证记录（2026-01-01）

- 当前云主机没有系统 clang/lld/qemu/AAVMF，使用 Zig 0.17.1 自带的
  clang/lld（`CLANG`/`LLD_LINK`/`LD_LLD` 指向包装器）执行
  `scripts/arm64-portability.sh`：20 个可移植源码 PASS，五个 PE32+/ARM64
  镜像与 ELF 校验全部 PASS。
- `bash scripts/arm64-port-selftest.sh`：PASS，170 checks。
- `bash scripts/port-iso.sh arm64` 与 `arm64-server`：生成并校验
  `out/novus-arm64.iso`（Desktop）与 `out/novus-arm64-server.iso`（Server）。
- 未在本机实际运行 QEMU/AAVMF 固件引导（环境缺少 `qemu-system-aarch64`
  与 EDK2 ARM64 固件），该步骤由 `make arm64-boot` 在具备条件的 CI/主机上
  执行；本机未做真机验证。

## 4. 完整 ARM64 系统仍需完成的工作

| 顺序 | 任务 | 涉及位置 | 验收方式 |
|---|---|---|---|
| 1 | 把 `kernel/` 的架构相关部分抽到 `arch/<arch>/`：`irq.h`/`msr.h` 汇编、页表构建、异常向量、AP 唤醒 | `kernel/`、`arch/` | x86 行为不变（`make check` + 冒烟）；ARM64 侧出现对应实现 |
| 2 | AArch64 页表与异常向量（4 KiB 页、MMU 使能、栈对齐、异常分发） | `arch/arm64/` | QEMU `virt` + AAVMF 串口日志 |
| 3 | 把端口 I/O 访问封装成可替换层（x86 端口 vs AArch64 MMIO） | `kernel/`、`drivers/` | 现有驱动回归不回归 |
| 4 | Rust 应用增加 `aarch64-unknown-none` 目标与启动汇编 | `apps/` | `cargo build --target aarch64-unknown-none` |
| 5 | 内核驱动的 AArch64 适配（xhci/ahci/nvme/net/gpu、中断控制器 GIC、定时器） | `drivers/` | 对应 QEMU 设备矩阵 |
| 6 | 把桌面/服务器前端与真实内核服务、VFS/网络协议栈接通 | `arch/arm64/port/`、`kernel/` | 真机或 QEMU 桌面/服务器端到端验收 |

## 5. 口径与边界

- **已完成**：ARM64 可构建、可校验、可作为 UEFI 应用引导的桌面版与服务器版
  前端，以及共享平台/图形/命令层、ISO 打包、CI 与宿主机回归。
- **未完成**：ARM64 内核核心、内核驱动、Rust 用户态与基于 Novus 内核的完
  整发行版仍未移植；上面两个 ISO 不是完整操作系统安装盘。因此不能宣称
  “ARM64 已完美兼容 Novus OS 全部功能”，完整兼容需完成第 4 节 1–6 项。
- 门禁只覆盖已经判定为可移植的子集；不可移植部分没有用宏屏蔽来“假装通过”。
- 本机未做 QEMU/AAVMF 实际引导与真机测试，相关验证由 `make arm64-boot` 在
  CI/具备固件环境执行；未验证的能力不作为已通过证据。
