# 第 480 批：nsh 无引号普通变量展开按 `$IFS` 字段拆分

## 问题

第 478/479 批分别让无引号的 `$@`/`${@:...}` 与 `$*`/`${*:...}` 按 `$IFS` 拆字段，但普通变量标量展开（`$v`、`${v}`、`$1`、`${x:-word}` 等）仍然直接走 `expand_var()` 把结果整段写进当前词，不经过字段拆分：

```
nsh$ v='a b'; printf '<%s>' $v; echo
<a b>                          # Bash: <a><b>
nsh$ v='a b'; printf '<%s>' x${v}y; echo
<xa by>                        # Bash: <xa><by>
nsh$ IFS=:; v='a:b:c'; printf '<%s>' $v; echo
<a:b:c>                        # Bash: <a><b><c>
nsh$ IFS=:; v='a::b'; printf '<%s>' $v; echo
<a::b>                         # Bash: <a><><b>
nsh$ unset x; printf '<%s>' A${x:-a b}Z; echo
<Aa bZ>                        # Bash: <Aa><bZ>
```

## 改法

1. **`apps/src/shell/parse.rs`**（+107 -14 行，121348 → 125026 B）
   - 抽出 `is_assignment_context()`：判断当前词与前面已完成参数是否都是 `NAME=value` 形式，供无引号位置参数与普通变量分支共用，赋值不再拆字段。
   - 新增 `push_unquoted_split_value()`：对无引号标量展开结果按 `$IFS` 流式拆字段，规则与第 478 批位置参数一致：IFS 空白连续合并、IFS 非空白分隔符保留空字段（末尾分隔符不产生尾随空字段）、前缀贴首字段、后缀/后续展开贴末字段；并携带 `value_q` 引号掩码，来自 `"a b"`、`'a b'`、`$'a\tb'`、反斜杠转义等带引号片段的字节不参与拆分且保留引号标志。
   - `parse_command()` 无引号 `$` 分支在非重定向且非赋值时，先把 `expand_var()` 的结果写入临时 `tw/tq/twlen`，再交给 `push_unquoted_split_value()` 写回当前词缓冲；赋值（`x=$v`、`x=pre$v`）与重定向目标仍按原路径直接连接。带引号分支（`"$v"`）不变。
2. **`scripts/shell-exec-selftest.rs`**（+61 行，265102 → 268675 B）
   - 新增 `test_shell_posix_480` **+27 条**（2120 → **2147**，`uvar.*`）：`$v`/`${v}` 默认拆分、前后缀、`x${v}y`、多空白合并、首尾空白、带引号片段拼接、连续 `$v$v`、`$1`/`${1}`、`IFS=:` 拆冒号且保留空格、`IFS=:` 前导与中间空字段、仅分隔符 `:` 产生一个空字段、`IFS=` 空值不拆、空变量零参数与 `x${v}y` 保持 `xy`、赋值 `x=$v`/`x=pre$v` 保持整段、`"$v"` 不变、`${x:-a b}` 拆字段、`${x:-"a b"}`/`${x:-a\ b}`/`${x:-$'a\tb'}` 带引号不拆、`${x:-$v}` 拆与显式 `IFS=:` 下不拆。
   - 期望值来自本机 Bash `LC_ALL=C` 探针。

## 反向对照

用 `git archive HEAD` 在 `/tmp/rev480` 还原第 479 批源码（旧 `parse.rs` 121348 B）并覆盖本批新 `scripts/shell-exec-selftest.rs`：

- 构建 RC=0，运行 RC=1，输出 `[SHELL-EXEC-TEST] 2147 checks, 15 failures`（`/tmp/rev480.out`）。
- 典型旧输出：`uvar.basic` → `<a b>`（期望 `<a><b>`）；`uvar.suffix` → `<xa by>`；`uvar.multiple` → `<a ba b>`；`uvar.ifs.colon` → `<a:b:c>`；`uvar.ifs.colon.lead` → `<:a:>`；`uvar.ifs.colon.mid` → `<a::b>`；`uvar.default.split` → `<Aa bZ>`；`uvar.default.var` → `<a b>`。
- 27 条新用例中 15 条在旧实现上失败，其余 12 条（`IFS=:` 保留空格、仅分隔符、`IFS=` 空、空变量、赋值、引号、带引号默认词等）旧实现本来通过。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 2147 checks, 0 failures`（`bash scripts/shell-exec-selftest.sh`，`/tmp/sel480.out`）。
- 本机 scan：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan480.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` 返回 `MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost480.log`）；wrapper 仅给宿主 gcc 加 `-Wno-format-truncation` 绕开 GCC 11 对既有 novusfs/fat 测试的误报截断警告。
- 交叉编译：`cargo build --release --target x86_64-unknown-none --bin nsh` 返回 `NSH_BUILD_RC=0`，产出 `build/rust-apps/x86_64-unknown-none/release/nsh`（325,160 B）。
- 本轮无 UI 改动，未做 QEMU 截图。
- 上游 `chen-xin-Liam/novus-os` main 无新提交（`git rev-list --left-right --count upstream/main...HEAD` = `0 39`，仍 `4fb1634079477109fba520e3d1046f7efa186d86`）。

## 备注

- 云主机环境仍未连接原 Windows 本机与 54 构建机；完整 EFI/ISO 受缺少 `x86_64-w64-mingw32-g++` 与 clang 兼容工具链限制未产出，证据以上述宿主全套用例和 `nsh` 目标产物为准。
- 遗留：`${v@E}` / `${v@Q}` / `${v@A}` 等 `@` 运算符结果在无引号上下文中仍按原有引号标志处理，暂不参与本次标量字段拆分（Bash 会对其中部分结果继续拆字段/通配）；重定向目标与赋值的展开保持连接。
- 待办 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) kernel/sched.c、kernel/ahci.c、fs/novusfs.c、fs/ntfs.c、fs/ext4.c 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 UI 缺陷 6) 长会话反复开关窗口键盘失灵，本批均未动。
