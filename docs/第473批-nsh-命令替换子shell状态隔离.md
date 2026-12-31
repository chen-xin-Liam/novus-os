# 第 473 批：nsh 命令替换按子 shell 隔离变量、`cd`、位置参数与别名

## 问题

`Shell::run_subst` 只保存了选项（`-e`/`-x`/`pipefail`/`-u`）和 `exit` 状态，没有恢复命令替换里修改过的变量表、工作目录、位置参数和别名表。于是 `$(...)` 里的赋值、`unset`、`cd`、`set --` 和 `alias` 会泄漏到父 shell：

```
nsh$ x=1; y=$(x=2; echo $x); echo "$x|$y"
2|2                     # Bash 应为 1|2
nsh$ cd /t473; y=$(cd sub; pwd); echo "$y|$(pwd)"
/t473/sub|/t473/sub     # Bash 应为 /t473/sub|/t473
```

这会让 `d=$(cd some/dir; pwd)`、`x=$(IFS=,; ...)`、`set -- ...` 之类的常见写法永久改变交互 shell 的状态，违背 POSIX 命令替换在子 shell 中执行的要求。

## 改法

代码改动在 `apps/src/shell/mod.rs`（+24 行），`run_subst` 在运行子 shell 前快照、返回前恢复：

1. 变量表与计数：`vars`、`vcount`（覆盖普通赋值、`export`、`unset`、`IFS`/`HOME`/`PWD` 等）；
2. 别名表与计数：`aliases`、`acount`（覆盖 `alias`、`unalias`）；
3. 工作目录：`cwd`、`cwd_len`（覆盖 `cd` 以及 `PWD` 的联动修改）；
4. 位置参数：`pos`、`pos_len`、`pcount`（覆盖 `set --`、`shift`）；
5. 原有选项与 `exit_code` 的保存/恢复保持不变，`set -e` 在子 shell 内仍默认关闭。

快照是固定数组的值拷贝，不引入堆分配，符合 nsh 无堆设计；单层约 4.6 KiB，最大嵌套深度 3 层。

## 用例与反向对照

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_473` **+29 条**（1941 → **1970**，全部为 `subiso.*`）。期望值来自本机 msys bash 5.3.20（`LC_ALL=C`）探针 `prob473.sh`：

- 变量与 `unset`（15 条）：普通赋值、只赋值无输出、同一命令行内前后取值、`unset`/重新赋值、空值、`export`、`IFS`、`HOME`、两次替换互不影响、算术/复合赋值、`eval`、带引号替换、`exit 3`；
- 嵌套替换（2 条）：内层赋值/`set` 后逐层恢复，`x-$(x=3)-x` 与三层赋值链；
- `cd` / `PWD`（6 条）：建目录 `/t473/sub`、进入子目录、进入 `/`、同一命令行两次替换、`$PWD` 同步、嵌套 `cd ..` 回退后外层替换仍保持自己的 cwd；
- 位置参数（3 条）：`set -- z1 z2 z3`、`shift 2`、嵌套替换中的 `$#/$1/$2`；
- 别名与选项（3 条）：`alias` 覆盖不泄漏、`set -e` 下替换内 `false` 不提前退出（仍执行 `echo in`）、`set -u` 下变量隔离。

反向对照：`C:\msys64\tmp\rev473` 用 `git archive HEAD` 取第 472 批源码（`mod.rs` 65759 B，旧文件中 `saved_vcount` / `saved_pcount` / 子 shell 快照注释匹配 0）加第 473 批新 selftest 编译，结果 `[SHELL-EXEC-TEST] 1970 checks, 28 failures`：首条 `FAIL subiso.var`（旧输出 `2|2` 期望 `1|2`），`cd` 用例旧输出两处都为 `/t473/sub`，`set --` 用例旧输出父位置参数变成 `3/z1/z2`，`alias zz` 旧输出 `echo new`；仅 `subiso.setup`（前置 `mkdir -p /t473/sub`）在旧代码上同样通过，其余 28 条新用例全部失败。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 1970 checks, 0 failures`（`C:\msys64\tmp\sel473_a.out`）
- 本机 scan：`[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan473_a.out`）
- 反向对照 exec：`1970 checks, 28 failures`（`C:\msys64\tmp\rev473_full.out`，`REV_RUN_RC=1`）
- 54 构建（上传 `apps/src/shell/mod.rs` 66862 B、`scripts/shell-exec-selftest.rs` 247245 B）：
  - `BUILD_RC=0`；`/home/zcy/build.log` 260 行
  - 第 81 行 `apps: nsh 314608 bytes`（472 批 314208，+400）
  - 第 259 行 `[54-build] EFI + ISO ok 2026-12-22T09:39:32+08:00`
  - 第 260 行 `exit=0`
  - `out/NOVUS.EFI` 6,251,711 B，md5 `45c869c1820f9898c9756a396db459dd`（472 批 `a6ffb288d43de2ea5ff430677a1b7232`）
  - `out/novus-live-1.6.0.iso` 73,037,824 B，md5 `8515f417c0e5e2a6d8e9ae3a5be35048`（472 批 `318dab6db491bf20f7c25374d9a181f3`）
  - `build.done` = `BUILD_RC=0`
- 54 全套 CI：
  - `CI_RC=0`；`/home/zcy/ci.log` 182 行，**180 PASS / 0 FAIL**
  - 第 179 行 `shell-scan-selftest.sh`、第 180 行 `shell-exec-selftest.sh`、第 181 行 `python-unittest`、第 182 行 `CI_EXIT=0`
  - `out/ci/host/shell-exec-selftest.sh.log` 末行 `[SHELL-EXEC-TEST] 1970 checks, 0 failures`；`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`
  - `ci.done` = `CI_RC=0`
- `git diff --stat HEAD`（仅代码）：2 文件 +110 行（`mod.rs` +24、`shell-exec-selftest.rs` +86）；`git diff --check` 返回 0。

## 上游同步

`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 32`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并。

## 未做到 / 限制

- 命令替换仍与父 shell 共用 `last`（`$?`）状态，替换后的 `$?` 会读到子 shell 最后一条命令的状态（与 Bash 对 `echo $(...) $?` 的观察一致），但 `$(...)` 内的 `PWD` 联动仅通过变量快照恢复，未模拟真实内核 cwd 隔离。
- 子 shell 不隔离文件系统副作用（写文件、`mkdir`、`rm` 等仍作用于共享 VFS），符合 nsh 无 fork/exec 的既有设计边界。
- 本轮无 UI 改动，未做 QEMU 截图。
- 待办清单 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 等 UI 缺陷 6) 长会话反复开关窗口后键盘失灵，本轮均未动。
- nsh 剩余待做：`$( (cmd) )` 子 shell 分组、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项、`test` 权限/链接/时间戳类、`~user`、超出 38 位有效数字的大数精确格式化、越界 `ERANGE` 诊断；本批已修命令替换子 shell 状态泄漏。