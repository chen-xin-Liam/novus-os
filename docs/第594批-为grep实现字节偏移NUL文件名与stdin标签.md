# 第 594 批：为 grep 实现 `-b` 字节偏移、`-Z/--null` 文件名 NUL 与 `--label`

日期：2026-12-24

## 动机

1. 继续补齐 GNU grep 常用输出控制选项：`-b/--byte-offset`（脚本/编辑器取证常用，
   输出文件行首或 `-o` 匹配片段的绝对字节偏移）、`-Z/--null`（打印文件名后用 NUL
   代替 `:`/换行，便于 `xargs -0` 等消费）以及 `--label=LABEL`（stdin 作为输入时
   替换 `(standard input)` 显示名）。
2. 三者会与上一批的彩色前缀/上下文/计数/列表输出交叉，需要统一进入前缀与文件名
   输出辅助函数，保证颜色转义、上下文分隔符与 NUL 终止符组合正确。

## 修改

`apps/src/shell/search.rs`（1888 行，MD5 `b5ca021b068bced737448a3db9dbf1dd`）：

- `GrepFlags` 新增 `byte_offset`、`null_after_name`；解析长选项 `--byte-offset`、
  `--null`、`--label`（`=` 或下一参数形式）与短选项 `-b`、`-Z`。缺少 `--label`
  参数输出 `grep: option '--label' requires an argument` 与 usage 并 rc2；多次
  `--label` 以最后一次为准。
- 字节偏移跟踪：`CtxEntry` 新增 `byte_off: u64`；`grep_line` / `grep_bytes` /
  `grep_finish_eof` / `ctx_push` / `ctx_emit` 传递当前行起始偏移，`grep_fd` 与
  `grep_mem` 维护 `line_off` 并在换行时累加 `line_len + 1`；支持跨 4 KiB 读块
  的长行、无末尾换行文件与 `-m` 提前结束。`-b -o` 偏移为 `line_off + 匹配起点`。
- 统一前缀输出 `emit_grep_prefix`：字段顺序与 GNU 一致为「文件名 → 行号 → 字节
  偏移 → 文本」，`-Z` 仅把文件名后的终止符从 `:`/`-` 改为 NUL（上下文行仍保留
  自身 `-` 前缀字段）；行号与字节偏移在 `--color=always` 下均用绿色，分隔符青色；
  `-b` 对 `-c/-l/-L` 无影响，`-o` 对每段匹配输出匹配起点偏移。
- `emit_listed_name` / `emit_count_label` 增加 `null_term`：`-l/-L` 文件名后输出
  NUL 而非换行，`-c -H` 文件名后输出 NUL 而非冒号；stdin 分支统一使用
  `stdin_label` 默认 `(standard input)`，`--label` 覆盖后用于 `-H` 前缀、`-l/-L`
  文件名与 `-c -H` 标签；无 `-H` 的单 stdin 匹配行仍不显示前缀。
- `emit_span`、`emit_full_line`、`ctx_emit` 增加字节偏移参数并接入新前缀逻辑。

`scripts/shell-exec-selftest.rs`（11622 行，MD5 `ddcdd51557aae2f40b2ea18401d9ab25`）：
6550 → 6569 checks（+19）：`-b` 行首/`-b -n -H` 字段顺序/`-b -o` 匹配偏移/上下文
偏移/`-b -c` 忽略/彩色 `-b` 前缀/跨 4096 字节读块偏移 7 条；`-Z/--null` 的
`-l`、`-H -n`、上下文、`-c -H`、彩色 `-Z` 5 条；`--label` 的 stdin `-H -n`、
`-l`、`-L` 与 rc、`-Z -l`、无 `-H` 普通输出、`-c -H` 6 条；另将原 `grep.badopt`
从已实现的 `-Z` 改为真正未知选项 `-Y`。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-594.log`）。
- 新增差分 `/tmp/check594_grep_boff_null_label.py`：156 组（56 组定向 + 100 组随机
  组合）中 155 组与 GNU 8.32 逐字节一致（含 ANSI 转义/NUL/退出码），唯一差异是
  `grep --label foo` 缺少模式时 nsh 只打印 usage、GNU 打印 Usage+Try（均 rc=2，属
  既有 usage 文案差异）；递归 `-rn -b --color=always` 排序后输出与退出码一致。
- 回归差分：`fuzz589_grep` 280/0；`check589_grep2` 56/57（余非法 ERE 文案）；
  `check590_grep_r` 19/26；`check591_grepctx` 51/53；`fuzz591_ctx` 210/0、
  `fuzz591_ctx2` 500/0；`check592_grep_f` 57/60；`check593_grep_color_rules`
  55/56；`fuzz593_color` 139/140（余 GNU 3.7 `-o`+上下文分隔边界）；
  `fuzz585_cut` 400/0、`fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6569 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-594.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-594.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- `grep --label` 缺参数或缺少模式时 usage 文案与 GNU 的 `Usage: ... Try 'grep --help'`
  不同（退出码一致）；`grep -b` 的行长仍受 64 KiB 行缓冲上限约束；`-Z` 不改变
  `-o` 无文件名前缀时的输出。
- 既有边界保持：模式文件 4096 字节/8 模式、include/exclude 规则 32 条、
  exclude-dir 8 条、默认 GREP_COLORS 不支持环境变量、`-o`+上下文不带 GNU 3.7 的
  额外 `--`、递归遍历按 nsh 目录顺序、缺失文件诊断 `cannot open file`。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
