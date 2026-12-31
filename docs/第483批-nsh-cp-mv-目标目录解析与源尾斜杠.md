# 第 483 批：nsh `cp`/`mv` 相对目标目录解析与源路径尾斜杠

## 问题

`cp` 与 `mv` 在目标是一个已存在目录时，都用「从源操作数截最后一段」来拼目标路径；这条路径有两处真实缺陷：

1. **`mv` 把目标拼成相对路径后直接交给 VFS**：`f` 路径用 `shell.abs_path()` 规范化成绝对路径，目标却用 `join_path(dest, leaf)` 拼完就调用 `fs::rename_code()`。当 shell 当前目录不是 `/`、目标目录又是相对路径时，源是 `/w/a`，目标却是 `dst/a`（相对路径），VFS 只接受绝对路径，移动直接失败：

```
nsh$ cd /w; mkdir dst; touch a; mv a dst; echo rc=$?
mv: cannot move 'a'
rc=1                           # Bash: rc=0，/w/dst/a 存在
```

2. **源路径尾斜杠没有剥离**：取源名时从末尾往前找 `/`，`cp -r src/ dst` / `mv src/ dst` 的源名取成空串，`join_path(dst, "")` 变回 `dst/` 本身：

```
nsh$ mkdir -p c1/sub cdst; echo hi > c1/sub/f; cp -r c1/ cdst; ls -R cdst
cdst:
sub
cdst/sub:
f                              # Bash: cdst/c1/sub/f，复制成 cdst/c1
nsh$ mkdir -p m1/sub mdst; echo hi > m1/sub/f; mv m1/ mdst; ls -R mdst
mdst:
sub
mdst/sub:
f                              # Bash: mdst/m1/sub/f，源目录改名为 mdst/m1
```

`mv m1/ mdst` 旧行为更严重：VFS rename 接受目录目标并直接替换空的 `mdst`，于是既没有生成 `mdst/m1`，原 `mdst` 目录也消失了。

## 改法

1. **`apps/src/shell/cmds.rs`**（+24 −11 行，281,382 → 282,055 B）
   - 新增 `source_leaf(src)`：先剥掉末尾所有 `/`，再取最后一个非空路径分量；纯 `/` 源返回空名，保持原有拼接行为。
   - `cmd_mv()`：目标为已存在目录时，改用已规范化的绝对目标目录 `&dabs[..dn]` 与 `source_leaf(src)` 拼接，确保 `fs::rename_code()` 拿到绝对路径；相对路径 `mv a dst`、`mv a dst/` 现在都落到 `<cwd>/dst/a`。
   - `cmd_cp()`：源存在时取 `source_leaf(args[k])`，`cp -r src/ dst` 生成 `dst/src`，`cp -r src/. dst` 仍得到 `.` 并合并进 `dst`（与 Bash 一致）。
2. **`scripts/shell-exec-selftest.rs`**（+48 行，275,495 → 278,142 B）
   - 新增 `test_shell_posix_483`，覆盖相对目标目录的 `mv`（无尾斜杠、带尾斜杠）、`cp -r src/ dst` 内容树、`mv src/ dst` 改名与源消失、多源复制到非目录文件仍报错。

## 反向对照（修前实测）

改源码前先加入本批用例并运行，`/tmp/sel483_before.out` 输出 `2204 checks, 7 failures`：

- `mv.reldir`：`mv a dst` 输出 `mv: cannot move 'a'\nrc=1\n`（期望 `rc=0\n`），`mv.reldir.state` 失败。
- `mv.reldir.slash`：`mv b dst2/` 同样失败。
- `cp.trailslash`：旧输出 `/w483/cdst:\nsub\n\n/w483/cdst/sub:\nf\n`（缺 `c1/` 层），`cp.trailslash.content` 失败。
- `mv.trailslash.tree`：旧输出 `/w483/mdst:\nsub\n\n/w483/mdst/sub:\nf\n`（缺 `m1/` 层）。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 2204 checks, 0 failures`（`/tmp/sel483.out`）。
- 本机 scan：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan483.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` 返回 `MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost483.log`）。
- 交叉编译：`cargo build --release --target x86_64-unknown-none --bin nsh` 返回 `NSH_BUILD_RC=0`，产出 `build/rust-apps/x86_64-unknown-none/release/nsh`（326,488 B，`/tmp/nsh483_build.log`）。
- 上游 `chen-xin-Liam/novus-os` main 无新提交（`git rev-list --left-right --count upstream/main...HEAD` = `0 42`，仍 `4fb1634079477109fba520e3d1046f7efa186d86`）。
- 本轮无 UI 改动，未做 QEMU 截图。

## 备注

- 云主机仍未连接原 Windows 本机与 54 构建机；完整 EFI/ISO 受缺少 `x86_64-w64-mingw32-g++` 与 clang 兼容工具链限制未产出。
- 遗留：nsh 待做项（`$( (cmd) )` 子 shell 分组、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项、`test` 权限/链接/时间戳类、`~user`、大数精确格式化、越界 `ERANGE` 诊断）本批未动；待办 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) kernel/sched.c、kernel/ahci.c、fs/novusfs.c、fs/ntfs.c、fs/ext4.c 降级路径 4) 非理想设备宿主机用例 5) 界面交互缺陷 6) 长会话反复开关窗口键盘失灵，本批均未动。
