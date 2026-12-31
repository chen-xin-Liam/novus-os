# 第 562 批：补齐 nsh `head`/`tail` 计数后缀与溢出检查、`wc` 列宽对齐

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`33058a042bdee9c3ee046eb72723596cff980746`（第 561 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 123`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/cmds.rs`：8815 行、303106 B，MD5 `C215C7F670D7AA6172B3DDBBC7144109`。
- `scripts/shell-exec-selftest.rs`：10395 行、679411 B，MD5 `630C5678521C91885FD098E731B15270`。

## 修复项

1. **`head`/`tail` 计数支持 GNU 后缀乘数**：此前 `-n 1k`、`-c 1KB`、`--bytes=1kB` 等都被当成非法数字拒绝。现在 `signed_num` 在数字后解析 GNU coreutils 同款后缀：`b` = 512 字节，`k`/`K`/`KiB` = 1024，`kB`/`KB` = 1000，`m`/`M`/`MiB` = 1024²，`mB`/`MB` = 1000²，`G`/`GiB`/`GB`、`T`/`TiB`/`TB`、`P`/`PiB`/`PB`、`E`/`EiB`/`EB` 同理；`B`、`kb`、`KIB`、`g`、`t`、`Z`、`Y` 等非法/溢出大小写仍拒绝。乘数同时适用于 `-n`/`-c`、`--lines`/`--bytes`、`-N` 历史写法与 `+N`/`-N` 符号。
2. **计数解析改为带检查的算术**：原 `signed_num` 用 `v = v * 10 + digit` 无溢出检查，`head -n 99999999999999999999` 在 release 下会回绕成一个很小的数并“成功”截断；现在数字累加与后缀相乘都走 `checked_mul`/`checked_add` 并校验 `usize` 范围，溢出统一按 `invalid number of lines/bytes` 拒绝（rc2 + usage），不会误输出。
3. **`wc` 数值列按 GNU `compute_number_width` 对齐**：此前多文件/多列输出为 `2 2 4 a`、`1 1 10 b`，GNU 8.32 为 ` 1  1  2 a`、` 1  1 10 b`。现在新增 `wc_decimal_width`/`wc_put_padded` 与 `wc_number_width`：
   - 宽度取所有常规文件 `stat` 大小之和的十进制位数；
   - 管道/非正则输入与目录等非正则项按 GNU 规则将最小宽度提升到 7；
   - `nfiles == 1 && 选中的数值列数 == 1` 时保持宽度 1（所以 `wc -l file` 无前导空格，而 `wc file`、`wc -l f1 f2`、`wc -lc file` 按列宽右对齐）；
   - 各数值列右对齐、列间仍为单个空格，`total` 行参与同一宽度；`wc --lines --words /c.txt` 等既有用例的期望同步为对齐后的 ` 4  4 /c.txt`。
4. **保留 nsh 目录/缺失文件诊断语义**：`wc /dir` 仍输出 `wc: /dir: is a directory` 并跳过该文件（GNU 8.32 会打印 0 行并告警）；仅列宽计算按 GNU 将目录视作非正则输入，因此 `wc -l /dir /file` 的输出列为 7 宽，与 GNU 的列宽一致。
5. **新增/更新自测**：`shell-exec` 增加 7 条 `wc.align.*` 列宽用例和 14 条 `head.suffix.*`/`tail.suffix.*`/`bad.overflow`/`bad.suffix` 用例，并更新 `wc.all`、`wc.long_combo`、`wc2.dir.and.file` 三条既有期望。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5567 checks, 0 failures`（上批 5546，+21；日志 `/home/user/.novus-tools/shell-exec-562.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-562.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-562.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-562.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- GNU coreutils 8.32 差分（`LC_ALL=C`）：
  - `/home/user/.novus-tools/fuzz_headtail562.py`：58 组有效后缀/符号/长选项命令 **0 差异**；7 组非法/溢出命令全部被拒绝且输出 `invalid number` + usage（日志 `fuzz-headtail562.log`）。
  - `/home/user/.novus-tools/fuzz_wc562.py`：22 组单文件、多文件、多种列组合、整数位数边界、stdin 与 `-` 混合命令 **0 差异**（日志 `fuzz-wc562.log`）。
  - `/home/user/.novus-tools/fuzz_headtail561.py` 回归：242 组 **0 差异**（日志 `fuzz-headtail561-regress562.log`）。

## 边界与未完成项

- 非法计数的退出码/诊断保持 nsh 既有风格（rc=2 并输出 usage，GNU 为 rc=1 且不输出 usage）；有效计数与输出完全一致。
- `wc` 仍不支持 `--files0-from` 与 `--help`/`--version`；stdin 为普通重定向文件（`wc < file` 多列）时 nsh 按非正则输入取 7 宽，GNU 会 `fstat` 到文件大小取更小宽度；nsh 对目录/缺失文件仍跳过该行，GNU 8.32 会为目录打印 0 计数行。
- `head`/`tail` 仍未实现 `--help`/`--version` 全文与 `tail -f/-F` 跟随模式。
- 仍保留之前未做项：8 MiB 系统卷 staging 余量、浏览器其它 scheme/URL 缺口、kernel/fs 显式 TODO 降级路径、非理想设备宿主机用例、UI 交互截图缺陷、长会话反复开关窗口键盘失效定位。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。
