# 第 684 批：诊断与输出对齐及 times 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 修复 `head`/`tail` 目录头顺序与 `tail -c` 遇目录的致命退出行为。
2. 对齐 `link`、`pr`、`realpath`、`printf`、`kill`、`file`、`xargs`、`ls`、`stat` 的 GNU coreutils 8.32 / bash 诊断与退出码。
3. 按 `templates/shell-command/README.md` 开发手册新增 `times` 内建。

## 修复缺陷（共 16 项，按可验证行为族计）

### 文件读取与链接（5 项）
1. `head` 多文件遇到目录时先输出 `==> DIR <==` 头再报 `head: error reading 'DIR': Is a directory`，后续文件前保留空行（`head_file`/`head_file_bytes`）。
2. `tail` 多文件遇到目录时同样先输出目录头再报错误（`tail_file`/`tail_file_bytes`）。
3. `tail -c N DIR FILE` 不再继续处理后续操作数，遇目录立即以 rc1 结束（与 `tail -n` 继续处理的 GNU 行为区分）。
4. `head -n -x`/`head -c -x` 等非法负数计数诊断剥掉前导 `-`，报 `invalid number of lines/bytes: 'x'`，与既有溢出分支口径一致。
5. `link DIR EXISTING` 在目标已存在时优先报 `File exists`，而 `link MISSING EXISTING` 仍先报源不存在，与 GNU `link` 的检查顺序一致。

### 分页、路径与格式化（5 项）
6. `pr -w/-W` 非法宽度改为 GNU 诊断 `pr: '-w PAGE_WIDTH' invalid number of characters: 'x'`；0 或负数报 `Numerical result out of range`，超长数字报 `Value too large for defined data type`。
7. `pr` 遇目录按致命读取错误终止，不再继续输出后续文件；首个操作数为目录时只报 `Is a directory` rc1。
8. `realpath ''`、`realpath -m ''` 与 `realpath --relative-to= DIR` 的空路径诊断带单引号 `''`。
9. `printf` 的整数转换（`%d`/`%x`/`%u`/`%o` 等）与浮点转换（`%f`/`%e`/`%g`/`%a` 等）对空字符串操作数输出 0 且 rc0；纯空白仍报 `invalid number` rc1。
10. `printf '%c' ''` 与缺参数 `printf '%c'` 输出一个 NUL 字节而非空串，宽度与左对齐处理保持不变。

### 命令诊断与退出码（6 项）
11. `kill -999 1` 报 `kill: 999: invalid signal specification`（剥掉前导 `-`），不再回显 `-999`。
12. `file -Z` 作为兼容开关接受并按普通文件类型输出 rc0，不再报 unsupported。
13. `xargs PATH` 对已存在的普通文件路径报 `xargs: PATH: Permission denied` rc126（NovusFS 无执行位，与目录一致）。
14. `ls` 缺失路径与空路径统一输出 `ls: cannot access 'PATH': No such file or directory` 且退出码为 2。
15. `stat` 缺失路径与空路径统一输出 `stat: cannot statx 'PATH': No such file or directory`，退出码保持 1。

（第 16 项为 `printf '%c'` 缺参数分支，与空字符串操作数同口径。）

## 按开发手册新增功能（1 项）

- `times [--]`（`apps/src/shell/cmds.rs` 内 `cmd_times`，`BUILTINS` 追加 `("times", cmd_times)`，`help.rs` 追加主题）：
  - 输出 bash `times` 格式的两行 `XmY.YYYs XmY.YYYs`（shell 与子进程的用户/系统时间）；Novus 无进程级 CPU 时间统计，两行均报告 0。
  - `times --`、`times x` 等操作数按 bash 行为忽略并返回 0。
  - `times -x` 报 `times: -x: invalid option` 与 `times: usage: times` rc2；`times --help` 输出 bash 帮助文本 rc2。
  - `which times` 返回 builtin，`help times` 输出版本化用法主题；可通过管道与重定向执行。

## 测试与差分

- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- GNU 差分：主机 coreutils 8.32 / bash 对照下列命令逐字节一致——`head`/`tail` 目录头与 `tail -c` 致命退出、`head` 非法负计数、`link` 检查顺序、`pr` 宽度诊断与目录终止、`realpath` 空路径、`printf` 空字符串（整数/浮点/`%c`）、`kill -999`、`file -Z`、`xargs` 普通文件、`ls`/`stat` 缺失与空路径；`times` 的 rc/帮助/非法选项与 bash 对照（CPU 时间数值因无统计固定为 0）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_684_diag_printf_times`/`n684.*` 断言 43 条，更新 15 条既有断言（`ls`/`stat` 诊断与退出码、`printf` 空串、`kill -99`、`printf %a ''`、`file -Z`、`realpath --relative-to=`）；checks 13843→13886，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/cmds.rs` | 16776 | `d087d1a244a2b9f432dfac2d80fdfe3e` |
| `apps/src/shell/file.rs` | 1490 | `768c5b4b448a40882b63e8e48541da55` |
| `apps/src/shell/fslink.rs` | 369 | `26cd48336140c22d74410edbd56c41d8` |
| `apps/src/shell/help.rs` | 90 | `16290559c36230214cd510aa915cf567` |
| `apps/src/shell/pr.rs` | 2297 | `3c81a25e4d2812bb8c48b19a2259de3d` |
| `apps/src/shell/xargs.rs` | 1849 | `cfdfe7e33760dbb4952ae2e52a3947f5` |
| `scripts/shell-exec-selftest.rs` | 24864 | `e6a840e0662f59d43697cd6d022ea30f` |
