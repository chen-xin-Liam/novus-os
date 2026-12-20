# Novus OS 蓝屏停止码参考（DEBUG）

> 适用版本：当前工作树（`kernel/bsod.c` / `kernel/bsod.h`）
> 停止界面：`kernel/bsod.c`。异常入口：`kernel/trap.c: trap_exception()`。
> 本文与源码中的 `BSOD_BC_*` 常量一一对应；新增停止码时必须同步修改两处。
> 内存子系统（PMM / 堆 / 用户地址空间）与指针规则见 `MEMORY.md`；本文的 `0x00000050` 一节与它互为对照。

---

## 1. 停止码对应表

| 停止码 | 名称 | 触发条件 | 含义 | 常见原因 | 排查建议 |
|---|---|---|---|---|---|
| `0x0000001E` | `KMODE_EXCEPTION_NOT_HANDLED` | 内核态异常向量未落入其他专用映射（默认分支） | 内核态出现未处理异常 | 空指针解引用、越界访问、非法指令（#UD=6）、通用保护错误（#GP=13） | 记录停止码、异常向量和 `ERROR_CODE`；结合复现步骤定位 |
| `0x00000050` | `PAGE_FAULT_IN_NONPAGED_AREA` | x86 异常向量 14（#PF），ring 0 | 访问了内核无法映射的线性地址 | 释放后使用、错误指针、页表被破坏、用户指针未走 `user_copy()` | 根据 `ERROR_CODE` 区分缺页、访问权限及读写类型；公开报告不附地址 |
| `0x0000000A` | `IRQL_NOT_LESS_OR_EQUAL` | 向量 8（#DF）、12（#SS）、17（#AC）、19（#XM） | 在高 IRQL/异常上下文中发生非法访问或嵌套异常 | 中断上下文调用了会睡眠的函数、栈破坏、 doubling fault 前的首次异常被掩盖 | 先看向量区分双重故障与栈错误；检查中断处理路径 |
| `0x00000124` | `WHEA_UNCORRECTABLE_ERROR` | 向量 18（#MC） | CPU 报告不可纠正的机器检查异常 | 硬件故障、内存位翻转、微码问题、错误的 MTRR/PAT 配置 | 结合串口日志的 MCE 信息；在 QEMU 中检查是否注入了机器检查 |
| `0x000000C2` | `BAD_POOL_CALLER` | 内核 panic 着陆点（`novus_rs_panic_hook`，`kernel/pmm.c`） | 内核组件 panic 或内存池耗尽 | Rust 静态库 panic、堆分配失败后继续运行 | 报告停止码；原始 panic 内容不输出 |
| `0x000000E3` | `MANUAL_STOP` | 键盘手动序列 `Tab×5 + Shift×2` | 人为触发的调试停止画面 | 调试/演示 | 无故障含义；按 `Ctrl+Alt+R` 直接重启 |

### 向量 → 停止码速查

| 向量 | x86 名称 | 停止码 |
|---|---|---|
| 6 | #UD invalid opcode | `0x0000001E` |
| 8 | #DF double fault | `0x0000000A` |
| 12 | #SS stack fault | `0x0000000A` |
| 13 | #GP general protection | `0x0000001E` |
| 14 | #PF page fault | `0x00000050` |
| 17 | #AC alignment check | `0x0000000A` |
| 18 | #MC machine check | `0x00000124` |
| 19 | #XM SIMD exception | `0x0000000A` |
| 其他（0–31） | — | `0x0000001E` |

---

## 2. 屏幕字段说明

| 字段 | 来源 | 解读 |
|---|---|---|
| `STOP 0xXXXXXXXX` | 上表映射 | Windows 风格 8 位十六进制停止码 |
| `VECTOR` | `trap_frame_t.vector` | 触发异常的 x86 向量；手动触发不显示 |
| `ERROR_CODE` | `trap_frame_t.errcode` | CPU 提供的错误码，#PF 时 bit0=P、bit1=W/R、bit2=U/S |

蓝屏只显示停止码及适用的异常向量、错误码，不输出寄存器、内核或栈地址、任务名、敏感路径和日志尾部。相同诊断信息输出到 COM1；发行镜像的崩溃路径不尝试阻塞写盘。`DEBUG=1` 诊断镜像是唯一例外，见下节。

正常运行时，`nsh dmesg` 查看本次启动的脱敏记录，`nsh dmesg --previous` 查看持久 NovusFS 根上上一份成功保存的启动日志。两个槽各最多 32,796 字节（32 KiB 正文加 28 字节头和校验），只覆写旧槽，普通文件调用不能修改槽位。Live ISO 不写磁盘。突然断电或崩溃只保留之前成功提交的快照，不保证最后一行落盘。`CONFIG_NOVUS_LOG_DEBUG=y` 可启用本地开发诊断（包括旧日志及裸介质跟踪），不会扩展 `dmesg` 或双槽归档范围，不用于发行镜像。

### 2.5 诊断镜像崩溃转储（DEBUG=1）

`make DEBUG=1 ...`（或 `CONFIG_NOVUS_DEBUG_DUMP=y`）产出诊断镜像：打开详细控制台输出，并在蓝屏/`kpanic` 终止前把转储写到**且仅写到**名为 `DEBUG_FAT32` 的 FAT32 分区。匹配规则是 GPT 分区名或 FAT 卷标精确等于 `DEBUG_FAT32`；其他 FAT32 介质（包括 ESP）一律跳过。

- 写入位置：命中分区根目录，固定 8.3 文件名 `BSOD.TXT`、`SERIAL.LOG`、`HWTABLE.TXT`、`MEMDUMP.BIN`。
- `SERIAL.LOG`：内核 32 KiB 全量日志环快照，含固件启动阶段与 COM1 同源文本。
- `HWTABLE.TXT`：hwcap 153 项能力表 + PCI/USB/块设备/GPT/ACPI/显示接口的只读枚举，便于据此补驱动。
- `MEMDUMP.BIN`：512 字节文本头 + 物理 0 地址起 256 KiB 低内存镜像（identity map 内）。
- 约束：不分配、不进调度器、不做 IPC；只走轮询块 I/O。卷标不匹配、介质不可写或 FAT32 挂载失败时只在串口记录 `[DBGDUMP] no FAT32 volume named DEBUG_FAT32; dump skipped`，不写任何文件。
- 发行镜像不含该代码；`make` 默认 `DEBUG=0`。

宿主回归：

```bash
bash scripts/fat-debug-write-selftest.sh
```

---

### 2.6 验收复跑

```bash
make check-klog
make out/novus-desktop.img CONFIG_NOVUS_KLOG_SELFTEST=y
python3 -B scripts/check_klog_boot.py --image out/novus-desktop.img --output out/ci/klog/boots
make iso CONFIG_NOVUS_TRAP_PF_SELFTEST=y
python3 -B scripts/check_klog_boot.py --fault --image out/novus-live.iso --output out/ci/klog/fault
make iso out/novus-desktop.img
```

两个测试镜像分别会自动重启和主动触发页故障，仅用作验收，最后一条命令恢复默认发行产物。
依赖历史串口调试标记的硬件或图形回归，请使用 `CONFIG_NOVUS_LOG_DEBUG=y` 构建的镜像。

## 3. 触发方式

### 自动触发

- ring 0 异常：`kernel/trap.c` 的 `trap_exception()` 判定 `CS & 3 == 0` 后调用 `bsod_fault()`。
- 内核 panic：`kernel/pmm.c` 的 `novus_rs_panic_hook()` 调用 `bsod_manual(0x000000C2)`。
- 用户态程序异常**不会**蓝屏：只终止出错任务，内核继续运行。

### 手动触发（正常运行时）

连续按 **5 次 Tab**，紧接着连续按 **2 次 Shift**（左右 Shift 均可）。要求：

- 两次按键之间不能混入其他按键；混入任意其他按键会重置计数。
- 整个序列必须在约 3 秒内完成，否则由 `bsod_hotkey_tick()`（在 `kernel/sched.c` 每个调度 tick 调用）重置。
- 触发后显示停止码 `0x000000E3`。

### 重启

- 蓝屏状态下：`Ctrl+Alt+R`，直接进入硬件复位（跳过磁盘停转，避免关中断时阻塞）。
- 正常运行中：`Ctrl+Alt+R` 同样走硬件复位。热键来自定时器中断（IF=0），不能在那里执行常规 `power_reboot()` 的刷盘/停盘流程。
- 蓝屏是全屏独占的，其他按键和鼠标均被忽略。

---

## 4. 实现位置

| 文件 | 作用 |
|---|---|
| `kernel/bsod.h` | 停止码常量、热键扫描码、模块接口 |
| `kernel/bsod.c` | 脱敏停止信息、向量映射、全屏绘制、热键状态机、8042 轮询与重启 |
| `kernel/trap.c` | ring 0 异常接入 `bsod_fault()` |
| `kernel/pmm.c` | Rust panic 接入 `bsod_manual()` |
| `graphics/nd_input.c` | PS/2 原始扫描码钩子（Shift/Alt/Ctrl 不会产生普通按键事件，必须在此拦截） |
| `kernel/hid_boot.c` | USB HID 启动协议键盘的热键映射 |
| `kernel/sched.c` | 每 tick 调用 `bsod_hotkey_tick()` 做序列超时 |
| `Makefile` | 把 `kernel/bsod.c` 加入 `SRC` |

> 术语说明：项目文档中 A 核 = BSP（启动守护）、B 核/P 核 = AP（主内核）。当前内核执行体实际仍在 BSP 上运行，本实现按"最快路径"在真实执行内核的那一颗核上接管显示，不改动 SMP 架构。
