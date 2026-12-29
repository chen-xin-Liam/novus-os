# 第 679 批：GNU 帮助/长选项与诊断对齐及 who 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 修复 `pwd`、`basename`、`dirname`、`cat`、`sdiff`、`diff` 的 GNU 完整帮助、长选项表/空前缀歧义、立即 `--help`/`--version`、带值/缺参诊断与 missing operand 尾 token 诊断，共 27 项真实缺陷。
2. 按 `templates/shell-command/README.md` 开发手册新增 `who` 内建（`apps/src/shell/who.rs`）。

## 修复缺陷

### pwd（10 项）
1. `pwd` 由忽略全部参数、只打印 cwd 的占位实现改为完整选项解析。
2. 新增 `--help`，完整 GNU coreutils 8.32 787 字节（MD5 `d01a0601fe272279a2f46d0a6ddf9e33`），此前会被当作非选项操作数告警。
3. 新增 `--version` 输出 `pwd (Novus OS nsh) 1.0`。
4. 4 项长选项表（logical/physical/help/version）驱动，支持唯一前缀（`--log`/`--phy`/`--he`/`--ver`）且精确匹配优先。
5. `--=`/`--=x` 报 ambiguous，按顺序列出 `'--logical' '--physical' '--help' '--version'` 并保留原 token 与 Try 页脚。
6. 无参长选项带值（`--logical=1`/`--he=1`/`--version=1`）按规范名报 `doesn't allow an argument`。
7. 未知长选项报 `pwd: unrecognized option '--bogus'` 与 Try 页脚，rc=1。
8. 非法短选项 `-Q` 报 `pwd: invalid option -- 'Q'` 与 Try 页脚，rc=1。
9. 支持 `-L`/`-P` 短选项簇（`-LP`/`-PL`）与长选项，重复时 last-wins。
10. 非选项操作数（`pwd foo`、`pwd -`、`pwd -- foo`）先输出 cwd，再单次告警 `pwd: ignoring non-option arguments`，rc=0，顺序与 GNU 一致。

### basename（6 项）
1. `--help` 由旧精简版替换为 GNU 8.32 完整 1021 字节（MD5 `6180f6f0bcbb0504c41d2767d3a758b2`）。
2. 长选项表包含 `--multiple`/`--suffix`/`--zero`/`--help`/`--version`，支持唯一前缀。
3. 空长前缀 `--=`/`--=x`/`--=y` 由 unrecognized 改为 ambiguous，列出全部 5 个候选并保留原 token（不再因 `name.is_empty()` 过滤）。
4. 缺参长选项 `--suffix` 按规范名报 `basename: option '--suffix' requires an argument`。
5. `--help`/`--version` 遇到即输出返回 0，`basename --help --bogus` 不再被后续未知选项抢先报错。
6. 首个操作数后停止选项解析，`basename foo --help` 输出 `foo`，与 GNU 一致。

### dirname（4 项）
1. `--help` 由旧精简版替换为 GNU 8.32 完整 756 字节（MD5 `6ecb9c4e4e215bb60fd0b2952f8dddad`）。
2. 空长前缀 `--=`/`--=x` 报 ambiguous，按顺序列出 `'--zero' '--help' '--version'`。
3. `--help`/`--version` 立即生效，`dirname --help --bogus` 与 `dirname foo --help` 均直接返回完整帮助 rc=0。
4. 唯一前缀与精确匹配沿用表驱动解析，缺参/歧义诊断保留原 token 与 Try 页脚。

### cat（4 项）
1. `--help` 由内联旧版 776 字节替换为 GNU 8.32 完整 1172 字节（MD5 `d76ec7d6443c9444406ea6d9b10e9960`）。
2. 长选项候选顺序改为 GNU 顺序：`number-nonblank, number, squeeze-blank, show-nonprinting, show-ends, show-tabs, show-all, help, version`。
3. 空长前缀参与匹配，`cat --=`/`--=x` 列出全部 9 个候选，`cat --s`/`--num` 按 GNU 顺序列出对应歧义候选。
4. `--help`/`--version` 立即输出返回 0，`cat --help --bogus` 直接显示帮助。

### sdiff（4 项）
1. `--help` 由旧版 1662 字节替换为 GNU diffutils 3.8 完整 1832 字节（MD5 `a0d5386a8fadac9e17128c4a5f98c8df`）。
2. 长选项匹配去掉 `!name.is_empty()` 过滤，`sdiff --=`/`--=x` 报 ambiguous 并列出全部 20 个候选，保留原 token 与 `sdiff: Try` 页脚、rc=2。
3. missing operand 在 0 个操作数时改用最后一个 argv token（`sdiff` 报 `'sdiff'`、`sdiff --w=10` 报 `'--w=10'`、`sdiff -w 10` 报 `'10'`），1 个操作数时报该操作数（`sdiff -i a` 报 `'a'`）。
4. 缺参长选项 `--w` 按规范名报 `sdiff: option '--width' requires an argument`。

### diff（1 项）
1. missing operand 诊断补全最后一个 argv token：`diff -i` 报 `diff: missing operand after '-i'`，`diff --unified` 报 `diff: missing operand after '--unified'`，无参仍报 `'diff'`，附 `diff: Try` 页脚 rc=2。

## 按开发手册新增功能：who

新增 `apps/src/shell/who.rs`（独立模块并在 `mod.rs`/`cmds.rs`/`help.rs` 注册，管道/重定向/命令替换自动可用）：

- GNU 18 项长选项表：`all, boot, count, dead, heading, ips, login, lookup, message, mesg, process, runlevel, short, time, users, writable, help, version`，支持唯一前缀（精确优先）、`--=`/`--=x` 歧义候选、无参长选项带值按规范名拒绝、unrecognized 诊断，均带 `Try 'who --help' for more information.`。
- `--help` 完整 GNU coreutils 8.32 1606 字节（MD5 `9abe1f01a7d9da9144ff4628af870f88`），`--version` 输出 `who (Novus OS nsh) 1.0`。
- 默认输出 nsh 唯一会话：`user     /dev/console 2026-12-21 21:30`（用户名 `%-8s` + 空格、line 宽 12 + 空格、`YYYY-MM-DD HH:MM` 本地时间）。
- `-H`/`--heading` 先输出 GNU 标题 `NAME     LINE         TIME         COMMENT`；`-q`/`--count` 输出 `user\n# users=1`；`-s`/`--short`、`-m` 接受。
- 操作数规则：单 FILE 操作数按空 utmp 文件输出空 rc=0；两操作数按 `ARG1 ARG2`（如 `who am i`）输出会话行；≥3 个操作数报 `who: extra operand '...'` + Try 页脚 rc=1。
- 边界：nsh 无 utmp 解析与其它记录类型，`-a/-b/-d/-l/-p/-r/-t/-T/-w/-u` 等未支持短选项按 GNU `invalid option` 诊断 rc=1，其它未实现长选项（如 `--all`）显式报 `who: option '--all' is not supported in nsh` rc=1，不静默接受。

## 测试与差分

- release 构建 exit=0，warning=5（均为既有 lib 警告：dot/ifs_len/in_word/item_len/on）；`rebuild_probe.sh` exit=0。
- GNU 差分矩阵：7 命令 66 个选项/帮助/诊断/行为用例；除环境固有差异（GNU cwd/argv0 路径宿主值、主机 `who` 读空 utmp、nsh `who --version` 品牌行）外，帮助字节/MD5、歧义候选顺序、带值拒绝、missing operand、pwd 警告顺序与 who 输出均逐字节一致。
- `scripts/shell-exec-selftest.rs` 新增 `n679.*` 断言 81 条（pwd 18、basename 10、dirname 7、cat 7、sdiff 9、diff 2、who 28），checks 13502→13583，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/who.rs` | 277 | `14a37b2e3183280c4ac59fdbf14967ee` |
| `apps/src/shell/pathops.rs` | 429 | `7861611b128e737dde4f7f7568233196` |
| `apps/src/shell/diff.rs` | 4069 | `4965c66d546307a5231203bb044f52a6` |
| `apps/src/shell/cmds.rs` | 15992 | `2f29f30150a83ab4c89d219929466241` |
| `apps/src/shell/mod.rs` | 2022 | `a9522f949b0cf048b1784a957ed5322b` |
| `apps/src/shell/help.rs` | 83 | `dc8f942f840af610f412a588bf4ac5c4` |
| `scripts/shell-exec-selftest.rs` | 24287 | `22438f7851d12f40914bf9f4ffc5800b` |
