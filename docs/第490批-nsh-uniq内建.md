# 第 490 批：nsh 新增 `uniq` 内建

## 问题

nsh 有 `cut`/`wc`/`head`/`tail`/`grep`，但没有 `uniq`：常见的 `sort | uniq -c`、
`uniq -d file`、`uniq -f1` 直接得到 `uniq: command not found`（rc=127），无法对相邻重复行
去重、计数或按跳过字段比较。

## 改法

新增 `apps/src/shell/uniq.rs`（671 行，19592 B），`apps/src/shell/mod.rs` 注册
`mod uniq;`，`apps/src/shell/cmds.rs` 引入 `cmd_uniq` 并在 `BUILTINS` 注册
`("uniq", cmd_uniq)`。实现完全无分配器：

- 输入抽象 `Input::{Mem, Fd}`：内存管道直接切片；文件或标准输入描述符通过 `lseek` 在任意
  偏移 `read_at`，`scan_line` 扫到行终止字节取得行长，`key_range`/`same_line`/`emit_raw`
  都按偏移分块读写，因此任意长度行不会被固定 4 KiB 行缓冲截断。
- 选项：`-c`（计数）、`-d`（仅重复组）、`-u`（仅唯一组）、`-i`（ASCII 忽略大小写）、
  `-f N`（跳过 N 个字段）、`-s N`（跳过 N 个字符）、`-w N`（最多比较 N 个字符）、
  `-z`（NUL 终止行）；支持选项簇（`-ci`、`-cd`、`-cu`）、紧贴参数（`-f1`）、分离参数
  （`-f 1`）以及长选项 `--count/--repeated/--unique/--ignore-case/--skip-fields/
  --skip-chars/--check-chars/--zero-terminated`（`=值` 或分离参数），`--` 结束选项。
- `-f N` 按 GNU uniq 语义跳字段：每个字段先跳前导空白（空格/TAB），再跳非空白字节；
  结束第 N 个字段的空白分隔符保留在比较键中，因此 `a b` 与 `a  b` 在 `-f1` 下仍不同，
  而 `a b` 与 `  a b` 相同；随后应用 `-s` 与 `-w`，键比较可叠加 `-i`。
- 分组规则：默认输出每组第一行的原始内容；`-d` 只输出出现次数大于 1 的组，`-u` 只输出
  次数等于 1 的组，`-d -u` 同时给出时不输出任何内容；`-c` 在选中组的原始行前输出
  7 列右对齐计数加一个空格（与 GNU `%7lu ` 一致），不影响 `-d/-u` 的筛选。
- `-z/--zero-terminated` 将扫行与输出终止字节改为 `\0`；无终止符的最后一段仍输出一个
  终止字节，空输入不产生输出，空行本身作为正常分组参与比较。普通模式下无末尾换行的输入
  同样补齐换行输出。
- 文件参数：支持 `input`、`-` 标准输入、`input output` 输出文件（先校验输入再打开输出，
  `CREATE|TRUNC`，`FileSink` 写失败报 `uniq: write error`）；缺失文件报
  `uniq: <path>: no such file`，目录报 `is a directory`，多余操作数报
  `uniq: extra operand '<arg>'`；`-f/-s/-w` 非法数字报 `uniq: invalid number: <val>`
  rc=1；缺参数/未知短选项/未知长选项 rc=2 并打印 usage。

## 用例（`scripts/shell-exec-selftest.rs`，+90 行，5534 行，294914 B）

新增 `test_shell_posix_490` 共 45 组：基础去重、`-c` 计数、`-d`/`-u`/`-d -u`、
`-cd`/`-cu`、`-i`/`-ci`、`-f1/-f2`（普通/前导空白/多空白/两字段）、`-f1 -s1` 组合与
对齐相等、`-s1`、`-w3`/`-w0`/`-w3` 区分、`-f/-s/-w` 叠加、空输入/空行分组、无末尾换行、
文件输入、`-` 标准输入、`-- -`、输出文件、`-z` 字节/计数/无终止符末段、长选项 `=值`
与分离参数、非法数字、缺参数、未知短/长选项、缺失文件、目录、多余操作数。

## 证据

- 反向对照（保留新测试，移除 `mod.rs`/`cmds.rs` 的 `uniq` 注册）：`[SHELL-EXEC-TEST]
  2335 checks, 45 failures`，全部新用例均为 `uniq: command not found`（rc=127），日志
  `/tmp/sel490_before.out`。
- 修后：`[SHELL-EXEC-TEST] 2335 checks, 0 failures`（`/tmp/sel490.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan490.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`，本批新增代码无编译
  警告（`/tmp/nsh490_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，
  **180 PASS / 0 FAIL**（`/tmp/checkhost490.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 49`，上游 main
  无新提交（`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- GNU uniq 的 `-D`/`--all-repeated`/`--group` 扩展未实现；`-i` 仅做 ASCII 大小写折叠
  （nsh 无 locale）；输入与输出指向同一路径时不做特殊检测。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，无 EFI md5；
  提交无 GPG 签名。
- 待办清单 1)、2)、3)、5)、6) 本批未动。
