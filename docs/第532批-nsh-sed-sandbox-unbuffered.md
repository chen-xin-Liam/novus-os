# 第 532 批：nsh `sed` 新增 `--sandbox` 与 `-u`/`--unbuffered`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch532.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 92`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 531 批 `55aa4a9ba7e7b5f7e43ad7064f6065eb7f625bdc`（`nsh: sed 新增 v 版本要求检查`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`--sandbox` 禁止外部命令与文件读写

- 文件：`apps/src/shell/sed.rs`（3709 行、120685 B，MD5 `867ca510f06f2ad7266b23523b24730d`）；`scripts/shell-exec-selftest.rs`（8614 行、532294 B，MD5 `8bcfa8732fd12d6ff281dd712a508b6a`）。
- `cmd_sed` 解析长选项 `--sandbox` 并传入 `ParseCtx.sandbox`；解析器在 `e`（带参/不带参）、`r`/`R`/`w`/`W` 以及 `s///e` 的 `e` 标志处直接以 `e/r/w commands disabled in sandbox mode` 失败返回 rc=1。
- 检查发生在脚本解析阶段且早于 `WTable::open_all`，因此被拒绝的 `w` 命令不会打开/截断目标文件；`a`/`i`/`c`/`F`/`z`/`v`/普通 `s`/`-i`/`-f` 正常脚本在 sandbox 下仍可用，与宿主 GNU sed 4.8 实测一致。

### `sed`：`-u` / `--unbuffered` 兼容选项

- 解析短选项 `u` 与长选项 `--unbuffered` 并作为兼容空操作（nsh 输出本就无 stdio 缓冲）；可与 `-n`、`-s`/`--separate`、`--sandbox` 组合，且不影响未启用 sandbox 时的 `e` 等 GNU 扩展命令。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_532(&mut h)` 调用，新增 `test_shell_posix_532` 30 项（setup 与 29 项断言）。
  - 覆盖：sandbox 下 `s`、`-n p`、`a`、`F`、`z`、`v`、`s///I`、`-i` 原地编辑、`-f` 正常脚本均通过；`e echo hi`、裸 `e`、`s///e`/`eI`/`Ie`、`r`、`R`、`w`、`W`、命令组内 `w`、`-f` 脚本内 `r`、多命令脚本中途出现 `e` 均被解析期拒绝且无输出；`w` 目标文件在拒绝后保持原内容不被截断；`-u`、`--unbuffered`、`-nu`、配合 sandbox/separate、非 sandbox 下 `e` 仍可用、`-u --sandbox e` 被拒绝。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4274 checks, 0 failures`（上批 4244，`/tmp/sel532_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh532_build.log`），二进制生成时间晚于 `sed.rs` 最后修改时间。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan532.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost532.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4274 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem532.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc532.log`）。

## 已知边界

- sandbox 错误文本采用既有简化格式 `sed: e/r/w commands disabled in sandbox mode`，未复刻 GNU 的 `-e expression #N, char M:` 前缀；只拒绝 GNU sed 4.8 实测的 `e`/`r`/`R`/`w`/`W` 与 `s///e`，未额外限制 `--follow-symlinks` 等未实现选项。
- `--unbuffered` 仅为兼容接受选项，nsh 本身输出即时写 sink，无缓冲刷新语义差异。
- `sed` 仍缺 POSIX collating locale 与 `--debug`/`--follow-symlinks`；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
