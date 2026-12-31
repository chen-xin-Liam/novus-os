# 第 539 批：nsh `sed` 新增 GNU `first~step` 步长地址

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch539.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 99`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 538 批 `b1fb4f7136a64148cbbb79418082ea90360b8606`（`nsh: sed 新增多行修饰符 M`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU 步长地址 `first~step`

- 文件：`apps/src/shell/sed.rs`（3994 行、130646 B，MD5 `d9b879d83f047c2a4f5ce7edb81b9436`）；`scripts/shell-exec-selftest.rs`（8982 行、556107 B，MD5 `846d697494327c027206495f873c935a`）。
- 地址解析：新增 `A_STEP` 地址类型与 `Addr.step` 字段；`parse_addr` 在解析数字后识别 `~` 并继续解析步长数字，支持 `first~step`、`0~step`（仅匹配 step 的倍数）、`first~0`（仅匹配 first 行）以及 GNU 允许的省略步长写法 `2~p`/`2~,5p`（步长按 0 处理）。
- 校验：`0~0` 作为首地址按 GNU 行为报 `sed: invalid line address 0`（rc=1），`0~N`（N>0）合法；`0~0` 作为范围第二地址时允许并由匹配函数立即结束范围，与 GNU `1,0~0p`、`2~2,0~0p` 行为一致。
- 运行时匹配：`addr_matches` 实现 A_STEP 匹配（`first==0, step==0` 匹配任意行；`step==0` 匹配 `lineno == first`；否则 `lineno >= first && (lineno-first) % step == 0`）；范围起点与终点均可用步长地址，起点命中且第二地址立即命中（`A_STEP`）时当行关闭范围；支持 `!` 取反、命令组、多命令、`-s` 逐文件重置行号、多文件连续行号、`N` 推进后的行号、`-i` 原地删除、`-e` 多脚本及 stdin。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_539(&mut h)` 调用，新增 `test_shell_posix_539` 44 项（含 setup）。
  - 覆盖：`1~2`/`0~2`/`2~2`/`3~0`/`2~0`/`11~2`/`12~2`/`1~1`/`0~1`/`4~2`/`2~100`、前导零 `1~02`/`01~2`、省略步长 `2~p`/`2~x`/`2~,5p`、取反、命令组、分号多命令；范围 `2~2,$`、`2,2~2`、`2,1~2`、`2~2,3`、`1~2,7`、`0~3,$`、`2~2,2~2`、`2~2,1~2`、`1~2,4`、`2~0,9`、`2~2,0~0`、`1,0~0`；`N` 行号推进、删除、`-s` 重置、多文件连续、stdin、`-e` 与 `-i`；错误 `0~0p`/`0~0,$p`；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4483 checks, 0 failures`（上批 4439，`/tmp/sel539_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh539_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan539.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost539.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4483 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem539.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc539.log`）。

## 已知边界

- 超大 first/step 数字按 u32 饱和处理，未复刻 GNU 对溢出数值的精确诊断文本；步长地址的匹配按当前记录行号（含 `N` 合并后的行号）计算，与 GNU 一致。
- 继续缺少相对范围地址 `addr,+N`/`addr,~N`、`--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。