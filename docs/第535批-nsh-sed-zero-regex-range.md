# 第 535 批：nsh `sed` 新增 GNU `0,/re/` 起始范围地址

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch535.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 95`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 534 批 `209108e140da50c9ca3cd2177d60097b9d8c2a40`（`nsh: sed -i 备份后缀支持 * 文件名替换`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：支持 `0,/re/` 范围地址

- 文件：`apps/src/shell/sed.rs`（3918 行、127598 B，MD5 `bb4a85805883492c79f641ccb1d9891d`）；`scripts/shell-exec-selftest.rs`（8770 行、543919 B，MD5 `9749eedbc7deef5be0ecce6bbac1f0c3`）。
- `parse_addr` 原先对所有行号 0 直接报 `invalid line address 0`，导致 GNU 扩展 `0,/re/` 无法解析；现在允许解析出 `A_LINE` 行号 0 并由 `parse_all` 校验：行号 0 只能作为首个地址且第二地址必须是正则（`0,/re/`），单独 `0p`、`0,2p`、`0,$p`、`0,0p` 仍报 `sed: invalid line address 0`（rc=1）。
- 运行时在范围起点判断加入 `zero_start`：每段的首行（`r.lineno == 1`）遇到 `0,/re/` 时直接进入范围匹配并立即用第二地址正则检验同一行。若第 1 行命中结束正则则只匹配第 1 行并结束；若未命中则范围保持到首次命中结束正则，始终未命中则持续到文件末尾；结束后不会重新开启。按 `-s`/`--separate` 分段时每段首行独立生效，`-z` 记录同样适用。
- 同时按 GNU sed 4.8 实测接受非零首地址配行号 0 的第二地址（`1,0p`、`2,0p`，因 `lineno >= 0` 立即结束，只匹配起始行）；`0,0p` 仍拒绝。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_535(&mut h)` 调用，新增 `test_shell_posix_535` 22 项（含 setup）。
  - 覆盖：`0,/a/` 首行命中、`0,/b/` 第二行命中、`0,/c/` 末行命中、`0,/z/` 永不命中匹配全文件、带 `!` 否定、`0,/b/ {p}` 命令组、逗号与命令间带空格 `0 , /b/ p`、`0,/b/d` 删除范围、`-i` 原地删除、同脚本两条 `0,/re/` 范围串联、接在普通 `1p` 之后、`-s` 多文件逐文件重启、`-z` 记录范围、`1,0p`/`2,0p` 兼容，以及 `0p`/`0,2p`/`0,$p`/`0,0p` 四类非法用法报错；期望逐项与宿主 GNU sed 4.8 实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4368 checks, 0 failures`（上批 4346，`/tmp/sel535_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh535_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan535.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost535.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4368 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem535.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc535.log`）。

## 已知边界

- 错误文本采用 nsh 既有简化格式 `sed: invalid line address 0`，未复刻 GNU 的 `-e expression #N, char M:` 前缀与 `invalid usage of line address 0` 措辞。
- 尚未实现 GNU 地址修饰符（`I`/`M`）与 `0,/re/I` 组合；继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
