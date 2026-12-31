# Novus OS LoongArch（龙芯 LA64）移植说明

> 状态：**UEFI 固件已能真正加载并执行本项目的 LoongArch 镜像（QEMU + EDK2 实测）；
> LoongArch 内核核心尚未移植**。
>
> 本文说明 Novus OS 在 LoongArch 上的现状、已完成的兼容改造、门禁与后续清单。
> 所有结论都来自仓库中的源码、工具链实测与 CI 结果，不把计划写成现状。

## 1. 现状一览

| 层次 | 现状 | 证据 |
|---|---|---|
| UEFI 表面（`include/uefi/uefi.h`） | **可移植**。协议、状态码、引导服务与 GOP/Simple Text 共享；`EFIAPI` 在 LA64 下使用平台默认 LP64 调用约定（非 x86 `ms_abi`） | `include/uefi/uefi.h`、`arch/loongarch/entry.c` |
| LoongArch CPU 层 | **可编译**。`arch/loongarch/cpu.h` / `cpu.c` 提供 `dbar 0`、`ibar 0`、`idle 0`、`invtlb` 全量失效与 CSR 读取（CPUCFG、CRMD、ERA、TLBRERA），`loongarch_boot_prepare()` 完成早期屏障 | `arch/loongarch/cpu.h`、`arch/loongarch/cpu.c` |
| LoongArch 入口 | **可编译、可链接、可校验**。`arch/loongarch/entry.c` 报告 CPUCFG/CRMD/ERA、内存映射与 GOP 模式；返回 `EFI_SUCCESS`（bring-up 已跑完，返回 `EFI_UNSUPPORTED` 会让固件报 "failed to start" 并落到 "No bootable option"） | `arch/loongarch/entry.c`、`scripts/check_loongarch_image.py` |
| 异常向量表 | **可汇编、可链接、可校验**。`arch/loongarch/exc.S` 提供 256 字节对齐的 32 项 ×4 字节 `b` 分支表 + `ertn` 桩，`arch/loongarch/link.ld` 固定在 `0x80002000` | `arch/loongarch/exc.S`、`arch/loongarch/link.ld` |
| 可移植驱动/UI 子集 | **可编译**：`drivers/reference/**`、`graphics/nvgui.c`、`graphics/nd_lang.c` 共 20 个源文件在 LA464 下以 `-Werror` 通过 | `scripts/loongarch-portability.sh` |
| 内核核心 | **未移植**。`kernel/` 仍含 x86 内联汇编（`cli/sti`、`rdmsr/wrmsr`）、x86 页表构建、SMP 唤醒与端口 I/O | `kernel/irq.h`、`kernel/msr.h`、`kernel/mm.c` |
| PE32+/LoongArch EFI 封装 | **已具备并实测可启动**。`loongarch64-linux-gnu-objcopy -O pei-loongarch64` 产出 machine `0x6264` 的 PE32+，`scripts/pe_reloc.py` 补 `.reloc`（objcopy 无法合成，缺它会因 `RELOCS_STRIPPED` 被固件以 `Not Found` 拒绝） | `build/loongarch/NOVUS-LOONGARCH64.EFI`、`scripts/check_loongarch_efi.py` |
| 真实固件启动 | **已通过**。QEMU `virt` + EDK2 `QEMU_EFI.fd` 读 `\EFI\BOOT\BOOTLOONGARCH64.EFI`（长于 8.3，走 VFAT 长文件名链）并进入 `efi_main`，串口打印 `CPUCFG/CRMD/ERA` 与固件内存 | `make loongarch-boot`、`scripts/loongarch-boot-test.sh` |
| 内核驱动、Rust 应用 | **未移植**。仍面向 x86_64 | `drivers/`、`apps/` |

## 2. 构建与验证

```bash
make ARCH=loongarch        # 默认目标切换为 LoongArch 构建（无需 mingw-w64）
make ARCH=loongarch all    # 同上
make loongarch-efi         # 同上（不依赖 ARCH 变量）
make loongarch             # 别名
make check-loongarch        # 只跑 LA64 可移植性门禁
make loongarch-iso         # out/novus-loongarch.iso（El Torito UEFI）
make check-port-iso        # 同时构建并校验 ARM64 / RISC-V / LoongArch 三个 ISO
```

产物：`build/loongarch/NOVUS-LOONGARCH64.elf`（ELF64 EM_LOONGARCH，入口
`0x80000000`，`.excvec` 在 `0x80002000`，256 字节对齐、32×4 字节 `b` 分支 +
4 字节 `ertn` 桩）。
`scripts/check_loongarch_image.py` 除校验 ELF 头外，还逐条解码 32 个分支的
偏移，确认每条都精确指向 `ertn` 桩。

CI 中 `build-loongarch` 作业在每次 push 与 PR 上执行 `make ARCH=loongarch`、
`make check-loongarch` 与 `make loongarch-iso`，并上传 ELF 与 ISO 构件。

### 真实固件启动验证

```bash
make loongarch-boot        # QEMU virt + EDK2，断言 efi_main 真的跑起来
```

`scripts/loongarch-boot-test.sh` 用 `mkfat` 造一张可启动 FAT 盘，
把 `BOOTLOONGARCH64.EFI` 放到 UEFI 规范的回退路径，挂到 virtio 磁盘上启动，
再在串口日志里断言 `Novus OS: LoongArch (LA64) UEFI bring-up` 与
`[LA64] port status: UEFI bring-up OK`。缺少 `qemu-system-loongarch64` 或
固件包时输出 `SKIP` 而不是失败。

实测串口输出：

```
Novus OS: LoongArch (LA64) UEFI bring-up
[LA64] CPUCFG=0000000000000800 CRMD=0000000000000000 ERA=000000000F0C5A2C
[LA64] memory 1040 MiB total, 976 MiB free, 49 descriptors
[LA64] no Graphics Output Protocol
[LA64] port status: UEFI bring-up OK, kernel core still x86_64
```

命中 `efi_main` 需要两个非显然的条件，两者都已固化进门禁：
1. PE 必须带 `.reloc` 且不得标 `RELOCS_STRIPPED`——镜像链接在 0，固件需要
   能把它放到任意地址；缺 `.reloc` 时固件直接返回 `Not Found`，`efi_main`
   一次都不会被调用。
2. `BOOTLOONGARCH64.EFI` 有 13 个字符，超出 8.3；`mkfat` 会写 VFAT 长文件名
   链，`mkiso` 的 Joliet 树保留原名（主描述符用 `BOOTLO~1.EFI` 别名）。

### LoongArch ISO 镜像

`scripts/port-iso.sh` 复用标准 `mkfat` + `mkiso`：24 MiB FAT16 ESP 内放
`EFI/BOOT/BOOTLOONGARCH64.EFI`（真正的 PE32+/LoongArch），ISO 带 El Torito
UEFI 引导项与 isohybrid MBR；`scripts/check_port_iso.py` 经 Joliet 树校验
描述符号、El Torito 平台 `0xEF`、内嵌 ESP 的 FAT 引导扇区与引导载荷的 PE 魔数。

已知限制：本仓库 CI/开发机使用的 Debian EDK2 LoongArch 固件
（`2025.02-8+deb13u1`）在 `-cdrom` 上不会为 El Torito 光盘建立 BDS 启动项，
因此该 ISO 在其内部 Shell 里需要手动执行；磁盘/U 盘路径（上面的
`make loongarch-boot`）已验证可自动启动。

## 3. 继续移植需要完成的工作

| 顺序 | 任务 | 涉及位置 | 验收方式 |
|---|---|---|---|
| 1 | 把 `kernel/` 的架构相关部分抽到 `arch/<arch>/`：中断开关、页表、异常、SMP | `kernel/`、`arch/` | x86_64 行为不变；LA64 侧出现对应实现 |
| 2 | LA64 页表（LA464 支持 48-bit VA）与异常分派（`EENTRY`/`ERA`/`CRMD`/`ESTAT`） | `arch/loongarch/` | QEMU `la464` + UEFI 串口日志 |
| 3 | 把端口 I/O 访问封装成可替换层（x86 端口 vs MMIO） | `kernel/`、`drivers/` | 现有驱动回归不退化 |
| 4 | 把 ELF 封装为 UEFI LoongArch PE32+ 镜像（machine `0x6264`） | `scripts/loongarch-portability.sh` | 固件能加载并进入 `efi_main` |
| 5 | Rust 应用增加 `loongarch64-unknown-none-elf` 目标与启动汇编 | `apps/` | `cargo build --target loongarch64-unknown-none-elf` |
| 6 | 内核驱动的 LA64 适配（MMIO 版 xHCI/AHCI/NVMe/网卡/显卡） | `drivers/` | QEMU virt 设备矩阵 |

## 4. 口径与边界

- LoongArch **尚不可启动内核**：`out/NOVUS.EFI` 仍是 x86_64 镜像；LA64 产物是
  独立的 `build/loongarch/NOVUS-LOONGARCH64.elf`，只完成 UEFI 早期流程与
  异常表布局。
- 门禁只覆盖**已经判定为可移植**的子集；不可移植部分没有用宏屏蔽来
  “假装通过”，而是明确留在上面的清单里。
- 验收清单中不因本轮工作勾选任何“LoongArch 已支持”类条目。
