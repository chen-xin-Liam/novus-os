# 第 488 批：nsh 新增 `cut` 内建

## 问题

nsh 有 `wc`/`head`/`tail`/`grep` 等文本工具，但没有 `cut`：常见的
`cmd | cut -d: -f2`、`cut -c1-10 file` 直接得到 `cut: command not found`（rc=127），
脚本无法按分隔符取列或按字节/字符位置截取。

## 改法

新增 `apps/src/shell/cut.rs`（554 行，16253 B），`apps/src/shell/mod.rs` 注册 `mod cut;`，
`apps/src/shell/cmds.rs` 引入 `cmd_cut` 并在 `BUILTINS` 注册 `("cut", cmd_cut)`。

- 支持三种选择模式：`-f LIST` 按字段、`-b LIST` 按字节、`-c LIST` 按字符位置；
  `-c` 与 `-b` 均按字节位置处理，与 GNU cut 8.32 在该环境的行为一致。
- `-d DELIM` 指定单字节字段分隔符（默认 TAB），支持 `-d:` 紧贴与 `-d :` 分离；
  `-s` 抑制不含分隔符的行，`-s` 也可与 `-f` 组合在选项簇里（如 `-sf2`）。
- LIST 支持 `N`、`N-M`、`N-`、`-M` 与逗号组合；解析后按起点排序并合并重叠/相邻区间，
  输出始终按输入位置顺序且不重复，兼容 GNU `cut -f3,1` 输出字段 1 再字段 2 的行为。
  位置从 1 开始；0、递减区间、空区间、超过 32 段区间都报错。
- `-b/-c` 流式按行输出，`-f` 按字段输出；字段模式下，行内有分隔符时按选中字段输出并用
  输入分隔符连接，行内无分隔符时未加 `-s` 原样输出整行、加 `-s` 整行（含换行）丢弃；
  尾分隔符产生的空字段可被选中（`printf 'a:\n' | cut -d: -f2` 输出空行），
  连续分隔符的空字段与多字段输出保持一致（`a::b` 全选原样输出）。
- 描述符输入不设固定行缓冲：`cut_fd` 先扫描到换行取得行长及是否含分隔符，再回退同一
  偏移重放该行，然后跳到换行后，因此任意长度行都不会被 4 KiB 缓冲截断；内存管道输入
  `cut_mem` 直接切片逐行处理。无末尾换行的输入补齐换行输出，空输入不产生输出，空行输出
  换行。
- 文件参数支持多文件、`-` 标准输入；目录报 `is a directory`，缺失文件报 `no such file`。
- 错误与 usage：未知选项 rc=2 并打印
  `usage: cut -b LIST | -c LIST | -f LIST [-d DELIM] [-s] [file...]`；
  缺 LIST、`-d` 用非 `-f`、`-s` 用非 `-f`、多字符分隔符、重复 LIST 类型 rc=1 并给出原因。

## 用例（`scripts/shell-exec-selftest.rs`，+34 行，285356 B）

新增 `test_shell_posix_488` 共 23 组：文件 `-f2`、字段组合 `-f1,3`、逆序 `-f3,1`、
`-f2-`、`-f-2`、默认 TAB 分隔、无分隔符原样输出、`-s` 抑制、末尾空字段、连续空字段
`a::b`、`-b1,3-4`、`-c2-3`、无末尾换行、`-` 标准输入、选项簇 `-sf2 -d:`、空行 `-c1`、
缺失文件、目录、未知选项 usage、缺 LIST usage、递减区间、位置 0、多字符分隔符。

## 证据

- 反向对照（保留新测试，换回修前 `mod.rs`/`cmds.rs`，未注册 `cut`）：
  `[SHELL-EXEC-TEST] 2258 checks, 23 failures`，每项均为 `cut: command not found`（rc=127），
  日志 `/tmp/sel488_before.out`。
- 修后：`[SHELL-EXEC-TEST] 2258 checks, 0 failures`（`/tmp/sel488.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan488.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`（`/tmp/nsh488_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，
  **180 PASS / 0 FAIL**（`/tmp/checkhost488.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 47`，上游 main
  无新提交（`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- GNU `cut` 的 `--complement`、`--output-delimiter`、`-n` 等扩展选项未实现，本批按
  POSIX 常用集合 `-b/-c/-f/-d/-s` 实现；多字节分隔符不支持（GNU 也要求单字符）。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，无 EFI md5。
- 待办清单 1)、2)、3)、5)、6) 本批未动。
