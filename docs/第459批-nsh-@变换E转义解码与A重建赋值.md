# 第 459 批：nsh 补全 `${name@op}` 变换——`@E` 转义解码、`@A` 重建赋值、`@K`、`@a`

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测，`probe459a~f.sh`）

第 457 批给 nsh 加了 `${name@Q}` / `@U` / `@u` / `@L`，其余 `@` 运算符一律 `bad substitution`：

- **`${v@E}` 不可用**：bash 里 `v='a\tb'; echo "${v@E}"` 输出真正的 TAB、`v='\x41\u4e2d\0101'` 输出 `A中` + 0x08 + `1`、`v='\cA'` 输出 0x01、`v='a\0b'` 截成 `a`；nsh 报 `nsh: ${v@E}: bad substitution` 并中止整行。
- **`${v@A}` 不可用**：bash 里 `x='a b'; echo "${x@A}"` 输出 `x='a b'`（内嵌 `'` 写成 `'\''`，未设置的变量为空，`v=$'a\nb'` 这种带控制字节的值改用 `v=$'a\nb'` 的 `$'...'` 形式，`v='中文 a'` 仍是单引号形式，`set -- p1 'p 2'; echo ${@@A}` 输出 `set -- 'p1' 'p 2'`、`${1@A}` 为空）；nsh 同样 `bad substitution`。
- **`${v@K}` / `${v@a}` 不可用**：bash 里普通标量变量 `${v@K}` 等于 `${v@Q}`（`'hello'`），`${v@a}` 对无属性的普通变量为空串；nsh 均 `bad substitution`。
- 另外 `$'...'` 的转义解码逻辑（第 458 批）写死在“遇到 `'` 收尾”的假设里，不能直接复用到变量值上：值里没有收尾引号，`'` 是数据、`\c'` 是控制转义（0x07）而不是“字面 `\c`”。

## 二、改法（`apps/src/shell/parse.rs`）

1. **`push_ansi_c` 抽成共享解码器 `decode_ansi_c(seg, start, stop_at_quote, w, q, wlen)`**：
   - `stop_at_quote = true` 保持 `$'...'` 原语义：`'` 收尾并返回其后下标、`\c` 紧跟收尾 `'` 保持字面、NUL 用 `skip_to_ansi_c_end` 跳到收尾引号继续后面的拼接（`x$'a\0b'y` → `xay`）。
   - `stop_at_quote = false` 供 `${name@E}` 用：整段值就是一个 run，`'` 是普通数据、`\c'` = 0x07、`\c` 在值尾保持字面 `\c`、NUL 直接结束输出（`v='a\0b'` → `a`）。
   - 转义表与 458 批一致：`\a \b \e \E \f \n \r \t \v \\ \' \" \?`、八进制 `\nnn`（最多 3 位取低 8 位，`\0101`→0x08+`1`）、`\xHH`（最多 2 位，`\x123`→0x12+`3`）、`\uHHHH` / `\UHHHHHHHH`（UTF-8，代理区/超 U+10FFFF → U+FFFD）、`\cX`（`\c?`→0x7f、`\c\\`→0x1c）；未知/无数字转义保持字面；尾随单个 `\` 保持字面。`push_ansi_c` 现在只是 `decode_ansi_c(seg, i + 2, true, ...)` 的薄包装。
2. **新增 `push_q_quoted` / `push_a_quoted` / `push_at_a`**：
   - `push_q_quoted`：`'...'` 包裹、内嵌 `'` → `'\''`，`@Q` / `@K` 共用；
   - `push_a_quoted`：值全为可打印 UTF-8 时与 `@Q` 相同；含控制字节（`< 0x20` 或 `0x7f`）或不是合法 UTF-8 时改用 `$'...'`，内部 `\a \b \E \f \n \r \t \v \\ \'` 用短转义，其余控制/非法字节写三位八进制（`\001`、`\037`、`\177`、`\200`），合法 UTF-8 多字节原样保留（`v='中文 a'` → `v='中文 a'`）；
   - `push_at_a`：`NAME=` + `push_a_quoted(value)`。
3. **`push_at_op` 增加 `name` 参数并扩充分支**：`Q | K` → `push_q_quoted`；`E` → `decode_ansi_c(val, 0, false, ...)`；`A` → 名为全数字（`${1@A}`、`${0@A}`）时按 bash 输出空，否则 `push_at_a(name, val)`；`a` → 不输出（nsh 变量没有属性位）；`U` / `L` / `u` 原样。所有产出字节仍标 `quoted=true`（不参与 glob）。
4. **`expand_var` 的 `${name@op}` 分派**：`matches!` 加入 `K`、`E`、`A`、`a`（未支持的 `@P` 等仍 `nsh: ${v@P}: bad substitution` rc1）；`${@@op}` / `${*@op}` 中 `@A` 特判为 `set --` + 每个位置参数经 `push_a_quoted` 单引号化后以单空格连接（无位置参数时为空，与 bash 一致）；其余运算符继续逐位置参数变换后空格连接；`@a` 走原循环因此两个位置参数时自然得到 bash `echo ${@@a}` 的一个空格。

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_459` **+72 条**（817 → **889**）：
  - `atE.*` 31：plain / tab / nl（`wc -l` = 2）/ 8 个简单转义 / 反斜杠 / `\"` `\?` 与 `\'` 分开验证 / `\101\102\7` / `\0101` / `\x41\x4a\x1Z` / `\x123` / `\u4e2d\u6587` / `\U0001F600` / `\uD800`→U+FFFD / 混合 / 未知 `\q\z\X41` / 无数字 `\x\u\U` / 尾随 `\` / 单独 `\` / `\ ` / `\cA` / `\c?` / `\c\\` / 值尾 `\c` / `\c'`→0x07 / NUL 三种（`\0`、`\x0z`、词中 `x${v@E}y`→`xay`）/ unset / 空串 / 词内 / `${1@E}` / `${@@E}` / 无引号不 glob（`v='*'`）；
  - `atA.*` 22：空格、内嵌单引号、普通、空串、未设置、`$`、反斜杠、尾随反斜杠、UTF-8、换行、TAB、`\x01`、`\x7f`、ESC、BEL、混合 `a\nb'c\d"e`、`*` 不 glob、`${1@A}` 空、`${0@A}` 空、`${@@A}` / `${*@A}` 两参数、单参数、无位置参数；
  - `atK.*` 7：plain / space / quote / empty / unset / glob / `${@@K}`；
  - `ata.*` 6：变量 / unset / 空串 → `[]`，`${@@a}` 两参数 → `[ ]`、无参数 → `[]`，`${1@a}` → `[]`；
  - 未支持运算符 2：`${v@P}` 仍 `bad substitution` 并中止整行、`echo ok` 恢复。
- 期望值来自本机 msys bash 5.3 C.utf8 `probe459a.sh`~`probe459f.sh` 实测；例外只在 458 批已文档化的两处：`\uD800` 等非标量输出 U+FFFD（bash 输出非法 UTF-8 字节），`@E` 在 C locale 下的 `\u` 仍按 UTF-8 解码（与 nsh `$'...'` 一致，bash C locale 会回显成大写 `\u4E2D` 字面量）。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 889 checks, 0 failures`（817 → 889，+72）、`[SHELL-SCAN-TEST] 144 checks, 0 failures`（本批未改 scan.rs）。
- 反向对照 `C:\msys64\tmp\rev459`（复制 `rev458` 后用 `git archive HEAD apps/src/shell` 换回第 458 批源码 + 459 新 selftest）：exec `[SHELL-EXEC-TEST] 889 checks, 70 failures`（首条 `FAIL atE.plain: rc=1 out="nsh: ${v@E}: bad substitution\n"`，`atE.*`、`atA.*`、`atK.*`、`ata.*` 均因 `bad substitution` 失败，只有 `at459.bad.P` 与 `at459.recover` 在旧代码上本来通过）。
- 54（192.168.1.54）：上传 `apps/src/shell/parse.rs`、`scripts/shell-exec-selftest.rs`（2 个文件）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T02:36:35+08:00`，第 62 行 `apps: nsh 281600 bytes`（458 批 280312，+1288）；`out/NOVUS.EFI` 6,218,943 B md5 `818634fd3fffa9b43b38e8145da44a33`；`out/novus-live-1.6.0.iso` 73,005,056 B md5 `d469296ada5c6c9f943ce54fede7b41b`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh`（`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（末行 `[SHELL-EXEC-TEST] 889 checks, 0 failures`）。

## 五、本轮没做到的

- `${v@P}`（提示符展开：`\u \h \w \n \t \d \$` 等）仍未实现，继续保持 `bad substitution`（nsh 没有主机名/进程号/作业表，时间相关转义也依赖 RTC 端口，留待单独一批）；`@k`、`@Q` 的数组形式（无数组）不适用；
- `@E` 解出的非法单字节（`v='\xff'`）仍受 `finish_word` 的合法 UTF-8 截断影响；`@A` 不含 `declare -x`/`declare -r` 前缀（nsh 不区分属性，所有变量一律 `name='value'`）；
- `${@@op}` 仍按 nsh 既有设计空格连接为单个词，不做 bash 的多词拆分；`${@@K}` 在 bash 中每项是独立词，nsh 输出 `'p1' 'p 2'` 单串（`echo` 文本相同）；
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–458 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲，反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 18`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工时 HEAD 为第 458 批 `41508b56e7135774962708040452df8a2bb8688d`。
- 本批划掉 nsh 待办中的：`@E / @A / @K / @a`（`@` 变换补全到除 `@P` 外的 bash 运算符）。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 自定义 IFS 与 bash 选项、`test` 权限/链接/时间戳类、`${v@P}`、`${!}`/`${!*}` 空前缀、`$"..."` 的 gettext 查找与 `expand_word` 内 `$"`。