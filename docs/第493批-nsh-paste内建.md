# 第 493 批：nsh 新增 `paste` 内建

## 问题

nsh 已有 `cut`、`uniq`、`tr`、`seq`、`fold` 等文本工具，但没有 `paste`，常见的并排合并与单文件串接命令直接报 `paste: command not found`（退出码 127）。本批新增 `paste` 内建并补齐选项、转义分隔符、NUL 记录模式与串行模式。

## 实现

- 新增 `apps/src/shell/paste.rs`（646 行、18908 B），并在 `mod.rs` 注册 `mod paste`、`cmds.rs` 引入 `cmd_paste`，注册 `("paste", cmd_paste)`。
- 并行模式（默认）：每次从每个输入读取一条记录，按顺序输出字段并以分隔符列表轮转连接；输入长度不齐时以空字段补齐到最长输入，尾部缺失字段仍输出相应分隔符；所有输入均结束的行不输出。记录内容分块流式传输，单行长度不受内部固定行缓冲限制。
- 串行模式 `-s/--serial`：把每个文件的全部记录用分隔符连接为一行，每个文件输出一条记录（空文件也输出一个记录终止字节）；分隔符列表在每个文件内从头轮转。
- 分隔符 `-d LIST` / `--delimiters LIST` / `--delimiters=LIST`：默认 TAB；支持轮转列表、紧贴/分离参数、短选项簇（如 `-sd:`）、选项出现在操作数之后与 `--`；支持 `\n`、`\t`、`\\`、`\0`（空分隔符）、`\b`、`\f`、`\r`、`\v` 及反斜杠转义任意其他字节；空列表（`-d ''`）不输出分隔符；末尾未转义反斜杠报错并返回 1，与 GNU paste 一致。
- NUL 模式 `-z/--zero-terminated`：输入记录分隔符与输出记录终止符均改为 NUL。
- 输入源：无文件时读取标准输入；`-` 表示标准输入，可重复出现，每次消耗后续记录；支持多文件与标准输入混排；并行模式先校验并打开全部操作数，缺失文件/目录时输出诊断并返回 1，且不产生半张表；串行模式跳过坏文件、继续后续文件并最终返回 1。
- 错误与诊断：未知短/长选项、缺少选项参数、布尔长选项带参数返回 2；缺失文件、目录、非法分隔符列表返回 1；诊断格式与现有 nsh 内建一致。

## 验证

- 新增 `scripts/shell-exec-selftest.rs::test_shell_posix_493`，共 55 组用例，覆盖并行/串行、重复 `-`、空文件/空行、无末尾换行、512 列长行、`-d` 全部转义、空分隔符、NUL 模式、短选项簇、`--`、操作数后的选项、缺失文件/目录、非法选项与尾反斜杠。
- 反向对照（保留测试、去掉 `("paste", cmd_paste)` 注册）：`2505 checks, 55 failures`，失败输出为 `paste: command not found`（rc=127）（`/tmp/sel493_before.out`）。
- 修后全套 `shell-exec`：`2505 checks, 0 failures`（`/tmp/sel493.out`）；`shell-scan`：`196 checks, 0 failures`（`/tmp/scan493.out`）。
- nsh release 构建：`BUILD_RC=0`，`paste.rs` 无新增警告（`/tmp/nsh493_build.log`）。
- 全套宿主机用例：`MK_RC=0`，`180 PASS / 0 FAIL`（`/tmp/checkhost493.log`）。
- 上游 `upstream/main...HEAD` 为 `0 52`，`upstream/main` 无新提交。

## 已知边界

- 仅单字节分隔符与单字节/空分隔条目；分隔符列表上限 256 项。
- 并行模式只支持最多 `MAX_ARGS`（40）个操作数。
- 输入读取错误因 `Stdin` 当前接口不区分错误与 EOF，串行/并行均按 EOF 处理；常规文件 `fs::read` 负返回可报 `paste: read error`。
- 本批无 UI 改动、未做 QEMU 截图；云主机未产出 EFI/ISO，提交无 GPG 签名。
