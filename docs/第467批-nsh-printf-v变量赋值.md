# 第 467 批：nsh `printf -v var` 把格式化结果写入变量

## 一、问题（对照本机 msys bash 5.3 C.utf8 实测，`probe467*.sh`）

第 464 批补齐了 `printf` 的 `%e/%E/%g/%G` 后，`printf` 仍只支持 POSIX 的基础写法，没有 bash 常用的 `-v var`。实际脚本里 `printf -v x '%s-%s' a b` 是很常见的「不经过命令替换就拼接字符串」写法（命令替换会开子 shell，还会吞掉末尾换行），而 nsh 当时把 `-v` 当成格式串直接输出：`printf -v v hi` 打印 `-vhi` 并返回 0，变量 `v` 没有赋值；`printf -x` 之类未知选项也被当成普通格式输出，而不是报错。对照 bash 实测：

- **基本赋值**：`printf -v v 'hi'` 不产生任何标准输出，`v` 变为 `hi`；`printf -v v '%05d/%x' 42 255` 得 `00042/ff`；原有同名变量被覆盖；格式没有产生字符时变量变成空串；结果中的换行、空格原样保留。
- **格式复用与全部转换**：`printf -v v '%s-' a b c` 得 `a-b-c-`；参数不足时按 `0`/空串补齐（`%d/%s` 7 得 `7/`）；`%*s` 支持负数宽度（左对齐）、`%.*s`、`%c`、`%%`、`%+d`/`%#x`/`%#o`、格式里的八进制/十六进制转义、`%b`（其中 `\c` 停止后续输出）、字符常量 `'A`、`%f`/`%e`/`%g` 都和输出到屏幕时一致。
- **选项规则**：`-v` 可写成 `-vv`（等价 `-v v`）；多个 `-v` 时最后一个生效，前一个目标变量保持原值；`--` 结束选项（`printf -v v -- '%s' x` 正常赋值）；单独一个 `-` 仍是格式串（打印 `-`）；`--` 之后的 `-v` 也是格式串；格式位置之后的 `-v v` 只是多余参数、不触发赋值。
- **错误行为**：`printf -v v` 缺少格式串 → 打印用法并返回 2，变量保持原值；`printf -v` 缺少变量名 → `printf: -v: option requires an argument` + 用法，返回 2；`printf -v a-b x`、`-v 1abc`、`-v ''`、`-v --` → `printf: NAME: not a valid identifier`，返回 2；`printf -x`/`printf -q ...` → `printf: -x: invalid option` + 用法，返回 2；`printf -v v -x` 同样报 `-x` 非法且不改变量。
- **诊断不进变量、出错前已格式化的部分仍保留**：bash 用 stderr 报错、用变量存有效输出，因此 `printf -v v 'ab%Z' 1` 报 `invalid format character`、状态 1，同时 `v=ab`；`printf -v v 'ab%d' 12x` 报 `invalid number`、状态 1，`v=ab12`；`printf -v v 'x%f' abc` 得 `x0.000000`、状态 1；`printf -v v 'ab%'` 得 `ab`、状态 1。

## 二、改法

### `apps/src/shell/mod.rs`

- `Sink` trait 增加带默认实现的 `write_err(&mut self, data: &[u8])`，默认转发到 `write`：终端和普通 `Capture`/`SpillSink`/`FileSink` 仍然只有一条流，行为不变；只有需要把数据与诊断分开的 sink 才覆盖它。这为 `printf -v` 提供了「格式化数据进变量、报错仍给用户看」的最小通道，不引入完整 stdout/stderr 分离。

### `apps/src/shell/cmds.rs`

- 在输出辅助函数旁新增 `eputs`/`eputb`/`eputc`，调用 `Sink::write_err`。
- `pf_num`（空串/非法数字、溢出）与 `pf_float_arg`（非法浮点）的报错改用 `eputs`/`eputb`；`printf_format` 里缺少转换字符、非法格式字符、缺少 `'%'` 后字符等 `printf:` 报错也全部走错误通道。
- 原来的 `cmd_printf` 拆成两层：`printf_format(fmt, args, out)` 保留完整的格式化循环；新的 `cmd_printf` 负责解析选项，再选择输出目标。
- 新增 `struct VarSink<'a> { data: Capture, err: &'a mut dyn Sink }`，`write` 写入 `Capture`，`write_err` 写到真实的 shell 输出。`printf -v var` 时用 `VarSink` 调 `printf_format`，结束后用 `shell.set_var(name, &data.buf[..len])` 赋值；格式或数字出错时 `printf_format` 仍返回 1，但已经写入 `Capture` 的部分照常赋给变量，报错只出现在终端输出。
- 选项解析：只扫描格式串之前的参数；`--` 结束；`-v NAME` 取下一个参数，`-vNAME` 取 `-v` 后的剩余字符（故 `-vv` 是变量 `v`）；多个 `-v` 覆盖前一个；未知的 `-x` 报 `printf: -x: invalid option` 并打印新用法 `printf: usage: printf [-v var] format [arguments]` 返回 2；`-v` 缺参、非法标识符返回 2；变量名超过 nsh 的 16 字节上限时明确报 `name too long (max 16 bytes)` 返回 2，避免 `set_var` 静默截断成另一个变量名。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_467` **+50 条**（1523 → **1573**，全部 `pv.*`），并更新已有一条 `pf.usage` 的用法文本：

- 基本赋值 9 条：`printf -v v 'hi'` 后 `$v`、不产生标准输出、`%05d/%x`、覆盖旧值、空结果、内嵌换行/前后空格、下划线变量名、`printf -v v '%s' "$v-new"` 自引用。
- 格式复用/转义/转换 15 条：`%s-` 复用、缺参补零、`%*s` 正负宽度、`%.*s/%c`、`%%`、`%+d/%#x/%#o`、格式八进制/十六进制转义、`%b` 展开、`%b` 的 `\c` 截断、格式串里的 `\c` 保持字面、字符常量 `'A`、`%.2f`、`%e`、`%g`。
- 展开/替换/`eval` 4 条：`$(echo sub)`、命令替换内部 `printf -v` 后读出、`eval 'printf -v ...'`、`set -u` 下赋值后正常展开。
- 选项形式 7 条：`-vv x`、多个 `-v` 保留前一个变量、`--` 结束选项、单 `-` 格式、`-- -v` 格式、格式位置之后的 `-v` 不算选项、16 字节变量名边界。
- 选项/标识符错误 11 条：缺格式串、`-v` 缺参、`-x`、`-q`、`-v v -x`、`a-b`/`1abc`/空名/`--` 非法标识符、17 字节名过长、纯 `printf --` 用法。
- 出错时变量内容 4 条：非法格式 `%Z`、缺少 `%` 后字符、非法整数 `12x`、非法浮点 `abc`，逐条核对报错文本、状态 1 与变量里保留的已格式化前缀（`ab`、`ab12`、`x0.000000`）。

期望值取自本机 msys bash 5.3 C.utf8 `probe467.sh`~`probe467f.sh`；`printf:` 前缀与报错措辞沿用 nsh 既有格式（如 `printf: abc: invalid number`），变量名长度上限是 nsh 自身限制。

## 四、证据

- 本机 rustc（`-O --edition 2021 -A warnings`）：exec `[SHELL-EXEC-TEST] 1573 checks, 0 failures`（1523 → 1573，+50，输出 `C:\msys64\tmp\sel467_a.out`）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan467.out`）。
- 反向对照 `C:\msys64\tmp\rev467`（`git archive HEAD apps/src/shell` 取第 466 批源码 + 467 新 selftest；旧 `cmds.rs` 中 `VarSink`/`write_err` 匹配 0）：exec `[SHELL-EXEC-TEST] 1573 checks, 49 failures`（`C:\msys64\tmp\rev467_full.out`，首条 `FAIL pv.attached` 输出 `-vvnsh: v: unbound variable`，期望 `x`；`pv.bad.opt` 输出 `-x` 状态 0，期望非法选项状态 2）。
- 54（192.168.1.54）：上传 3 个文件——`apps/src/shell/mod.rs`（65759 B）、`apps/src/shell/cmds.rs`（255864 B）、`scripts/shell-exec-selftest.rs`（203469 B）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log`（242 行）第 242 行 `exit=0`，第 241 行 `[54-build] EFI + ISO ok 2026-12-22T06:42:12+08:00`，第 72 行 `apps: nsh 298160 bytes`（466 批 297208，+952）；`out/NOVUS.EFI` 6,235,327 B md5 `12dad8a0e9c09dc47c83bf34d11862ba`（466: 6,234,303 B `064850f474bfa80cc292458b923d3c73`，+1024 B）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `3d9ca3cbf36c169fccf01210eeed22ab`（466: `f4bd02bcbc00ec6ae96ab763521ae20f`）。
- 54 全套 CI：`CI_RC=0`，`/home/zcy/ci.log`（182 行）**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（日志 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（日志 `[SHELL-EXEC-TEST] 1573 checks, 0 failures`）。

## 五、本轮没做到的

- 变量容量仍是 nsh 既有的 16 字节名 / 64 字节值：`printf -v` 写入超过 64 字节会被 `set_var` 截断（与普通赋值一致），本轮没有扩大变量表；超过 16 字节的目标名已改为报错拒绝。
- `Sink::write_err` 只是给 `printf -v` 开的一条旁路，普通管道的 stdout/stderr 仍是同一个 sink，真正的 `2>file` 分离仍未实现。
- 顺带发现但未修：`printf '%f' 1.5x` 这类带尾随字符的浮点，bash 会格式化已解析前缀 `1.5` 并报 invalid number，nsh 仍按 0 处理并报 invalid number（本轮 `pv.badfloat` 只覆盖 `abc`）。
- nsh 其余未做项：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read -t/-a/-p/-u/-e/-i`、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` gettext、`printf` 的 `%a/%A`、`inf`/`nan`、`%q`。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–466 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 26`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 466 批 `22d75e40583494e62f2b50ff3f9c4378e8383e5c`，远端 fork `fix/nightly-bugfixes` 开工时同 SHA。
- 本批修复：`printf -v var` / `-vvar` 赋值（含多 `-v`、`--`、单 `-`、选项错误、标识符校验、诊断与数据分流、出错保留已格式化前缀），并顺带让未知选项 `-x` 返回状态 2 而不是被当作格式串输出。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u/-e/-i`）、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` 的 gettext 查找、`%a`/`%A`、`inf`/`nan`、`%q`。
