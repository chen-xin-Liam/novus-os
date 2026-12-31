# 第 492 批：nsh 新增 `seq` 与 `fold` 内建

## 问题

nsh 没有 `seq` 与 `fold` 内建，常见命令直接报 `seq: command not found` / `fold: command not found`（rc=127）。缺少 `seq` 时脚本无法生成数字序列（循环、编号、批量测试）；缺少 `fold` 时无法把长行按指定列宽折行。

## 改动

- 新增 `apps/src/shell/seq.rs`（437 行、12162 B），`mod.rs` 注册 `mod seq;`，`cmds.rs` 引入 `cmd_seq` 并在 `BUILTINS` 注册 `("seq", cmd_seq)`。
- 新增 `apps/src/shell/fold.rs`（409 行、12553 B），`mod.rs` 注册 `mod fold;`，`cmds.rs` 引入 `cmd_fold` 并在 `BUILTINS` 注册 `("fold", cmd_fold)`。

### `seq`

- 支持 GNU 操作数形式：`seq LAST`、`seq FIRST LAST`、`seq FIRST INCREMENT LAST`。
- 选项：`-s/--separator SEP`（支持紧贴、分离与 `--separator=SEP`）、`-w/--equal-width`，支持短选项簇与 `--`；以 `-` 开头的数字操作数（如 `seq -2 -1`、`seq -1 1`）按操作数处理，不需要额外转义。
- 数字以十进制精确定标 `i128` 解析（最多 18 位小数），支持正负号、小数点、`e/E` 指数与前导零；不经过二进制浮点，`seq 0.1 0.1 0.3` 精确输出 `0.1 0.2 0.3`。
- 输出精度遵循 GNU：取 FIRST 与 INCREMENT 的最大小数位（`seq 1 0.5 2` → `1.0 1.5 2.0`，`seq 1 2 3.0` → `1 3`）；`-w` 按 FIRST/LAST 格式化宽度左侧补零，负数符号在零填充之前保留（`seq -w -2 1` → `-2 -1 00 01`）。
- 默认换行分隔；最后一项后输出换行，零项序列不输出任何字节。
- 错误：零增量、非法数字、缺失/多余操作数返回 1；非法选项、缺少选项参数返回 2；循环累加溢出时报错而不是回绕。

### `fold`

- 选项：`-b/--bytes`（按原始字节计宽）、`-s/--spaces`（在最后一个可容纳的空格/制表符后折行）、`-w/--width N`（默认 80，支持紧贴 `-w4`、分离 `-w 4`、`--width=4`），支持短选项簇（如 `-sw3`）与 `--`。
- 流式处理，不缓存整行：每个输出段最多保留当前行宽；列模式按 GNU 规则计算制表符（前进到下一个 8 列制表位）、退格（回退一列）与回车（列归零）；`-b` 对所有字节一律计 1 列。
- 保留输入原有换行（空行输出空行）；输入无末尾换行时，最后一个未折行段也保持无换行；折行时才插入换行。
- 支持多文件顺序拼接与 `-` 标准输入；缺失文件、目录报诊断并继续处理后续文件，最终返回 1。
- 宽度非法（0、非数字、超过单段缓冲 16384）返回 1；未知选项或缺少选项参数返回 2。

## 用例与证据

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_492`，共 62 组（`seq` 32 组、`fold` 30 组，+99 行，文件 5704 行、305882 B）。

- 反向对照（仅加入新测试、未注册两个命令）：`2449 checks, 62 failures`，失败均为 `seq/fold: command not found`（rc=127）或由此导致的输出/状态不符，日志 `/tmp/sel492_before.out`。
- 注册并实现后：`2449 checks, 0 failures`（`/tmp/sel492.out`）。
- shell-scan：`196 checks, 0 failures`（`/tmp/scan492.out`）。
- nsh release（`x86_64-unknown-none`）：`BUILD_RC=0`；日志 `/tmp/nsh492_build.log` 中 5 条警告均为既有代码，`seq.rs` / `fold.rs` 无新增警告。
- 全套宿主机用例：`make check-host MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost492.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` 为 `0 51`，**上游 main 无新提交**（`upstream/main` = `4fb1634079477109fba520e3d1046f7efa186d86`）。

## 已知边界

- `seq` 未实现 `-f/--format`（GNU 的 printf 风格浮点格式化）；`i128` 定标上限为 18 位小数，超出范围按非法数字报错。
- `fold` 的单段缓冲上限为 16384 字节/列，超过时会明确报 `invalid number of columns`，不会静默按其他宽度折行。
- 本批只改 nsh 用户态，无 UI 改动、未做 QEMU 截图；云主机未产出完整 EFI/ISO，提交无 GPG 签名。