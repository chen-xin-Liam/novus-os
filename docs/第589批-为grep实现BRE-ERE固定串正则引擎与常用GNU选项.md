# 第 589 批：为 grep 实现 BRE/ERE/固定串正则引擎与常用 GNU 选项

日期：2026-12-24

## 动机

对 `grep` 做 GNU coreutils 8.32 差分（`/tmp/fuzz589_grep.py` 280 组）时发现，
原实现只支持 `-i/-n/-c/-v/-q/-l`，并且只能做字面子串匹配，201/280 组与 GNU
不一致：`-E`、`-F`、`-w`、`-x`、`-o`、`-e`、`-m`、`-h/-H`、`-L`、`-s`
以及正则元字符（`.`、`*`、`^`、`$`、`[0-9]`、`\<...\>`、分组等）都无效或
被当成普通选项/字面量，无法承担脚本里常见的 `grep -E 'foo|bar'`、
`grep -w`、`grep -o` 等用法。

## 修改

`apps/src/shell/search.rs`（985 行，MD5 `f4fbe43056e3cf749449ebac8c961`）：

- 重写 grep 引擎：删除旧的流式 KMP 字面子串匹配及辅助函数，统一走按行
  缓冲（64 KiB）的 fd/内存输入路径，复用 sed 的 `compile_re`/`re_match_at`
  实现 BRE（默认）、ERE（`-E`/`--extended-regexp`）、固定串（`-F`、
  `--fixed-strings`）三种模式，支持 `-G`/`--basic-regexp`、`-i` 忽略大小写。
- 选项补齐：`-w/--word-regexp`、`-x/--line-regexp`、`-o/--only-matching`、
  `-h/--no-filename`、`-H/--with-filename`、`-L/--files-without-match`、
  `-s/--no-messages`、`-m N/--max-count`、`-e PATTERN/--regexp`（最多 8 个
  pattern），以及 `--ignore-case`、`--invert-match`、`--count`、
  `--line-number`、`--quiet/--silent`、`--files-with-matches` 等长选项与
  `=` 形式。
- 支持 GNU 选项与操作数混排（如 `grep beta f -n`、`grep beta f --count`）：
  解析阶段把非选项收集到 `operands[MAX_ARGS]`，遇到 `--` 后全部视为操作数，
  所有选项解析完再决定首个操作数是 pattern 还是文件。
- 退出码对齐 GNU：`-L` 只影响输出文件名，不反转退出状态（有选中行返回 0、
  无选中行返回 1），`-q` 依据是否选中过行短路；`-v -c ''` 的 0 计数输出
  与 GNU 8.32 一致地省略。
- 非法正则统一报错 rc=2，固定串模式不做正则编译。

`scripts/shell-exec-selftest.rs`（11407 行，MD5 `4216a51343a021e2e53d758d4c18db0a`）：
6435 → 6458 checks（+23）：覆盖 ERE/BRE 分支、固定串与正则点号、
`-w/-x/-o/-no`、多 `-e`、长选项及 `=` 形式、`-h/-H`、`-L` 输出与退出码、
`-m1`、选项后置、`-v -c ''`、非法 ERE 返回 2。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-589.log`）。
- grep 随机差分：`/tmp/fuzz589_grep.py` 280 组（覆盖 BRE/ERE/固定串、
  `-i/-n/-c/-v/-q/-l/-L/-E/-F/-w/-x/-o/-e/-m`、多文件、空 pattern、
  非法正则等），所有输出与退出码与 GNU 8.32 一致：280 组 0 DIFF。
- grep 定向边界差分：`/tmp/check589_grep2.py` 57 组中 56 组完全一致；
  唯一差异为 `grep -E '('` 的错误文案（GNU `Unmatched ( or \(`，nsh
  `Invalid regular expression`），两者 rc 均为 2、均不输出匹配行。
- 附带回归差分：sort 260 组 0 差异；sed 280 组仅余 9 组“无脚本文件”
  诊断文案差异；rev/fold 340 组仅无效 UTF-8 夹具差异。
- `shell-exec-selftest.sh`：6458 checks，0 failures（日志
  `/home/user/.novus-tools/shell-exec-589.log`）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `make check-host`：180 PASS / 0 FAIL。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。

## 边界

- 非法 BRE/ERE 的正则错误文案未按 GNU 具体原因（如 `Unmatched (`）
  细分，统一输出 `grep: Invalid regular expression` 并返回 2。
- grep 递归（`-r/-R`）、`--color`、`-A/-B/-C` 上下文、`-P` PCRE 等尚未实现；
  行缓冲上限 64 KiB，超长行按块处理而非完整行。
- `sed --debug`、`head/tail -f`、`xargs -P >1` 仍未实现。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows
  junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
