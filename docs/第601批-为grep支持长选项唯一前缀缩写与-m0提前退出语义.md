# 第 601 批：为 grep 支持长选项唯一前缀缩写、歧义诊断与 `-m0` 提前退出语义

日期：2026-12-24

## 动机

1. GNU `getopt_long` 允许长选项唯一前缀（如 `--recurs`＝`--recursive`、
   `--line-num`＝`--line-number`、`--binary-f=text`＝`--binary-files=text`），
   前缀匹配多个选项时报歧义并按声明顺序列出候选；同一语义的别名
   `--color/--colour` 在前缀 `--colo`/`--col` 下 GNU 视为无歧义。
   此前 nsh 只接受完整长选项，直接报 unrecognized。
2. 实测发现 `grep -m0` 有重要边界：GNU 在解析选项和模式来源后立即退出
   （rc1），不编译正则（`grep -m0 '['` 不报非法正则）、不打开文件
   （缺失文件也不报错），且 `-c -m0` 不输出 `0`；只有 `-L` 仍会列出存在的
   文件（缺失文件照常报错 rc2）。nsh 旧实现会输出 `0` 并对缺失文件报错。

## 修改

`apps/src/shell/search.rs`（2574 行，MD5 `61f7a43255a3e34d39d80b6056fa3064`）：

- 新增 `GREP_LONG_OPTS`（47 个长选项名，按 GNU 声明顺序排列），长选项解析
  先做精确匹配，再找唯一前缀；唯一前缀解析为规范名后继续走原有参数/等号校验。
- 别名前缀：当且仅当匹配数恰为 2 且为 `color`/`colour` 时取前者，不报歧义。
- 歧义诊断输出
  `grep: option 'FULL_ARG' is ambiguous; possibilities: '--A' '--B' ...`
  （使用用户输入完整参数，含 `=value`）+ usage，rc2；候选顺序与 GNU 实测
  一致（`--in`、`--ex`、`--no`、`--b` 已验证）。
- 未知长选项（包括带 `=` 的 `--foo=bar`）在等号校验前先报
  `grep: unrecognized option 'FULL_ARG'` + usage rc2，避免误报
  `doesn't allow an argument`。
- `-m0` 语义：在模式操作数校验/`-f` 加载完成后、正则编译与文件处理之前，
  若 `flags.max_count == Some(0) && !flags.files_without` 直接返回 1；
  `-L` 时保留正常文件循环以列出存在文件并保留缺失文件错误。
  `grep_count_suppressed` 增加 `max_count == Some(0)` 兜底，确保任何遗留
  计数路径不输出 `0`。

`scripts/shell-exec-selftest.rs`（11959 行，MD5 `76612dcf148e1acb771806e7b925e87e`）：
6748 → 6781 checks（+33）：`--recurs`、`--colo=always`、`--col=always`、
`--binary-f=text`、`--line-num`、`--exclude-d=sub` 递归排除；
`--in`/`--ex` 歧义候选顺序与 rc2、带值歧义 `--exclud=foo` 使用完整参数名；
未知 `--foo=bar` 诊断与 rc2、缩写无参选项带等号 `--recurs=1` 报规范名
`--recursive`；`-m0` 普通文件/缺失文件/`--max-count=0`/`-c`/非法正则/`-l`
空输出且 rc1，`-L` 列文件 rc1、`-L` 缺失文件报错 rc2、`-d read -c -m0`
目录不报错空输出 rc1、管道 stdin rc1。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-601.log`）。
- 新增差分 `/tmp/check601_grep_abbrev_m0.py`：47 组（21 组缩写/歧义/未知 +
  26 组 `-m0` 与长短选项组合）**31 组逐字节一致**，16 组差异均为已知类别
  （递归输出顺序 3 组、usage 文案 11 组、缺失文件诊断 2 组、极端 `--=x`
  候选表含 GNU 隐藏选项差异 1 组；`--=x` 候选列表缺
  `fixed-regexp/perl-regexp/unix-byte-offsets`），**47/47 退出码一致**。
- 回归差分：`check600_grep_binary_window.py` 25/26（余 1 递归顺序）、
  `check598_grep_binary.py` 196/198（已知文案）、`check597_grep_initial_tab.py`
  151/151、`check599_grep_dir_misc.py` 116/158 且 158/158 退出码一致。
- 全套宿主机验证：`shell-exec-selftest.sh` **6781 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-601.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-601.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 长选项候选表只含 nsh 已实现选项；GNU 隐藏/未实现的 `--fixed-regexp`、
  `--perl-regexp`、`--unix-byte-offsets` 不在其中，因此空前缀 `--=x` 的
  歧义列表比 GNU 少这几项。
- usage 仍为 nsh 既有小写格式，缺失文件诊断仍为 `cannot open file`，
  递归输出顺序仍按 nsh 目录顺序。
- 既有边界保持：二进制预扫描首 32 KiB（可 lseek 输入）、管道 4 KiB 分块、
  `-D` 仅校验兼容、`--help` 为 nsh 自有文本、模式文件 4096 字节/8 模式、
  include/exclude 32 条、exclude-dir 8 条、分组分隔符 256 字节、
  exclude-from 4096 字节、行缓冲 64 KiB、`-o` 带上下文忽略上下文。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
