# 第 531 批：nsh `sed` 新增 `v` 版本要求检查

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch531.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 91`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 530 批 `dc4c56a23b3f3512c17b870635ef50e6eadc6bb4`（`nsh: sed 新增 -s/--separate 逐文件独立处理`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`v` GNU 版本要求命令

- 文件：`apps/src/shell/sed.rs`（3686 行、119656 B，MD5 `8cffb699e113cd8c5488ddcd8b96a74d`）；`scripts/shell-exec-selftest.rs`（8562 行、528898 B，MD5 `fdbd4f21b1a6ec6699dfc4f25b055b86`）。
- 新增 `C_VERSION = 33` 与解析器 `v` 命令分支：跳过前导空白后读取版本 token，截至空白/`;`/换行/`\r`；空参数视为当前版本直接通过（运行时 no-op），可带地址/范围/`$`/`!`，也可与后续命令以空白或分号连接解析；解析发生在执行前，因此 `-e p -e 'v 4.9'` 或脚本文件中的过新版本不会产生任何输入输出。
- 新增 `version_too_new` 比较器，按 GNU sed 4.8 实测语义与当前版本 `4.8` 比较：接受空、`4.2`、`4.8`、`3.9`、`4`、`4.`、`.8`、`4.7`、`03.9`、`4.08`、`4..2`、`04.8` 等不大于当前版本的形式；拒绝 `4.9`、`10.0`、`4.10`、`4.8.0`、`4.8.1`、`4.8x`、`4.8,1`、`foo` 等过新或非法版本，失败时返回 rc=1 并输出 `sed: expected newer version of sed`。
- 模块文档 Supported commands 增加 `v` GNU version check 说明。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_531(&mut h)` 调用，新增 `test_shell_posix_531` 35 项（setup 与 34 项断言），有效版本接受/拒绝清单逐项与宿主 GNU sed 4.8 对照。
  - 覆盖：无参数、`4.2`/`4.8`/`3.9`/`4`/`4.`/`.8`/`4.7`/`03.9`/`4.08`/`4..2`/`04.8`、无空格 `v4.2`；`v 4.8 p`、`v 4.2; p`、`v; p`、尾部 Tab；`1v`/`1,2v 4.2`/`$v` 地址；`-f` 脚本文件正常与 `v` 位于 `p` 之后；错误路径 `4.9`/`10.0`/`4.10`/`4.8.0`/`4.8.1`/`4.8x`/`4.8,1`/`foo`/`v4.9`、第二个 `-e` 表达式失败、`v 4.9; p` 失败、`-f` 脚本中过新版本失败。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4244 checks, 0 failures`（上批 4209，`/tmp/sel531_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh531_build.log`），二进制生成时间晚于 `sed.rs` 最后修改时间。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan531.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost531.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4244 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem531.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc531.log`）。

## 已知边界

- 版本错误文本采用项目既有简化格式 `sed: expected newer version of sed`，未复刻 GNU 的 `sed: -e expression #N, char M:` / `sed: file ... line N:` 前缀；比较器覆盖 GNU 4.8 实测的常规与边界形式，未实现 glibc `strverscmp` 的全部奇异字符语义。
- `sed` 仍缺 POSIX collating locale；未实现 `--debug`/`--sandbox`/`--follow-symlinks`。
- `nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
