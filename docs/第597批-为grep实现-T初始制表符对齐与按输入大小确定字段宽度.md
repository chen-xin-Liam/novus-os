# 第 597 批：为 grep 实现 `-T/--initial-tab` 初始制表符对齐与按输入大小确定字段宽度

日期：2026-12-24

## 动机

1. GNU grep 的 `-T/--initial-tab` 让行号/字节偏移按输入大小位数右对齐，并以
   制表符把正文推到统一制表位，常用于多文件或大文件输出对齐。继续补齐
   grep 输出格式选项。
2. 需要复现 GNU 的宽度规则：每个文件独立按该文件字节数的十进制位数确定宽度
   （空/极小文件 1 位），标准输入为普通重定向文件时按文件大小，为管道或未知
   大小时固定 20 位（u64 最大十进制位数）。

## 修改

`apps/src/shell/search.rs`（2210 行，MD5 `0a026136109ed882c6b277e25f1412f0`）：

- `GrepFlags` 新增 `initial_tab: bool`；解析短选项 `-T` 与长选项
  `--initial-tab`。
- 新增静态字段宽度 `GREP_FIELD_WIDTH`（`WidthCell`）与
  `grep_field_width_reset` / `digits_u64` / `grep_field_width_set_for_size` /
  `grep_field_width` / `emit_num_padded`；`cmd_grep` 开头重置为 1。
- `emit_grep_prefix`：在 `-T` 下，行号与字节偏移用空格右对齐到当前字段宽度，
  补位空格包含在绿色数字颜色段内；所有前缀字段处理完后，只要存在任一前缀
  （文件名/行号/字节偏移）就追加一个 `\t`；无前缀时正文前不加制表符；
  `-Z` 文件名 NUL、上下文 `-` 分隔符、`-o` 均沿用同一前缀逻辑。
- 宽度设置：`grep_one_file` 在打开后 `fs::fstat(fd)` 取文件字节数并换算位数；
  标准输入分支仅在 `stdin.is_regular_file()`（真正 `< file` 重定向）时用
  `fstat` 大小，管道/内存输入固定 20 位，避免把管道当普通文件取到错误小宽度。

`scripts/shell-exec-selftest.rs`（11769 行，MD5 `d86ff15b6a0fb4f5fdb1c2e0ed101bcd`）：
6624 → 6641 checks（+17）：`-T -n`、`--initial-tab`、`-n -H`、`-b`、
`-n -b -H`、仅文件名 `-H`、无前缀、`-o -n -H`、三位宽度文件、宽度+字节偏移、
带长首行的上下文对齐、`-Z` 组合、彩色下补位空格在绿色段内、`-c -H`、`-l`、
管道 stdin 20 位宽度、`--label` 管道宽度。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-597.log`）。
- 新增差分 `/tmp/check597_grep_initial_tab.py`：151 组（51 组定向 + 100 组随机
  选项/文件/上下文组合）**151/151** 与 GNU 8.32 逐字节一致（含彩色转义、NUL、
  退格宽度、stdin/重定向/管道、递归与 exclude-from 组合）。
- 回归差分：`fuzz589_grep` 280/0；`check589_grep2` 56/57；`check590_grep_r`
  19/26；`check591_grepctx` 51/53；`fuzz591_ctx` 210/0、`fuzz591_ctx2` 500/0；
  `check592_grep_f` 57/60；`check593_grep_color_rules` 55/56；`fuzz593_color`
  139/140；`check594_grep_boff_null_label` 155/156；`check595_grep_gsep_exfrom`
  172/178；`check596_grep_null_data` 168/170；`fuzz585_cut` 400/0、
  `fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6641 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-597.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-597.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- `-T` 宽度仅按输入字节数位数（与 GNU 实测一致）；超过 64 KiB 的长行仍受行缓冲
  上限约束；管道 stdin 固定 20 位。
- 既有边界保持：模式文件 4096 字节/8 模式、include/exclude 合计 32 条规则、
  exclude-dir 8 条、分组分隔符 256 字节、exclude-from 4096 字节、缺失文件诊断
  文案与 GNU 不同、`-o` 带上下文忽略上下文、递归遍历按 nsh 目录顺序。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
