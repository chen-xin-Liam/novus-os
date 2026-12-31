# 第 530 批：nsh `sed` 新增 `-s`/`--separate` 逐文件独立处理

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch530.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 90`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 529 批 `0df08248b11dba134eaa7ac314d79bbbbeee1769`（`nsh: sed 新增 z 清空 pattern 与 F 打印当前文件名`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`-s` / `--separate` 按文件独立成流

- 文件：`apps/src/shell/sed.rs`（3615 行、117616 B，MD5 `a99b31b229183b8fec9280bda47690e0`）；`scripts/shell-exec-selftest.rs`（8509 行、525773 B，MD5 `06fbcf5fa4f35163d264936dffcd3174`）。
- `cmd_sed` 新增 `separate` 标志，短选项集群解析 `b's'`、长选项解析 `--separate`；`-s` 与 `-n`/`-E`/`-r`/`-z`/`-e`/`-f` 可组合。
- `Loaded` 增加 `Clone, Copy`；`run_script` 新增 `line_start`/`line_count`/`quit_all` 参数，循环边界改为 `line_end = line_start + line_count`，行号改为 `li - line_start + 1`，`$` 地址与 `n`/`N` 的“下一行/末行”判定均以当前文件片段为界，不再跨文件串行；`q`/`Q` 命中时置位 `quit_all`，使 `-s` 下仍按 GNU 语义终止整个 sed 进程。
- 主路径在 `separate` 为真时按已记录的 `SedLine.src`（第 529 批加入的操作数下标）把输入行切分为连续文件片段，每段调用一次 `run_script`：行号、`$`、范围地址状态自然逐文件重置；每次片段前调用 `rt.rewind()` 重置 `R` 读取游标（与 GNU 实测一致）；`WTable` 仍在启动时统一打开/截断，多文件 `w` 共享同一输出文件；缺失文件造成的 `rc=2` 由 `overall` 保留并继续处理后续文件；`N`/`n` 在单文件末尾只结束当前片段，不吞下一文件。
- `-i` 原本即逐文件载入并调用 `run_script`，行为保持独立流；无结尾换行文件的块间换行沿用 `load_input` 既有拼接规则，单文件无结尾换行仍不补换行。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_530(&mut h)` 调用，新增 `test_shell_posix_530` 36 项（setup 与 35 项断言）；期望逐项与宿主 GNU sed 4.8 实测对照。
  - 覆盖：行号按文件重置（与不带 `-s` 的基线对比）、`$p` 逐文件末行、`1,2` 范围、`1p`/`2p`/`1!p`、`=` 行号、`2d`、`s`、`1a` 追加；`F` 与 `2F` 文件名；缺失文件 rc=2 且继续输出、空文件、同一文件两次；单无换行文件、无换行文件后接普通文件、两个无换行文件；`q`/`$q`/`1q`/`1Q`/`$Q` 全局退出；`n`/`N` 跨文件边界重置与奇数行 `N`；`R` 游标逐文件重置、`w` 共享输出、`--separate` 长选项、`-ns` 短选项组合、纯 stdin、file-stdin-file、`-` 出现两次。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4209 checks, 0 failures`（上批 4173，`/tmp/sel530_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh530_build.log`），二进制生成时间晚于 `sed.rs` 最后修改时间。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan530.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost530.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4209 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem530.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc530.log`）。

## 已知边界

- `-s` 未实现 GNU 的 `--debug`/`--sandbox`/`--follow-symlinks` 等选项；`sed` 仍缺 `v` 版本要求命令与 POSIX collating locale。
- `-s` 与 `-i` 同用时走既有原地编辑逐文件路径，未额外处理原地模式下 `q` 跨文件退出语义。
- `nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
