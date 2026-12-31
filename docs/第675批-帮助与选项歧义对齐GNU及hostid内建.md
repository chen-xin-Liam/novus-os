# 第 675 批：帮助与长选项歧义对齐 GNU 及 hostid 内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **17 个独立缺陷**，并按手册新增 **`hostid` 主机标识内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- 参照本机 GNU coreutils 8.32（`LC_ALL=C`），对 `sum`、`cksum`、`nl`、`cut`、`comm`、`wc`、`pr`、`head`、`tail` 逐一扫描 `--help`/`--he`/`--hel`/`--h`/`--version`/`--v`/`--ver`/`--vers`/`--=`/`--=x`/`--help=1`/`--version=1`/`--bogus`/`-Q`/`--`/`-` 等选项组合，并对比真实输出与退出码。
- 按开发手册新增 `apps/src/shell/hostid.rs`（185 行，无堆静态实现），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("hostid", cmd_hostid)`，`apps/src/shell/mod.rs` 加 `mod hostid;`，`apps/src/shell/help.rs` 增加 `hostid` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 17 个真实缺陷

### sum / cksum 帮助页脚（GNU coreutils 8.32 对齐，2 项）

1. **sum `--help` 缺少 GNU 翻译报告行**：补齐 `Report any translation bugs to <https://translationproject.org/team/>`；argv0 归一化后 `--help` 从 549 字节变为 GNU 一致的 **619 字节**（MD5 `b46f972076d9cb59d078cef37a69f34c`），`--help`/`--he`/`--h` 全部同步生效。
2. **cksum `--help` 缺少 GNU 翻译报告行**：同样补齐该行，`--help` 从 390 字节变为 GNU 一致的 **460 字节**（MD5 `414ed86546b6b79bc4f412eec245a39e`），并同步更新 662/663 批旧断言中锁定截断帮助的 MD5/字节数。

### nl / cut / comm 空前缀歧义（3 项）

3. **nl `--=`/`--=x` 被报为 unrecognized option**：`NL_LONG` 的前缀匹配错误地跳过空候选名，导致空前缀零匹配；现改为对空前缀匹配整表并按 GNU 13 项顺序列出 `--header-numbering` … `--version`，保留完整原 token 与 Try 页脚，返回 1。
4. **cut `--=`/`--=x` 被报为 unrecognized option**：`cut_long_resolve` 同样以 `!name.is_empty()` 排除了空前缀；移除后按 GNU 10 项顺序列出 `--bytes` … `--version`，行为与诊断逐字节对齐。
5. **comm `--=`/`--=x` 被报为 unrecognized option**：`resolve_long` 原先只返回 `Option`，把“多候选”和“零候选”合并；改为返回 `(Option<usize>, usize)`，空前缀按 GNU 7 项顺序列出 `--check-order` … `--version` 并保留原 token，同时保留精确匹配优先。

### wc 帮助与歧义诊断（3 项）

6. **wc `--help` 严重截断**：原帮助仅 617 字节，缺 `or: wc --files0-from=F`、完整单词定义、文件说明、选项说明与 GNU 页脚；补齐为 GNU 完整 **1267 字节**（MD5 `a5ecff773a1827ca0c7f8bf3c851284c`）。
7. **wc `--=`/`--=x` 歧义消息丢失原参数**：原实现用 `puts("wc: option '--"); putb(name)` 重组参数，空前缀时把 `--=x` 显示成 `'--'`；改为直接输出原始 argv token，得到 GNU 的 `wc: option '--=x' is ambiguous` 与 `'--='`。
8. **wc 歧义候选顺序与 GNU 不符**：`WC_LONG_OPTS` 中 `max-line-length` 排在 `files0-from` 之前；按 GNU 表调整为 `bytes, chars, lines, words, files0-from, max-line-length, help, version`，歧义候选顺序随之对齐。

### pr 长选项前缀与歧义（3 项）

9. **pr 唯一前缀缩写缺失**：原解析只识别完整拼写，`--hel`、`--vers`、`--hea` 等被报 unrecognized；新增 `PR_LONG_OPTS` 26 项 GNU 顺序表与 `resolve_pr_long`，支持唯一前缀且精确优先，`--hel` 输出帮助、`--vers` 输出版本、`--hea` 按规范名报 `option '--header' requires an argument`。
10. **pr 歧义前缀未列出候选**：`--h`/`--he` 等原报 unrecognized；现按 GNU 顺序输出 `pr: option '--he' is ambiguous; possibilities: '--header' '--help'`，保留完整原 token 并附 Try 页脚。
11. **pr `--=`/`--=x` 歧义未识别**：空前缀现按 GNU 全表 26 项顺序列出 `--pages`、`--columns` … `--version` 并附 Try 页脚；同时把 `long_opt` 改为接收规范选项名与已解析的 `=值`，避免二次解析原始 token 造成前缀选项漏派发。

### head 帮助、歧义与隐藏选项（3 项）

12. **head `--help` 严重截断**：原帮助 588 字节，缺 `With more than one FILE`、`-c`/`-n` 负数说明、`-q, --quiet, --silent` 说明、乘后缀说明与 GNU 页脚；补齐为 GNU 完整 **1459 字节**（MD5 `f54a56a5532777ea349ca29f800ce24c`）。
13. **head `--=`/`--=x` 歧义丢失原参数**：原实现用 `lname` 重组消息，空前缀时显示 `'--'`；改为输出原始 argv token，得到 GNU 的 `'--=x'`/`'--='`。
14. **head 歧义候选缺隐藏 `---presume-input-pipe` 且不支持该选项**：将 `-presume-input-pipe` 按 GNU 选项表顺序加入 `HEAD_LONG`，歧义候选完整列出 `bytes, lines, ---presume-input-pipe, quiet, silent, verbose, zero-terminated, help, version`；实现 `---presume-input-pipe`/`---p` 为无操作接受（与 GNU 测试开关行为一致），`---presume-input-pipe=1` 按规范名报 `doesn't allow an argument`。

### tail 帮助、歧义与完整候选表（3 项）

15. **tail `--help` 严重截断**：原帮助 573 字节，缺 `-f/--follow`、`-F`、`--max-unchanged-stats`、`--pid`、`--retry`、`-s/--sleep-interval`、乘后缀与跟随说明/页脚；补齐为 GNU 完整 **2841 字节**（MD5 `b634c1ddd28e0cbc38183733eca00b1e`）。
16. **tail `--=`/`--=x` 歧义丢失原参数**：同 head，改为直接输出原始 argv token，得到 GNU 的 `'--=x'`/`'--='`。
17. **tail 歧义候选缺未实现/隐藏选项且顺序不符**：新增 GNU 完整 15 项顺序的 `TAIL_AMBIG_LONG` 仅用于歧义诊断，候选按 `bytes, follow, lines, max-unchanged-stats, ---disable-inotify, pid, ---presume-input-pipe, quiet, retry, silent, sleep-interval, verbose, zero-terminated, help, version` 输出；`--v` 报 `'--verbose' '--version'`，完整保留原 token 与 Try 页脚。

## 按开发手册新增功能：`hostid` 主机标识内建

`apps/src/shell/hostid.rs` 为无堆静态实现，按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `hostid [OPTION]`：打印当前主机数值标识（8 位小写十六进制）。Novus OS 具有静态节点身份（`uname -n`/`hostname` 固定 `novus`），hostid 固定为 `0x4e4f5655`（ASCII `NOVU`），输出 `4e4f5655`。
- 选项解析：GNU getopt_long 语义，支持 `--help`/`--version` 的唯一前缀（`--h`、`--he`、`--v`、`--ver`、`--vers` 等）且精确优先；`--=`/`--=x` 输出歧义候选 `'--help' '--version'` 并保留完整原 token；`--help=1`/`--he=x` 按规范名报 `option '--help' doesn't allow an argument`；未知长选项、非法短选项（如 `-x`/`-h`）、额外操作数（含 `-` 与 `-- foo`）、`--` 后不再解析选项均附带 `Try 'hostid --help' for more information.` 并返回 1。
- 选项置换：按 GNU getopt 行为，选项可出现在操作数之后（`hostid foo --version` 输出版本并返回 0），出现首个操作数后若无更早的选项错误/帮助/版本请求，则在扫描结束时报告 `extra operand 'foo'`；`--` 之后所有参数按操作数处理（`hostid -- foo --help` 报 `extra operand 'foo'`）。
- `--help` 归一化后 **459 字节**，与 GNU coreutils 8.32 逐字节一致（MD5 `bac480aeff26d1c9bd8e66f754341c1b`）；`--version` 输出 `hostid (Novus OS nsh) 1.0`。

明确边界：hostid 数值是 Novus 静态节点固定常量，不读取宿主机 `/etc/hostid` 或 gethostid；`--version` 保留 Novus 品牌串（不为 GNU 版权文本）。

## 测试与差分

- `scripts/shell-exec-selftest.rs`（23602 → **23651 行**）在 `npatch.unified_basic` 前新增 47 条 Batch 675 断言：`sum`/`cksum` 帮助字节与页脚 4 条；`nl`/`cut`/`comm` 空前缀 3 条；`wc` 帮助/页脚/歧义 3 条；`pr` 前缀/版本/歧义/无参 6 条；`head` 帮助/页脚/歧义/隐藏选项/前缀/无参 6 条；`tail` 帮助/页脚/歧义/歧义 v/前缀 5 条；`hostid` 20 条（注册/帮助主题/帮助字节/页脚/版本/默认/--/前缀/歧义/带值拒绝/未知选项/非法短选项/额外操作数/选项后置/-- 后操作数等）。同步更新 662/663 批旧帮助断言（MD5、字节数、translation 行断言）与 `npr.prefix_missing_arg` 用例（`--pag` 本身是 pages/page-width 歧义，改用唯一的 `--hea`）。checks 13168 → **13215**，0 failures。
- GNU coreutils 8.32 差分：`/tmp/scan_diag2.py` 对 `sum/cksum/od/pr/wc/head/tail/nl/cut/uniq/cmp/comm` 执行固定参数矩阵（16 项/命令，含 help、版本、前缀、空前缀、带值、未知、短非法、`--`、`-`），除保留的 `od` 9 项既有差异外，本轮涉及的 **9 个命令全部 0 diff**（版本品牌串按 NSh 既有约定忽略）；`sum`/`cksum`/`wc`/`head`/`tail`/`hostid` 帮助在 argv0 归一化后字节与 MD5 全部对齐 GNU。
- `hostid` 选项诊断逐项对照 GNU 8.32：`--he`、`--h`、`--help=1`、`--he=x`、`--v=1`、`--bogus`、`-x`、`-h`、`--=`、`--=x`、`-- foo`、`foo`、`-` 输出与退出码一致（仅 `--version` 品牌串按 Novus 约定）；数值输出为设计固定的 `4e4f5655`。

## 工程验证

- 上游同步：收尾前再次 `git fetch upstream main`，`HEAD..upstream/main = 0`。
- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：13168 → **13215 checks**，0 failures。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/sum.rs` | 359 | `d50b2cd8fc6f60e4c78e8c4a19f16df0` |
| `apps/src/shell/cksum.rs` | 273 | `c242b4906ebad43f0365cba254209358` |
| `apps/src/shell/nl.rs` | 917 | `2db6fe9628f3e40b89b1b77c733514ff` |
| `apps/src/shell/cut.rs` | 1212 | `910b5aeedffe26388038b528ce0a5e11` |
| `apps/src/shell/comm.rs` | 763 | `cbc841196ecb9d360d95231368cc6561` |
| `apps/src/shell/cmds.rs` | 14753 | `ab5e273b510294f3a10c3f4cc072d8cd` |
| `apps/src/shell/pr.rs` | 2280 | `450e3f3c79f69806be244a055af075a5` |
| `apps/src/shell/help.rs` | 79 | `578d3655332ff1d17871840d2fc855dc` |
| `apps/src/shell/mod.rs` | 2018 | `4b09437987154e4d3af20e0f9b79d874` |
| `apps/src/shell/hostid.rs`（新增） | 185 | `b02e7ce0f34f75c609cbd28613f59757` |
| `scripts/shell-exec-selftest.rs` | 23651 | `fd72878a60b3a1319c4c1aabc473b968` |
| `ROADMAP.md` | 433 | `2350b2e0f712034cfa9b41e13a0e4386` |
| `docs/系统能力完成度总表.md` | 1145 | `0b5a2a3f84c1162ef8e6da89c1bf02c8`（第 675 批行 hash `B671EC8F0348B90D8040B78A8816DA52`） |
