# 第 468 批：nsh `printf %q`/`%#q` 与浮点前缀解析

## 一、问题（对照本机 msys bash 5.3 C.utf8 实测，`probe468_q*.sh`、`probe468_f.sh`）

第 467 批给 `printf` 补了 `-v`，并顺手登记了两处缺口：`%q` 尚未实现；`printf '%f' 1.5x` 这类带尾随字符的浮点数和 bash 行为不一致。本批把这两条都补上。

### 1. `%q` / `%#q` 原本是非法格式字符

nsh 的 `printf_format` 只认 `%s %b %c %d %i %u %o %x %X %f %F %e %E %g %G`，`printf '%q' 'a b'` 直接报 `printf: %q: invalid format character` 并返回 1。实际脚本常用 `eval "cmd $q"`、把参数安全拼回命令行等场景依赖 `%q`。bash 5.3 实测行为：

- **普通文本走反斜杠转义**：空串与缺参都是 `''`；`abc`、`123`、`-x`、`a_b.c/d:e@f%g+h=i`、`a=b` 原样输出；空格、单双引号、反斜杠、`$`、反引号、`!`、`*`、`?`、`[`、`]`、`{`、`}`、逗号、分号、`&`、`|`、`<`、`>`、`(`、`)`、`^` 前加 `\`；`#` 只在词首转义（`#` → `\#`，`a#b` → `a#b`）；`~` 只在词首或紧跟 `=`/`:` 时转义（`~root` → `\~root`，`a=~b` → `a=\~b`，`a:~b` → `a:\~b`，`a~b`、`a:.~`、`a=b:c~d` 保持原样）；合法 UTF-8（如 `中文`、`é`）原样输出。
- **控制字节与非法 UTF-8 改用 `$'...'`**：tab/换行/回车/ESC/响铃/退格等控制字节出现时整串切成 ANSI-C 引用，短转义用 `\a \b \t \n \v \f \r \E`，其他控制字节用三位八进制（`\001`、`\037`、`\177`），单引号写作 `\'`，反斜杠写作 `\\`；`中\n` 这类混合文本在 `$'...'` 内仍保留可读 UTF-8；非法字节如 `\200\377` 写成 `$'\200\377'`。
- **`%#q` 是单引号形式**：普通文本包单引号，内嵌 `'` 写作 `'\''`（`'a'\''b'`），双引号、`$`、反斜杠、`~`、`#`、`!`、`*` 都原样放进单引号；空串/缺参仍是 `''`；带控制字节或非法 UTF-8 时与 `%q` 一样退回 `$'...'`。
- **宽度/精度作用在引用后的结果上**：`%10q 'a b'` → 6 个空格 + `a\ b`；`%-10q` 右侧补齐；`%.3q 'a b'` → `a\ `（先得到 `a\ b` 再按输出字节截断），不是截断操作数后重引用；`%.0q` 为空；`%6.2q 'a b'` → `    a\`；`%#.4q 'a b'` → `'a b`（引号也被精度截断）；`%+q`/`% q` 无效，`%05q` 只把 5 当宽度、零填充忽略（` a\ b`）。
- **组合能力**：`%q` 可和 `-v`、`eval`、其他转换混用，如 `printf -v q '%q' 'a b'; eval "x=$q"` 得到 `x` 为 `a b`；非法转换 `%Q` 仍报 invalid format character。

### 2. 浮点数遇到尾随字节时整串作废

nsh 的 `pf_decimal` 要求整个参数（去掉首尾空白后）全是数字，`1.5x` 直接返回 `None`，`pf_float_arg` 报 invalid number 并格式化为 `0`。bash 走 C `strtod` 语义：解析出合法数字前缀后仍格式化该前缀，同时因末尾有未消费字节报 `invalid number`、状态 1。实测：

- `%f 1.5x` → 报错 + `1.500000`；`1.5e2abc` → `150.000000`；`.5xyz` → `0.500000`；`-2.5px` → `-2.500000`；`+3.5%` → `3.500000`。
- `1e`、`1e+`、`1e-x` → 数字只取到 `1`（悬空的 `e`/`e+` 不被吞掉），报错并输出 `1.000000`；`1..2` → `1.000000`；`1.2.3` → `1.200000`。
- 前导空格由 `strtod` 跳过，不报错（`' 1.5'` → `1.500000`、状态 0）；尾随空格不算合法输入（`'1.5 '` → 报错 + `1.500000`、状态 1）。
- 空串、纯空白、`.`、`+.`、`abc` 没有数字前缀 → 报错并输出 0；`1e999` 仍正常溢出处理。

## 二、改法

### `apps/src/shell/cmds.rs`

- **浮点前缀解析**：`pf_decimal` 返回 `(neg, mant, exp10, trailing)`，只跳过前导空白；数字循环在第一个不能继续的字节停下；指数只在 `e/E`、可选符号后确实有至少一个数字时才被消费，否则留给尾部检查；`trailing = (i != arg.len())`。`pf_float_arg` 在 `Some((..., trailing))` 且 `trailing` 时仍打印 `printf: ARG: invalid number` 并把状态置 1，但返回已解析的 `(neg, mant, exp10)` 交给现有定点/科学计数/通用格式化器，因此 `%f %e %g` 自动获得前缀格式化；无数字前缀走原来的零值报错分支。整数 `pf_num`（`%d/%u/%o/%x`）与 `%*` 宽度解析未动，仍保留 nsh 既有的首尾空白 trim 行为。
- **`%q` 基础设施**：新增 `pf_utf8_len`（严格 UTF-8 2–4 字节序列校验，拒绝过长编码、代理区、截断序列）、`pf_q_needs_ansi`（任一字节 `<0x20`、`0x7f` 或非法 UTF-8 即需要 `$'...'`）、`pf_q_octal`、`pf_q_ansi`（`$'...'`，短转义 + 单引号/反斜杠 + 其他控制/非法字节三位八进制，合法 UTF-8 原样保留）、`pf_q_plain`（反斜杠转义，安全字符集为字母数字与 `@ % + = : / - _ .`，`#` 仅词首转义，`~` 仅词首及紧跟 `=`/`:` 时转义）、`pf_q_alt`（`%#q`：普通文本单引号包裹、`'` → `'\''`，控制/非法字节退回 `pf_q_ansi`）。
- **`%q` 输出**：`pf_quote` 先把引用结果写入 `Capture`，再用 `pf_str(out, ..., width, left, prec)` 施加宽度与精度，因此精度截断的是引用后的最终字节，与 bash 一致（包括截断引号）。`printf_format` 的转换分支新增 `b'q'`，缺参按空串处理（输出 `''`），`alt`（`#` 标志）决定走 `pf_q_plain` 还是 `pf_q_alt`。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_468` **+65 条**（1573 → **1638**，全部 `q468.*` / `f468.*`）：

- `%q` 普通文本 20 条：空串、缺参、安全词表、`=`/`:`/`@`/`+`/`%`、单空格/多空格、单双引号、反斜杠、`$`、反引号、`!`、glob、花括号与逗号、8 种 shell 运算符、`#` 词首/词中、`~` 词首/词中、`=`/`:` 后的 `~`、URL 中的 `?`/`&`、UTF-8 与中英混合。
- `%q` 控制字节 8 条：tab、换行、回车、ESC、响铃/退格、一组控制字节（`\001\002\003\033\177`）、含单引号换行、含中文换行。
- `%q` 集成 5 条：与 `%s` 混用、`printf -v` 捕获 `%q` 结果、`eval "x=$q"` 往返（空格与单引号两种）、`%Q` 仍报非法格式字符。
- `%#q` 9 条：空串、缺参、普通词/空格/单引号、双引号/`$`/反斜杠、`~`/`#`/`!`/`*` 原样置于单引号、中文、换行/单引号控制串退回 ANSI-C、tab 退回 ANSI-C。
- 宽度/精度/flags 9 条：`%10q`、`%-10q`、`%.0q`、`%.1q`–`%.4q`、`%.2q`/`%.3q`/`%.4q` 对已引用文本截断、`%6.2q`/`%-6.2q`、`%#.2q`/`%#.4q`/`%#.5q`、`%#6.3q`/`%-#6.3q`、`%+q`/`% q`/`%05q`。
- 浮点前缀 14 条：`%f` 的 `1.5x`、`1.5e2abc`、`.5xyz`、尾随空格、前导空格（无错）、`1e`、`1e+`、`1..2`、`1.2.3`、`-2.5px`；`%e 1.5x`；`%g 0.5xyz`；格式复用 `'%f %f' 1.5x 2`；`printf -v v 'x%f' 1.5x` 下诊断走 stderr 且变量保留 `x1.500000`、rc=1。

期望值取自本机 msys bash 5.3 C.utf8 `probe468_q.sh`~`probe468_q8.sh`、`probe468_f.sh`；因 nsh 报错与正常输出汇聚到同一测试捕获流，带前置字面量的浮点用例按实际顺序断言为 `<printf: ...: invalid number\n1.500000>`。

## 四、证据

- 本机 rustc（`-O --edition 2021 -A warnings`）：exec `[SHELL-EXEC-TEST] 1638 checks, 0 failures`（1573 → 1638，+65，输出 `C:\msys64\tmp\sel468_c.out`）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan468.out`）。
- 反向对照 `C:\msys64\tmp\rev468`（从 `rev467` 复制后移走旧 shell，`git archive HEAD apps/src/shell` 取第 467 批源码 + 468 新 selftest；旧 `cmds.rs` 中本轮新增符号 `pf_q_plain`/`pf_q_alt`/`pf_quote` 匹配 0）：exec `[SHELL-EXEC-TEST] 1638 checks, 63 failures`（`C:\msys64\tmp\rev468_full.out`，harness 只打印前 40 条；首条 `FAIL q468.empty` 旧代码报 `printf: %q: invalid format character`，期望 `''`）。
- 54（192.168.1.54）：上传 2 个文件——`apps/src/shell/cmds.rs`（262261 B）、`scripts/shell-exec-selftest.rs`（211723 B）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log`（242 行）第 242 行 `exit=0`，第 241 行 `[54-build] EFI + ISO ok 2026-12-22T07:20:42+08:00`，第 70 行 `apps: nsh 300008 bytes`（467 批 298160，+1848）；`out/NOVUS.EFI` 6,237,375 B md5 `a815a83b2a041b74deab5deae0e82f5b`（467: 6,235,327 B `12dad8a0e9c09dc47c83bf34d11862ba`，+2048 B）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `4ba04c6abac6e3bb4575f494fd2bab6a`（467: `3d9ca3cbf36c169fccf01210eeed22ab`）。
- 54 全套 CI：`CI_RC=0`，`/home/zcy/ci.log`（182 行）**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（日志 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（日志 `[SHELL-EXEC-TEST] 1638 checks, 0 failures`）。

## 五、本轮没做到的

- **非法 UTF-8 操作数无法从 nsh 命令行进来**：测试 `$'\200\377'` 时发现 `apps/src/shell/parse.rs:finish_word` 会对每个词做 `from_utf8` 检查，失败就按 `valid_up_to()` 砍掉非法尾巴（`$'\200\377'` 变成空串，`$'a\200b'` 变成 `a`）。因此 `pf_q_ansi` 的非法字节分支目前只是防御性实现，无法通过 shell 参数用用例覆盖（本批已移除 3 条因此失败的测试）；未改动 `finish_word` 的 UTF-8 归一化策略。
- bash 的 `%f 0x10` 按十六进制浮点得到 `16.000000`；nsh 的 `pf_decimal` 只认十进制，`0x10` 现在会解析成 `0` + 尾随 `x10`，报 invalid number 并输出 `0.000000`，本轮未补十六进制浮点。
- `%q` 只覆盖 bash 在 UTF-8 locale 下的行为；nsh 无 locale 概念，`$'...'` 内对合法 UTF-8 一律原样保留。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–467 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 27`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 467 批 `af9b1883eab2612f2a76ce235b77770daa5028f7`，远端 fork `fix/nightly-bugfixes` 开工时同 SHA。
- 本批修复：`printf` 支持 `%q` 与 `%#q`（反斜杠转义、`$'...'` 控制字节、单引号形式、宽度/精度作用在引用结果、与 `-v`/`eval` 组合），并修 `%f/%e/%g` 遇到尾随字节时丢掉合法数字前缀的问题。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u/-e/-i`）、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` 的 gettext 查找、`%a`/`%A`、`inf`/`nan`、十六进制浮点。