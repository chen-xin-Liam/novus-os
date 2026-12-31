# 第 668 批：`help <name>`/`man` 详情功能 + `uname`/`id` 对齐 GNU 选项解析

日期：2026-12-29
分支：`fix/nightly-bugfixes`

## 目标

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **23 个独立缺陷**，并按手册新增 **`help <name>` 详情查询与 `man` 内建命令** 功能。

## 功能：`help <name>` + `man` 手册页

- 新增 `apps/src/shell/help.rs`（72 行，MD5 `e4452d797a87783a7d81cc75195a850a`）：维护 63 个常用 nsh 内建命令的详细参数说明（`ls/cd/pwd/cat/echo/printf/mkdir/rm/cp/mv/ln/stat/env/export/unset/clear/date/ps/grep/find/sed/sort/xargs/wc/head/tail/cut/uniq/tr/seq/true/false/test/[/read/eval/set/shift/exit/whoami/id/uname/realpath/readlink/mktemp/which/type/command/touch/history/sleep/expr/base64/md5sum/sha256sum/diff/tree/df/du/help/man/version`）；未单独撰写的已注册 builtin 由 `cmds::BUILTINS` 回退输出一行通用用法。
- `cmd_help` 重写：无参数保留内置命令清单并把提示改为 ``Run `help <name>` or `man <name>` for detailed usage.``；`help <name>` 支持多主题按顺序输出（空行分隔）、`-h/--help`、`--version/-V`、`--` 结束选项；未知主题报 `help: no help topics match '<name>'` 并返回 1；非法选项给出与 GNU 风格一致的诊断并返回 1。
- 按开发手册在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册新命令 `("man", cmd_man)`，`cmd_man` 复用同一主题库：`man <name>` 输出与 `help <name>` 完全一致；支持多主题、`-h/--help`、`--version/-V`、`--`；缺主题报 `man: missing topic`、未知主题报 `man: no manual entry for <name>` 并返回 1。
- 自动获得 `which`/`type`/管道/重定向/`$(...)`/`; && ||` 接入能力，无需额外改解析器。

## 修复缺陷清单（23 项）

### `uname`（11 项）

1. `--help` 被当作未知长选项拒绝；现输出与 GNU coreutils 8.32（LC_ALL=C、argv0=`uname`）逐字节一致的 1053 字节帮助（MD5 `4d8dac210491de2fc42aedc5b95e3a0a`），并立即退出 0。
2. `--version` 被拒绝；现输出 nsh 品牌串并退出 0。
3. 长选项只做精确匹配，`--he`、`--a`、`--mach` 等唯一前缀全部失败；现按 GNU `getopt_long` 规则支持唯一前缀。
4. 缺少 GNU 仍保留的历史别名 `--sysname`（等价 `--kernel-name`）与 `--release`（等价 `--kernel-release`）。
5. `--all=1`/`--help=1`/`--machine=x` 等带值长选项被误报 `unrecognized option`；现按规范名输出 `option '--X' doesn't allow an argument`。
6. 存在歧义前缀（`--h`、`--k`、`--ke`、`--ker`、`--=x` 等）时无候选提示；现输出完整候选列表并保持 GNU 长选项顺序（含隐藏别名，共 13 项），且保留用户原始参数体。
7. 未知长选项带等号时错误信息丢失原始参数；现保留完整原参数（如 `--bogus=1`）。
8. 无“精确匹配优先于前缀匹配”处理；`--release=1`/`--sys=1` 应按命中的规范长选项拒绝参数，而不是歧义（与 `id --group=1` 共用修复）。
9. 操作数在选项扫描前就报错，`uname x --help` 无法显示帮助、`uname x -q` 错误顺序不符；现按 GNU 选项置换语义先扫描全部选项，结束后再按首个操作数报 `extra operand`。
10. `--` 之后的操作数处理与 `-- -- x`、`-- --help`、`-` 等边界统一按 GNU 输出 `extra operand`。
11. 原帮助文本缺失；现帮助常量固定为 GNU 8.32 完整内容（包含在线帮助、翻译报告、Full documentation 与 info 提示）。

### `id`（12 项）

12. `--help` 缺失；现输出与 GNU 8.32（LC_ALL=C、argv0=`id`）逐字节一致的 1085 字节帮助（MD5 `a5d13831051134e7d1fe53b28e0e58b8`），立即退出 0。
13. `--version` 缺失；现输出 nsh 品牌串并退出 0。
14. 长选项不支持唯一前缀且无歧义候选列表（`--h`、`--g`、`--=x` 等）；现按 GNU longopts 顺序输出 9 项候选。
15. `--group=1` 被误判为 `group`/`groups` 歧义而非命中精确项 `--group` 的带值错误；现精确匹配优先，并同样输出 `option '--group' doesn't allow an argument`。
16. `--user=1`、`--name=1`、`--zero=1` 等带值拒绝诊断不完整；现统一按规范名报错。
17. 原实现接受 GNU 已不存在的 `--effective` 且静默忽略；现与 GNU 一致报 `unrecognized option '--effective'`，前缀 `--eff` 同样拒绝。
18. 短选项 `-a` 被拒绝；GNU 为兼容其他版本接受并忽略，现 `id -a`、`id -au` 正常。
19. `id -n` / `id --name` / `id -r` / `id --real` 在默认格式下静默输出完整身份；现按 GNU 报 `id: cannot print only names or real IDs in default format` 并返回 1。
20. `id -z` / `id --zero` 在默认格式下未诊断；现报 `id: option --zero not permitted in default format` 并返回 1，且在 `-u/-g/-G/-n/-r` 组合下真正使用 NUL 分隔输出。
21. `-Z` / `--context` 被静默接受；现按当前内核无 SELinux 报 `id: --context (-Z) works only on an SELinux-enabled kernel` 并返回 1（`-Z --help` 立即报错、`--help -Z` 帮助优先，与 GNU 顺序一致）。
22. 原实现遇到非 `user` 操作数立即返回，且多个 `user` 只输出一次；现收集全部操作数逐个处理：每个 `user` 输出一行/NUL 条目，未知用户逐个报错并继续，最终返回 1。
23. 原实现选项冲突（`-u -g`）在解析中途立即失败，导致 `id -u -g --help`/`--version` 无法像 GNU 一样优先输出帮助/版本；现延迟冲突检查到选项解析完成之后（`-u -g` 本身仍报 `cannot print "only" of more than one choice`）。

## 验证

- GNU 对照差分：`uname` + `id` 共 134 项主矩阵，121 项退出码与输出逐字节一致；余 13 项为已知非缺陷差异：7 项 GNU `GNU/Linux` vs Novus-OS `NovusOS` 系统名、4 项 `--version` 品牌串、2 项测试采集时 stdout/stderr 拼接顺序（真实终端 `2>&1` 顺序与 nsh 一致）。另补测 `--group`/`--groups`/`--all=`/`--version=` 等边界，除品牌/系统名外全部与 GNU 一致。
- 帮助文本校验：`uname --help` 1053 字节 MD5 `4d8dac210491de2fc42aedc5b95e3a0a`；`id --help` 1085 字节 MD5 `a5d13831051134e7d1fe53b28e0e58b8`；与 GNU LC_ALL=C（argv0 分别为 `uname`/`id`）逐字节一致。
- `scripts/shell-exec-selftest.rs`（22604→22814 行、MD5 `d6dbce28d39089e0006aec8725f0c284`）：新增 `test_shell_posix_668_help_man_sysident_gnu_parity` 200 条 `h.expect` 断言，覆盖 `help <name>`/`man` 主题、多主题、未知主题、选项与 `--`、帮助 MD5/字节数，以及 `uname`/`id` 全部选项解析边界；checks 12429→12629。
- 构建：release `nsh` 构建 exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`，`grep -c '^warning:'`=6 含汇总行）。
- 全套验证：`shell-exec` 12629 checks / 0 failures；`shell-scan` 196/0；`check-host` exit=0 且 `out/ci/host/report.json` `ok=true` 181/181 pass；`check_memcalls` 13/13；`check_proccalls` 46/46。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO、GPG 签名验证条件。

## 边界与说明

- `uname` 输出的系统名保持 Novus-OS 语义（`NovusOS`/`novus`/`1.6.0`/`V1.6-FinalSpec`），与 GNU 自检机 `Linux`/`GNU-Linux`/宿主版本不同属预期；选项解析与诊断文本按 GNU 8.32 对齐。
- `id` 仅模拟单用户 `user`（uid/gid 1000、单组 1000），不提供任意系统用户查询或 SELinux 上下文；`-z` 已实现 NUL 分隔输出但不能用于默认格式。
- `help`/`man` 的详细主题为手写表，未列入表内的合法 builtin 回退为一行通用用法；`help`/`man` 未知主题返回 1。
- ROADMAP G-F02/P1-03 已同步更新：`help <name>`/`man` 与 `uname`/`id` 项已落地，剩余 `awk/kill` 等。
