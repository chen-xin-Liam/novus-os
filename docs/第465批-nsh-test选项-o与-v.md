# 第 465 批：nsh `test`/`[` 支持 `-o NAME` 查询 `set -o` 状态与 `-v NAME` 判断变量/位置参数是否已设置

## 一、问题（对照本机 msys bash 5.3 C.utf8 实测，`probe465.sh`）

第 462/463 批给 nsh 加上了 `set -e`/`-u`/`-o pipefail`/`-x` 之后，`test` 的 `-o NAME` 仍写死返回假（代码注释还是「No shell options exist, so every `-o name` question is false」），`[ -o errexit ]` 在 `set -e` 后仍为假，属于选项状态与测试内建直接不一致。`test -v NAME`（bash 的「变量是否已设置」测试）则完全未实现，会报 `test: -v: unary operator expected`、状态 2。对照 bash 实测：

- **`test -o NAME`**：`errexit`/`nounset`/`pipefail`/`xtrace` 分别跟随 `set -e`/`-u`/`-o pipefail`/`-x`（开为 0，关为 1）；`set -o` 与 `set +o` 均生效；未知名字、大小写不同（`ERREXIT`）、空串都返回 1，不报用法错误；`[ -o nounset ]` 同样可用；`$(...)` 内 `set -e` 按 nsh/bash 规则被清掉（`test -o errexit` 得 1），`pipefail` 继承（得 0）。
- **`test -v NAME`**：未设置返回 1，已设置（包括空值 `v=`）返回 0，`unset` 后回到 1；覆盖 `HOME`/`PWD`/`IFS` 等已设置变量；空参数、`foo-bar`/`a.b`/`a[0]` 这类非合法标识符返回 1；全数字参数按位置参数处理：`$0` 恒为已设置（`0`、`-0`、`+0`、`00` 都为 0），`set -- alpha beta` 后 `1`、`2`、`01`、`+1` 为 0，`3`、`9`、`-1` 为 1，`set --` 后 `1` 为 1；`test ! -v NAME` 可否定；可与 `-a`/`-o` 组合（`test -v a -a -v HOME`、`test -v a -o -v nope`、`test ! -o errexit`）；`set -u` 下测试未设置变量不触发 unbound 错误。

## 二、改法

### `apps/src/shell/cmds.rs`

- 把 `set -o`/`set +o` 的四个选项名提到模块级 `SHELL_OPT_NAMES: [&[u8]; 4] = [errexit, nounset, pipefail, xtrace]`，新增 `shell_opt_get(shell, name) -> Option<bool>` 与 `shell_opt_set(shell, name, on) -> bool`（未知名字返回 `None`/`false` 且不改状态）。
- `cmd_set` 的 `-o`/`+o` 列表与 `set -o NAME`/`set +o NAME` 改为复用这两个 helper，删掉原先两处重复的 `if nm == ... else if ...` 分支，保证 `set` 与 `test` 对同一份选项名单口径一致。
- `test_is_unary` 增加 `b"-v"`（`-o` 原本已在名单里）；更新注释说明 `-o NAME`/`-v NAME` 语义。
- `test_apply_unary`：`b"-o" => shell_opt_get(shell, arg).unwrap_or(false)`；新增 `b"-v" => test_var_is_set(shell, arg)`。
- 新增 `test_var_is_set(shell, arg)`：空串返回 false；可选 `+`/`-` 后全数字则按十进制累加（`saturating_mul/add` 防溢出）成位置参数下标，下标 0 恒为真，其余要求非负且 `shell.positional(idx).is_some()`；否则要求 `read_is_ident(arg)` 且 `shell.get_var(arg).is_some()`（空值变量 `Some(b"")` 也算已设置，非合法标识符/带 `[...]` 下标一律 false）。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_465` **+53 条**（1382 → **1435**）：

- `t465.o.*` 22：默认四项全 off、未知/大写/空名、`-e` 开与关、`-u`、`-o pipefail` 开与关、`xtrace` 开（含 xtrace 输出逐行核对）与关、`set -eu` 后 errexit/nounset、三个选项同时开、`[ -o nounset ]` 开关、`$(...)` 内 errexit 清除与 pipefail 继承、`test ! -o errexit`。
- `t465.v.*` 31：未设置/空值/有值/再次 unset、`HOME`/`PWD`、空参数、`foo-bar`/`a.b`/`a[0]`、位置参数 0/-0/未设/1/2/3/01/+1/-1/清空后、`[ -v 1 ]`/`[ -v 9 ]`、`test ! -v` 两种状态、`-a`/`-o` 组合、与 `test -n ""` 组合、`IFS` 设/清、`set -u` 下测空值变量。

期望值全部取自本机 msys bash 5.3 C.utf8 `probe465.sh`（逐条输出与退出码一致；错误行为按 nsh 既有格式约定）。

## 四、证据

- 本机 rustc（`-O --edition 2021 -A warnings`）：exec `[SHELL-EXEC-TEST] 1435 checks, 0 failures`（1382 → 1435，+53，输出 `C:\msys64\tmp\selftest465_2.out`）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan465.out`）。
- 反向对照 `C:\msys64\tmp\rev465`（`git archive HEAD apps/src/shell` 取第 464 批源码 + 465 新 selftest；`cmds.rs` 中 `SHELL_OPT_NAMES`/`test_var_is_set` 匹配 0）：exec `[SHELL-EXEC-TEST] 1435 checks, 41 failures`（`rev465_full.out`，首条 `FAIL t465.o.e.on` 因 `set -e` 后 `test -o errexit` 为假触发退出，`out=""`；`t465.o.u.on` 输出 `1`；`t465.v.ifs` 报 `test: -v: unary operator expected`）。
- 54（192.168.1.54）：上传 2 个文件——`apps/src/shell/cmds.rs`（253196 B）、`scripts/shell-exec-selftest.rs`（188428 B）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log`（242 行）第 242 行 `exit=0`，第 241 行 `[54-build] EFI + ISO ok 2026-12-22T05:35:30+08:00`，第 72 行 `apps: nsh 296504 bytes`（464 批 295872，+632）；`out/NOVUS.EFI` 6,233,791 B md5 `6b230411148f877396ce5e34b9a12c20`（464: 6,233,279 B `ece63a79b466aa6ce7fb7facb4d70e6f`）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `e4014c80d5c004c9e36899a7413a8313`（464: `c164c88f37c66d743ac306c6d4ba86e9`）。
- 54 全套 CI：`CI_RC=0`，`/home/zcy/ci.log`（182 行）**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（`[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（`[SHELL-EXEC-TEST] 1435 checks, 0 failures`）。

## 五、本轮没做到的

- `test -v` 只覆盖标量变量和位置参数；nsh 没有数组/下标变量，`arr[3]` 之类一律 false；`test -o` 只认识 nsh 真正实现的四个选项名（bash 的其余 `set -o` 选项如 `allexport`/`noclobber` 仍未实现也返回 false）。
- 本批使用 `test ! -v x` 而非 `! test -v x`：nsh 的 `!` 不是命令前缀（`! test ...` 报 `!: command not found`），这是既有语法缺口，本批未扩展。
- nsh 其余未做项：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read -t/-a/-p/-u/-e/-i`、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` gettext、`printf` 的 `%a/%A`、`inf`/`nan`。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–464 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 24`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 464 批 `fe21d2b12d1773b463f442aed9440dcffa16ee41`，远端 fork `fix/nightly-bugfixes` 开工时同 SHA。
- 本批修复：`test`/`[` 的 `-o NAME` 状态查询（此前恒假）与 `-v NAME` 变量/位置参数已设置查询（此前报 unary operator expected）；`set -o` 列表与 `test -o` 共用选项表。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u/-e/-i`）、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` 的 gettext 查找、`%a`/`%A` 与 `inf`/`nan`。