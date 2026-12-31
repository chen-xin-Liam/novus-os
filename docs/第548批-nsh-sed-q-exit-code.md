# 第 548 批：nsh `sed` 支持 `q`/`Q` 退出码参数与非法尾随字符校验

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch548.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 108`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 547 批 `bbc793a600a9796782a43e0a4bc0f8e7bbcfb09a`（`nsh: sed 支持 s///w filename 写文件标志`）；无冲突、无未推送半成品。

## 修复与功能

### `q[exit-code]` / `Q[exit-code]`：GNU 扩展退出码

- 文件：`apps/src/shell/sed.rs`（4526 行、150535 B，MD5 `21e00d30b9db43d61ef9db7b36ad4bd3`）；`scripts/shell-exec-selftest.rs`（9487 行、590107 B，MD5 `ccd6c37e457d6bfba84c0ccf154002d2`）。
- 修复前 `b'q'` / `b'Q'` 只设置 `C_QUIT` / `C_QUITS`，不解析 GNU 的可选退出码：`sed '1q3'` 会被当作后续命令解析或报 `unsupported command`，无法按退出码退出；非法尾随字符也没有 GNU 同文案的 `extra characters after command`。
- `SedCmd` 新增 `exit_code: u8`（默认 0）。解析 `q`/`Q` 时跳过可选空格/制表符，再按十进制逐位累加 `code = (code * 10 + digit) & 255`（任意长度不溢出，结果与 GNU 对 256/300/9999999999999999999 取低 8 位一致）；数字后再次跳过空格/制表符，只接受 `;`、`\n`、`\r`、`#`、`}` 或脚本结束作为分隔，否则报 `sed: extra characters after command`（rc=1）。
- 执行 `C_QUIT` 时仍按 `-n` 语义决定是否自动打印当前 pattern space，然后设置 `r.quit` 与 `quit_all`；`C_QUITS` 不自动打印直接退出。两者在 `runtime_rc == 0` 且退出码非 0 时写入 `runtime_rc`，保留更早的输入读取错误（如前面文件不存在时 rc=2 优先于 `q7`）。退出码经 shell `$?` 返回，256 取模为 0、300 为 44、Q999 为 231，`q9999999999999999999` 为 255。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_548(&mut h)`，新增 `test_shell_posix_548` 26 项（含 setup 与读错误优先），期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照（`/tmp/sel548_run.log`）。
  - 覆盖：裸 `q`、`q3`、`q 3`（允许空格）、`q0`、`q255`、`q256`→0、`q300`→44、超长数字 `q9999999999999999999`→255、第二行 `2q9`、`-n` 下 `q5` 不自动打印、`s///;q7` 先替换再退出、`Q7` 不自动打印、`Q 5`、`Q999`→231；`q3;p`、`q3 ;p`、`q3#note`、`q3 # note`、块内 `1{q3;}` 均按 GNU 接受；非法 `q+3`/`q-1`/`q3p`/`q3 p`/`Q2x` 报 `sed: extra characters after command` rc=1；缺文件 + `1q7` 返回 rc=2 且仍输出可读文件内容。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4781 checks, 0 failures`（上批 4755，`/tmp/sel548_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh548_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan548.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost548.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4781 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem548.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc548.log`）。

## 已知边界

- 退出码只保留低 8 位（GNU 行为），不区分正负号，`q+3`/`q-1` 按 GNU 报额外字符。
- `q`/`Q` 仍受脚本命令上限与行缓冲模型约束；多文件读取沿用既有预加载实现，因此后续不存在的文件名会在执行前计入 rc=2（本批只保证先前读取错误不被退出码覆盖）。
- 仍缺 `--debug`、`--follow-symlinks`、多字节 collating locale 与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
