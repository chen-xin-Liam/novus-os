# 第 529 批：nsh `sed` 新增 `z` 清空 pattern 与 `F` 打印当前输入文件名

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch529.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 89`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 528 批 `02cfda4c903ee272c12c71c837e45c64f9665356`（`nsh: od 新增 16 字节 x87 long double 支持`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`z` 清空 pattern space

- 文件：`apps/src/shell/sed.rs`（3539 行、115741 B，MD5 `5fe24141bda0f2a5723b71382da59bc7`）；`scripts/shell-exec-selftest.rs`（8447 行、521607 B，MD5 `4cd2594372acde95532943870f439f0e`）。
- 新增 `C_ZAP = 31`，解析器识别 `z` 命令；执行时直接把 pattern 长度 `plen` 置 0，不删除行、不触碰替换成功标志 `subst_flag`（与 GNU 实测一致：`s/a/x/; z; t` 仍会跳转，而 `z; t` 不跳），随后仍按当前 `r.nl`/`r.term` 自动输出空行或空记录。支持地址、否定、`{...}`、`-n`、`-z`、`s` 后处理和无结尾换行的输入。

### `sed`：`F` 打印当前输入文件名

- 新增 `C_FILENAME = 32`，`SedLine` 增加 `src: u16` 记录每行来源：隐式 stdin 为 `NONE16`，否则保存 `cmd.argv` 的操作数下标；`RunCtx.src` 随 `n`/`N` 读取下一行（含跨文件读取）更新，从而 `N`/`n` 跨文件时输出新文件对应名称。
- `F` 通过 `emit_piece(..., true)` 输出当前输入名：隐式 stdin 或显式 `-` 操作数输出 `-`，文件操作数按命令行原样（相对路径保持相对路径）输出，`-z` 下使用 NUL 终止符；`-i` 临时输出流下写入待替换文件（与 GNU 行为一致），并支持地址、否定、命令组和管道组合。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_529(&mut h)` 调用，新增 `test_shell_posix_529` 32 项（setup 与 31 项断言）；旧 `sed.unsupported_cmd` 原用 `sed 'z'` 触发“不支持命令”，因本批 `z` 已实现，改为仍不支持的 `sed 'u'`。新用例覆盖：`z` 基本/`-n p`/行地址/否定/`$`/`t` 标志两种状态/后续 `s`/命令组/`a` 追加/`-z` NUL/无结尾换行；`F` stdin/`-n`/单文件/多文件/混入 stdin/显式 `-`/地址/否定/`s`/组/同文件 `N`/跨文件 `N` 与 `n`/无结尾换行/`-z`/`-i`/相对路径/与 `z` 同用。期望逐项与宿主 GNU sed 4.8 实跑输出对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4173 checks, 0 failures`（上批 4141，`/tmp/sel529_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh529_build.log`），二进制生成时间晚于 `sed.rs` 最后修改时间。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan529.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost529.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4173 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem529.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc529.log`）。

## 已知边界

- `sed` 仍未实现 `v` 版本要求命令与 POSIX collating locale；未对 `z`/`F` 后的非法尾随字符做 GNU 同款“extra characters after command”拒绝。
- `nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
