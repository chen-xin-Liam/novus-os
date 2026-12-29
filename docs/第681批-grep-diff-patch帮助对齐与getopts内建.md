# 第 681 批：grep/diff/strings/patch 帮助与选项对齐及 getopts 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 补齐 `grep`、`diff`、`strings`、`patch` 的 GNU 完整 `--help`，并让长选项解析按 getopt_long 语义处理唯一前缀、歧义候选与缺参/带值诊断。
2. 为 `diff` 实现并排输出及相关选项（`-y`、`-W/--width`、`--left-column`、`--suppress-common-lines`、`-t/--expand-tabs`、`--tabsize`、`-d`、`-v`），并为帮助页列出但暂未实现的选择器给出明确的不支持诊断。
3. 按 `templates/shell-command/README.md` 开发手册新增 `getopts` 内建（`apps/src/shell/getopts.rs`）。

## 修复缺陷（共 23 项，按可验证行为族计）

### grep（3 项）
1. `--help` 补全为 GNU grep 4042 字节（MD5 `e71ea667e6e19a9e0cd9e328251a5497`），补上 `-P, --perl-regexp` 描述行及 bug 反馈/GNU 帮助页脚，此前仅 3821 字节。
2. `-P` 不再报 invalid option，`--perl-regexp`（含唯一前缀 `--perl`）加入 50 项长选项表，统一显式报 `grep: option '...' is not supported in nsh` rc2（nsh 无 PCRE 引擎）。
3. 长选项带值校验现在覆盖 `--perl-regexp=x`，报 `doesn't allow an argument` 并附 usage/Try 页脚。

### diff（11 项）
1. `--help` 补全为 GNU diffutils 3.8 5388 字节（MD5 `134d7680c0b08f1dba14a268cc1d91d8`），此前 1799 字节、缺少并排/格式/颜色等整段说明。
2. 长选项改为 58 项表驱动解析（含隐藏 `--sdiff-merge-assist`/`--forward-ed`/`--inhibit-hunk-merge`），实现唯一前缀（如 `--brie`）、精确优先、按字母序输出歧义候选（`--re`/`--s`/`--i` 等与 GNU 一致）、unrecognized 与 `diff: Try ...` 页脚。
3. 新增 `-y`/`--side-by-side`，实际进入现有 SideBySide 差异引擎输出双列对比，不再报 invalid option。
4. 新增 `-W NUM`、`-WNUM`、`--width=NUM` 设置输出宽度，并拒绝 0/非数字，报 `diff: invalid width '...'` rc2。
5. 新增 `--left-column` 与 `--suppress-common-lines`，分别只显示公共行左列和隐藏公共行。
6. 新增 `-t`/`--expand-tabs` 与 `--tabsize=NUM`，支持制表符展开与制表宽度配置，非法 tabsize 报 `diff: invalid tabsize '...'` rc2。
7. 新增 `-d` 作为 `--minimal` 别名（此前 `-d` 报 invalid option）。
8. 新增 `-v` 输出版本串（此前 `-v` 报 invalid option）。
9. 修复 `-q` 被 `-y` 绕过的问题：`diff -q -y` 现在只输出 `Files ... differ`，与 GNU 行为一致。
10. 长选项缺参、无参选项带 `=VALUE` 均按规范名诊断并附 `diff: Try` 页脚（如 `--width`、`--brief=x`）。
11. 帮助页列出但 nsh 未实现的选项统一显式报 `diff: option '...' is not supported in nsh` rc2：`--color`、`-p/--show-c-function`、`-F/--show-function-line`、`-T/--initial-tab`、`-l/--paginate`、`-I/--ignore-matching-lines`、`-D/--ifdef`、`--suppress-blank-empty`、`--no-dereference`、`--ignore-file-name-case`/`--no-ignore-file-name-case`、`--from-file`/`--to-file`、`--changed-group-format` 等 8 个 group/line format、`--horizon-lines`、`--speed-large-files`、`--palette` 及 3 个隐藏选项，不再落入 unrecognized。

### strings（1 项）
1. `--help` 补全为 GNU binutils 2.38 1596 字节（MD5 `8cab387b0ccc7067a4a21dca59443a47`），补上 `strings: supported targets: ...` 目标列表行和 `Report bugs to <https://sourceware.org/bugzilla/>` 页脚，此前 1296 字节。

### patch（8 项）
1. `--help` 补全为 GNU patch 2956 字节（MD5 `d591b5f1fdcc017a418ecbc351edca7b`），涵盖 `--ifdef`/`--merge`/`--set-time`/`--quoting-style`/`--read-only` 等全部输入/备份/杂项段落，此前 1584 字节。
2. 长选项改为 39 项表驱动解析，实现唯一前缀（`--he`、`--rev`、`--dry`）、精确优先与 GNU 顺序的歧义候选（`--ver`、`--re=x`、`--s` 逐字节对齐主机）。
3. unrecognized/ambiguous/缺参/无参带值诊断统一带 `patch: Try 'patch --help' for more information.` 页脚；`--strip` 缺参报规范名 `requires an argument`，`--reverse=x` 报 `doesn't allow an argument`。
4. `-v` 修复为立即输出版本串 `patch (Novus OS nsh) 1.0`（此前仅被当作无操作并继续读取 stdin）。
5. 新增对 `--ifdef`/`-D`、`--merge`、`--set-utc`/`-Z`、`--set-time`/`-T`、`--quoting-style`、`--backup-if-mismatch`、`--no-backup-if-mismatch`、`--version-control`/`-V`、`--prefix`/`-B`、`--basename-prefix`/`-Y`、`--get`/`-g`、`--directory`/`-d`、`--reject-format`、`--read-only` 的显式不支持诊断 rc2（短选项此前报 invalid option，长选项报 unrecognized）。
6. 长选项带值选项（`--strip`/`--fuzz`/`--input`/`--output`/`--reject-file`/`--suffix`）保持既有解析行为并通过统一表校验缺参；`--silent`/`--verbose`/`--binary`/`--posix` 兼容语义保留。
7. 短选项 `-D/-Z/-T/-V/-B/-Y/-g/-d` 改为明确 `patch: option '-X' is not supported in nsh` rc2，不再静默忽略或报 invalid。
8. 修正长选项表候选顺序，使 `--ver` 列出 `version/version-control/verbose`、`--re` 列出 `remove-empty-files/reject-file/reverse/reject-format/read-only`、`--s` 列出 `strip/silent/set-time/suffix/set-utc`。

## 按开发手册新增功能：getopts

新增 `apps/src/shell/getopts.rs`（独立模块，`mod.rs` 注册 `mod getopts;` 并增加 `getopts_ind`/`getopts_off` 扫描状态字段，`cmds.rs` 注册 `("getopts", cmd_getopts)`，`help.rs` 增加主题）：

- 完整 POSIX `getopts optstring name [arg ...]` 语法：默认扫描位置参数，也可解析显式 `arg ...`；支持选项簇（`-abX`）、紧跟参数（`-bVAL`）、分离参数（`-b VAL`）、`--` 终止、遇到首个非选项操作数停止。
- 维护 `OPTIND`/`OPTARG`：按参数内的字节偏移跟踪簇内进度，支持脚本将 `OPTIND` 重置为 1 后重新扫描；无参选项会清除 `OPTARG`。
- `optstring` 支持选项后跟 `:` 表示需要参数；前导 `:` 开启静默模式：未知选项写 `name=?`、`OPTARG=<字母>`，缺参写 `name=:`、`OPTARG=<字母>`；非静默模式打印 `illegal option -- x` / `option requires an argument -- x` 并置 `name=?`。
- 诊断与边界：缺少操作数报 usage rc2；非法变量名/超过 16 字节变量名报错 rc1；无更多选项返回 1 并置 `name=?`；不实现 `+` 长选项（写入模块文档）。

## 测试与差分

- release 构建 exit=0，5 条既有 lib warning（dot/ifs_len/in_word/item_len/on；`grep -c '^warning:'` 含汇总行=6）；`rebuild_probe.sh` exit=0。
- GNU 差分：`grep`/`diff`/`strings`/`patch` 的 `--help` 与主机输出逐字节一致（4042/5388/1596/2956 字节，MD5 全匹配）；`diff -y`、`-W`、`--left-column`、`--suppress-common-lines`、`--tabsize`、`-t`、`-d`、`--brie` 与主机 diff 3.8 输出逐字节一致；`patch --ver/--re=x/--s/--reverse=x/--strip/--zzz` 与主机错误输出一致（仅替换调用路径前缀）。
- `scripts/shell-exec-selftest.rs` 新增 `n681.*` 断言 84 条（grep 7、diff 26、strings 4、patch 25、getopts 22），并更新 2 条既有断言（`ndiff.bad_opt` 改用 `-J`，`gre641.c152` 帮助长度 3821→4042）；checks 13667→13751，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/getopts.rs` | 280 | `6179f4dfc68fa5cd1e539f5027c7d379` |
| `apps/src/shell/search.rs` | 3294 | `17ef48201ea0896ff4f2def0648f2494` |
| `apps/src/shell/diff.rs` | 4187 | `e8dc4c36050d40325a938e5054b8760b` |
| `apps/src/shell/patch.rs` | 1451 | `1e5e65414f1c3480b1b42a2667e01c0b` |
| `apps/src/shell/strings.rs` | 724 | `98ae735168b5a3383a9f37a6988b4185` |
| `apps/src/shell/cmds.rs` | 16516 | `cb68b09dc59c071685fff6aed08d93d6` |
| `apps/src/shell/mod.rs` | 2033 | `83338ed5537d8b71fe1b43e6507a269b` |
| `apps/src/shell/help.rs` | 85 | `05eb1bddeaf02bb0584806c881e51f31` |
| `scripts/shell-exec-selftest.rs` | 24594 | `fff65caefc819608d89ab624bf6606e9` |
