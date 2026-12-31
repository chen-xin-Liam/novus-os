# 第 685 批：诊断与输出对齐及 hash 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 对齐 `echo`、`printf`、`diff`、`shift`、`unalias`、`umask`、`tail`、`history` 的 GNU coreutils 8.32 / bash 5.1 诊断与退出码。
2. 按 `templates/shell-command/README.md` 开发手册新增 `hash` 内建。

## 修复缺陷（共 16 项，按可验证行为族计）

### 输出与数值诊断（5 项）
1. `echo` 不再把 `--` 当作选项终止符：`echo --` 输出 `--`，`echo -- hello` 输出 `-- hello`，`echo -n --` 输出两字节 `--`，`echo -e -- 'a\tb'` 正常展开。
2. `printf` 整数转换按原始操作数区分 GNU 诊断：`0x...` 报 `: invalid hex number`，`0` 后紧跟数字报 `: invalid octal number`，其余（含 `0X1g`、`-08`、`+08`、`' 08'`）保持 `: invalid number`。
3. `printf` 非法整数前缀不再丢失负号：`-0x1g` 输出 `-1`、`-12abc` 输出 `-12`，诊断仍为 `invalid number`。
4. `printf` 格式串与 `%b` 中 `\x` 缺十六进制数字时向 stderr 输出 `printf: missing hex digit for \x`，`\u`/`\U` 缺位输出对应 `missing unicode digit for \u`/`\U`，字面反斜杠序列保留且 rc0；已有至少一位数字时不告警（`\x1`→0x01、`\u12`→0x12）。
5. `diff -U x`/`diff -U -1` 非法上下文长度诊断去掉 ` value` 一词，输出 `diff: invalid context length 'x'` / `'-1'` 与 `Try 'diff --help'`，rc2。

### 参数解析与命令诊断（4 项）
6. `shift -1` 等负数纯数字计数输出 `shift: -1: shift count out of range` rc1；`shift +1` 正确接受；`shift -x` 仍报 `shift: -x: numeric argument required` rc2。
7. `unalias` 无参 usage 改为 `unalias: usage: unalias [-a] name [name ...]`，与 bash 对齐。
8. `tail --retry` 与唯一前缀 `--r` 被识别为合法长选项，解析时输出 GNU 警告 `tail: warning: --retry ignored; --retry is useful only when following` 后正常执行；`--retry=x` 仍报 `doesn't allow an argument` rc1。
9. `history` 非法选项 `history -Z` 报 `history: -Z: invalid option` 与 usage rc2；非数字 `history x` 报 `history: x: numeric argument required` rc1。

### umask 行为与边界（4 项）
10. `umask 7777`/`1777`/`2777` 等 4 位八进制输入按权限位归一化为 `0777`，不再出现越界掩码。
11. `umask -S 022` 在成功设置 mode 后输出 symbolic 形式 `u=rwx,g=rx,o=rx`；`umask -p -S 022` 同样打印 symbolic；`umask -p 022` 保持静默。
12. `umask` 符号模式改为 GNU 逐字节诊断：非法字符报 ``umask: `q': invalid symbolic mode character``，非法操作符报 ``umask: `q': invalid symbolic mode operator``；`u+X` 拒绝字符 `X`；缺字符尾（`umask u=r,`、`umask ''`、`umask u`）按 GNU 输出原始 NUL 字节诊断并 rc1。
13. 修复 `umask ''` 因空 mode 索引 `mode[0]` 触发的 panic，改为正常诊断 rc1。

### history 列表与删除（3 项）
14. `history [n]` 仅显示最后 n 条历史（`0` 不输出，超过总数显示全部）。
15. `history -c` 清空历史；`history -c extra` 清空并 rc0。
16. `history -d offset` 删除指定条目（1-based 正偏移、负数倒数）；`0`、非数字、越界报 `history: VAL: history position out of range` rc1；缺少参数报 `history: -d: option requires an argument` 与 usage rc2。

## 按开发手册新增功能（1 项）

- `hash` 内建（`apps/src/shell/cmds.rs` 内 `cmd_hash`、`HASH_USAGE`、`HASH_HELP`、`hash_put_hits`、`hash_list_reusable`，`BUILTINS` 在 `history` 后追加 `("hash", cmd_hash)`，`help.rs` 追加 `hash` 主题并更新 `history` 主题；`mod.rs` 增加 `HASH_MAX=16`、`HASH_NAME_MAX=48`、`HASH_PATH_MAX=96` 及 Shell 哈希表字段与方法）：
  - 空表时 `hash` 输出 `hash: hash table empty`；已注册命令解析为 `/Novus/bin/<name>.nuc`，列表输出 `hits\tcommand\n   0\t/Novus/bin/browser.nuc` 形式。
  - 支持 `hash -p PATH NAME` 记录、`hash -t NAME` 查路径（缺失报 `hash: NAME: not found` rc1）、`hash -d NAME` 删除、`hash -r` 清表、`hash -l` 输出 `builtin hash -p PATH NAME`。
  - 内建名（如 `hash cd`）成功 no-op；未知名称报 `hash: NAME: not found` rc1；非法选项 `-X` 报 `hash: -X: invalid option` 与 usage rc2；`--help` 输出 `HASH_HELP` rc0。
  - `which hash` 返回 builtin，`help hash` 输出版本化用法主题。

## 测试与差分

- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- GNU 差分：主机 coreutils 8.32 / bash 5.1.16 (LC_ALL=C) 对照 `echo --`、`printf` 整数诊断/负号/缺位告警、`diff -U` 上下文诊断、`shift -1/+1`、`umask` 归一化/-S/符号诊断（含原始 NUL 字节）、`tail --retry`、`history` 选项诊断逐字节一致（bash stderr 的 `bash: line 1: ` 前缀差异除外）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_685_diag_echo_printf_umask_hash` / `n685.*` 断言，更新 3 条既有断言（`unalias` usage、`umask 7777`、`umask` bad symbolic）；checks 13886→13950，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/cmds.rs` | 17108 | `f01719f2cd2a77ce02f256e36a5e0055` |
| `apps/src/shell/diff.rs` | 4187 | `ffb5e64e319c65c23da92b21070864fd` |
| `apps/src/shell/help.rs` | 91 | `b4fda288d97beb4041a0aca1237b58e9` |
| `apps/src/shell/mod.rs` | 2163 | `2864cfc70fe19e31f82f37f0da4fa56e` |
| `apps/src/shell/umask.rs` | 253 | `b1a2f3a701007bb8f14c6bb862ae3c1e` |
| `scripts/shell-exec-selftest.rs` | 24998 | `25a73fbd7cb750aaf2cf08aed2a8b068` |