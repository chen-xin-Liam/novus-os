# 第 499 批：nsh 新增 `expand` 与 `unexpand` 内建

## 开工检查

- `git status` 干净，HEAD 为第 498 批 `82a8803`；`git fetch upstream main` 后 `upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 59`，**上游 main 无新提交**，无需合并。
- 扫描 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c`、`fs/ext4/*.c` 的 `TODO`/`FIXME`/`not supported` 等显式降级注释，只剩 `fs/ext4/inode.c:2274` 一段说明历史行为的注释，没有可直接照做的 TODO；待办 3) 本轮先放，继续补 nsh 常用文本工具缺口。

## 问题

nsh 没有 `expand` 和 `unexpand`：`printf 'a\tb\n' | expand` 报 `expand: command not found`（rc=127），制表符展开与空格压缩都需要外部工具；`unexpand` 同样缺失。这是 nsh 相对 POSIX/文本处理常用命令的空白，属于可直接在宿主机端到端验证的缺失功能。

## 实现：`apps/src/shell/expand.rs` 与 `apps/src/shell/unexpand.rs`

- 新增 `apps/src/shell/expand.rs`（479 行、14432 B，MD5 `264d4dbc9f2e9e6a5997de270c94c800`）：`TabStops`（行 28）与 `cmd_expand`（行 292）；`mod.rs` 注册 `mod expand`，`cmds.rs` 引入 `cmd_expand` 并注册 `("expand", cmd_expand)`。
- 新增 `apps/src/shell/unexpand.rs`（371 行、11551 B，MD5 `7f7d72be0fbde9c47a4bc6af9b968868`）：`cmd_unexpand`（行 156）；`mod.rs` 注册 `mod unexpand`，`cmds.rs` 引入 `cmd_unexpand` 并注册 `("unexpand", cmd_unexpand)`。
- 共用制表符列表解析（`TabStops::parse`）：
  - 默认 8 列；`-t LIST` / `--tabs=LIST` 支持逗号或空白分隔的升序列；单个 N 表示每 N 列一个停靠点。
  - 支持 GNU 的 `/N`（在最后一个显式停靠点之后按 N 的倍数对齐停靠）与 `+N`（相对最后一个显式停靠点每 N 列停靠）；`/N` 或 `+N` 单独出现时等价于每 N 列。
  - 校验 `tab size cannot be 0`、`tab sizes must be ascending`、重复/逆序、非法字符、超过 64 个停靠点、超过上限 65536，均返回 1；空列表回退默认 8 列。
  - 超过有限列表最后一个显式停靠点后：expand 的制表符按 1 列宽展开（与 GNU 实测一致），unexpand 不再新造停靠点并保留原空格/制表符。
- `expand`（4096 字节分块流式，无堆）：
  - 默认把 `\t` 展开到下一个停靠点的空格；`-i/--initial` 仅转换行首连续空白（空格/制表符），遇到非空白后保留后续制表符原样。
  - 列计数按 GNU 实测行为：`\n` 回到 0 并重置行首状态，`\x08` 退格减 1，其他字节（包括 `\r`）按 1 列递增并视为非空白；`a\r\tb`、`abc\r\tb`、`a\b\tb` 等边界与 GNU 一致。
  - 无操作数或 `-` 读标准输入，支持多文件、`--`、操作数前后选项；缺失文件/目录逐项诊断并继续后续文件，返回 1；选项错误返回 2 并输出 `usage: expand [-i] [-t LIST] [FILE...]`。
- `unexpand`（流式缓冲一段空白 run，再按列区间贪心重编码）：
  - 默认只转换行首空白，`-a/--all` 转换所有空白，`--first-only` 无论出现在 `-a`/`-t` 前后都强制仅行首（GNU 实测语义）；`-t` 在未出现 `--first-only` 时按 GNU 默认同时启用全空白转换。
  - 把连续空格与已有制表符合并为同一空白 run 后贪心输出：能落在停靠点上的列输出 `\t`，剩余输出空格，保证展开后的列位置不变（例如 7 个空格 + `\t` 在 `-t4` 下变成两个 `\t`；`a` 后 8 个空格在 `-a -t4` 下变成 `\t\t `）。
  - 行尾换行刷新空白 run 并重置行首状态；`\r` 与 `\x08` 按普通非空白列更新（与 GNU 实测一致）；有限 stop 列表耗尽后保留末尾空格和原制表符。
  - 文件/stdin `-`/`--`/错误诊断与 exit code 规则同 expand；用法行 `usage: unexpand [-a] [--first-only] [-t LIST] [FILE...]`。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_499`（行 6107，文件 6277 行、350415 B，MD5 `6509c9c18a19280e48c0baa88690f9fc`）新增 100 项检查（2 项准备 + 98 项用例）：
  - expand：默认/单值/多值/`/N`/`+N`/空列表/有限列表尾、`-i` 行首与行中、退格与回车列计数、多行/无尾换行/空输入、文件/多文件/`-`/操作数后选项/`--`、缺文件/目录/全部选项与制表符列表错误；期望值逐项用 GNU coreutils 8.32 `expand` 核对。
  - unexpand：行首/全空白、`-a`/`--all`、`-t`，默认/`-t4`/`-t4,8`/`2,6,+4`/`4,/8`、空格与已有制表符合并、行首处理与有限列表尾、`--first-only` 覆盖顺序、换行/CR/退格/EOF 刷新、文件/多文件/`-`/`--`/缺文件/目录/全部选项与列表错误；期望值逐项用 GNU coreutils 8.32 `unexpand` 核对。
- 反向对照（保留新测试，临时还原旧 `apps/src/shell/mod.rs` 与 `cmds.rs` 去掉两个内建的注册）：`2832 checks, 98 failures`，98 项用例全部 `command not found`（rc=127），日志 `/tmp/sel499_old.out`；恢复注册后 `2832 checks, 0 failures`，日志 `/tmp/sel499_final.out`。
- nsh release 构建：`BUILD_RC=0`（`/tmp/nsh499_build.log`），警告数 6（5 条既有未读赋值警告 + 汇总），无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan499.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost499.log`）；其中 `shell-exec-selftest.sh.log` 末行 `2832 checks, 0 failures`，`shell-scan-selftest.sh.log` 末行 `196 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem499.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc499.log`）。

## 已知边界

- 与 nsh 现有 `fold` 等工具一致按字节/ASCII 列宽计数，不按 UTF-8 显示宽度；未处理 `\f`/`\v` 等其它控制字符的特殊列语义。
- 显式停靠点列表最多 64 项、单项最大 65536；不输出 GNU 的 `--help`/`--version`（其余内建同样未提供）。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
