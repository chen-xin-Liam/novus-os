# 第 471 批：nsh `${name@P}` 提示符转义展开

## 问题

第 459 批补齐了 `${name@Q/@K/@U/@u/@L/@E/@A/@a}` 之后，剩下的 `${name@P}` 仍被当作未知操作符拒绝：

```
nsh$ v='\u@\h:\w\$'; echo "${v@P}"
nsh: ${v@P}: bad substitution
```

`bash 5.3.20` 会把参数值按提示符字符串解码（`user@host:/cwd$`）。脚本里用它构造状态栏、提示符模板或对提示符转义做单元测试时，nsh 直接报错退出（selftest `at459.bad.P` 之前正是把 `@P` 当作“仍不支持的示例”）。

## 改法

全部改动在 `apps/src/shell/parse.rs`（+401/-4 行），把 `P` 加入 `@` 操作符分发，并新增纯无分配的实现：

1. **`push_prompt_value`**：逐字节扫描参数值，`\` 后按 Bash 提示符规则解码：
   - 身份：`\u` → `user`（与 nsh 自带提示符 `user@novus:<cwd>$` 一致，不读 `$USER`）、`\h` / `\H` → `novus`、`\s` → `nsh`、`\v` → `1.6`、`\V` → `1.6.0`（取编译期 `NOVUS_VERSION`）、`\$` → `$`。
   - 路径：`\w` 输出当前目录并把 `$HOME` 缩写为 `~`（`HOME` 末尾斜杠会先剥掉；`/Users/alice` 不会误缩写 `/Users/al`）；`\W` 输出最后一段目录，当前目录正好是 `$HOME` 时为 `~`，根目录为 `/`。
   - 时间：`\d`（`Mon Dec 21`）、`\t`（24 小时 `HH:MM:SS`）、`\T`（12 小时 `HH:MM:SS`）、`\@`（12 小时 `HH:MM AM/PM`）、`\A`（24 小时 `HH:MM`）从 RTC（`sys::localtime()`）读取；`\D{format}` 走内置的小型 `strftime`，覆盖 `%a %A %b %B %h %C %d %D %e %F %H %I %j %m %M %n %p %P %R %S %t %T %u %w %y %Y %%`，未知 `%x` 原样输出。
   - 控制字符与八进制：`\a`、`\e`、`\n`、`\r`、`\\`；`\nnn` 最多三位八进制（`\044` → `$`，`\101` → `A`，`\12` → 换行，值为 0 的 `\0` / `\400` 不输出）。
   - 提示符标记：`\[` / `\]` 丢弃（与 Bash 一样不计入可见宽度）。
   - 其它：`\j` → `0`、`\l` → `console`、`\!` / `\#` 用历史位置 `history_len()+1`；未知转义（`\q`、`\b`、`\f`、`\x..`、`\U...`）保留反斜杠和字母，末尾孤立 `\` 保留。
2. **`push_prompt_strftime`**：用整数运算从 `LocalTime` 格式化日期时间，含闰年与年内第几天（`%j`）、星期/月份英文名、12 小时制换算；`%F` / `%T` / `%R` / `%D` 递归复用同一套格式化。
3. **`push_prompt_cwd_w` / `push_prompt_cwd_w_basename` / `push_prompt_num` / `push_prompt_version`**：共享的路径缩写、补零数字与版本截取辅助函数；输出字节全部标为 literal（不参与 glob）。
4. **`push_at_op`** 增加 `shell: &Shell` 参数，`b'P'` 分支调用 `push_prompt_value`；`${@@P}` / `${*@P}` 复用既有位置参数循环，逐项转换后以空格连接；未设置的参数展开为空，`set -u` 下报 `nsh: NAME: unbound variable`。

## 用例与反向对照

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_471` **+48 条**（1833 → **1881**，`prompt471.*`），并把原先拿 `@P` 当“未知操作符”示例的 `at459.bad.P` 改为 `at459.bad.Z`（仍验证未知 `@` 操作符报 `bad substitution`）。期望值来自本机 msys bash 5.3.20（`LC_ALL=C`）探针 `prob471_1.sh`~`prob471_5.sh`，主机 RTC 桩固定为 `2026-12-21 21:30:05` 星期一：

- 身份/版本/标记（15 条）：`\u@\h:\w\$`、`\h|\H`、`\s \v \V`、忽略 `$USER`、`\j|\l`、`\! \# \j`、`\[a\]`、ANSI 颜色 `\e[31mX\e[0m`、`\a\e\n\r`、`\\`、末尾 `\`、`\044`、`\101\102\12\1`、`\0|\400`、未知转义 `\q\b\f\x41\U0001F600`
- 取值/拼接/位置参数（11 条）：未设置、空值、嵌入单词 `a${v@P}b`、同一行两次展开、不加引号、`@@P` 三项、`*@P`、空位置参数、`${1@P}`、`set -u` 下空值允许/未设置报错
- `\w` / `\W`（10 条）：根目录、`$HOME`、`$HOME` 子目录、`HOME` 末尾斜杠、前缀边界 `/Users/al` 不误匹配、普通目录、自定义 `HOME`、自定义 `HOME` 子目录、`HOME` 不存在、`/scr` 不匹配 `/scratch`
- 时间（13 条）：`\d`、`\t`、`\T`、`\@`、`\A`、`\D{%Y-%m-%d %H:%M:%S}`、`\D{%F %T %R %D}`、`\D{%a %A %b %B %h %j}`、`\D{%I %p %P %u %w %y %C}`、`%%`、未知 `%Q`、裸 `\D`

反向对照：`C:\msys64\tmp\rev471b` 用 `git archive HEAD`（HEAD=`88247cfa2`，即第 470 批源码：`cmds.rs` 281382 B、`parse.rs` 91231 B）加第 471 批新 selftest 编译；旧 `parse.rs` 中 `push_prompt_value` / `push_prompt_strftime` / `push_prompt_cwd_w` 匹配 0，结果 `[SHELL-EXEC-TEST] 1881 checks, 48 failures`，48 条新用例全部因旧代码报 `nsh: ${v@P}: bad substitution` 失败（首条 `FAIL prompt471.basic`）；`rev471` 中途目录被旧锁定句柄污染的结果（151 failures）已弃用，以干净目录 `rev471b` 为准。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 1881 checks, 0 failures`（`C:\msys64\tmp\sel471_a.out`）
- 本机 scan：`[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan471_a.out`）
- 反向对照 exec：`1881 checks, 48 failures`（`C:\msys64\tmp\rev471b_full.out`）
- 54 构建（上传 `apps/src/shell/parse.rs` 105421 B、`scripts/shell-exec-selftest.rs` 236764 B）：
  - `BUILD_RC=0`；`/home/zcy/build.log` 260 行
  - 第 79 行 `apps: nsh 312880 bytes`（470 批 305960，+6920）
  - 第 259 行 `[54-build] EFI + ISO ok 2026-12-22T08:40:16+08:00`
  - 第 260 行 `exit=0`
  - `out/NOVUS.EFI` 6,250,175 B，md5 `d8d5d24857bad59d48e7a87375dd5eb2`（470 批 6,243,519 B / `0550a73c5cdb04572230b61e0776b413`）
  - `out/novus-live-1.6.0.iso` 73,037,824 B，md5 `7a75d7e74cb7e7f098bf9848647ba01d`（470 批 `8549c631fca02fab8bf6100e28ce33de`）
  - `build.done` = `BUILD_RC=0`
- 54 全套 CI：
  - `CI_RC=0`；`/home/zcy/ci.log` 182 行，**180 PASS / 0 FAIL**
  - 第 179 行 `shell-scan-selftest.sh`、第 180 行 `shell-exec-selftest.sh`、第 181 行 `python-unittest`、第 182 行 `CI_EXIT=0`
  - `out/ci/host/shell-exec-selftest.sh.log` 末行 `[SHELL-EXEC-TEST] 1881 checks, 0 failures`；`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`
  - `ci.done` = `CI_RC=0`
- `git diff --stat HEAD`（仅代码）：2 文件 +473/-5 行（`parse.rs` +401/-4、`shell-exec-selftest.rs` +72/-1）；`git diff --check` 返回 0。

## 上游同步

`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 30`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并。

## 未做到 / 限制

- `@P` 当前只解码提示符反斜杠转义，不会像 Bash 那样再对值里的 `$VAR`、`$(...)`、`$((...))`、引号做二次展开；`\$` 会输出字面的 `$`。
- `\u` / `\h` / `\H` / `\s` / `\l` 固定为 nsh 的 `user` / `novus` / `nsh` / `console`，没有用户库、主机名或 tty 查询；`\!` 与 `\#` 共用历史位置（nsh 没有独立的命令计数），无后台任务所以 `\j` 恒为 0。
- `\D{...}` 只覆盖上面列出的 strftime 转换，未实现 `%Z`、`%s`、locale 名称和 GNU 的 `%-`/`%_` 标志；缺少闭合 `}` 时按普通未知转义保留原文（Bash 会回落到当前时间）。
- 参数值仍受既有 `param_value()` 的 64 字节缓冲限制，所有 `@op` 变换（含 `@P`）都只处理前 64 字节。
- 本轮无 UI 改动，未做 QEMU 截图。
- 待办清单 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 等 UI 缺陷 6) 长会话反复开关窗口后键盘失灵，本轮均未动。
- nsh 剩余待做：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项、`test` 权限/链接/时间戳类、`~user`、`$"..."` gettext、超出 38 位有效数字的大数精确格式化、越界 `ERANGE` 诊断；本批已划掉 `${v@P}`。