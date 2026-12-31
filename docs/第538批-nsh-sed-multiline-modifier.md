# 第 538 批：nsh `sed` 新增多行修饰符 `M`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch538.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 98`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 537 批 `967cb247e852fe5b0d1aca61ff9e37ca7ad03827`（`nsh: sed 地址正则支持自定义分隔符`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：正则多行修饰符 `M`（地址与 `s///`）

- 文件：`apps/src/shell/sed.rs`（3967 行、129436 B，MD5 `ce7ff2abbd12d2555776c13effa24f12`）；`scripts/shell-exec-selftest.rs`（8912 行、551467 B，MD5 `3d4d6a8d59c102d08abeb2fde22b2606`）。
- 地址解析：`Addr` 增加 `ml` 字段，`parse_regex_addr` 的修饰符解析改为循环，支持 `/re/M`、`/re/MI`、`/re/IM`、重复修饰符（`/re/MM`）及空白分隔（`/re/ M`、`/re/M I`）；`addr_matches` 将 `ml` 传入 `re_search`，范围两端修饰符独立生效。
- 正则语义：`MatchState` 增加 `ml` 标志；开启 `M` 后，`^` 与 `$` 匹配模式空间内嵌换行边界（`K_BOL` 允许前一字节为 `\n`，`K_EOL` 允许当前字节为 `\n`）；`.`（`K_ANY`）与否定字符类（`parse_class` 通过 `ReNode.pad` 记录否定属性）不匹配 `\n`；正字符类如 `[[:space:]]` 与字面 `\n` 仍可匹配换行。未开启 `M` 时保持原有单行语义（`.` 与 `[^x]` 匹配换行）。
- `s///` 标志：新增 `m`/`M`（GNU 两者均接受）写入命令标志位 bit16，`do_substitute` 将其传给 `re_search`，支持 `s/^b/B/M`、`s/^b/B/m`、`s/^/X/Mg`、`s/^b/B/MI` 等组合，并兼容 `p`、`g`、`i`、`-i` 原地编辑。
- 修复 `0,/re/` 与 `N`/`n` 组合的起始范围状态：原先以 `r.lineno == 1` 判定零起点，`N` 把下一行并入模式空间后会更新 `r.lineno` 为 2，导致首行执行 `N;0,/^b/Mp` 时范围无法启动；现改为每条命令独立的 `zero_started` 状态，在首次实际求值该零起点范围时启动并只启动一次，兼容被分支/分组跳过后在后续行首次执行及 `n`/`N` 改变行号的情况。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_538(&mut h)` 调用，新增 `test_shell_posix_538` 28 项（含 setup）。
  - 覆盖：`M` 下 `^`/`$` 内嵌换行边界、`.` 与 `[^x]` 不匹配换行、`[[:space:]]` 与字面 `\n` 匹配换行、无 `M` 对照；地址 `/^b/ Mp`、`/^b/IM`、`/^b/MI`、`/^b/MM`、`/^b/M Ip`、`N;0,/^b/M`、`\%^b%M` 与范围 `/^b/M,/^c/M`；`s///` 的 `M`/`m`、行尾锚点、全局替换、点号、`MI`/`IM` 组合及 `-i` 原地替换；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4439 checks, 0 failures`（上批 4411，`/tmp/sel538_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh538_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan538.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost538.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4439 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem538.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc538.log`）。

## 已知边界

- 地址修饰符仅支持大写 `M`/`I`（与 GNU 地址语法一致），`s///` 同时接受 `m`/`M`；未实现的反斜杠修饰符组合诊断与多字节 locale 大小写折叠仍按字节 ASCII 处理。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。