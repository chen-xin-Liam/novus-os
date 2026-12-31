# 第 640 批：`sort` 选项层与 `--debug` 对齐 GNU coreutils 8.32

日期：2026-12-27

## 上游同步

开工与提交前各执行一次 `git fetch upstream main`：`FETCH_HEAD` 仍为 `ba89a01`（与第 638 批合并的上游提交相同），`git rev-list --count HEAD..FETCH_HEAD` 为 0，无新提交，本轮无需 merge。

## 本批方向

承接第 639 批差分扫描，对 `sort` 做 GNU 8.32 `src/sort.c` 逐项对齐。差分矩阵（`/tmp/d640/test_opts.py`、`/tmp/d640/test_debug.py`，nsh MemFS 与 GNU 8.32 `LC_ALL=C` 同夹具目录，stdout+stderr+rc 逐字节比较）确认旧实现缺失或偏离的点集中在：

- 长选项不支持唯一前缀缩写与 getopt_long 诊断（歧义候选按 longopts 表序、无参带 `=` / 缺参 / 未知选项）；
- 缺 `--sort=WORD`、`--check=WORD`（含 argmatch 有效参数列表与 `-c/-C` 冲突）、`--parallel=N`、`--batch-size=NMERGE`、`--compress-program`、`--debug`、`--help`，`-S/--buffer-size` 尺寸后缀与溢出诊断缺失，`-y` 未兼容 Solaris 语义；
- 数值排序类全局/键内选项此前是「后者覆盖前者」，GNU 8.32 将多个数值/随机/字典/不可打印/月份/版本选项并存判为 `options '-xx' are incompatible`；
- `--debug` 完全缺失：文本排序提示行、不可用组合诊断、键警告（obsolete `+A -B`、零宽键、前导空白、数值跨字段、被忽略全局选项、`-r` 仅末级比较）以及逐键/整行下划线标注。

## 修改内容

### 1. `apps/src/shell/sort.rs`（2577→3472 行，MD5 `3712014d11c847ac88a818415f5a0231`）

1. **`--help` / `--version`**：`--help` 换为 GNU 8.32 原文（4147 字节，含 `--debug`、`--parallel`、`--compress-program` 等条目）；`--version` 保留 nsh 品牌串。
2. **长选项层**：按 GNU `long_options` 表序实现 31 个长选项（含隐藏别名与 `--check` 可选参数）。精确匹配优先、否则唯一前缀缩写；歧义时报 `option '--<原始串>' is ambiguous; possibilities: '--x' '--y' ...`（表序）；无参带 `=` 与缺参均报规范名；未知选项保留原始串；均附 `Try 'sort --help' for more information.`、rc=2。
3. **`--sort=WORD` / `--check=WORD` argmatch**：支持词表前缀匹配；非法/歧义时报 `invalid|ambiguous argument '<arg>' for '--sort'` 并列出全部有效词（`--check` 按 `'quiet', 'silent'` 分组打印）；空串判歧义；`--check` 无 `=` 取下一 argv 或默认 `diagnose-first`；`-c` 与 `-C` 共存报 `options '-cC' are incompatible`。
4. **尺寸/并发参数校验**：
   - `-S/--buffer-size`：十进制前导空白与 `+`、无后缀默认 ×1024、后缀 `b`、`%`、`k/K m/M g/G t/T P E Z/Y`（小写 `p/e/z/y` 无效），按 1024 指数校验溢出（`0Y` 合法、`1Y/1Z` too large），诊断使用 `invalid [-S] argument` / `invalid suffix in …` / `… too large`，长形式统一报 `--buffer-size`。
   - `--batch-size`：非法、非法后缀、<2 报 `minimum --batch-size argument is '2'`、超 `MAX_NMERGE=20477` 或溢出报 `too large` + `maximum --batch-size argument with current rlimit is 20477`；诊断沿用 GNU 原文（无 Try 行、rc=2）。
   - `--parallel`：非法/后缀/0/溢出（照 GNU 行为输出 `sort: memory exhausted`）诊断，合法值忽略。
   - `-T/--temporary-directory` 可重复接受忽略；`--compress-program` 不同值重复报 `multiple compress programs specified`、同值允许；`-o` 不同值重复报 `multiple output files specified`、同值允许。
5. **`-t` 与 `-y`**：`-t '\0'`（两字节反斜杠+0）表示 NUL 分隔符；不同值重复报 `sort: incompatible tabs`，同值允许；空/多字符诊断保留。`-y` 按 GNU Solaris 兼容逻辑：紧贴参数的 `-y0`/`-yc` 一律吞掉忽略；分离参数中纯数字（含空串）被吞掉，含非数字的独立词（如 `sort -y f1` 中的 `f1`）不作为 `-y` 参数而回退为普通操作数/选项；完全无后继参数才报缺参。
6. **排序选项互斥检查**：全局与键内 `n/g/h/M/R/V/d/i` 不再互相覆盖；按 GNU `check_ordering_compatibility` 统计 `numeric+general+human+month+(version|random|ignore)`，>1 时按 `key_to_opts` 顺序（`d f g h i M n R V`）拼出选项串报 `sort: options '-…' are incompatible`、rc=2、优先于 `--debug` 输出；键继承全局选项的既有规则（无局部排序选项且非局部 `-r` 才继承）保持不变，因此被键局部选项覆盖的全局冲突选项不报错（仅 `--debug` 时提示 ignored）。
7. **`--debug`**：
   - 与 `-c/-C/-o` 组合报 `options '-c|C|o --debug' are incompatible`（check 优先于 `-o`）；否则在读取输入前输出 `sort: text ordering performed using simple byte comparison`。
   - **键警告**（`debug_warnings`）：① `obsolescent key '+A -B' used; consider '-k S,E' instead`（仅整数旧式键）；② 零宽键 `key N has zero width and will be ignored`；③ 前导空白警告按 GNU 条件（`!zero_width && sep 未指定 && !line_offset && ((!skips && !implicit) || (!skips && sc>1) || (!skipe && ec!=0))`），新增 `KeySpec.b_start/b_end` 区分逗号前/后的局部 `b`；④ 数值类键 `key N is numeric and spans multiple fields`；⑤ 被键覆盖的全局选项按 `b d f g h i M n R V` 顺序（`-u/-s` 时含 `r`）输出单/复数 `option/options '-…' is/are ignored`；⑥ 剩余全局 `-r` 且无 `-u/-s` 时输出 `option '-r' only applies to last-resort comparison`。
   - **行标注**（`write_debug_line` / `debug_underline`）：每行先输出原文（TAB→`>`，行尾固定 `\n`），随后逐键按 GNU `begfield`/`limfield`（使用各自的 skipsblanks/skipeblanks）计算起止；无 `-k` 且无全局排序选项时只画整行；有全局排序选项时按合成整行键（`sword=SIZE_MAX`）先画键范围再画整行；有 `-k` 时逐键后（非 `-u/-s`）再画整行。键范围收紧规则：跳过前导空白（整行键带 `-b` 或数值/月份键）、`-M` 匹配 3 字母月份前缀、`-g` 取 `strtold` 前缀（inf/infinity/nan(nan)/十六进制浮点/十进制指数）、`-n/-h` 取可选 `-` + 数字 + 可选小数 + `-h` 的 `K/k/M/G/T/P/E/Z/Y` 单位字节；无匹配宽度输出 `^ no match for key`；下划线列宽按 GNU `debug_width`（TAB 计 1、其他控制字节计 0）。

### 2. `scripts/shell-exec-selftest.rs`（17224→17918 行，MD5 `37101a7944ec4a2d03e2d2ec7aa0c2c5`）

- 更新 26 条旧断言以匹配 GNU 8.32：`sort.help_usage` 首行改为 `Usage: sort [OPTION]... [FILE]...`；`sort.f0_help_line` 因 GNU 帮助两处出现 `files0-from=F` 改为 2；`sort.g_opt_conflict_*`、`sort.h_conflict_*`、`sort.v_conflict_*`、`sort.m_conflict_*`、`sort.r_conflict_*` 共 24 条从旧的「后选项覆盖前选项」输出改为 GNU 的 `options '-xx' are incompatible`（rc=2）。
- 新增 `test_shell_posix_640_sort_options_debug` 共 225 项检查（1 条夹具 + 221 条选项/`--debug` 差分用例 + 3 条 `--help` md5/字节数/末行校验），所有期望先用 nsh 探针与 GNU 8.32 在 `LC_ALL=C` 下逐字节核对一致后固化；main 中紧随 639 注册。

## 验证

- **nsh release 构建**：`cargo build --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on）；本批曾新引入 `debug_underline` 的 `whole` 未读警告，已改为 `matches!` 初始化消除。
- **探针差分**：`/tmp/d640/test_opts.py` 127/127 逐字节一致；`/tmp/d640/test_debug.py` 96/96 逐字节一致；`sort --help`（4147 字节）、`--help | head -1` 与 GNU 逐字节一致。
- **shell-exec**：9241→**9466 checks，0 failures**（`sort --help` 更新与新增 640 测试后全通过）。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9466/0）；另行运行 `scripts/check_memcalls.py` 13/13、`scripts/check_proccalls.py` 46/46。
- 本批无 UI 改动，无需 QEMU 截图。

## 已知边界

- `--version` 输出 `sort (Novus OS nsh) 1.0`，非 GNU 版权全文（有意保留）。
- 未复刻 GNU `quote()`/`quotef()` shell-escape 引号：多字符 `-t` 等诊断中的参数按原字节输出（如含反斜杠的 `-t '\t'` 两字符参数，GNU 显示 `'\\t'`，nsh 显示 `'\t'`）。
- `--batch-size` 上限使用固定常量 `20477`（当前宿主机 `ulimit -n` 为 20480，GNU 按 rlimit 动态计算得到 20477；nsh 未建模 rlimit）。
- `--parallel` 溢出按 GNU 可观察行为输出 `sort: memory exhausted`；`-S/-T/--parallel/--compress-program` 在 nsh 中接受并忽略（内存排序单线程实现）。
- 旧式 `+A.x -B.y` 带字符偏移 `x/y` 仍不支持（报 invalid field specification）；仅整数旧式键 `+A[-B]` 参与 obsolescent 警告。
- `--debug` 列宽按 C locale 单字节字符处理（TAB=1、控制字符=0），未做多字节 locale 宽度计算。
- 差分扫描中 grep 的 invalid-option usage 行/正则错误文案等差异未纳入本批。
