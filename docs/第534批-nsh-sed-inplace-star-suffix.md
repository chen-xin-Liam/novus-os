# 第 534 批：nsh `sed` 支持 `-i` 备份后缀中的 `*` 文件名替换

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch534.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 94`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 533 批 `81f9e5d765a28b287689aac3dfe04bbeac77d2cc`（`nsh: sed 新增 l 转义列举与 -l/--line-length 行宽`）；无冲突、无未推送半成品。

## 修复与功能

### `sed -i`：备份后缀 `*` 按输入文件名展开

- 文件：`apps/src/shell/sed.rs`（3900 行、126601 B，MD5 `3fd0354f649d96fbcba08a3a94fe98b6`）；`scripts/shell-exec-selftest.rs`（8723 行、541441 B，MD5 `194d4a16864ee938da45ea18ce311744`）。
- 原先 `run_in_place` 只把 `-i[SUFFIX]`/`--in-place[=SUFFIX]` 的 suffix 直接拼到绝对路径末尾，遇 suffix 中的 `*` 会生成字面星号，无法实现 GNU sed 的前缀/嵌名备份。现新增 `expand_star_suffix`：逐字节扫描 suffix，普通字节原样复制，每个 `*` 替换为命令行输入操作数 `name` 的完整字节（保留相对/绝对路径及子目录），结果经 `shell.abs_path` 解析为绝对路径后用于 rename。
- 不含 `*` 的 suffix 保持原有 `build_appended(abs_bytes, sfx)` 行为；空 suffix 仍不备份；多个 `*` 均替换；展开结果超过 `PATH_MAX` 沿用 `File name too long` 错误（rc=4）并清理临时文件；备份 rename 失败沿用 `sed: cannot rename <operand>`（rc=4），原文件与内容保持不变。
- 与原有 `-i` 多项行为兼容：支持短选项附着 `-ibak_*` / `-i*.bk`、长选项 `--in-place=pre_*` / `--in-place=*.orig`、相对与绝对输入操作数、子目录路径、多个输入文件、`-n`/脚本组合；临时文件仍使用同目录 `.nshsedtmp` 独占创建与 rename 替换。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_534(&mut h)` 调用，新增 `test_shell_posix_534` 10 项（含 setup）。
  - 覆盖：相对操作数前缀备份 `bak_*`、长选项 `--in-place='pre_*'`、子目录后缀 `*.bk`、多个 `*`（`pre_*_*_suf`）、已存在前缀目录 `pre_sub` 的前缀备份 `pre_*`（操作数 `sub/f4` 展开为 `pre_sub/f4`）、前缀目录不存在时 rename 失败保留原文件并返回 rc=4、普通 `.bak` 后缀回归、多文件备份、绝对操作数 `--in-place='*.orig'`；成功输出逐项与宿主 GNU sed 4.8 实测一致，失败路径按 nsh 既有简化诊断断言。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4346 checks, 0 failures`（上批 4336，`/tmp/sel534_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh534_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan534.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost534.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4346 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem534.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc534.log`）。

## 已知边界

- 备份 rename 失败诊断仍为 nsh 既有简化文本 `sed: cannot rename <operand>`，未附 GNU 的 `strerror` 细节；展开路径受 `PATH_MAX` 限制。
- 继续缺少 `sed` 的 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
