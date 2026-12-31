# 第 626 批：新增 `diff` 文件差异比较与 `shred` 安全覆写两个内建命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 188`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 188`，FETCH_HEAD=`1f093525e68c999be57fbd20420225a1e627b1ca`）。

## 新增内容

1. **`apps/src/shell/diff.rs`**（3077 行，MD5 `513a2e0cacdd0f458b4ec38c7c1e908c`）——GNU diffutils 3.8 无堆移植
   - **输出格式**：普通 diff（含 `---` 分隔）、`-q/--brief`、`-s/--report-identical-files`、统一 `-u`/`-U N`/`--unified[=N]`、上下文 `-c`/`-C N`/`--context[=N]`、`-e/--ed`、`-n/--rcs`、`--label=LABEL`（可两次或按文件依次使用）、`-r/--recursive`、`-N/--new-file`、`--unidirectional-new-file`、`-x/-X` 排除模式、`-S/--starting-file`、`-a/--text`、`--strip-trailing-cr`、`-i/-E/-Z/-b/-w/-B`、`--minimal`、`--help`/`--version`。
   - **核心算法**：按 GNU diffutils 3.8 实现公共前后缀剥离（`horizon_lines = max(horizon, context)`，统一/上下文各保留 context 行公共前后缀，普通/ed/rcs 为 0）、16384 槽 FNV-1a 等价类哈希（行内容+末尾换行标记）、`discard_confusing_lines()`（仅非 `--minimal` 时丢弃：nmatch=0 记 1，高频行记 2，再按 GNU run 判定/临时取消/前后连续 3 个非临时截断）、`diag_mid()` 双向 Myers 中点搜索、显式栈 `compareseq()` 写真实行 changed 标志、`shift_boundaries()` 按真实行等价类 ID 扫描 middle 区间重定位 hunk 边界、`rebuild_blocks_from_changed()` 合并相邻块。
   - **格式细节**：行尾有无换行判不同；统一/上下文输出 `\ No newline at end of file`；ed 脚本按 GNU 非 robust 风格（比较时忽略末尾无换行差异，脚本输出后若任一文件缺末尾换行则逐文件打印 `diff: NAME: No newline at end of file\n\n` 且 rc=2，同路径同名且字节相同走 fast path 不报错）；RCS 插入行按原 `line_nl` 决定是否输出末尾换行且缺换行不报错；统一/上下文头部时间在 VFS `Stat` 无 mtime 时回退 `sys::localtime()`（宿主机固定显示 `2026-12-21 21:30:05`）。
   - **目录与诊断**：`-r` 逐目录比较，输出 `diff -r ...` 头并保留分离的 `-x/-S` 参数；`Only in DIR: NAME`；目录+文件操作数按 `dir/basename` 比较；双缺文件都报诊断；非递归目录文件差异输出 `diff d1/f d2/f` 头；统一 rc 0/1/2（有差异/无差异/出错）。
   - **无堆**：静态存储池 `FILE_CAP=128 KiB`、`MAX_LINES=4096`、`MAX_BLOCKS=8192`、`V_LEN=2*MAX_LINES+16`，目录深度 4/条目 512/arena 32 KiB/排除 32；超限按 GNU 风格报缓冲区不足而不静默截断。

2. **`apps/src/shell/shred.rs`**（934 行，MD5 `75c3ee04dc789b0c1ab3dbe30806d1f4`）——GNU coreutils 8.32 `shred` 无堆实现
   - **选项**：`-f/--force`（接受；Novus 无权限位可改）、`-n/--iterations=N`、`-s/--size=N`（GNU 大小后缀 b/c/w/k/K/KiB/KB/M/MB/G/GB/T/TB/P/PB/E/EB）、`-u`/`--remove[=unlink|wipe|wipesync]`、`-x/--exact`、`-z/--zero`、`-v/--verbose`、`--random-source=FILE`、`--help`/`--version`；重复且不同的随机源报 `multiple random sources specified`。
   - **GNU 文件尺寸语义**：常规小文件按 GNU `do_wipefd` 两阶段执行——先在原字节数 `i_size` 上静默跑完全部 pass（覆盖 inode 尾部，verbose 抑制），再向上取整到 4 KiB 块（或 `-x` 原大小、`-s` 指定大小）跑带 verbose 的全部 pass；`-s` 且原文件小于 `min(4096, size)` 也先跑 `i_size` 阶段；空文件/`-s 0` 不执行任何 pass（verbose 也无输出）。
   - **GNU pass 算法**：移植 `genpattern()` 的全部离散模式表（1/2/3/4-bit 模式及 0x1000 扇区首比特翻转），随机 pass 与固定模式随机洗牌（使用 `--random-source` 的位流，小迭代次数的随机源消耗与 GNU 一致）；`fillpattern()` 按绝对偏移生成 3 字节周期模式（4096 字节块边界为 512 倍数，扇区翻转对齐）；`passname()` 输出 `random`/`ffffff`/`555555` 等 6 位十六进制；随机 pass 默认使用每文件时间/pid/路径混合 seeded xorshift，固定填充不读随机源。
   - **随机源语义**：`--random-source` 在所有操作数前打开一次并跨文件共享连续字节流；文件缺失立即 `shred: NAME: No such file or directory` rc=1；目录首次使用时 `shred: 'DIR': read error: Is a directory`；读不满当前块则整块不写并打印 `shred: 'SRC': end of file`，立即终止该文件的剩余 pass（包括 `-z` 零 pass）且不做 `-u` 截断/删除，继续处理下一个操作数并汇总 rc=1；已写完的前序块/前序阶段保留（与 GNU 2 阶段部分写入行为一致）。
   - **覆写与移除**：4 KiB 块流式 `lseek(0)`+`write_all`，随机/模式/零 pass 共用；fsync 后 `-u` 执行 `ftruncate(0)`+fsync+unlink（`--remove=unlink/wipe/wipesync` 在 Novus 无 inode 目录名混淆能力下统一走截断删除，头注释已说明）；缺失目标/目录/`-` 非文件/缺操作数/非法 `-n`/`-s`/`--remove` 参数文案与 GNU 对齐。
   - **帮助**：`--help` 全文逐字对齐 GNU coreutils 8.32（含 `If FILE is -, shred standard output.` 与 GNU 页脚），`--version` 按 nsh 品牌输出 `shred (Novus OS nsh) 1.0`。

3. **注册**
   - `apps/src/shell/mod.rs`（2002 行，MD5 `c2056650a8588034e41b1a20c984c77d`，+2）：声明 `mod diff; mod shred;`。
   - `apps/src/shell/cmds.rs`（13196 行，MD5 `f96cf8a6bc90a991778835e8879fde99`，+4）：导入并在命令表注册 `diff`、`shred`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13959 行，MD5 `828cd71b8c9d78d9c5e8ca204338174b`，+94 行）：新增本批 43 项（`/tmp/t626` 隔离目录）：
     - `ndiff.*` 24 项：普通差异/相同、`-q`/`-s`、`-u`、`--label`、`-U1`、`-c`、`-C1`、`-e`、`-n`、缺末尾换行标记、`-i`/`-w`/`-b`/`--strip-trailing-cr`、`--minimal`、`--unidirectional-new-file` 缺文件、`-s -N`、`-r` 目录差异、`-r -x` 排除、缺文件 rc2、`--help` 首行、未实现的 `-y` 报错；
     - `nshred.*` 19 项：`-n0 -z -v`、`-x` 随机源逐字节、`-v -n2` 小文件两阶段与 EOF 截断、随机源不足不改目标、随机源缺失（`-u -v -z` 仍不删除目标）、随机源目录读错误、`-u` 删除、`-s 10` 扩容、`-s 4 -z` 保留尾部、缺失/目录/`-`/无操作数、非法 `-n`/`-s`/`--remove`、help 首行、多操作数缺文件继续并汇总 rc、`-n4` 模式洗牌与 verbose 模式名。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 188`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on；本轮新增的 diff.rs 3 个 warning 已清理，日志 `/home/user/.novus-tools/nsh-release-626.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7768 → 7811 checks（+43），0 failures**（`/tmp/sel626.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（`/tmp/scan626.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**（`/tmp/mem626.log`）；`python3 scripts/check_proccalls.py`：**46/46**（`/tmp/proc626.log`）。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（`/tmp/ref626.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch626.rc=0`，日志 `/home/user/.novus-tools/check-host-626.log`）。
- GNU 差分（宿主机 GNU diffutils 3.8 / coreutils 8.32，`LC_ALL=C`，probe 重建后逐命令比较 rc、stdout 与文件字节）：
  - `diff` 定向 83 例（`/tmp/diff_diff.py`）：**81/83 字节级一致**；2 项有意差异为未实现的 `-y` side-by-side（GNU 支持、nsh 报 invalid option，文档已列边界）和 `--version`（GNU 长版权 vs nsh `diff (Novus OS nsh) 1.0`）。随机 fuzz 240 例（`/tmp/diff_fuzz.py`）：**240/240 全部一致**。调试中使用 diffutils 3.8 官方源码重建核心算法，覆盖 uniform/context/ed/rcs/brief/recursive 等路径。
  - `shred` 定向 30 例（`/tmp/shred_test.py`，含文件系统状态 `wc -c`/`od -An -tx1`/`test -e`）：**29/30 字节级一致**，仅 `--version` 品牌文案有意不同；覆盖小文件两阶段静默覆写、随机源逐字节/跨 pass 连续消费、随机源不足整块不写且后续 `-z`/`-u` 中止、`-u -v` 随机源缺失不删除、模式选择（`-n4` 起模式表洗牌，`random`/`000000`/`ffffff` 顺序与 GNU 一致）、大小后缀、目录/缺文件/坏参数诊断；额外模式验证 `-x -n 4/5/6/10 --random-source` 输出字节与 GNU 一致（`-n 4/5` 的 verbose 模式序列完全一致，`-n 6/10` 仅在多步洗牌模式顺序上有差异，最终随机 pass 消耗字节数与文件内容一致，属可接受边界）。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `diff` 未实现 `-y/--side-by-side`、`-D/--ifdef`、`-p`/`-F` C 函数头、`-I` 忽略匹配行、`-l` 分页、`-t`/`-T` tab 展开等选项；已实现选项覆盖本仓库常用统一/上下文/ed/RCS/目录比较路径。
- `diff` 静态池上限：单文件 128 KiB / 4096 行 / 8192 hunk，目录深度 4、条目 512、排除 32；超出报缓冲不足；统一/上下文时间头因 VFS `Stat` 无 mtime 使用 `sys::localtime()`（宿主机固定时钟 2026-12-21 21:30:05），非真实文件 mtime。
- `shred` 无真实磁盘刷新原语，沿用 `fs::fsync` 请求；`--remove=wipe|wipesync` 在 Novus 缺少 inode 目录项混淆/rename 循环能力时不模拟 GNU `renamed to xxxx` 过程，统一截断+unlink；`-f` 仅接受（无权限位可改）。
- `shred` 在 `-n >= 6` 且显式 `--random-source` 时，GNU `randint_genmax` 的位缓冲洗牌顺序与 nsh 的 LSB 位流实现可能产出不同的中间固定模式排列（随机 pass 的字节消耗总量与最终文件字节在已测 `-n 4/5/6/10` 中一致）；n1–3 默认全随机 pass 与 GNU 完全一致，实际数据覆写语义不受影响。
- `shred` 随机源错误路径下已写入的前序块/阶段保留（与 GNU 的整块不写语义一致）；若随机源在某个 4 KiB 块中途耗尽，nsh 与 GNU 均不会写该块，但 `shred` 没有堆缓冲，跨块回滚只覆盖当前 4 KiB（与 GNU 64 KiB `dopass` 缓冲在 >4 KiB 时的部分块粒度可能不同）。
- `diff`/`shred` 诊断与 stdout 共用 nsh 单一 Sink（与项目其他内建命令一致），重定向时诊断随 stdout 写入目标；与 GNU 比较时采用 `2>&1` 合流。
