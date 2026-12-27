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
| ARM64 UEFI 入口 | **可编译、可链接、可校验**。`arch/arm64/entry.c` 通过固件读取内存映射与 GOP 模式，并如实打印移植状态 | `arch/arm64/entry.c`、`scripts/check_arm64_image.py` |
| 可移植驱动/UI 子集 | **可编译**：`drivers/reference/**`（输入、显示、块、CPU、内存、PCI、IOAPIC、e1000）以及 `graphics/nvgui.c`、`graphics/nd_lang.c` 在 AArch64 下以 `-Werror` 通过 | `scripts/arm64-portability.sh` |
| 内核核心 | **未移植**。`kernel/` 仍含 x86 内联汇编（`kernel/irq.h` 的 `cli/sti`、`kernel/msr.h` 的 `rdmsr/wrmsr`）、x86 页表构建、SMP 唤醒与端口 I/O | `kernel/irq.h`、`kernel/msr.h`、`kernel/mm.c` |
| 内核驱动 | **未移植**。xHCI/AHCI/NVMe/网卡/显卡驱动直接使用 x86 端口 I/O 与 MMIO 布局 | `drivers/` |
| 应用与运行时 | **未移植**。Rust 应用面向 `x86_64-unknown-none`，AArch64 需要新的 `aarch64-unknown-none` 目标与汇编启动 | `apps/`、`Cargo.toml` |

## 2. 已完成的兼容改造

1. **共享 UEFI 头**：`include/uefi/uefi.h` 承载架构中立的 UEFI 定义；
   `arch/x86_64/include/uefi.h` 变成转发头，x86 构建行为不变。
2. **跨架构调用约定**：`EFIAPI` 现在按目标架构选择（x86_64 `ms_abi`，
   AArch64 使用平台默认），因此同一份协议声明可被两个架构共用。
3. **ARM64 入口**：`arch/arm64/entry.c` 只用 UEFI 引导服务，不含任何汇编，
   会打印内存总量、显示模式与移植状态，并以 `EFI_UNSUPPORTED` 返回，避免
   被误当成“已能启动 ARM64 内核”。
4. **可移植性门禁**：`scripts/arm64-portability.sh` 用
   `clang --target=aarch64-unknown-none-elf` 以 `-Werror` 编译可移植子集，
   再用 `clang --target=aarch64-pc-windows-msvc` + `lld-link` 生成
   PE32+/ARM64 的 EFI 应用，最后由 `scripts/check_arm64_image.py` 校验
   PE 头（machine `0xAA64`、subsystem `10`、PE32+ 头）。

## 3. 构建与验证

```bash
make check-portability   # AArch64 可移植子集编译 + ARM64 EFI 镜像校验
make arm64-efi           # 同上（产物 build/arm64/NOVUS-ARM64.EFI）
```

CI 中 `build-arm64` 作业在每次 push 与 PR 上执行该门禁，并上传
`NOVUS-ARM64.EFI` 作为构件。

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
