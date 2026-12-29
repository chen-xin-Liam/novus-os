# 第 690 批：Shell 导出/只读保护、awk 字段与脚本、printf %T、find 多起点及 getconf 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查

## 本轮范围

1. 修复 Shell 变量导出语义泄漏与 `let`/算术展开/`printf -v` 的只读保护缺口。
2. 推进 compact `awk`：字段赋值后重建 `$0` 与 OFS/NF、`-f` 脚本文件、相对输入路径按 shell cwd 解析、`match()` 与 `RSTART`/`RLENGTH`、`ARGC`。
3. 补齐 `printf %(fmt)T` 时间格式化、`find` 多起始路径，以及 `touch --help`/帮助主题与实际无 utime 行为不一致的失实说明。
4. 按 `templates/shell-command/README.md` 开发手册新增 `getconf` 内建。

## 修复缺陷（共 11 项行为族）

1. **裸赋值新变量默认被导出**：`Shell::set_var` 新建变量曾默认 `exported = true`，导致 `x=1; env` 与 `x=1; export -p` 都泄漏 `x`（bash 不导出）；现新建变量默认不导出，启动环境 `HOME`/`PWD`/`USER`/`SHELL` 显式导出，命令前缀临时赋值 `P=temp env` 仅对该子命令导出并在恢复时还原原导出属性，`env Z=9 env` 的赋值也显式导出。
2. **只读保护在 `let` 与算术展开中缺失**：`readonly x=1; let 'x=2'` 此前绕过保护把 x 改成 2，`$((x=2))`、`$((x++))`、`$((++x))` 同样生效；现 `store_arith_var` 写回前检查 `is_var_readonly` 并返回 `readonly variable` 错误，`let` 报 `let: x=2: readonly variable` rc1 保持原值，算术展开报 `nsh: arithmetic error: readonly variable` rc1 且不修改变量。
3. **`printf -v` 可覆盖只读变量**：`readonly x=1; printf -v x 2` 此前把 x 改成 2；现校验目标名长度后检查只读属性，报 `printf: x: readonly variable` rc1 且保持原值。
4. **awk 字段赋值不生效且不重建记录**：`$1=$1`、`$2="X"` 此前被解析后丢弃，记录保持原样，`$3="c"` 不增加 NF；现 `State::set_field` 在双缓冲 `REC_A`/`REC_B` 中按当前 OFS 重建 `$0`，支持字段赋值、尾部扩展增长 NF、`$0` 赋值重新按 FS 切分及 `$n +=/-=/*=//=`、`$n++`/`--`；`OFS="-"; $1=$1; print` 输出 `a-b-c`，`$3="c"` 使 NF=3。
5. **`awk -f scriptfile` 不受支持**：此前报 `unrecognized option 'f'`；现支持 `-f file`、`-f file` 连续多脚本拼接及 `-ffile`，缺失参数报诊断 rc2，打开失败报 `awk: can't open file ...` rc2，程序内容读入 `PROG` 静态缓冲并保留选项与输入文件参数。
6. **awk 相对输入文件路径未按 shell cwd 解析**：`cd /dir; awk '{print $1}' in` 此前在非根目录报 `can't open file in`，因为直接对 VFS 传相对路径；现 `-f` 与输入文件操作数均经 `shell.abs_path` 解析后再 open，也覆盖相对脚本路径。
7. **awk `match()` 与 `RSTART`/`RLENGTH` 缺失**：`match("abc","b")` 此前落入未实现函数返回 0；现复用 `sed::re_find`（与 grep/sed 同一回溯引擎）返回 1-based 起始位置，命中时更新 `RSTART=pos`、`RLENGTH=len`，未命中设 `RSTART=0`、`RLENGTH=-1`。
8. **awk `ARGC` 恒为 0**：`awk 'BEGIN{print ARGC}'` 此前输出 0；现 `State::argc` 初始化为 1 并在解析输入文件后设为 `1 + 文件数`，带一个文件输出 2，带两个文件输出 3。
9. **`printf %(fmt)T` 时间格式不支持**：此前报 `%(: invalid format character`；现 `printf_format` 识别 `%(strftime)T`，按参数 epoch 秒（缺省或负数用当前时间）经 `date_from_epoch`/`date_format` 输出，`printf '%(%Y-%m-%d)T\n' 0` 输出 `1970-01-01`。
10. **`find` 仅允许一个起始路径**：`find dir1 dir2 -name '*.txt'` 此前报 `find: only one starting path is supported`；现解析全部起始路径并逐个 stat/遍历/触发 -exec 动作，单个文件起始路径继续工作，缺失路径报错后继续处理其余起点并保留 rc2。
11. **`touch --help` 与 `help touch` 宣称不存在的改时间能力**：帮助列出 `-a`/`-m`/`-d`/`-r`/`-t`/`--time` 等能力，但实现会因 NovusFS 无 utime 报 `setting file timestamps is not supported in nsh`；现两份帮助改为明确说明创建空文件与 `-c`/`-h` 可用、改时间选项被识别但拒绝，避免帮助与行为矛盾。

## 按开发手册新增功能（1 项）

- `getconf [OPTION]... NAME [PATHNAME]` 内建（`apps/src/shell/cmds.rs` 新增 `cmd_getconf` 与 `GETCONF_USAGE`，`BUILTINS` 注册 `("getconf", cmd_getconf)`，`apps/src/shell/help.rs` 新增 `getconf` 主题）：
  - 查询 Novus/nsh 自身确定常量：`CHAR_BIT`/`SCHAR_MIN/MAX`/`UCHAR_MAX`/`CHAR_MIN/MAX`、`SHRT_MIN/MAX`/`USHRT_MAX`、`INT_MIN/MAX`/`UINT_MAX`、`LONG_MIN/MAX`/`ULONG_MAX`、`LLONG_MIN/MAX`/`ULLONG_MAX`、`LONG_BIT=64`、`WORD_BIT=32`、`PAGE_SIZE=4096`、`PATH_MAX=256`、`NAME_MAX=56`、`_POSIX_VERSION=200809`、`_POSIX2_VERSION=200809`；可选 PATHNAME 兼容接受。
  - 未知变量名报 `getconf: Unrecognized variable 'NAME'` rc1；缺参数/非法选项输出 usage rc2；非法选项报 `getconf: invalid option -- 'x'`；支持 `--`、`--help`、`--version`（`getconf (Novus OS nsh) 1.0`）。
  - `which getconf`/`type getconf` 识别为 shell builtin，`help getconf` 输出用法与变量说明。

## 测试与差分

- 主机 GNU 差分（probe 重建 exit=0）：通过 `/home/user/.novus-tools/novus-probe` 对 bash 5.1.16、GNU awk 5.1.0 与 findutils 4.8.0 差分验证导出语义、只读算术路径、awk 字段重建/`-f`/相对输入/`match()`/`ARGC`、`printf %T`、`find` 多起点；`touch --help`/`help touch` 按 nsh 自身无 utime 说明断言；`getconf` 按 Novus 常量与 nsh 用法文案断言。
- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_690_export_readonly_awk_find_getconf` / `n690.*` 断言，更新 5 条 `r670.awk.help` MD5/字节数断言（529→543 字节，MD5 `d8649e7c8d15d25670f174df245b4df0`）与 1 条 `n677.touch.help_bytes`（1644→691）；checks 14186→14231，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL；无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/arith.rs` | 1025 | `f8b428344e8b3e89fbce3b7061e78bd9` |
| `apps/src/shell/awk.rs` | 1848 | `48a6c600b361dd8262a6dc0af9958a27` |
| `apps/src/shell/cmds.rs` | 18239 | `3e32c61889369ef58069fba5dda19481` |
| `apps/src/shell/help.rs` | 97 | `b5381c662120c0d2f6df4d77afec50c1` |
| `apps/src/shell/mod.rs` | 2257 | `c08d982b9796347713e0d0d73fb4ef2b` |
| `apps/src/shell/search.rs` | 3331 | `e05b4645f3cc326475609b805ddf1c2d` |
| `apps/src/shell/sed.rs` | 5413 | `f9e40d3eee6da506de9c6ce8045a3460` |
| `scripts/shell-exec-selftest.rs` | 25531 | `80c474909d863b805a3de6092256964e` |
