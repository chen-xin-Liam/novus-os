# 第 536 批：nsh `sed` 地址正则支持 `I` 大小写不敏感修饰符

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch536.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 96`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 535 批 `710a0431b0cd7b513a3f6ecdd479a508317b2532`（`nsh: sed 新增 0,/re/ 起始范围地址`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：地址正则 `/re/I` 大小写不敏感匹配

- 文件：`apps/src/shell/sed.rs`（3932 行、128120 B，MD5 `fac1d5c4284ef26e5de73812226c854c`）；`scripts/shell-exec-selftest.rs`（8816 行、546127 B，MD5 `dd49834793d53f39f1df0e2206a4341f`）。
- `Addr` 结构新增 `ic: bool` 字段；`parse_addr` 解析 `/regex/` 后检查紧随的 `I` 修饰符并置位，同时允许 `/regex/ I` 这种地址与修饰符间带空格/制表符的 GNU 兼容写法（未遇到 `I` 时恢复位置，交给外层正常跳过空白解析命令）；返回 `Addr` 时把 `ic` 传入 `re_search`，复用既有正则引擎的大小写不敏感路径（含字面量、字符类 `[a]`/`[a-z]` 的 ASCII 大小写折叠）。
- 范围地址的两个端点各自保留独立修饰符：如 `/a/,/b/I` 只让结束正则忽略大小写，`/A/I,/b/` 只让起始正则忽略大小写，`/A/I,/B/I` 两端都忽略；与 `0,/re/I` 起始范围、`!` 否定（`/ABC/I!p`）、命令组、删除、`-i` 原地编辑、`-z` NUL 记录均兼容。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_536(&mut h)` 调用，新增 `test_shell_posix_536` 21 项（含 setup）。
  - 覆盖：`/abc/Ip`、`/ABC/Ip`、`/ABC/I!p`、`/ABC/ Ip`（空格后修饰符）、范围结束带 `I`、范围开始带 `I`、两端均带 `I`、范围带 `I` 后否定、`0,/b/Ip`、`0,/B/Ip`、`0,/z/Ip` 不命中覆盖全文件、`0,/z/I!p` 否定为空、字符类 `/[a]/Ip` 同时匹配 `a1`/`A2`、多命令脚本、删除与 `-i` 原地删除、命令组、`/ABC$/I` 与 `/^a/I` 锚点、`-z` 输入；期望逐项与宿主 GNU sed 4.8 实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4389 checks, 0 failures`（上批 4368，`/tmp/sel536_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh536_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan536.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost536.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4389 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem536.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc536.log`）。

## 已知边界

- 仅实现地址修饰符 `I`，未实现多行修饰符 `M`（及 `I`/`M` 组合）；`/xyz/!I` 这类修饰符置于 `!` 之后的 GNU 非法写法仍按未知命令报错，错误文本为 nsh 简化格式。
- 地址仍未支持自定义分隔符（如 `\%re%`）；继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
