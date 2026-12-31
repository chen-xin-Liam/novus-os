# 第 541 批：nsh `sed` 支持 `s///` 大小写转换转义

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch541.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 101`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 540 批 `fffd14c58a09a2e3e5095aca52e51047a3022af1`（`nsh: sed 支持 GNU 相对范围地址 +N/~N`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU `s///` 替换大小写转换 `\U`/`\L`/`\u`/`\l`/`\E`

- 文件：`apps/src/shell/sed.rs`（4074 行、133743 B，MD5 `7d35fdf210e1b50cefbf715765492f44`）；`scripts/shell-exec-selftest.rs`（9112 行、564052 B，MD5 `d28c0372c2f55c1ec40f53e93f0f290d`）。
- 实现：新增 `append_repl_chunk` 与替换状态 `mode`（0 无 / 1 全大写 / 2 全小写）和 `once`（0 无 / 1 下一字符大写 / 2 下一字符小写）；`append_repl` 在解析替换文本时识别 `\U`/`\L`（设置持续大小写模式并清除待处理的 `once`）、`\u`/`\l`（设置下一字符转换）、`\E`（清空模式与 `once`），其余字面量、`\n`/`\t`/`\r`、`\&`、反斜杠转义、`&` 与 `\1`–`\9` 捕获输出均逐字节应用模式与一次性转换。
- 语义：每个匹配替换独立重置状态，全局 `g` 多匹配互不污染；模式与一次性转换叠加顺序与 GNU 一致（`\L\u` 下一字符大写其余小写、`\U\l` 下一字符小写其余大写、`\u\L`/`\l\U` 以后者为准）；支持 `I`/`i` 标志、自定义分隔符 `s#...#`、`-i` 原地编辑及字面量 `&`/`\\`/`\n` 消耗一次性转换。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_541(&mut h)` 调用，新增 `test_shell_posix_541` 36 项（含 setup）。
  - 覆盖：`\U&`/`\u&`/`\L&`/`\l&`、`\E` 重置与中途重置、字面量大小写与连续指令（`\u\L`、`\L\u`、`\U\l`、`\l\u`、`\u\u`、`\l\U`、`\U\L`、无字符 `\u`、`\U\E`/`\l\E`）、捕获组与 `\U`/`\u`/`\E` 组合、`\&`/`\\`/`\n` 消耗一次性转换、自定义分隔符、全局 `g` 单词与字符匹配、`gi` 标志、`-i` 原地；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4560 checks, 0 failures`（上批 4524，`/tmp/sel541_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh541_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan541.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost541.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4560 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem541.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc541.log`）。

## 已知边界

- 大小写转换按字节 ASCII 折叠，未实现多字节 locale 大小写映射；`\u` 等直接放在未识别的转义序列上时按 GNU 逐字节语义处理。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。