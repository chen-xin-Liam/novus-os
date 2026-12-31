# 第 540 批：nsh `sed` 支持 GNU 相对范围地址 `+N`/`~N`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch540.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 100`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 539 批 `5a7a1eb...`（`nsh: sed 新增 GNU first~step 步长地址`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU 范围第二地址 `addr,+N` 与 `addr,~N`

- 文件：`apps/src/shell/sed.rs`（4029 行、132487 B，MD5 `6d8b7817852f9ab9a55208f4b266b5fa`）；`scripts/shell-exec-selftest.rs`（9052 行、560498 B，MD5 `830ec52a10640996e7a9a1ddfb4a8c38`）。
- 地址解析：新增 `A_REL_PLUS`/`A_REL_TILDE` 地址类型，`parse_addr(allow_rel)` 仅在范围第二地址位置接受 `+`/`~` 及可选数字（缺省为 0，兼容 `2,+p`/`2,~p` 与逗号后空白 `2, +2p`）；第一地址位置出现 `+`/`~` 报 `sed: invalid usage of +N or ~N as first address`（rc=1）；`0,+N`/`0,~N` 沿用零首地址校验拒绝。
- 运行时语义：新增每命令 `range_end_line` 保存相对范围结束行；`+N` 计算 `start + N`（含 N 行后续行，`+0` 仅当前行）；`~N` 计算 `start + (N - start % N)`（N>0 时到此后的首个 N 倍数行，`~0` 仅当前行）；起始行命中时若当前行已达结束行立即关闭范围，否则保持到行号到达结束行；与步长起始地址（`2~2,+1`、`0~3,+1`、`2~2,~4`）、`!` 否定、命令组、多范围串联、`-e`、`-s` 逐文件重置、多文件连续行号、`N`、删除、`-i` 原地编辑及 stdin 兼容。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_540(&mut h)` 调用，新增 `test_shell_posix_540` 41 项（含 setup）。
  - 覆盖：`+0`/`+1`/`+2`/`+5` 越界、空白、缺省步长、取反、命令组；`~1`/`~2`/`~3`、`2,~4`、`4,~4`（起始已是倍数取下一个倍数）、`8,~4`、`10,~4`、空白、缺省、`~0`、取反、命令组；步长起始配相对结束、多个范围、`-e` 多脚本；`N` 行号推进、删除、`-s` 重置、多文件、stdin、`-i` 原地；`+2p`/`~2p` 首地址错误与 `0,+2p`/`0,~2p` 零地址错误；期望与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4524 checks, 0 failures`（上批 4483，`/tmp/sel540_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh540_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan540.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost540.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4524 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem540.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc540.log`）。

## 已知边界

- `0,+N`/`0,~N` 等非法输入使用 nsh 既有简化错误文本 `sed: invalid line address 0`，未复刻 GNU 的表达式/字符位置前缀与 `invalid usage of line address 0` 措辞。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。