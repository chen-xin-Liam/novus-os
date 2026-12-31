# 第 502 批：nsh 新增 `od` 内建

## 开工检查

- `git status` 干净，HEAD 为第 501 批 `7eb5152`；`git fetch upstream main` 后 `upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 62`，**上游 main 无新提交**，无需合并。
- 待办 3) 此前已扫过 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c`、`fs/ext4/*.c`，仅剩一条历史说明注释；本轮继续补 nsh 最核心的二进制查看缺口 `od`（此前 nsh 无 `od`，直接报 `command not found`，rc=127）。

## 实现：`apps/src/shell/od.rs`

- 新增 `apps/src/shell/od.rs`（1105 行、32590 B，MD5 `41cce8ba6178b4d6b5f4c2df02c19080`）；`cmd_od` 位于行 922；`mod.rs` 注册 `mod od`，`cmds.rs` 引入并注册 `("od", cmd_od)`。
- 无堆实现：输入按 `-w` 指定块大小（默认 16，单独 `-w` 为 32，最大 4096）流式读取，多个操作数按一个连续字节流处理，块可跨文件边界；静态 `UnsafeCell` 仅保存上一完整块用于重复折叠。
- 输出类型（`-t TYPE`，可多次叠加，每类型每块一行，前一行带地址、后续类型行用等宽空格地址占位）：
  - `a`（nul/soh/.../sp/A/del）、`c`（可打印字符与 `\0 \a \b \t \n \v \f \r`，不可打印输出 3 位八进制）、`d` 有符号十进制、`u` 无符号十进制、`o` 八进制、`x` 十六进制；
  - 数值类型尺寸 1/2/4/8，不带尺寸默认 4；`-b`=`-t o1`、`-c`=`-t c`、`-d`=`-t u2`、`-o`=`-t o2`、`-x`=`-t x2`、`-a`=`-t a`；
  - 小端读取，末块缺高字节补 0；多类型块宽 `max(各类型值数×字段宽)`，各类型按本行值数均分块宽、值右对齐（与 GNU od 实测一致）；
  - 字段宽：x1/2/4/8=3/5/9/17，o1/2/4/8=4/7/12/23，u1/2/4/8=4/6/11/21，d1/2/4/8=5/7/12/21，a/c=4；八进制与十六进制按位宽零填充，十进制右对齐。
- 地址与选项：
  - `-A RADIX` / `--address-radix=RADIX` 支持 `d`（至少 7 位十进制）、`o`（至少 7 位八进制）、`x`（至少 6 位小写十六进制）、`n`（不打印地址与末尾地址行）；非法基数按 GNU 文案报错；
  - `-j SKIP` / `--skip-bytes=SKIP` 与 `-N BYTES` / `--read-bytes=BYTES`，数量支持十进制、`0x` 十六进制、前导 0 八进制及 `b/K/M/G/T` 二进制后缀；跳过量超过输入报 `od: cannot skip past end of combined input`（rc=1）；`-N0` 仍打开/检查操作数并打印初始地址；
  - `-w[BYTES]` / `--width[=BYTES]`；宽度不是最大类型尺寸整数倍时按 GNU 打印 `od: warning: invalid width N; using M instead` 并向下对齐到合法宽度（`0` 按最大类型尺寸处理）；
  - `-v` / `--output-duplicates`；无 `-v` 时连续相同完整块只打印一次并输出一行 `*`；支持短选项组合、粘参数、长选项与 `--`，选项错误统一按 GNU 文案输出 `Try 'od --help' for more information.` 且返回 1。
- 输入与诊断：
  - 支持 stdin（无操作数或 `-`）、多文件、空文件、空 stdin；无数据且 radix 非 `n` 时仍打印初始/最终地址（如空文件输出 `0000000` 与换行）；
  - 缺失文件输出 `od: <name>: No such file or directory` 并继续处理其余文件（rc=1）；目录输出 `od: <name>: read error: Is a directory`，仍打印最终地址（rc=1）；仅缺失文件时不打印地址行（rc=1）；
  - 地址行始终反映合并流偏移：首块为 `skip`，逐块递增，末尾打印 `skip + 实际读取量`。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_502`（行 6535；文件 6625 行、382616 B，MD5 `318796d7696e5316daafae75bf9840ce`）新增 59 项检查（1 项准备 + 58 项 `od` 用例），期望逐项对照宿主 GNU coreutils 8.32（`LC_ALL=C`）实测：
  - 基础格式：默认 o2、`-An -tx1`、`-c`、`-a`、`-b`、`-d`、`-o`、`-x`、空文件、空 stdin、仅换行、`abc` 的 o2/x4/o4/d4 默认尺寸；
  - 特殊字符：`-c` 对 NUL/响铃/退格/制表/换行/垂直制表/换页/回车/ESC/DEL/空格/0xFF 的转义与八进制显示；`-a` 对 ASCII 控制符、空格、DEL 的符号名；
  - 地址基数：`-Ax`、`-Ad`、`-Ao`、`-An`、非法 `-Aq` 文案、长选项 `--address-radix=x --format=x1 --width=4 --skip-bytes=2 --read-bytes=3 --output-duplicates` 组合；
  - 宽度与类型：`-w8`、单独 `-w` 默认 32、`-w8 -tx4`、`-w1`、`-t x1` 分参、`-tx/-to/-td` 默认 4 字节、`-w3 -tx2` 警告与宽度 2 对齐、`-w0 -tx1` 警告与宽度 1；
  - 多类型对齐：`-tx1 -tc -w4`（无地址与带地址）、`-tx1 -tx4 -w4`、`-bc -w2`；
  - 跳过与限制：`-j2 -N3`（带/不带地址）、`-j 010 -N1` 八进制跳过量、`-N0`、`-j 12` 恰好 EOF、`-j 5` 超 EOF 报错、非法 `-j x`/`-N x`；
  - 重复折叠：41 字节（32 个 `a` + 8 个 `a` + NUL）无 `-v` 输出一次后 `*`，`-v` 全部展开；
  - 多文件与 stdin：`/odf1_502 /odf2_502` 跨文件 4 字节分块、`-j2` 跨文件跳过、stdin `-`、仅缺失文件、缺失文件后接有效文件、目录 `/`；
  - 诊断：非法短选项 `-Z`、长选项 `--bogus`、布尔长选项带 `=`、`-t`/`--format` 缺参、未知类型 `-tq`、3 字节类型 `-tx3`、长短选项混排。
- 最终 `bash scripts/shell-exec-selftest.sh`：`3082 checks, 0 failures`（`/tmp/sel502_final.out`；上一批 3023 项加本批 59 项）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`（`/tmp/nsh502_build.log`），仅 5 条既有未读赋值警告 + 汇总，无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan502.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost502.log`）；其中 `shell-exec-selftest.sh` 末行 `3082 checks, 0 failures`，`shell-scan-selftest.sh` 末行 `196 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem502.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc502.log`）。

## 已知边界

- 未实现浮点类型 `f`（如 `-tf4` 按未知字符报错）、`-s`/`--strings`、`--traditional`、`--endian` 及 `--help`/`--version`；这些选项按未知选项报错返回 1。
- 单块宽度上限 4096 字节，最多同时 16 个 `-t` 类型；超出显式报错。
- `-a` 对 0x80..0xFF 与 GNU 的本地化符号名不同，统一输出 3 位八进制；`-c` 已按 GNU 对照覆盖 0x80/0xFF。
- 从特殊字符设备（如 `/dev/null`）跳过超过其长度时，GNU 可 seek 后打印偏移，本实现按管道/普通文件统一报 `cannot skip past end of combined input`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
