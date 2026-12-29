# 第 686 批：选项诊断、export/unset 属性与 builtin 内建及 tree/du 深度选项

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 对齐 `export`、`unset`、`which`、`type`、`unalias`、`alias`、`getopts`、`hash`、`umask`、`tree`、`du` 的 GNU bash 5.1 / coreutils 8.32 选项解析、诊断与行为。
2. 按 `templates/shell-command/README.md` 开发手册新增 `builtin` 内建。

## 修复缺陷（共 15 项行为族）

### 变量与导出一组（4 项）
1. `export -p` 输出 bash 可重放形式 `declare -x NAME="VALUE"`；值内 `\`、`"`、`$`、反引号按反斜杠转义（如 `a b"c$d` → `a b\"c\$d`），空表变量只列出已导出项。
2. `export` 选项解析：`export -x` 报 `export: -x: invalid option`，`export --bad` 报 `export: --: invalid option`，均输出 `export: usage: export [-fn] [name[=value] ...] or export -p` 并 rc2；`--` 作为选项终止符。
3. `export` 校验标识符：`export =x` / `export 1bad=x` 报 `export: NAME: not a valid identifier` rc1；`export -f nope` 报 `export: nope: not a function` rc1；`export -n NOPE` rc0。
4. `Shell` 变量增加真实 `exported` 属性（`Var.exported`、`is_var_exported`、`set_var_exported`），`export -n FOO` 真取消导出并从 `env`/`export -p` 隐藏；`env` 只列已导出变量，既有全部默认导出行为与 `env.after.*`、`export.noargs` 断言保持兼容。

### 变量删除与命令查询（3 项）
5. `unset` 解析自身选项：`unset -Z` 报 `unset: -Z: invalid option`、`unset --bad` 报 `unset: --: invalid option`，附 `unset: usage: unset [-f] [-v] [-n] [name ...]` rc2；支持 `--` 终止符。
6. `unset -f X` 与 `unset -n X` 不再删除同名变量（保留 `X`），仅 `unset -v X` / 无选项删除变量，与 bash 对齐。
7. `which` 无操作数返回 rc1 不再静默成功；支持 `--` 终止符与 `-a`（可重复匹配形式）；非法选项 `-Z` 输出 `which: illegal option -- Z` 与 usage rc2；`which -- ls` 正确跳过 `--` 查找 `ls`。

### 内建命令使用与诊断（4 项）
8. `type` usage 更新为 `type: usage: type [-afptP] name [name ...]`；`type --bad` 报告 `type: --: invalid option` 而非 `-d`；`type -t nosuch` / `type -p nosuch` 静默 rc1（不再打印 `not found`）；接受 `-f`/`-P` 选项。
9. `unalias -a extra` 清空别名表后直接 rc0，不再把 `extra` 当缺失别名报错 rc1；`--` 可终止选项；非法选项统一 `-x: invalid option` + usage。
10. `alias` 按字符解析选项簇：`alias -px` / `alias -x` 报 `alias: -x: invalid option` 与 `alias: usage: alias [-p] [name[=value] ... ]` rc2；`--bad` 报 `--`；任意数量 `p` 组成的选项簇均视为列表模式。
11. `getopts` 校验自身参数：`getopts -x`、`getopts -x o` 先输出 `getopts: -x: invalid option` 再输出 usage rc2；`getopts -- a` 输出 usage rc2。

### hash / umask 与文件命令选项（4 项）
12. `hash` 无名字调用：`hash -t` 报 `hash: -t: option requires an argument` rc1、`hash -d` 报 `hash: -d: option requires an argument` rc1；`hash --bad` 报 `hash: --: invalid option` + usage rc2；`hash -p /x` 无 NAME 时按 bash 显示当前表（空表时 `hash: hash table empty`）rc0，`hash -p` 仍报缺参 rc2。
13. `umask -p -S`（含 `-pS`）无 mode 时输出可重放的 `umask -S u=rwx,g=rx,o=rx`；带 mode 的 `umask -p -S 022` / `umask -S 022` 仍输出无前缀 `u=...`；默认格式与既有 n680/n685 断言不变。
14. `tree` 真正解析帮助中宣称的选项：`-a` 显示隐藏项（默认隐藏点文件）、`-d` 仅列目录、`-L LEVEL`（支持 `-L 1` 与 `-L1`）限制深度；支持 `--`、`--help`；非法选项 `-Z` 报 `tree: invalid option -- 'Z'` + usage rc2，非法层级 `-L x` 报 `tree: invalid level 'x'` + usage rc2；默认输出格式与空操作数 `tree ''` 诊断保持原断言。
15. `du` 实现 `-d N` 短选项（支持 `-d 1`、`-d1`）与 `--max-depth=N`（含分离参数形式）的深度限制语义，仅抑制超过深度的目录/文件报告，总计仍汇总子树；`du -d x`/`du --max-depth=x` 报 `du: invalid maximum depth 'x'` + `Try 'du --help' for more information.` rc1，`du -d` 缺参报 `du: option requires an argument -- 'd'` + Try 页脚 rc1；既有长选项歧义表与帮助断言不变。

## 按开发手册新增功能（1 项）

- `builtin` 内建（`apps/src/shell/cmds.rs` 新增 `cmd_builtin`、`BUILTIN_USAGE`、`BUILTIN_HELP`，`BUILTINS` 在 `command` 之后注册 `("builtin", cmd_builtin)`；`apps/src/shell/help.rs` 新增 `builtin` 主题并同步更新 `export`/`unset`/`type` 主题）：
  - 无参数静默 rc0；`--` 终止选项；`--help` 输出帮助文本并 rc2；`--version`/未知长选项报 `builtin: --: invalid option`、`-x` 报 `builtin: -x: invalid option`，附 `builtin: usage: builtin [shell-builtin [arg ...]]` rc2。
  - 首操作数必须是 shell 内建（`lookup_builtin` 命中，包括 `builtin` 自身可嵌套），否则报 `builtin: NAME: not a shell builtin` rc1；直接调用内建实现，绕过 alias 表与外部 `/Novus/bin` 应用解析，例如 `alias printf='echo ALIAS'; builtin printf 'hi\n'` 输出 `hi` 而不是 `ALIAS`。
  - `which builtin`/`type builtin` 识别为 shell builtin，`help builtin` 返回用法主题。

## 测试与差分

- 主机 GNU 差分（probe 重建 exit=0）：对 15 项行为族逐项与 bash 5.1.16 / coreutils 8.32（LC_ALL=C）比对，`export -p` 转义、`export`/`unset`/`which`/`type`/`alias`/`unalias`/`getopts`/`hash`/`umask`/`tree`/`du` 的输出、诊断文案与退出码一致（nsh 差异化：`which ls` 报内建而非外部路径、`export =x` 只显示变量名、`tree`/`du` 为 VFS 固定目录顺序，均属既有设计）。
- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_686_options_builtin_tree_du` / `n686.*` 断言，更新 6 条既有断言（`alias2.badopt`、`alias3.badopt`、`unalias.badopt`、`type.t.nf`、`type.unalias`、`type.badopt`）；checks 13950→14011，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/cmds.rs` | 17518 | `fbe0e0e11b68010bd5695a5cecc51ef4` |
| `apps/src/shell/getopts.rs` | 294 | `91ea813b27476740fc8f2e96f88e219f` |
| `apps/src/shell/help.rs` | 92 | `64047966f33c2e2d8257329a0b2bd3ae` |
| `apps/src/shell/mod.rs` | 2186 | `26e3aeb171b2767e810df352b0da17a0` |
| `apps/src/shell/umask.rs` | 256 | `41ab4218ee0efd70144755e0d089f178` |
| `scripts/shell-exec-selftest.rs` | 25139 | `54084462134fece9185d337386c473f9` |
