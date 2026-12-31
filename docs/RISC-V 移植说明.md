# Novus OS RISC-V 64（RV64）移植说明

> 状态：**移植基线已就位，RISC-V 内核尚未可启动**。
>
> 本文说明 Novus OS 在 RV64 上的现状、已完成的兼容改造、门禁与后续清单。
> 所有结论都来自仓库中的源码、工具链实测与 CI 结果，不把计划写成现状。

## 1. 现状一览

| 层次 | 现状 | 证据 |
|---|---|---|
| UEFI 表面（`include/uefi/uefi.h`） | **可移植**。协议、状态码、引导服务与 GOP/Simple Text 共享；`EFIAPI` 在 RV64 下使用平台默认 AAPCS 兼容约定（非 x86 `ms_abi`） | `include/uefi/uefi.h`、`arch/riscv64/entry.c` |
| RISC-V CPU 层 | **可编译**。`arch/riscv64/cpu.h` / `cpu.c` 提供 `fence.i`、`sfence.vma`、`wfi` 与 CSR 读取（`mvendorid`、`marchid`、`mimpid`、`mhartid`、`misa`、`mstatus`），`riscv64_boot_prepare()` 完成早期屏障 | `arch/riscv64/cpu.h`、`arch/riscv64/cpu.c` |
| RISC-V 入口 | **可编译、可链接、可校验**。`arch/riscv64/entry.c` 报告 hart/MISA/vendor、内存映射与 GOP 模式；返回 `EFI_SUCCESS`（bring-up 已跑完，返回 `EFI_UNSUPPORTED` 会让固件报 "failed to start" 并落到 "No bootable option"） | `arch/riscv64/entry.c`、`scripts/check_riscv64_image.py` |
| 向量式陷阱表 | **可汇编、可链接、可校验**。`arch/riscv64/trap.S` 提供 256 字节对齐的 16×4 字节 `jal` 向量表 + `mret` 桩，`arch/riscv64/link.ld` 固定在 `0x80002000` | `arch/riscv64/trap.S`、`arch/riscv64/link.ld` |
| 可移植驱动/UI 子集 | **可编译**：`drivers/reference/**`、`graphics/nvgui.c`、`graphics/nd_lang.c` 共 20 个源文件在 RV64GC 下以 `-Werror` 通过 | `scripts/riscv64-portability.sh` |
| 内核核心 | **未移植**。`kernel/` 仍含 x86 内联汇编（`cli/sti`、`rdmsr/wrmsr`）、x86 页表构建、SMP 唤醒与端口 I/O | `kernel/irq.h`、`kernel/msr.h`、`kernel/mm.c` |
| PE32+/RISC-V EFI 封装 | **未具备**。lld-link 尚不接受 `/machine:riscv64`，GNU objcopy 当前也不提供 `pei-riscv64-little` 目标；本基线先产出 ELF64 | `scripts/riscv64-portability.sh` |
| 内核驱动、Rust 应用 | **未移植**。仍面向 x86_64 | `drivers/`、`apps/` |

## 2. 构建与验证

```bash
make ARCH=riscv64          # 默认目标切换为 RISC-V 构建（无需 mingw-w64）
make ARCH=riscv64 all      # 同上
make riscv64-efi           # 同上（不依赖 ARCH 变量）
make riscv64               # 别名
make check-riscv64         # 只跑 RV64 可移植性门禁
```

产物：`build/riscv64/NOVUS-RISCV64.elf`（ELF64 EM_RISCV，入口 `0x80000000`，
`.trap` 在 `0x80002000`，256 字节对齐、16×4 字节 `jal` 向量 + 4 字节 `mret`）。
`scripts/check_riscv64_image.py` 除校验 ELF 头外，还逐条解码 16 个 `jal` 的
立即数，确认每条都精确指向 `mret` 桩，避免向量表尺寸或偏移被破坏。

CI 中 `build-riscv64` 作业在每次 push 与 PR 上执行 `make ARCH=riscv64` 与
`make check-riscv64`，并上传 `NOVUS-RISCV64.elf` 与 `out/novus-riscv64.iso`
作为构件。

### RISC-V ISO 镜像

```bash
make riscv64-iso          # out/novus-riscv64.iso（El Torito UEFI）
make check-port-iso       # 同时构建并校验 ARM64 / RISC-V 两个 ISO
```

`scripts/port-iso.sh` 复用标准 `mkfat` + `mkiso`：24 MiB FAT16 ESP 内放
`EFI/BOOT/BOOTRV64.ELF`，ISO 带 El Torito UEFI 引导项与 isohybrid MBR；
`scripts/check_port_iso.py` 校验描述符号、El Torito 平台 `0xEF`、内嵌 ESP 的 FAT
引导扇区与 `/EFI/BOOT/BOOTRV64.ELF;1` 的 ELF 魔数。当前载荷仍是 ELF（非 PE32+），
因此这份 ISO 是**移植打包产物**，尚不能被 UEFI 固件直接引导；ARM64 对应产物
`out/novus-arm64.iso` 内为真正的 PE32+/ARM64 `BOOTAA64.EFI`。

## 3. 继续移植需要完成的工作

| 顺序 | 任务 | 涉及位置 | 验收方式 |
|---|---|---|---|
| 1 | 将 `kernel/` 的架构相关部分抽到 `arch/<arch>/`：中断开关、页表、陷阱、SMP | `kernel/`、`arch/` | x86_64 行为不变；RV64 侧出现对应实现 |
| 2 | RV64 Sv39/Sv48 页表与 S 模式陷阱分派（`stvec`/`scause`/`sepc`） | `arch/riscv64/` | QEMU `virt` + OpenSBI 串口日志 |
| 3 | 将端口 I/O 访问封装成可替换层（x86 端口 vs MMIO） | `kernel/`、`drivers/` | 现有驱动回归不退化 |
| 4 | 把 ELF 封装为 UEFI RISC-V PE32+ 镜像（machine `0x5064`） | `scripts/riscv64-portability.sh` | 固件能加载并进入 `efi_main` |
| 5 | Rust 应用增加 `riscv64gc-unknown-none-elf` 目标与启动汇编 | `apps/` | `cargo build --target riscv64gc-unknown-none-elf` |
| 6 | 内核驱动的 RV64 适配（MMIO 版 xHCI/AHCI/NVMe/网卡） | `drivers/` | QEMU virt 设备矩阵 |

## 4. 口径与边界

- RISC-V **尚不可启动内核**：`out/NOVUS.EFI` 仍是 x86_64 镜像；RV64 产物是
  独立的 `build/riscv64/NOVUS-RISCV64.elf`，只完成 UEFI 早期流程与向量表布局。
- 门禁只覆盖**已经判定为可移植**的子集；不可移植部分没有用宏屏蔽来
  “假装通过”，而是明确留在上面的清单里。
- 验收清单中不因本轮工作勾选任何“RISC-V 已支持”类条目。
