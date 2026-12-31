# 第 542 批：nsh `sed` 支持反斜杠续行 `a`/`i`/`c` 多行文本，并修正 `-z` 下 `a` 终止符

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch542.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 102`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 541 批 `b4034c17270cda352a5dfc45715db448ddeb0376`（`nsh: sed 支持 s/// 大小写转换转义`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU 反斜杠续行多行文本

- 文件：`apps/src/shell/sed.rs`（4108 行、134919 B，MD5 `2d933cb0b6fbfdaf7e40dbaf2aee08bc`）；`scripts/shell-exec-selftest.rs`（9166 行、566804 B，MD5 `92b48c50fe486107eab316572befc4a7`）。
- `parse_text_arg` 扫描文本行时把反斜杠后跟换行视为续行（`\\` 成对跳过，避免 `\\\\` 结尾误续行），继续读取下一行脚本；文本区间保留原始字节，由运行时 `emit_text` 将 `\`+换行解码为换行输出，末尾追加终止符。
- 支持 `a`/`i`/`c` 的 `a\` 换行文本、`a text\` 续行、空续行（末尾空行）、三行以上文本、`-n` 与 `p` 顺序、范围 `c`、`-e` 多脚本、`-f` 脚本文件、`-i` 原地编辑及 `-z` NUL 记录。

### 修正 `-z` 模式下 `a` 文本终止符

- 实测 GNU sed 4.8：`-z` 模式下 `i`/`c` 文本使用 NUL 终止，但 `a` 追加文本始终以换行 `\n` 终止（如 `printf 'a\0b\0' | sed -z 'a X'` 输出 `a\0X\nb\0X\n`）。原 `emit_text` 统一使用记录终止符，`-z` 下 `a` 会错误输出 NUL；现 `emit_text` 接收独立终止符参数，flush_pending 对 `C_APPEND` 固定传 `b'\n'`，`C_INSERT`/`C_CHANGE` 仍用 `ost.term`。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_542(&mut h)` 调用，新增 `test_shell_posix_542` 20 项（含 setup）。
  - 覆盖：单行/两行/三行/空续行/`a text\` 续行 append，多行 insert/change/range change，`-n` 与 `p` 顺序（append/insert），`-e` 多脚本，`-f` 脚本文件，`-i` 原地编辑，`-z` 下多行 append、单行 append（`a X` 以 `\n` 终止）、`i X` 与多行 `c`（以 NUL 终止）；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4580 checks, 0 failures`（上批 4560，`/tmp/sel542_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh542_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan542.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost542.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4580 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem542.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc542.log`）。

## 已知边界

- 文本续行按 GNU 单反斜杠换行规则处理；`a\\` 结尾（双反斜杠）作为文本结束并交给后续命令解析，未额外模拟 GNU 的精确错误字符位置。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。