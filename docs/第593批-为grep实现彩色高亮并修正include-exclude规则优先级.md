# 第 593 批：为 grep 实现 `--color` 彩色高亮并修正 include/exclude 规则优先级

日期：2026-12-24

## 动机

1. 第 589–592 批已补齐 grep 的正则、递归、上下文、`-f` 模式文件和文件名过滤，
   但 `--color=always/never/auto` 仍未实现，脚本与交互终端无法获得 GNU 默认高亮。
2. 第 592 批留下一个已知边界：`--include` 与 `--exclude` 按「include 并集后排除」
   处理，与 GNU 实际规则不一致。GNU 把两类选项记录为**一条有序规则表**：未命中任何
   规则时默认取首条规则的反面，命中多条规则时最后一条命中的规则生效。典型例子：
   `--exclude='*.txt' --include='*.txt'` 在 GNU 中所有文件都会命中（默认包含，txt
   最后命中 include），而旧实现会全部排除。

## 修改

`apps/src/shell/search.rs`（1836 行，MD5 `bb231ce0c536cb22d229a2434ac8484e`）：

- `GrepFlags` 新增 `color: u8`（0 never / 1 always / 2 auto）；解析长选项
  `--color`、`--colour`，支持 `=WHEN`（`always/yes/force`、`never/no/none`、
  `auto/tty/if-tty`），省略 `=WHEN` 时按 auto；非法 WHEN 输出
  `grep: invalid argument '<v>' for '--color'` rc2。
- 新增 GNU 默认 GREP_COLORS 调色板常量与输出辅助：匹配文本
  `\x1b[01;31m\x1b[K…\x1b[m\x1b[K`、文件名/`-l`/`-L` 名 `\x1b[35m`、行号
  `\x1b[32m`、分隔符 `:`/`-` 与上下文分组 `--` `\x1b[36m`，每段均以
  `\x1b[m\x1b[K` 复位；`emit_grep_prefix` 统一生成 label+行号+分隔符组合前缀，
  `emit_highlight_line` 按最左最长、非空匹配逐段着色（零宽匹配跳过不吞字节），
  `emit_span` 用于 `-o` 只给匹配片段着色，`-c` 的 label+冒号着色而计数不着色。
- `ctx_emit` 新增 `pats` 参数：匹配行、上下文行、`-v` 下的上下文行均按原始模式
  高亮命中的文本，前缀按 `:`/`-` 分节着色，分组 `--` 用分隔符色。
- `grep_one_file` 与 stdin 分支的 `-l/-L/-c -H` 输出改用彩色文件名/标签辅助；
  `-q/-c` 计数、`--color=never`、非 tty 的 `--color=auto` 保持无转义。
- `apps/src/shell/mod.rs` `Sink` 增加 `fn is_tty(&self) -> bool { false }`；
  `apps/src/bin/nsh.rs` 的 `TermSink` 覆盖为 true，`--color=auto` 据此在交互终端
  启用、在管道/Capture/FileSink/串口日志中禁用。
- 文件名规则从两个独立数组改为有序 `filter_globs`/`filter_include`（最多 32 条），
  `grep_file_included` 实现首条规则取反默认值 + 最后命中规则生效；`--include`、
  `--exclude` 按命令行顺序入表，`--exclude-dir` 独立保留最多 8 条；超过 32 条报
  `grep: too many file name patterns` rc2。

`scripts/shell-exec-selftest.rs`（11585 行，MD5 `5a11685e5f9a890227dd941f6d5778c3`）：
6526 → 6550 checks（+24）：颜色 17 条（always/colour/never/auto、`-n`/`-H`/`-H -n`、
`-i`、`-v`、`-o`、`-o -n -H`、`-c -H`、`-l`、`-L`、`-A1` 上下文、`-v -A1` 上下文高亮、
`-A0` 分组分隔色）；规则顺序 7 条（exclude→include、include→exclude、星号通配、
exclude 先于 include 改变默认包含、include 先于 exclude 改变默认排除及对应 rc）。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-593.log`）。
- 新增定向差分 `/tmp/check593_grep_color_rules.py`：56 组中 55 组与 GNU 8.32
  逐字节一致（含 ANSI 转义、退出码），余 1 组仅为已知的 `grep -r` 目录遍历顺序差异。
  覆盖颜色 39 组（基础/长选项/上下文/递归/stdin/`-l/-L/-c/-o/-v/-i/-w/-x/-E/-F`）与
  include/exclude 顺序矩阵 17 组。
- 额外颜色随机差分 `/tmp/fuzz593_color.py`：140 组中 139 组逐字节一致；余 1 组为
  GNU 3.7 在 `-o` 同时带上下文选项时跨不连续匹配额外输出 `--` 的边界（本实现按
  `-o` 忽略上下文且不输出该分隔，既有行为不变）。
- 回归差分：`fuzz589_grep` 280/0；`check589_grep2` 56/57（余非法 ERE 文案）；
  `check590_grep_r` 19/26（余递归顺序/缺失文件文案）；`check591_grepctx` 51/53
  （余递归顺序）；`fuzz591_ctx` 210/0、`fuzz591_ctx2` 500/0；`check592_grep_f`
  57/60（余 3 组缺失文件文案）；`fuzz585_cut` 400/0、`fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6550 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-593.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-593.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 仅实现 GNU 默认 GREP_COLORS 配色，不支持读取 `GREP_COLORS` 环境变量自定义；
  非法 `--color=...` 参数本实现报诊断 rc2（GNU grep 3.7 该路径会打印用法 rc0）。
- `-o` 与 `-A/-B/-C` 组合时，GNU 3.7 会在部分跨不连续匹配处输出 `--`，本实现保持
  「`-o` 忽略上下文且不补分隔」；普通 `--color` 路径与 GNU 一致。
- include/exclude 有序规则上限 32 条、exclude-dir 8 条、模式数 8 个、模式文件
  4096 字节；矛盾规则顺序现在按 GNU 首条默认/末条命中语义。
- grep 缺失文件诊断仍用 nsh `cannot open file` 文案；递归遍历仍按 nsh 目录顺序；
  `--color` 的 auto 在 TermSink 交互终端启用，串口日志/管道/捕获不启用。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
