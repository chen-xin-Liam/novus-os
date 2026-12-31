# 第 564 批：nsh `xargs` 输入 NUL 语义与 `od -A` 多字符参数修复

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`e87e53b488874e223ff1154b953c08fdd0067c37`（第 563 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 125`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/xargs.rs`：1519 行，MD5 `b86df36ba508b5bc2f4ad0c83e24a206`（+76/-19 行）。
- `apps/src/shell/od.rs`：2499 行，MD5 `e8dbf6de533256ee66d336decd86c1bd`（+10/-2 行）。
- `scripts/shell-exec-selftest.rs`：10506 行，MD5 `dad67b03b7f5c53a379a11547ba921ef`（+11 行）。

## 修复项

1. **`xargs -d` 非 NUL 分隔符下的输入 NUL**：GNU 8.32 在每个分隔项中是按 C 字符串处理，遇到首个 NUL 就截断该项且不打印警告。此前 `parse_delim` 把 NUL 原样放进参数，导致命令行带 NUL 或截断结果不同。新增 `delim_item_len`，在 `delim != 0` 时于 `STORE.data` 中查找首个 NUL 并以此截断 item（包括 EOF 哨兵比较）；`-0`/`-d '\0'` 仍按 NUL 正常分隔，不受影响。
2. **`xargs -I` 行模式下的输入 NUL**：GNU 对每条物理行按 C 字符串处理：遇到首个 NUL 时只打印一次 `xargs: WARNING: a NUL character occurred in the input.  It cannot be passed through in the argument list.  Did you mean to use the --null option?`，该项在该 NUL 处截断，但同一行 NUL 之后的引号/反斜杠转义仍参与语法检查（如 `a\0'b\n` 仍报 `unmatched single quote` 并 rc1，`a\0'b'\n` 正常输出 `[a]`，`a\0\\\nb\n` 仍按续行处理并输出 `[a]`），后续行继续处理。此前 `parse_replace_lines` 遇到 NUL 既不截断也不警告（或早先版本直接丢弃尾部并吞掉引号错误）。新增 `warned_nul`/`trunc` 状态，逐字节继续解析语法但不再向 item 追加内容，并只警告一次；首字节为 NUL 时输出空项 `[]`。
3. **`od -A`/`--address-radix` 多字符参数**：GNU 只读取第一个字符并忽略其余字符（`-Ad2` 等同 `-Ad`、`-Axf`/`-Axxxx` 等同 `-Ax`、`-Anx` 等同 `-An`）；非法首字符报错只打印首字符（`-Aqxyz` 报 `invalid output address radix 'q'`）。此前 `set_radix` 要求 `arg.len() == 1`，导致 `od -Ad2`、`-Axf` 等传统可运行命令被拒绝。现在改为仅检查非空参数首字节，并让诊断输出首字符。
4. **新增自测**：`shell-exec` 增加 11 条用例：`xargs.delim_nul_cut`、`xargs.delim_nul_cut_lines`、`xargs.I_nul_warn`、`xargs.I_nul_quotes`、`xargs.I_nul_unmatched`、`xargs.I_nul_cont`、`xargs.I_nul_empty_first`，以及 `od.addr_multi_dec`、`od.addr_multi_hex_ignored`、`od.addr_multi_bad_first`、`od.addr_long_multi`。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5616 checks, 0 failures`（上批 5605，+11；日志 `/home/user/.novus-tools/shell-exec-564.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-564.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-564.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-564.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- GNU coreutils 8.32 差分（`LC_ALL=C`，`/home/user/.novus-tools/fuzz_shell564.py`，日志 `/home/user/.novus-tools/fuzz-shell564.log`）：**310 组 0 差异**，含 300 组 `od` 随机选项/数据组合（覆盖 `-Ad2/-Axf/-Axxxx/-Ad-x/-Ao2/-An2/-A2` 等）与 10 组 `xargs -d/-I` NUL/引号/续行场景。

## 边界与未完成项

- `xargs -I` 中若占位符位于词中间且该项被 NUL 截断，GNU 会把占位符后的固定后缀一并丢掉（如输入 `a\0b\n`、`xargs -I % echo X%Y` GNU 输出 `Xa`），nsh 输出 `XaY`；该处 GNU 行为属其 C 字符串截断边界，nsh 保留语法一致的后缀拼接。
- 全批尚未覆盖 `xargs` 其他 GNU 长诊断/`--help/--version` 文案、`od` 其他长选项缩写等；本批无 UI 改动，未做 QEMU 截图；当前为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
