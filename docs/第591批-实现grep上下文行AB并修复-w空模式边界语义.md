# 第 591 批：实现 grep 上下文行 -A/-B/-C 并修复 -w 空模式边界语义

日期：2026-12-24

## 动机

1. 第 590 批补齐 grep 递归后，常用脚本里的 `grep -A/-B/-C N pattern file` 仍会被
   当成未知选项拒绝；上下文行还需要成组分隔符 `--`、匹配行/上下文行不同的前缀分隔符
   （`:` 与 `-`）、`-m` 命中上限后的尾随上下文、以及跨文件分组分隔等 GNU 语义。
2. 随机差分中发现既有 bug：`grep -w ''` 空模式应匹配位于非单词字符/行首行尾边界的
   零宽位置（例如空行、只含非单词字符的行），原实现直接返回不匹配。
3. 显式 `-A0/-B0/-C0` 在 GNU 中仍会启用分组模式，对不连续的命中组输出 `--` 分隔符，
   不能简单以 `before > 0 || after > 0` 判断是否启用上下文路径。

## 修改

`apps/src/shell/search.rs`（1420 行，MD5 `53b8957af8c312dc3bf6884ccb63f9af`）：

- `GrepFlags` 新增 `before`、`after`、`context_set`；解析 `-A/-B/-C NUM`（附着或
  下一参数）、长选项 `--after-context`、`--before-context`、`--context`（`=N` 或下一参数）
  以及旧式数字简写 `-NUM`；非法长度输出 `grep: <arg>: invalid context length argument` 并
  返回 2。
- 新增静态上下文环形存储 `GREP_CTX`（64 KiB 缓冲、最多 64 行前文）。`ctx_push` 保存前文
  行并淘汰最旧行，`ctx_flush_before` 在命中时补齐前文，`ctx_emit` 统一输出前缀：
  匹配行用 `:`，上下文行用 `-`（带文件名时 `file:line:text` 与 `file-line-text`），并在
  不连续组之间或跨文件输出 `--` 分隔行。
- 上下文模式在 `context_set` 为真且非 `-o`/`-q/-c/-l/-L` 时启用；支持 `-v`、`-i`、
  `-n`、`-H`、无末尾换行、递归目录。`-m` 达到上限后继续输出剩余 `-A` 行并停止；
  `-o` 与 GNU 一样忽略上下文选项。
- 修复 `find_lit` 空模式 + `-w`：从 `from` 起到行尾寻找满足 `boundary_ok(line,p,p)` 的
  零宽位置。

`scripts/shell-exec-selftest.rs`（11475 行，MD5 `57776293bfaf8fbf2b8eaa228263e32b`）：
6480 → 6501 checks（+21）：上下文 19 条（-A/-B/-C、-n/-H、长选项、`-NUM`、选项后置、
非法长度、多组 `--`、显式 0 分组、`-m` 尾随上下文、`-o` 忽略、无末尾换行），
`-w` 空模式 2 条。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-591.log`）。
- 上下文定向差分 `/tmp/check591_grepctx.py`：53 组中 51 组逐字节一致；余 2 组为
  `grep -r -C1/-A1` 的目录遍历顺序差异（GNU ext4 hash 顺序 vs nsh 创建顺序，输出内容
  集合相同）。
- 上下文随机差分 `/tmp/fuzz591_ctx.py`：210 组 0 差异；`/tmp/fuzz591_ctx2.py`：500 组
  0 差异（随机行、空行、无末尾换行、-A/-B/-C 0..4、-n/-H/-v/-i/-w/-x/-m/-E/-F 等）。
- 回归差分：`/tmp/fuzz589_grep.py` 280 组 0 差异；`/tmp/check589_grep2.py` 57 组 56 组
  一致（余 1 为非法 ERE 诊断文案）；`/tmp/check590_grep_r.py` 26 组 19 组一致（余为遍历
  顺序或缺失文件文案）；`/tmp/fuzz585_cut.py` 400 组 0 差异；`/tmp/fuzz586_misc.py`
  780 组 0 差异。
- `shell-exec-selftest.sh`：6501 checks，0 failures（日志
  `/home/user/.novus-tools/shell-exec-591.log`）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `make check-host`：180 PASS / 0 FAIL。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。

## 边界

- 前文缓冲上限 64 行且总数据 64 KiB；单行超过 64 KiB 或前文总字节超限时按淘汰最旧行
  处理，极端长行下的前文上下文可能少于请求行数。
- grep 递归遍历顺序仍按 nsh 目录创建顺序，与 GNU 底层文件系统顺序不同；`--include/
  --exclude`、`-A/-B/-C` 之外的高级选项、`--color`、`-P` 尚未实现；缺失文件诊断仍为
  nsh 文案。
- 既有 `sed --debug`、`head/tail -f`、`xargs -P >1` 仍未实现。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows junction/QEMU
  工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
