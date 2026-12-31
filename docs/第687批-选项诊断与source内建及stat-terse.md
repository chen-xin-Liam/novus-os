# 第 687 批：cd/eval/set/command/help/ls 选项诊断、stat terse 与 source/. 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 修复 `cd`、`eval`、`set`、`command`、`help`、`ls`、`stat`、`export`、`unset`、`alias`、`command -v`、`umask`、`times`、`history` 的选项解析、诊断文案、退出码与状态语义缺陷。
2. 实现 `stat` 帮助中已宣称但此前为 no-op 的 `-t`/`--terse` 简短格式。
3. 按 `templates/shell-command/README.md` 开发手册新增 `source` 与 POSIX 同义内建 `.`。

## 修复缺陷（共 15 项行为族）

### cd 与 eval（3 项）
1. `cd` 选项诊断对齐 bash：`cd -Z` 报 `cd: -Z: invalid option`，`cd --bad` 报 `cd: --: invalid option`，均输出 `cd: usage: cd [-L|[-P [-e]] [-@]] [dir]` 并 rc2（此前 rc1 且长选项报 `cd: unrecognized option '--bad'`）；同时接受 `-e`/`-@` 兼容开关。
2. `cd` 路径错误改为路径在前：`cd /p/file` 报 `cd: /p/file: Not a directory`，`cd /p/nope` 报 `cd: /p/nope: No such file or directory`（此前为 `cd: not a directory: ...` / `cd: no such file or directory: ...`）。
3. `eval` 解析自身选项：`eval -x echo hi` / `eval -n echo hi` / `eval --bad` 分别报 `eval: -x: invalid option` / `eval: -n: invalid option` / `eval: --: invalid option`，附 `eval: usage: eval [arg ...]` rc2（此前把 `-x` 当命令执行并 rc127）；`--` 仍为选项终止符，`eval -- echo hi` 正常执行。

### set 与 command（3 项）
4. `set` 非法选项诊断改为带符号形式：`set -q` / `set -eq` 报 `set: -q: invalid option`，`set +Z` 报 `set: +Z: invalid option`，附 `set: usage: set [-abefhkmnptuvxBCHP] [-o option-name] [--] [arg ...]` rc2（此前为 `set: invalid option -- 'q'` 且无 usage）。
5. 修复 `set -eq` 等选项簇中途报错后残留 `errexit` 状态：非法选项返回 rc2 前回滚本轮已修改的 `-e/-u/-x` 选项，不再让当前命令行提前终止并导致后续命令全部被退出状态拦截。
6. `command` 非法选项簇保留首个非法字符：`command --bad` 报 `command: --: invalid option` + usage rc2（此前取最后一个非法字符报 `command: -d: invalid option`）；`command -t echo` 仍报 `-t`。

### help 与 ls 选项诊断（2 项）
7. `help` 非法选项诊断对齐：`help -Z` 报 `help: -Z: invalid option`，`help --bad` 报 `help: --: invalid option`，附 `help: usage: help [TOPIC]...` 并 rc2（此前 `invalid option -- 'Z'` / `unrecognized option` 且 rc1）。
8. `ls` 非法/未知选项诊断补上 `Try 'ls --help' for more information.` 页脚并改为 rc2：`ls -1Z /dir` 报 `ls: invalid option -- 'Z'`，`ls --bad` 报 `ls: unrecognized option '--bad'`。

### stat 与文件状态（1 项）
9. `stat` 实现 `-t` / `--terse`：短选项 `-t` 不再报 `invalid option`，长选项 `--terse` 不再静默无输出；按帮助宣称的等价格式 `%n %s %b %f %u %g %D %i %h %t %T %X %Y %Z %W %o %C` 输出单行，NovusFS 未跟踪字段按既有 `stat` 约定输出 `?`（如 `stat -t /p/file` → `/p/file 3 ? ? ? ? ? ? ? ? ? ? ? ? ? ? ?`）；`-c` 显式格式仍优先，缺失文件诊断与 rc1 不变。

### 变量与别名（5 项）
10. `export -p` 带操作数时不再忽略参数并倾倒全部导出变量：先校验操作数标识符，`export -p 1bad` 报 `export: 1bad: not a valid identifier` rc1，合法操作数（如 `export -p FOO`）按 bash 不打印声明并 rc0。
11. `unset` 同时给出 `-f` 与 `-v` 时拒绝执行：`unset -vf X` / `unset -fv X` 报 `unset: cannot simultaneously unset a function and a variable` rc1，且不再删除同名变量。
12. `unset -nv X`（以及 `-n` 与 `-v` 组合）不再删除普通变量：`-n` 作用于名字引用，Novus 无名字引用时保留原变量，仅 `unset -v X` / 无选项删除。
13. `alias` 列表及按名查询输出使用 POSIX 单引号转义嵌入单引号：值 `echo 'hi'` 输出 `alias x='echo '\''hi'\'''`，可重新粘贴回 shell（此前输出 `alias x='echo 'hi''` 会被截断）。
14. `command -v` 查询别名时同样使用单引号转义输出，保持与 `alias` 列表一致。

### 长选项令牌（1 项）
15. `umask --bad`、`times --bad`、`history --version` 等长选项错误统一报告 `--` 令牌（`umask: --: invalid option` / `times: --: invalid option` / `history: --: invalid option`），不再把整个 `--bad` / `--version` 拼进 `invalid option` 前。

## 按开发手册新增功能（1 项）

- `source` / `.` 内建（`apps/src/shell/cmds.rs` 新增 `cmd_source`、`SOURCE_LINE_MAX`、`SOURCE_DEPTH_MAX`、`source_ignorable`，`BUILTINS` 注册 `("source", cmd_source)` 与 `(".", cmd_source)`；`apps/src/shell/help.rs` 新增 `source` 与 `.` 主题；`apps/src/shell/mod.rs` 新增 `PosSaved` 与 `Shell::save_pos` / `restore_pos`）：
  - 在当前 shell 中逐行读取并执行文件（变量、`cd`、`$?`、`read` 读取管道 stdin、`exit` 等状态生效），空行/注释行跳过，CRLF 行尾兼容。
  - 支持可选位置参数：`source FILE a b` 在脚本执行期间设置 `$1=a`、`$2=b`、`$#=2`，返回后恢复调用方原位置参数；不带参数时保持 bash 语义，脚本内 `set --` 的修改保留。
  - 支持 `source -- FILE`；诊断：无文件名报 `<name>: filename argument required` + `<name>: usage: <name> filename [arguments]` rc2；缺失文件报 `<file>: No such file or directory` rc1；目录报 `<name>: <file>: is a directory` rc1；嵌套深度受 `SOURCE_DEPTH_MAX=8` 限制，超限报 `<name>: nesting too deep` rc1；返回值为脚本最后一条执行命令的退出码，空文件 rc0。
  - `which source` / `which .` 识别为 shell builtin，`help source` / `help .` 返回用法主题。

## 测试与差分

- 主机 GNU 差分（probe 重建 exit=0）：对 `cd`、`eval`、`set`、`command`、`help`、`stat`、`ls`、`export`、`unset`、`alias`、`umask`、`times`、`history` 及 `source`/`.` 行为与 bash 5.1.16 / coreutils 8.32（LC_ALL=C）比对；`cd`/`eval`/`set`/`command`/`help`/`ls --bad`/`export -p`/`unset`/`alias`/`umask --bad`/`times --bad`/`history --version`/`source` 参数与状态行为一致（nsh 差异化：`stat -t` 对 NovusFS 未跟踪字段输出 `?`、`help` usage 使用 nsh 的 `help [TOPIC]...`、`ls -Z` 在 nsh 属未知选项、`source` 缺失文件沿用 bash 的无前缀 `<file>: No such file or directory`）。
- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_687_diag_source_stat_terse` / `n687.*` 断言，更新 7 条既有断言（`pos.set.badopt`、`seto.bad.short`、`seto.bad.short2`、`ls604.bad_opt`、`ls604.bad_opt.rc`、`sysident668.help.bad_long`、`sysident668.help.bad_short`）；checks 14011→14065，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/cmds.rs` | 17793 | `5186e63c6b8eb8293152cdec640cfe8c` |
| `apps/src/shell/help.rs` | 94 | `6553abe1ab27c4dcf4397bb77279a94d` |
| `apps/src/shell/mod.rs` | 2206 | `9e82a9d14e7792865970bb6f77336195` |
| `apps/src/shell/umask.rs` | 254 | `20f06f2ab2532282f4e723ebccf47d7c` |
| `scripts/shell-exec-selftest.rs` | 25276 | `82303b58cf9d89f798660d9c4d9f2ded` |
