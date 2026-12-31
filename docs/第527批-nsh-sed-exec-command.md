# 第 527 批：nsh `sed` 新增 `e` 执行命令与 `s///e` 标志

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch527.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 87`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 526 批 `f6040470f8718639e9d84fa6b9734353181dc2ab`（`nsh: sed 新增 P/D/n/N 多行命令`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`e` 执行命令

- 文件：`apps/src/shell/sed.rs`（3516 行、114846 B，MD5 `44bdcedb717e3e0415ba8c39473fb643`）；`scripts/shell-exec-selftest.rs`（8366 行、514958 B，MD5 `b406123595685002c83bae9df6eece3e`）。
- 新增 `C_EXEC = 30`；解析器新增 `b'e'`，按 GNU 语义跳过命令后前导空格、截取到行尾（含分号，分号属于 shell 命令而不是 sed 命令分隔符），裁剪尾部空白/`\r`，空命令（含仅空白）表示“执行 pattern space”；`e` 命令文本存入 `SedCmd.text_off/text_len`，可与地址、否定、`{...}` 命令组、`-n`/`-z`/`-f` 组合。
- 有命令文本的 `e` 通过 `shell.run_subst` 在当前输出流执行命令（不捕获输出、不改 pattern），输出顺序紧跟命令执行点，早于本周期自动输出与 pending 的 `a`/`r`/`R`；`e` 本身不清除 `subst_flag`。
- 无命令文本的 `e` 以及 `s///e` 共用 `exec_replace_pattern`：用自定义 `ExecSink` 将 shell stdout 捕获到 `tmp` 缓冲（上限 `PAT_MAX`），执行后若末尾字节等于当前记录终止符则去掉一个（普通模式 `\n`、`-z` 为 `\0`，与 GNU 实测 `printf 'echo hi\0' | sed -z 'e'` 输出 `68 69 0a 00` 一致），再替换 pattern space；无输出命令（如 `false`）把 pattern 置空并照常自动输出空行。
- `run_script` 参数由 `&Shell` 改为 `&mut Shell`，以调用 `run_subst`；`run_subst` 的快照机制保证 `e` 内的 `cd`/变量改动不泄漏回外层 shell（用例 `printf 'cd /sdx527\n' | sed 'e'; pwd` 验证 cwd 仍为 `/`）。

### `sed`：`s///e` 标志

- 解析 `s` 命令 flags 新增 `b'e'`（`flags` bit3）；替换成功并写入 pattern 后先执行 `s///e` 命令替换 pattern，再置 `subst_flag`，最后处理 `p` 标志（因此 `s///ep` 打印的是命令执行后的 pattern，`-n` 输出一次、非 `-n` 输出两次，与 GNU 一致）。
- 无匹配时不执行命令；`e` 与 `g`/`p`/`i`/`I`/数字标志可组合；`s///e` 后的 `t`/`T` 分支能看到替换成功标志；`-z` 下按 NUL 终止符裁剪规则处理。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_527(&mut h)` 调用，新增 30 项（setup 与 29 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4128 checks, 0 failures`（上批 4098，`/tmp/sel527_run.log`）。
  - 用例覆盖：`e` 无参数执行 pattern（单行、多行命令输出、`-z`、仅空格）、带命令文本（基本、`-n`、无换行输出、前导空格、`true`、带分号多命令）、与 pending/地址/`{...}` 组/后续 `s`/`p` 组合、`-f` 脚本文件、cwd 不泄漏；`s///e` 基本、无换行输出、`ep` 单/双输出、空输出、无匹配、`t` 分支、多行脚本、`eI`/`ei` 组合。期望与宿主 GNU sed 8.32 实跑输出逐项对照。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan527.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh527_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost527.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4128 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem527.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc527.log`）。

## 已知边界

- `exec_replace_pattern` 捕获缓冲上限为 `PAT_MAX`（16384 字节），超长命令输出截断不报错；`tmp`/`pat` 使用模块静态缓冲，`e` 内部再调用 nsh `sed` 等重入场景未保证隔离。
- nsh 的 shell stdout/stderr 共用统一输出模型：`ExecSink` 将 `write_err` 转发给外层输出，但部分命令诊断仍走普通写路径，失败命令的 stderr 可能混入捕获结果；未完全复刻 GNU 独立 stderr 管道。
- `sed` 仍不支持 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
