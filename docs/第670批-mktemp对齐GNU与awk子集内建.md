# 第 670 批：mktemp 对齐 GNU 8.32 与 compact awk 子集内建

日期：2026-12-29
分支：`fix/nightly-bugfixes`
基线：`800742d599b4443142dba09a5586a6be8d7e3f44`（第 669 批）
上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`（本轮开工与收尾 fetch 均 0 新提交）

## 修复的真实缺陷（mktemp，`apps/src/shell/cmds.rs`）

1. `--help` 缺失：原实现报 `unrecognized option '--help'`；现补齐 GNU coreutils 8.32 `argv0=mktemp` 逐字节 1632 字节帮助（MD5 `a4c2b8658adb4aeada80adc130c087e8`）并立即退出 0。
2. `--version` 缺失：现输出 nsh 品牌串 `mktemp (Novus OS nsh) 1.0`（GNU 对照仅品牌差异）。
3. 长选项无唯一前缀缩写：`--he/--v/--di/--dry/--q/--suf/--tm` 等原本 unrecognized；现按 GNU longopts 表支持唯一前缀，精确匹配优先。
4. 歧义诊断缺失：`--d` 与 `--=x` 原报 unrecognized；现按 GNU 顺序列出 `'--directory' '--quiet' '--dry-run' '--suffix' '--tmpdir' '--help' '--version'` 对应候选并保留原始参数体。
5. `--suffix` 缺参原仅报 requires an argument 缺 `Try 'mktemp --help' for more information.`；现补齐 Try 页脚。
6. `-p` 缺参原缺 Try 页脚；现补齐。
7. 额外 TEMPLATE（too many templates）原缺 Try 页脚；现补齐。
8. 无参长选项带值原报 unrecognized：`--directory=1`、`--dry-run=1`、`--quiet=1`、`--help=1`、`--version=1` 现按规范名报 `option '--xxx' doesn't allow an argument` 并附 Try 页脚。
9. `--suffix` 值含 `/` 原被接受；现报 `mktemp: invalid suffix '...', contains directory separator` 返回 1。
10. 显式 `--suffix` 且 TEMPLATE 不以 `X` 结尾原未校验（会当作后缀拼接）；现报 `with --suffix, template '...' must end in X` 返回 1，校验顺序与 GNU 一致（先模板结尾再后缀斜杠）。
11. `--tmpdir` / `-p` 搭配绝对 TEMPLATE 原未拒绝并错误拼成 `/tmp//tmp/...`；现报 `invalid template, '...'; with --tmpdir, it may not be absolute` 返回 1；`-p` 现在真正置入 tmpdir 模式（本轮自测捕获）。
12. `-t` 搭配含目录分隔符 TEMPLATE 原未拒绝；现报 `invalid template, '...', contains directory separator` 返回 1。
13. 原接受 GNU 8.32 已不存在的 `--treat-template-relative-to-tmpdir` 隐藏选项；现按 unrecognized 拒绝（`--treat` 同）。
14. `-q` 原误抑制 `too few X's in template` 模板诊断；现与 GNU 一致仅在 file/dir 创建失败时静默，模板错误始终输出。
15. `--tmpdir`/`-p` 下带斜杠 TEMPLATE 原被截成 basename；现按 GNU 相对 DIR 完整拼成 `DIR/sub/XXXXXX`（目录不存在时按创建失败诊断）。
16. 创建失败原对任何 errno 盲重试 128 次且失败信息无原因；现仅对 `SVC_EEXIST` 冲突重试，其他错误（如 ENOENT）首次即停，并输出 `failed to create file|directory via template '...': <errno 文本>`（新建 `mkdir_code` 路径）。

### mktemp 验证

- `scripts/shell-exec-selftest.rs` 第 670 批新增 42 条 mktemp 断言（帮助 MD5/字节数/首尾行、版本、前缀、歧义与带值诊断、缺参、后缀/绝对路径/`-t` 模板校验、移除伪选项、quiet 语义、`--tmpdir=`/`--tm`/`$TMPDIR`/`--`/`--dry` 长度、缺失目录诊断与 rc）。
- GNU coreutils 8.32 LC_ALL=C 差分 54 项确定性用例全部逐字节一致（另 10 项因主机 `/u670` 无 root 写权限仅环境差异，不计入）；`--version` 为预期 nsh 品牌串。
- 原有 `mk612.*` mktemp 用例全部保持通过。

## 按开发手册新增功能：compact `awk` 子集内建

按 `templates/shell-command/README.md` 约定采用 `pub(super) fn cmd_awk(shell, cmd, stdin, out) -> i32` 签名，新增 `apps/src/shell/awk.rs`（967 行，MD5 `75ef249f80c98bd16655da6b2246dde4`）并在 `apps/src/shell/cmds.rs` 注册 `("awk", cmd_awk)`、`apps/src/shell/mod.rs` 加 `mod awk;`、`apps/src/shell/help.rs` 新增 `awk` 主题；自动进入 `which`/`type`/管道/重定向/命令替换/短路运算符。

已落地能力（无堆静态 arena，固定上限）：

- 规则：`BEGIN { ... }`、`END { ... }`、`/regex/ { ... }`（正则复用 `sed::compile_grep_re`/`re_is_match`，最多 4 个正则）、任意比较/算术表达式模式、无动作规则默认 `print $0`；最多 16 条规则。
- 语句：`print`（无参打印 `$0`、逗号分隔参数、相邻表达式拼接如 `print NR ":" $0`）、变量 `=`/`+=` 赋值、`next`、`;`/换行分隔、`#` 注释。
- 表达式：整数、`"字符串"`（解码 `\n \t \r \\ \"`）、`$0`..`$127` 字段、`$N`/`$(expr)`、变量、`NF/NR/FNR`、`OFS/ORS/FS`、`+ - * / %`、比较 `== != < <= > >=`、`!`、括号、一元正负。
- 选项与输入：`-F sep`（含 `\t` 转义）、`-v var=value`（数字/字符串、可重复、支持紧贴 `-vx=5`）、`--help`、`--version`、`--`；文件列表或 stdin/`-`、无末尾换行的最后一行、`FNR` 每文件重置、多文件 `NR` 累计；缺失文件诊断并返回 2。
- 资源上限：程序 4096 字节、记录行 16384 字节、字段 128、变量 16、单值 64 字节；超限给出显式诊断。

明确边界：不支持函数/数组/`printf`/`if`/`while`/`getline`/`FILENAME`/字段赋值/正则匹配运算符 `~`/表达式内正则字面量，仅支持整数数值运算、单字节字段分隔符；`--help`/`--version` 立即生效；`--version` 为 nsh 品牌串。

### awk 验证

- 新增 61 条 awk 自测断言：帮助 MD5/大小/主题/which/type、无参与选项错误、BEGIN/END、字段/NF/`$0`/越界/动态字段、`-F` 冒号/制表符/空格、`FS` 赋值、`NR`/`FNR`、正则与表达式过滤、多规则、`next`、`OFS`/`ORS`、拼接、`-v` 数值/字符串/紧贴/多值、赋值/分号/注释、文件与多文件、stdin `-`、无末尾换行、空行、程序语法/正则错误、管道链与重定向。
- GNU awk 5.1.0 差分（并入上述 54 项稳定用例，其余为 mktemp 22 项与其后 awk 32 项）全部逐字节一致（无随机/品牌项）。

## 工程验证

- 探针重建：`rebuild_probe.sh` exit=0，并与 HEAD 同步。
- release 构建：`cargo build --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：12730 → 12833 checks，0 failures（新增 103 条断言）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：见下方收尾记录（PATH 带 `/home/user/local/usr/bin` 与 `.cargo/bin`，`HOSTCC=/home/user/.novus-tools/ccwrapbin/cc`）。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/awk.rs`（新增） | 967 | `75ef249f80c98bd16655da6b2246dde4` |
| `apps/src/shell/cmds.rs` | 14519 | `5814a84e797b9a84782c662aa0c3d84b` |
| `apps/src/shell/help.rs` | 74 | `ed645c9f2f3ce80c4d6f04502a81f6de` |
| `apps/src/shell/mod.rs` | 2013 | `62c21615b6359f7a6b06265abe2aff48` |
| `scripts/shell-exec-selftest.rs` | 23089 | `9f3aab948f1d70e8fbc64c74621fc4db` |
| `ROADMAP.md` | 433 | `003ac1c945ca6d439780992d3925cecd` |
| `docs/系统能力完成度总表.md` | 1140 | `1e416cd742b2affe46c595c79e5cf62b`（第 670 批行 hash `3E07D5286927A5E28C0A5DE9A464A58C`） |

- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass（含 shell-exec 12833 checks、shell-scan 196 checks、shell-path、python-unittest 等）。
