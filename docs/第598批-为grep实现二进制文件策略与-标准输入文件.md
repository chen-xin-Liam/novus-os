# 第 598 批：为 grep 实现二进制文件策略（默认提示/`-a`/`-I`/`--binary-files`）与 `-` 作为标准输入文件

日期：2026-12-24

## 动机

1. 此前 nsh 的 grep 对含 NUL 字节的二进制文件仍按文本输出原始字节，既会把
   终端写花，也与 GNU grep 的行为不一致。GNU 默认识别到 NUL 后按「二进制文件」
   处理：不打印匹配行，只输出 `grep: 文件: binary file matches` 摘要，同时
   `-c` 仍正常计数、`-l/-L/-q/-s` 各自生效。
2. GNU 还提供 `-a/--text`、`-I/--binary-files=without-match`、
   `--binary-files=binary|text|without-match` 与无操作别名 `-U/--binary`，
   需要让 grep 的策略可切换。
3. 顺带发现 `grep PATTERN -` 把 `-` 当作普通文件名而报 `cannot open file`，
   GNU 约定 `-` 表示标准输入（可与其它文件混用、受 `--label/-H/-l/-c` 影响），
   一并补上。

## 修改

`apps/src/shell/search.rs`（2344 行，MD5 `3bd2e2c414aa8cfe6ab4bd108af90e57`）：

- `GrepFlags` 新增 `binary_files: u8`（0 默认 binary 摘要、1 文本、2 跳过/视为
  无匹配），默认 0；解析 `-a`、`-I`、`--text`、`--binary`、`--binary-files=TYPE`
  （`=` 与空格两种形式；`binary`/`text`/`without-match`，其他值报
  `grep: unknown binary-files type` rc2，缺参数报诊断+usage rc2，
  `--binary=...` 报不接受参数+usage rc2），后出现的选项覆盖先出现者；`-U` 为
  无操作别名。`-z/--null-data` 下不做二进制检测（NUL 是记录分隔符，与 GNU 一致）。
- 新增静态 `GREP_BINARY_MODE`（`BinaryCell`）与 `grep_binary_reset` /
  `grep_binary_mode` / `grep_binary_set` / `grep_binary_check`：每个输入先重置；
  读块/内存数据中出现 NUL 时，默认策略记为 1、`-I` 直接以 `(false, 0)` 返回。
- 默认二进制摘要语义：与 GNU 实测一致，NUL 与换行都作为记录分隔符参与匹配和
  计数（因此 `-v` 的 `-c` 计数也与 GNU 相同）；`grep_line` 在模式 1 下只更新
  `count/any`、不输出行/上下文/高亮。`grep_one_file` 与 stdin 分支在命中、
  非 `-q/-c/-l/-L/-s/-z` 时向 stdout 输出
  `grep: LABEL: binary file matches\n`（无彩色、无 NUL，`--label` 生效）。
- `-a` 保持原有文本语义（NUL 原样输出）；`-I` 下 `-c` 输出 0、`-L` 列出文件、
  `-l` 不列出、与文本文件混查互不影响。
- 提取 `grep_stdin_run` 复用无文件 / `-` 的标准输入处理（含 `-T` 字段宽度、
  内存/真实 stdin、`--label` 与二进制摘要）；文件循环中遇到 `-` 时按标准输入
  执行，标签使用 `stdin_label`（`(standard input)` 或 `--label`），支持与普通
  文件混用及 `-l/-L/-c/-H/-I`，`-q` 命中提前返回 0。

`scripts/shell-exec-selftest.rs`（11815 行，MD5 `a1f2e946e9bbb73c504f605195b951cb`）：
6641 → 6673 checks（+32）：默认二进制摘要/`-H`/`-s` 与 rc/`-c`/`-v -c` 两种模式/
`-l`/`-L`/与文本混查；`-a` 与 `--binary-files=text` 的原始 NUL 输出和
`-a -H -n`；`-I` 与 `--binary-files=without-match` 的无输出 rc1、`-c`、`-L`、
与文本混查；`-z -I` 忽略检测；选项先后覆盖；非法类型、缺参数诊断与 rc；
`-` 单独 stdin 摘要、`--label`、与普通文件混查的摘要/`-c`/`-l`/`-I -L`。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-598.log`）。
- 新增差分 `/tmp/check598_grep_binary.py`：198 组（98 组定向 + 100 组随机
  `-a/-I/-U/-n/-H/-b/-Z/-o/-v/-i/-c/-l/-L/-m1/-s/-q` × 二进制/文本/多文件组合）
  **196/198** 与 GNU 8.32 逐字节一致，余 2 组均为既有的缺参数 usage 文案差异
  （`Usage: ... Try 'grep --help'` vs `usage: ...`，退出码同为 2）；
  `-` 作为标准输入文件的 8 组差异已全部转为通过。
- 回归差分：`check597_grep_initial_tab.py` 151/151、`check598_grep_binary.py`
  196/198（同上 2 组文案）；更早差分脚本保持既有基线。
- 全套宿主机验证：`shell-exec-selftest.sh` **6673 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-598.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-598.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 二进制检测按 4 KiB 读块进行：若 NUL 出现在首个读块之后且更早的行已经输出，
  已输出的行不会撤回（GNU 通常按 32 KiB 缓冲整体检测）；本轮测试文件均在首块内。
- 默认二进制模式下 NUL/换行均为记录分隔符属 GNU 实测行为；`-o` 带上下文等既有
  边界不变。
- 既有边界保持：模式文件 4096 字节/8 模式、include/exclude 合计 32 条规则、
  exclude-dir 8 条、分组分隔符 256 字节、exclude-from 4096 字节、行缓冲 64 KiB、
  缺失文件诊断文案与 GNU 不同、递归遍历按 nsh 目录顺序。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
