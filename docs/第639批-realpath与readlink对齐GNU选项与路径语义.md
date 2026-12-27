# 第 639 批：`realpath` / `readlink` 对齐 GNU coreutils 8.32（存在性模式、ENOTDIR/ENOENT、相对路径选项与长选项诊断）

日期：2026-12-27

## 上游同步

开工执行 `git fetch upstream main`，`upstream/main` 仍为 `ba89a01`（与第 638 批合并的上游提交相同），无新提交，本轮无需 merge。

## 本批方向

用差分矩阵（`/tmp/d639/sweep_a.py`，`wc/head/tail/tee/basename/dirname/realpath/readlink/expr/echo` 97 项，nsh MemFS 与 GNU coreutils 8.32 同目录树、`LC_ALL=C`，stdout+stderr+rc 逐字节）扫描 617–638 批未覆盖的基础路径/文本命令。6 项差异中除 dash/环境/引号差异外，**真实缺陷集中在 `realpath` 与 `readlink`**：

- `realpath -s` 被旧实现误当成 `-q`（静默），GNU 中它是 `--strip`（不展开符号链接），不静默；
- 缺 `-L`/`-P`、`--relative-base`、`--help`、`--version`，长选项不支持唯一前缀缩写与 `=` 传参；
- 长选项错误诊断不完整：无歧义候选列表、无 `option '--x' doesn't allow an argument` / `requires an argument`、无 `Try 'realpath --help' for more information.`；
- 存在性判定不合 gnulib `canonicalize_filename_mode`：缺失的中间组件（如 `a/../b` 中 `a` 不存在）应报 `No such file or directory`，nsh 宽松通过；穿越非目录（`f/..`、`d/g/`、`d/g/.`、`d/g/..`，`d/g` 为普通文件）应报 `Not a directory`，nsh 报 ENOENT 或直接成功；
- `readlink` 缺 `--help`/`--version` 与长选项前缀；非规范模式下 `-v` 对不存在路径恒报 `Invalid argument`（应区分 ENOENT/ENOTDIR）；多操作数带 `-n` 时应打印 `readlink: ignoring --no-newline with multiple arguments` 并忽略 `-n`。

以 GNU 8.32 `src/realpath.c`、`src/readlink.c` 与 gnulib `lib/canonicalize.c` 为参考，重写两个命令的参数解析与路径规范化，并把两者的 `--help` 换成 GNU 原文（1111 / 1418 字节）。

## 修改内容

### 1. `apps/src/shell/cmds.rs`（13585 行，MD5 `2433887cd47a55c4d984668a500eb3f3`）

替换原 `abs_path`/`cmd_realpath`/`cmd_readlink` 区段（约 7468–8141 行），新增：

1. **路径规范化 `rp_canon(shell, arg, mode, dst)`**（对齐 `canonicalize_filename_mode`，无符号链接文件系统）：
   - `mode`：0=默认（除末组件外都必须存在）、1=`-e`（全部必须存在）、2=`-m`（全可不存在，按文本归一化、忽略尾部斜杠且不做 stat）。
   - 原始路径组装：绝对路径直接用；相对路径拼 `cwd`；`~/`/`~` 展开 `HOME`（与 nsh 其他路径命令一致）。按 `/` 拆组件逐段处理 `.`、`..` 与普通名。
   - 每段进入前（非 `-m`）检查当前路径存在且为目录，否则 ENOENT / ENOTDIR；入栈后 stat：存在、还有后续组件且非目录 → `ENOTDIR`；不存在且（还有后续组件 或 `mode==1`）→ `ENOENT`（默认模式末组件缺失允许）；带尾部斜杠且非 `-m` 时要求最终为目录（`f/`、`d/g/` → `Not a directory`）。
   - `rp_errmsg`/`rp_error` 统一输出 `<prog>: <arg>: No such file or directory|Not a directory`，受 `-q` 控制。
2. **`rp_components` / `rp_relative` / `rp_prefix`**：gnulib relpath 语义的相对路径计算（相等为 `.`，祖先前缀补 `..`）；`rp_prefix` 按完整组件边界判断前缀（避免 `/a/bc` 误判为 `/a/b` 子路径）。
3. **`rp_parse_long`**：GNU `getopt_long` 风格长选项解析——精确匹配优先，其次唯一前缀缩写，同 id 别名不算歧义；歧义报错 `option '--<arg>' is ambiguous; possibilities: '--x' '--y' ...`（按 GNU longopts 表序）；无参选项带 `=` 报 `option '--<规范名>' doesn't allow an argument`；缺参报 `option '--<名>' requires an argument`；未知报 `unrecognized option '<arg>'`；均附 `Try '<prog> --help' for more information.` 并返回 1。
4. **`cmd_realpath`**（短选项 `eLmPqsz`，长选项顺序 `canonicalize-existing/canonicalize-missing/relative-to/relative-base/quiet/strip/no-symlinks/zero/logical/physical/help/version`）：
   - `-e`/`-m` 后者覆盖前者；`-s`/`--strip`/`--no-symlinks` 与 `-L`/`-P`/`--logical`/`--physical` 为解析兼容空操作（不再误置静默）。
   - `--relative-base` 单独给出时同时充当 `--relative-to`；两者都给出时，若 base 不是 to 的组件前缀则整体退化为输出绝对路径；`--relative-to`/`--relative-base` 的规范化失败或 `-e` 下非目录直接报错返回 1（不受 `-q` 影响）。
   - 每个操作数规范化后，满足 `have_to && (!have_base || base 是 abs 前缀)` 时输出相对路径，否则绝对路径；`-z` 以 NUL 结尾；`--help` 输出 GNU 原文（1111 字节），`--version` 输出 `realpath (Novus OS nsh) 1.0`。
5. **`cmd_readlink`**（短选项 `efmnqsvz`，长选项顺序 `canonicalize/canonicalize-existing/canonicalize-missing/no-newline/quiet/silent/verbose/zero/help/version`）：
   - 规范模式（`-f`/`-e`/`-m`，后者覆盖前者）：成功输出路径（`-n` 不加换行，`-z` 用 NUL），失败在 `-v` 时按 ENOENT/ENOTDIR 报错。
   - 非规范模式：路径存在（含非目录穿越等非法形态）→ 返回 1，`-v` 报 `Invalid argument`；不存在 → `-v` 报 `No such file or directory` / `Not a directory`。
   - `-q`/`-s` 设 quiet 并清除 verbose，`-v` 反之；多个操作数且带 `-n` 时打印 `readlink: ignoring --no-newline with multiple arguments` 并关闭 `-n`；`--help` 输出 GNU 原文（1418 字节），`--version` 输出 `readlink (Novus OS nsh) 1.0`。

### 2. `scripts/shell-exec-selftest.rs`（16595 → 17224 行，MD5 `ed73fa1395e7fb43a599b59ab1ad1df8`）

新增 `test_shell_posix_639_realpath_readlink_options`，共 **205** 项（1 项夹具 `rp639.mk` + 204 条期望：realpath 115、readlink 89，其中 4 条为 `--version`），在 main 中紧随 638 批次之后注册：

- `realpath` 113 条（另 2 条 `--version`）：默认/`-e`/`-m` 存在性组合、`d/sub/..`、`d/../d`、`f/..`、`d/g/`、`d/g/.`、`d/g/..`、绝对与相对路径、`.`/`..`、`//` 折叠、`-q`/`-z`/`-s`/`-L`/`-P`、`--relative-to`/`--relative-base` 单给与组合（含 base 非前缀退化、`-e` 下相对目录校验、`-m` 组合）、长选项唯一前缀（`--s`/`--st`/`--strip`/`--no`/`--q`/`--qu`/`--z`/`--l`/`--p`/`--can` 等）、歧义与带值/缺参/未知诊断、`--help` 全文、`--version`（nsh 品牌串）。
- `readlink` 87 条（另 2 条 `--version`）：`-f`/`-e`/`-m` 各形态与缺失/穿越、`-f -v` 区分 ENOENT/ENOTDIR、`-q`/`-v` 覆盖顺序、`-n`/`-z`/`-nz`、多操作数 `-n` 警告、长选项 `--canon`/`--c` 歧义、`--quiet=x` 诊断、`--s`/`--si` 唯一前缀、`--canonicalize=1`、`--help` 全文、`--version`（nsh 品牌串）。

全部期望值由 nsh 探针生成，并与 `/usr/bin/realpath`、`/usr/bin/readlink`（GNU coreutils 8.32，`LC_ALL=C`，同一 `/tmp/t9` 目录树）逐用例差分确认。

## 验证

- GNU 差分矩阵：`/tmp/d639/rp2.py` 共 **202** 项（realpath 114 + readlink 88），其中 **199** 项 stdout+stderr+rc 与 GNU 8.32 逐字节一致；3 项差异均为有意/已知边界（两条 `--version` 品牌串、一条空参数诊断引号）。
- **release 构建**：`cargo build --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` `dot`/`ifs_len`，`parse.rs` `in_word`/`item_len`/`on`）；本批新引入的 `rn` 未读 warning 已消除。
- **shell-exec**：`9241 checks, 0 failures`（9036 → +205），既有 `rp612.*` / `rl612.*` 全部保持通过。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，报告 `ok=true`，**181/181 PASS**（含 shell-exec、shell-scan 196/0、check_memcalls 13/13、check_proccalls 46/46、drivers/reference 用例）。
- 本批无 UI 改动，未重跑 QEMU 截图。

## 已知边界（如实说明）

1. **GNU `quotef()` shell-escape 引号未复刻**：诊断里的参数原样输出，含特殊字符或空串时不加引号（如 GNU `realpath --relative-to= d` 报 `realpath: '': No such file or directory`，nsh 报 `realpath: : No such file or directory`）；普通文件名（无特殊字符）两边一致。本批已把该差异作为已知边界保留，未引入引号转义。
2. **`~` 展开**：nsh 内置的 `realpath`/`readlink` 直接展开 `~`/`~/...` 为 `HOME`（沿用本仓其他路径命令与旧版 realpath 行为）；GNU 程序本身不展开，由调用方 shell 展开。
3. **`-L`/`-P`/`-s`/`--logical`/`--physical`/`--strip`**：NovusFS 无符号链接，这些选项按 GNU 接受但解析结果与物理路径相同；`-s` 不静默、仍做存在性检查。
4. **`--version`**：按本仓既有约定输出 nsh 品牌串 `realpath (Novus OS nsh) 1.0` / `readlink (Novus OS nsh) 1.0`，非 GNU 版本与版权全文。
5. **无符号链接**：非规范模式 `readlink` 对任何存在的非链接路径返回 1 并（`-v`）报 `Invalid argument`，与 Linux 对上普通文件的行为一致；符号链接解析能力待 NovusFS 支持链接后另行实现。
