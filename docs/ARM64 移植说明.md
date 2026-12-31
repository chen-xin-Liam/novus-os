# Novus OS ARM64（AArch64）移植说明

> 状态：**移植基线已就位，ARM64 内核尚未可启动**。
>
> 本文说明 Novus OS 在 ARM64 上的现状、已经做到的兼容改造、门禁方式，以及
> 继续推进所需的清单。所有结论都来自仓库中的源码与 CI 结果，未实现的能力
> 不会被写成“已支持”。

## 1. 现状一览

| 层次 | 现状 | 证据 |
|---|---|---|
| UEFI 表面（`include/uefi/uefi.h`） | **可移植**。协议类型、状态码、引导服务与 GOP/Simple Text 定义已从 `arch/x86_64/include/` 抽到共享目录；`EFIAPI` 按目标选择调用约定（x64 用 `ms_abi`，AArch64 用 AAPCS64 默认约定） | `include/uefi/uefi.h`、`arch/x86_64/include/uefi.h` |
| ARM64 UEFI 入口 | **可编译、可链接、可校验**。`arch/arm64/entry.c` 读取 EL/MIDR/PFR0、执行 `arm64_boot_prepare()` 屏障与 TLB 失效，并通过固件读取内存映射与 GOP 模式，如实打印移植状态 | `arch/arm64/entry.c`、`arch/arm64/cpu.c`、`arch/arm64/cpu.h`、`scripts/check_arm64_image.py` |
| ARM64 CPU 与异常向量 | **可编译、可链接、可校验**。`arch/arm64/cpu.h` 提供 `dmb sy` / `isb` / `wfi` / `tlbi vmalle1is` / `mrs` 寄存器读取；`arch/arm64/vectors.S` 提供 4×16 项、2048 字节对齐、8192 字节的 AArch64 向量表（当前为 `eret` 桩），由 `arch/arm64/link.ld` 校验布局 | `arch/arm64/vectors.S`、`arch/arm64/link.ld`、`scripts/check_arm64_image.py --elf` |
| 可移植驱动/UI 子集 | **可编译**：`drivers/reference/**`（输入、显示、块、CPU、内存、PCI、IOAPIC、e1000）以及 `graphics/nvgui.c`、`graphics/nd_lang.c` 在 AArch64 下以 `-Werror` 通过 | `scripts/arm64-portability.sh` |
| 内核核心 | **未移植**。`kernel/` 仍含 x86 内联汇编（`kernel/irq.h` 的 `cli/sti`、`kernel/msr.h` 的 `rdmsr/wrmsr`）、x86 页表构建、SMP 唤醒与端口 I/O | `kernel/irq.h`、`kernel/msr.h`、`kernel/mm.c` |
| 内核驱动 | **未移植**。xHCI/AHCI/NVMe/网卡/显卡驱动直接使用 x86 端口 I/O 与 MMIO 布局 | `drivers/` |
| 应用与运行时 | **未移植**。Rust 应用面向 `x86_64-unknown-none`，AArch64 需要新的 `aarch64-unknown-none` 目标与汇编启动 | `apps/`、`Cargo.toml` |

## 2. 已完成的兼容改造

1. **共享 UEFI 头**：`include/uefi/uefi.h` 承载架构中立的 UEFI 定义；
   `arch/x86_64/include/uefi.h` 变成转发头，x86 构建行为不变。
2. **跨架构调用约定**：`EFIAPI` 现在按目标架构选择（x86_64 `ms_abi`，
   AArch64 使用平台默认），因此同一份协议声明可被两个架构共用。
3. **ARM64 入口与 CPU 层**：`arch/arm64/entry.c` 只使用 UEFI 引导服务和
   `arch/arm64/cpu.h` 的 AArch64 原语，打印 EL/MIDR/PFR0、内存总量、显示模式
   与移植状态。它返回 `EFI_SUCCESS`：bring-up 本身完整跑完了，返回
   `EFI_UNSUPPORTED` 会让固件打印 "failed to start ... Unsupported" 并落到
   "No bootable option or device was found"，看起来像光盘损坏而不是移植未完成。
   控制台输出、内存映射与 GOP 报告统一走 `include/uefi/console.h` 与
   `include/uefi/system_info.h`，三个非 x86 端口共用一份实现。
4. **异常向量表**：`arch/arm64/vectors.S` 按 AArch64 规范排布 4 组 ×16 项、
   每项 128 字节、2048 字节对齐的向量表（当前统一为 `eret` 桩），
   `arch/arm64/link.ld` 把它固定在 `0x4000`，由校验脚本确认对齐与 8192 字节大小。
5. **可移植性门禁**：`scripts/arm64-portability.sh` 用
   `clang --target=aarch64-unknown-none-elf` 以 `-Werror` 编译可移植子集，
   再用 `clang --target=aarch64-pc-windows-msvc` + `lld-link` 生成
   PE32+/ARM64 的 EFI 应用，并用 `ld.lld` 链接带向量表的 AArch64 ELF；
   `scripts/check_arm64_image.py` 分别校验 PE 头（machine `0xAA64`、
   subsystem `10`、PE32+ 头）与 ELF 头及 `.vectors` 布局。

### 2.1 串口输出与内存报告（三个非 x86 端口共用）

- **换行必须带 CR**：只输出 `\n` 会让串口终端把下一行接着上一行的列继续
  打印，日志呈阶梯状。`uefi_con_put()` 统一把 `\n` 展开成 `\r\n`。
- **内存映射不能假设缓冲够大**：原先用 64 项固定数组调 `GetMemoryMap`，
  在普通机器上描述符数量超过 64（实测 80 项），协议返回
  `EFI_BUFFER_TOO_SMALL`，旧代码把它当成「内存为 0」打印 `0 bytes`。
  现在先取所需大小、`AllocatePool` 后再取，并分别统计总量、可用量、
  描述符数量；`GetMemoryMap` 失败时报「unavailable」而不是 0。
- 分辨率用十进制打印（`1280x800` 而不是 `0x500x0x320`）。

## 3. 构建与验证

```bash
make ARCH=arm64          # 默认目标切换为 ARM64 构建（无需 mingw-w64）
make ARCH=arm64 all      # 同上
make arm64-efi           # 同上（不依赖 ARCH 变量）
make arm64               # 别名
make check-portability   # 只跑 AArch64 可移植性门禁
make arm64-boot          # QEMU virt + AAVMF 真实固件加载并执行
```

四条入口产出相同：`build/arm64/NOVUS-ARM64.EFI`（PE32+/ARM64）与
`build/arm64/NOVUS-ARM64.elf`（含 `.vectors` 的 AArch64 ELF）。
`ARCH` 只接受 `x86_64`（默认）与 `arm64`，非法值立即报错。

CI 中 `build-arm64` 作业在每次 push 与 PR 上执行 `make ARCH=arm64`、
`make check-portability`、`make arm64-boot` 与 `make arm64-iso`，并把 EFI、ELF
与 ISO 三个产物都上传为构件。

### ARM64 ISO 镜像

```bash
make arm64-iso            # out/novus-arm64.iso（El Torito UEFI）
make check-port-iso       # 同时构建并校验 ARM64 / RISC-V 两个 ISO
```

`scripts/port-iso.sh` 复用标准 `mkfat` + `mkiso`：24 MiB FAT16 ESP 内放
`EFI/BOOT/BOOTAA64.EFI`（PE32+/ARM64），ISO 带 El Torito UEFI 引导项与
isohybrid MBR；`scripts/check_port_iso.py` 校验描述符号、El Torito 平台
`0xEF`、内嵌 ESP 的 FAT 引导扇区与 `/EFI/BOOT/BOOTAA64.EFI;1` 的 PE 魔数。
该 ISO 携带的是 UEFI 早期启动基线，不是可安装的 Novus 发行版。

## 4. 继续移植需要完成的工作

| 顺序 | 任务 | 涉及位置 | 验收方式 |
|---|---|---|---|
| 1 | 把 `kernel/` 的架构相关部分抽到 `arch/<arch>/`：`irq.h`/`msr.h` 的汇编、页表构建、异常向量、AP 唤醒 | `kernel/`、`arch/` | x86 行为不变（`make check` + 冒烟）；ARM64 侧出现对应实现 |
| 2 | AArch64 页表与异常向量（4 KiB 页、MMU 使能、栈对齐） | `arch/arm64/` | QEMU `virt` + AAVMF 串口日志 |
| 3 | 把端口 I/O 访问封装成可替换层（x86 端口 vs AArch64 MMIO） | `kernel/`、`drivers/` | 现有驱动回归不回归 |
| 4 | Rust 应用增加 `aarch64-unknown-none` 目标与启动汇编 | `apps/` | `cargo build --target aarch64-unknown-none` |
| 5 | 内核驱动的 AArch64 适配（xhci/ahci/nvme/net/gpu） | `drivers/` | 对应 QEMU 设备矩阵 |

## 5. 口径与边界

- ARM64 **尚不可启动**：`out/NOVUS.EFI` 仍然是 x86_64 镜像；ARM64 产物是
  独立的 `build/arm64/NOVUS-ARM64.EFI`，只完成 UEFI 早期流程。
- 门禁只覆盖**已经判定为可移植**的子集；不可移植部分没有用宏屏蔽来
  “假装通过”，而是明确留在上面的清单里。
- 验收清单中不因本轮工作勾选任何“ARM64 已支持”类条目：相关能力仍需
  第 4 节的 1–5 步完成并留证后才能判定。
