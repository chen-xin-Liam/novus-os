# 第 479 批：nsh 无引号 `$*` / `${*}` / `${*:off[:len]}` 按 `$IFS` 字段拆分

## 问题

第 478 批已经让无引号的 `$@`、`${@}`、`${@:off[:len]}` 按 `$IFS` 拆字段，但同样形态的星号位置参数仍然走 `expand_var()` 的标量连接路径：

- `$*` / `${*}`：用 `$IFS` 首字节（未设置时用空格）把所有参数拼成一个词；
- `${*:off[:len]}`：先选出切片，再按同一分隔符拼成一个词；
- 只有双引号 `"$*"` / `"${*}"` 才应该连接；Bash 中无引号的 `$*` 与 `$@` 一样，会把每个选中参数按 `$IFS` 拆成多个字段，前缀贴第一个字段、后缀贴最后一个字段，空参数不产生字段但分隔前后字段。

```
nsh$ set -- 'a b' c ''; printf '<%s>' $*; echo
<a b c >                       # Bash: <a><b><c>
nsh$ set -- 'a b' c ''; printf '<%s>' x$*y; echo
<xa b c y>                     # Bash: <xa><b><c><y>
nsh$ set -- 'a b' c ''; printf '<%s>' ${*:2}; echo
<c >                           # Bash: <c>
nsh$ IFS=:; set -- a:b c; printf '<%s>' x$*y; echo
<xa:b:cy>                      # Bash: <xa><b><cy>
nsh$ IFS=:; set -- 'a b' c; printf '<%s>' $*; echo
<a b:c>                        # Bash: <a b><c>
```

## 改法

1. **`apps/src/shell/parse.rs`**（+40 -6 行，120259 → 121348 B）
   - 新增 `unquoted_at_len(seg, i)`：识别无引号状态下的 `$@`、`$*`、`${@}`、`${*}`（长度 2 或 4），供 `parse_command()` 的无引号分支使用。
   - 新增 `unquoted_at_slice_len(seg, i)`：识别 `${@:` 与 `${*:` 切片，用 `find_brace_close()` 找到闭合 `}`，两种切片获得相同长度。
   - `parse_command()` 无引号分支的预判从 `quoted_at_len()` / `quoted_at_slice_len()` 换成上面两个新函数；命中后仍走第 478 批的 `push_unquoted_pos_range()`：非重定向、非赋值时按 `$IFS` 流式拆字段，`$IFS` 空白合并、非空白分隔保留空字段、参数边界强制分词、零参数不拆分，前缀与后缀分别贴首尾字段；赋值（`x=$*`、`x=${*:2}`）和重定向目标保持原来的连接行为。带引号分支未改动，`"$*"` / `"${*}"` 仍按 `$IFS` 首字符连接，`"${*:...}"` 仍走第 477 批连接。
2. **`scripts/shell-exec-selftest.rs`**（+48 -1 行，262211 → 265102 B）
   - 新增 `test_shell_posix_479` **+20 条**（2100 → **2120**，`ustar.*`）：`$*` / `${*}` 默认 IFS 拆分、前后缀贴首尾、`${*:2}` 与 `${*:1:2}` 切片、切片前后缀、`IFS=:` 拆冒号且保留参数内空格、`IFS=` 空值仍分隔参数、切片在显式 IFS 下的行为、赋值保持连接（`$*` 与切片）、零参数 `x$*y`/`x${*}y`/`x${*:1}y` 为 `xy`、零长度切片 `x${*:2:0}y` 为 `xy`、带引号 `"$*"` 仍按 `$IFS` 首字符连接。
   - 修正旧用例 `star.ifs.unquoted`：该用例原来断言 `IFS=:; set -- p q; echo [$*]` 输出 `[p:q]`，这是旧的连接行为；Bash 中无引号 `$*` 拆成两个参数后由 `echo` 用自己的空格连接，应为 `[p q]`，已按 Bash 实际行为更新期望并补注释。
   - 期望值以本机 Bash `LC_ALL=C` 探针核对（`$0` 在 nsh 固定为 `nsh`）。

## 反向对照

用 `git archive HEAD` 在 `/tmp/rev479` 还原第 478 批源码（旧 `parse.rs` 120259 B）并覆盖本批新 `scripts/shell-exec-selftest.rs`：

- 构建 RC=0，运行 RC=1，输出 `[SHELL-EXEC-TEST] 2120 checks, 13 failures`（`/tmp/rev479.out`）。
- 典型旧输出：`ustar.basic` → `<a b c >`（期望 `<a><b><c>`）；`ustar.affix` → `<xa b c y>`；`ustar.slice` → `<c >`；`ustar.ifs.colon` → `<a:b:c>`（期望 `<a><b><c>`）；`ustar.ifs.colon.space` → `<a b:c>`（期望 `<a b><c>`）；`ustar.ifs.empty` → `<a bc>`（期望 `<a b><c>`）；`star.ifs.unquoted` → `[p:q]`（期望 `[p q]`）。
- 20 条新用例中 13 条在旧实现上失败，其余 7 条（赋值两条、零参数三条、零长度切片、带引号连接）旧实现本来通过。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 2120 checks, 0 failures`（`bash scripts/shell-exec-selftest.sh`）。
- 本机 scan：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`bash scripts/shell-scan-selftest.sh`）。
- 全套宿主机用例：`env -u CC PATH=/tmp/ccwrapbin:/home/user/local/usr/bin:$HOME/.cargo/bin:$PATH make HOSTCC=/tmp/ccwrapbin/cc check-host` 返回 `MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost479g.log`）；`/tmp/ccwrapbin/cc` 只是给宿主 gcc 加 `-Wno-format-truncation`，绕开 GCC 11 对现有 `novusfs-namelen-selftest.c` / `fat-capacity-selftest.c` 的误报截断警告，不改产品代码或构建产物。
- 交叉编译目标验证：`apps` crate 以 `x86_64-unknown-none` release 构建成功，产出 `build/rust-apps/x86_64-unknown-none/release/nsh`（324,440 B）；`cargo` 构建日志 `BUILD_RC=2` 仅因当前云主机缺少 `x86_64-w64-mingw32-g++`（`out/win32/cpp98test.exe`）和 `nd-core` 的 `--target` clang 兼容性问题，未产出最终 EFI/ISO。
- 本轮无 UI 改动，未做 QEMU 截图。
- 上游 `chen-xin-Liam/novus-os` main 无新提交（`git rev-list --left-right --count upstream/main...HEAD` = `0 38`，仍 `4fb1634079477109fba520e3d1046f7efa186d86`）。

## 备注

- 本批继续只修无引号位置参数展开；普通变量展开 `$v` / `${v}` 仍不做完整 IFS 字段拆分（nsh 既有设计）。
- 在云主机环境执行，未连接原 Windows 本机与 54 构建机；因此没有 `build_sync.cmd` / 54 CI 日志与 EFI/ISO MD5，构建证据以上述宿主件全过和 nsh 目标产物为准。
- 待办 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) kernel/sched.c、kernel/ahci.c、fs/novusfs.c、fs/ntfs.c、fs/ext4.c 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 UI 缺陷 6) 长会话反复开关窗口键盘失灵，本批均未动。
