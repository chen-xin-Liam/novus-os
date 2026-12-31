# 第 494 批：nsh 新增 `tee` 内建

## 问题

nsh 可以把输出重定向到单个文件（`>` / `>>`）或接入单条管道（`|`），但无法同时写入 stdout 和多个文件：`cmd | tee log`、`cmd | tee a b` 直接报 `tee: command not found`（退出码 127）。本批新增 `tee` 内建，补齐分流输出能力。

## 实现

- 新增 `apps/src/shell/tee.rs`（223 行、6642 B），并在 `mod.rs` 注册 `mod tee`、`cmds.rs` 引入 `cmd_tee`，注册 `("tee", cmd_tee)`。
- 数据路径：从标准输入按 4096 字节（`fs::IO_MAX`，单次文件写入上限）分块读取，每块先写当前 Sink（stdout/管道），再依次用 `fs::write_all` 写入所有已打开的文件，处理短写并继续后续块，不丢尾部；无文件操作数时仅回显到 stdout。
- 选项：`-a/--append` 追加（默认 `O_TRUNC` 清空重写）；`-i/--ignore-interrupts`、`-p` 接受为兼容选项（nsh 不投递信号，写错误统一按 warn-and-continue 处理）；`--output-error[=MODE]` 接受 GNU 拼写（`=` 后的 MODE 被接受但不改变 warn-and-continue 行为）；支持短选项簇（如 `-ai`）、`--` 与夹在操作数之间的选项；操作数 `-` 按普通文件名处理，与 GNU tee 一致。
- 文件打开：所有操作数在读取前统一解析相对路径并按 `O_WRONLY|O_CREAT|O_TRUNC`（或 `O_APPEND`）打开；目录操作数报 `is a directory`，无法打开报 `cannot open`；单个操作数失败只停用该文件，其余文件与 stdout 仍收到完整数据，最终返回 1。
- 写入失败：为该文件打印 `tee: <absolute path>: write error` 并关闭停用，不重复报错，继续写入其他输出，最终返回 1。
- 选项错误：未知短/长选项、布尔长选项带 `=参数` 返回 2，并打印用法行。

## 验证

- 新增 `scripts/shell-exec-selftest.rs::test_shell_posix_494`，共 29 组用例，覆盖仅 stdout、单/多文件、空输入截断、`-a/--append`、`-i/-p/--ignore-interrupts/--output-error=warn`、短选项簇、操作数后的选项、8893 字节多块输入（验证 stdout、文件大小与末行）、`--` 与 `-` 文件、目录/缺父目录/多错误操作数、其余文件仍写入以及选项错误。
- 反向对照（保留测试、去掉 `("tee", cmd_tee)` 注册）：`2535 checks, 29 failures`，失败均为 `tee: command not found`（rc=127）（`/tmp/sel494_before.out`）。
- 修后全套 `shell-exec`：`2535 checks, 0 failures`（`/tmp/sel494.out`）；`shell-scan`：`196 checks, 0 failures`（`/tmp/scan494.out`）。
- nsh release 构建：`BUILD_RC=0`，`tee.rs` 无新增警告（`/tmp/nsh494_build.log`）。
- 全套宿主机用例：`MK_RC=0`，`180 PASS / 0 FAIL`（`/tmp/checkhost494.log`）。
- 上游 `upstream/main...HEAD` 为 `0 53`，`upstream/main` 无新提交。

## 已知边界

- 最多 `MAX_ARGS`（40）个输出操作数；nsh 无信号机制，`-i` 与 `--output-error` 的退出模式仅兼容接受，不会改变写错误策略。
- 写错误只会发生在文件输出路径；Sink 接口不回报 stdout/管道写失败。
- 本批无 UI 改动、未做 QEMU 截图；云主机未产出 EFI/ISO，提交无 GPG 签名。
