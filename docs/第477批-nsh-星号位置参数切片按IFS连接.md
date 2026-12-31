# 第 477 批：nsh `${*:offset[:length]}` 参数切片按 `$IFS` 首字符连接

## 问题

第 476 批为 `${@:offset[:length]}` 的带引号形式补上了按参数分词，但双引号内的 `${*:offset[:length]}` 虽然走同一个切片分支，连接符却写死为空格，没有像 `"$*"` / `"${*}"` 那样按 `$IFS` 第一个字符连接。Bash 里 `*` 无论是否切片，都把选中的参数连接成一个词，分隔符取 `$IFS` 首字符（`IFS` 未设置时为空格，为空时不插分隔符）。

```
nsh$ IFS=:; set -- a 'b c' d; printf '<%s>' "${*:2}"; echo
<b c d>                         # Bash: <b c:d>
nsh$ IFS=; set -- a 'b c' d; printf '<%s>' "${*:2}"; echo
<b c d>                         # Bash: <b cd>
nsh$ IFS=xy; set -- a b c; printf '<%s>' "${*:1:2}"; echo
<a b>                           # Bash: <axb>
nsh$ IFS=:; set -- a 'b c'; x="${*:1}"; printf '<%s>|' "$x"; echo
<a b c>|                        # Bash: <a:b c>|
```

`expand_var()` 的 `${@|*:off[:len]}` 分支用 `push_char(..., b' ', ...)` 固定拼空格；同一文件里的 `push_positional_all()` 在展开 `$*` / `${*}` 时已经有按 `$IFS` 取首字符的逻辑，两处不一致。

## 改法

1. **`apps/src/shell/parse.rs`**（+35/-17 行，113367 → 114041 B）
   - 抽出 `ifs_star_sep(shell) -> ([u8; 4], usize)`：`$IFS` 未设置时返回一个空格；为空时返回长度 0；否则用 `char_len()` 取 `$IFS` 的第一个完整字符（最多 4 字节）作为分隔符。
   - `push_positional_all()`（处理 `$*` / `${*}`）改用 `ifs_star_sep()`，行为不变、消除重复代码。
   - `${@|*:off[:len]}` 分支在识别到 `*` 时记录 `is_star = true`，输出循环里把固定空格改为 `ifs_star_sep(shell, ...)` 返回的分隔符（`@` 切片仍固定空格）；引号内、引号外、赋值形式和命令替换内都走这一个分支，连接符一致。
2. **`scripts/shell-exec-selftest.rs`**（+29 行，257465 → 259581 B）
   - 新增 `test_shell_posix_477` **+14 条**（2067 → **2081**，`stsl.*`）：默认空格连接、`IFS=:`、`IFS=` 空分隔、`IFS=xy` 只取首字符、负偏移切片、下标 0 取 `$0`、零参数产生空词、前后缀保持单词、带引号/不带引号赋值、`${*}` 与 `${*:1}` 一致、`${*:1}` 与 `${@:1}` 语义对比（前者连成一个词、后者逐个分词）、`unset IFS` 后恢复空格。
   - 期望值以本机 msys bash 5.3.20 `LC_ALL=C` 探针核对（`$0` 在 nsh 固定为 `nsh`）。

## 反向对照

`C:\msys64\tmp\rev477c` 用 `git archive HEAD apps scripts lib`（HEAD 为 476 批 `be9a365e0e39274a4f7ef3b97612bcbf3f6acd78`，旧 `parse.rs` 113367 B）配 477 批新 `scripts/shell-exec-selftest.rs`：

- 构建 `TAR_RC=0`、`REV_BUILD_RC=0`，运行 `REV_RUN_RC=1`，输出 `[SHELL-EXEC-TEST] 2081 checks, 8 failures`（`C:\msys64\tmp\rev477c_full.out`）。
- 旧输出证据：`stsl.ifs` → `<b c d>`（期望 `<b c:d>`）；`stsl.ifs.empty` → `<b c d>`（期望 `<b cd>`）；`stsl.ifs.multi` → `<a b>`（期望 `<axb>`）；`stsl.ifs.neg` → `<b c>`（期望 `<b:c>`）；`stsl.assign` / `stsl.assign.unquoted` → `<a b c>|`（期望 `<a:b c>|`）；`stsl.consistency` → `<a:b:c><a b c>`（期望 `<a:b:c><a:b:c>`）；`stsl.at.compare` → `<a b><a><b>`（期望 `<a:b><a><b>`）。
- 14 条新用例中 6 条旧实现本来通过（默认 `IFS` 空格、单元素、下标 0、零参数、前后缀、恢复默认），8 条失败。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 2081 checks, 0 failures`（`C:\msys64\tmp\sel477.out`，`BUILD_RC=0`、`RUN_RC=0`）
- 本机 scan：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`C:\msys64\tmp\scan477.out`，`SCAN_BUILD_RC=0`、`SCAN_RUN_RC=0`）
- 54 构建（上传 `apps/src/shell/parse.rs` 114041 B、`scripts/shell-exec-selftest.rs` 259581 B 到 `/home/zcy/novus`）：
  - `BUILD_RC=0`；`/home/zcy/build.log` 260 行
  - 第 78 行 `apps: nsh 317872 bytes`（476 批 317696，+176）
  - 第 259 行 `[54-build] EFI + ISO ok 2026-12-22T11:35:30+08:00`
  - 第 260 行 `exit=0`
  - `out/NOVUS.EFI` 6,255,295 B，md5 `9375178f5fb67b8e242a437aeceacc32`（476 批 6,255,295 B `4ecbb994d282d783cfea740a6de1209a`）
  - `out/novus-live-1.6.0.iso` 73,054,208 B，md5 `225f28ec6a44f46e2c6b3286a3da59c1`（476 批 73,054,208 B `92ea6816440963c4e1ff097b990d1286`）
  - `build.done` = `BUILD_RC=0`
- 54 全套 CI：
  - `CI_RC=0`；`/home/zcy/ci.log` 182 行，**180 PASS / 0 FAIL**
  - 第 179 行 `shell-scan-selftest.sh`、第 180 行 `shell-exec-selftest.sh`、第 181 行 `python-unittest`、第 182 行 `CI_EXIT=0`
  - `out/ci/host/shell-exec-selftest.sh.log` 末行 `[SHELL-EXEC-TEST] 2081 checks, 0 failures`；`shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 196 checks, 0 failures`
  - `ci.done` = `CI_RC=0`
- 54 构建机 `/home/zcy/novus` 的 `git rev-parse HEAD` 仍是 `6e440c350ead32bb0f3187da92f1b3242d2f3a21`（构建日志首行 `6e440c3`）并带有其它未提交改动；本轮上传的 `parse.rs` 114041 B 与 selftest 259581 B 与本地尺寸一致，构建日志中 `apps: nsh 317872 bytes`、CI 中本批 2081 条用例全过，但 EFI/ISO MD5 只对应那台构建机当前工作树产物，不完全等价本地上游 HEAD 的干净构建。

## 上游同步

`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` 开工时为 `0 36`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并。

## 未做到 / 限制

- 无引号 `$@` / `${@:...}` 仍按 nsh 既有设计不按 IFS 做字段拆分；`"${@:...}"` 切片继续保持逐参数分词与新用例 `stsl.at.compare` 一致。
- 带引号 `${*:...}` 为单个词，前缀/后缀附着在该词上（`pre"${*:1}"post` → `<prea b c dpost>`），与 Bash 一致。
- 本轮无 UI 改动，未做 QEMU 截图；待办 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 等 UI 缺陷 6) 长会话反复开关窗口后键盘失灵，本轮均未动。
- nsh 剩余待做：`$( (cmd) )` 子 shell 分组、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项、`test` 权限/链接/时间戳类、`~user`、超出 38 位有效数字的大数精确格式化、越界 `ERANGE` 诊断；本批已修 `${*:...}` 的 `$IFS` 分隔符。