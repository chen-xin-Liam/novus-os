# 第 454 批：nsh 算术展开 `$(( ... ))`、`${NAME:-word}` 族、`printf` / `type` 内建、`alias` 名字校验与裸括号语法错误

## 一、问题（探针实测，`scripts/probe-tmp454.rs` 三轮共 80 + 127 + 49 行）

把第 450 批的端到端夹具复制成探针，喂进对照 bash/POSIX 应当展开或报错的行，修前输出：

- **算术展开被当成命令替换**：`echo $((1+2))` → `(1+2): command not found` rc 127；`echo $((1<<4))` 因为 `1<<4` 被当重定向，甚至会在根目录建出文件，输出 `16` 的背后是一次写盘。
- **`${NAME:-word}` 族是字面量**：`echo ${NOPE:-def}` 原样打印 `${NOPE:-def}`，`${x:+alt}`、`${x:=v}`、`${x:?msg}` 同样；`${1:-x}` 也不认。
- **没有 `printf` 内建**：`printf '%05d\n' 42` → `printf: command not found` rc 127。
- **没有 `type` 内建**：`type echo` → `type: command not found` rc 127。
- **`alias` 名字不校验**：`alias a/b=c` 被接受并让别名表里多出一个永远打不出来的名字；超过 16 字节的名字被 `set_alias` 静默截断，两个不同长名会互相覆盖。
- **裸括号当普通字符**：`echo $((1+2)))` 打印 `3)`、`echo (a)` 打印 `(a)`，bash 都是 `syntax error near unexpected token` rc 2。
- **算术或 `${x:?}` 出错后整行继续跑**：`echo hi; echo $((1/0)); echo after` 在修前把 `after` 也执行了（交互式 bash 出错即回到提示符，后面的语句不跑）。

## 二、改法

1. **算术求值器**（新增 `apps/src/shell/arith.rs`，`mod.rs` 加 `mod arith;`；`parse.rs::finish_subst` 在 `seg[start+2] == '('` 且 `skip_subst` 返回的 `j` 满足 `seg[j-1] == ')'` 时按算术处理，`inner = &seg[start+3..j-1]`，`arith::eval` 成功则 `push_i64`，失败 `shell.set_arith_err(e)`）
   - `i64` 回绕运算；字面量十进制、`0x`/`0X`、前导 `0` 八进制、`base#digits`（2..64，`2#101`=5、`36#z`=35），非法数字（`08`、`2#102`）报 `value too great for base`；
   - 变量：裸变量名、`$x`、`${x}`、`$?`、`$1..`、`$#`、`${#}`；变量值递归按表达式求值（`x=1+2` → `$((x))`=3，`x=abc` → 0，`x=x` → `expression recursion level exceeded`）；表达式内 `$(...)` 走 `Capture` + `run_subst`，嵌套 `$((...))` 递归求值；
   - 运算符优先级从低到高：逗号、赋值 `= += -= *= /= %= <<= >>= &= ^= |=`、三元 `?:`、`||`、`&&`、`|`、`^`、`&`、`== !=`、`< <= > >=`、`<< >>`（移位量 `& 63`）、`+ -`、`* / %`、右结合 `**`、一元 `+ - ! ~`、括号；
   - `&&`、`||`、`?:` 短路：未选分支只解析不求值（`$((0 && 1/0))`=0、`$((0 ? 1/0 : 5))`=5）；
   - 错误返回静态串：`division by 0`、`operand expected`、`syntax error in expression`、`value too great for base`、`exponent less than 0`、`expression recursion level exceeded` 等；`Shell` 新增 `arith_err: Option<&'static str>` 与 `set_arith_err`/`take_arith_err`，`run_statement` 在 `parse_command` 后立即检查：写 `nsh: arithmetic error: <e>\n`、关 `stdin_fd`、`clear_spill`、`self.last = 1`、置 `abort_line = true` 返回 1（整条命令不执行，同一行后续语句也不跑）。
2. **`${NAME:-word}` 族**（`parse.rs::expand_var` 的 `${` 分支，位于全数字 `${1}` 块之后、普通 `${NAME}` 之前；新增递归展开 word 的 `expand_word` 与做嵌套 `${...}` 平衡的 `find_brace_close`）
   - 支持 `:-` `-` `:+` `+` `:=` `=` `:?` `?`，带冒号时空值也算未设；名字可为变量或数字位置参数（`${1:-x}`）；word 内继续展开 `$`、`${...}`、`$(...)`、`$((...))`；
   - `:=` 对非位置参数且名字 ≤16 字节回写 `shell.set_var`；`:?` 把 word 展开结果（或默认 `parameter null or not set` / `parameter not set`）经 `raise_xerr` 报错；`Shell` 新增 `xerr` 状态（`xerr: bool`、`xerr_name[32]`/`xerr_nlen`、`xerr_msg[128]`/`xerr_mlen`、`raise_xerr`/`has_xerr`/`write_xerr`），`run_statement` 在算术检查后检查：写 `nsh: <NAME>: <msg>\n`、`last = 1`、`abort_line = true` 返回 1。
3. **`printf` 内建**（`cmds.rs` 新增 `put_n`/`put_padded`/`pf_hex`/`pf_unicode`/`pf_octal`/`fmt_escape`/`b_escape`/`pf_trim`/`PfNum`/`pf_num`/`pf_signed`/`pf_unsigned`/`pf_decimal`/`pf_fixed`/`pf_int`/`pf_str`/`next_arg`/`cmd_printf`，注册到 `BUILTINS` 的 `echo` 之后；顶部 import 加 `Capture`）
   - 首参 `--` 结束选项；无参数 `printf: usage: printf format [arguments]\n` rc 2；
   - 格式串转义：`\n \t \r \a \b \e \E \f \v \\ \" \'`、`\0NNN` 1–3 位八进制、`\xHH`、`\uHHHH`/`\UHHHHHHHH`（越界/代理区 → U+FFFD，0 位保留字面）、未知 `\c` 保留字面 `\c`；
   - 转换：`%%`、`%s %b %c %d %i %u %o %x %X %f %F`；标志 `- + 空格 # 0`；宽度/精度常量与 `*`（宽度上限 4096）；长度修饰符 `h l L j z t` 忽略；格式在参数耗尽后重复，若某轮零消费则停；
   - 缺参不报错（`printf '%d %d\n' 1` → `1 0`、`printf '%f %f\n' 1.5` → `1.500000 0.000000`）；显式空串算非法数字：`printf: <arg>: invalid number` rc 1 并输出已解析值（`0` / `0.000000`）；坏尾字节保留前缀输出并报错；溢出报 `Numerical result out of range` 并饱和；`-9223372036854775808`、`%u 18446744073709551615` 正常；`'A` → 65；`0x`/前导 `0` 八进制/`+5`/带空格数字都认；
   - `%b` 展开反斜杠（`\0NNN`/`\NNN` 八进制、`\x`、`\u`/`\U`、`\c` 停止全部输出），`%5b` 按渲染后字节补空格、`%.2b` 按字节截断；
   - `%f` 纯整数运算：`pf_decimal` 解析符号、尾数 `u128` 与十进制指数；按 `prec` 缩放，负幂除以 10^k 采用 half-to-even 舍入（`%.0f` 2.5→2、3.5→4、0.5→0、-2.5→-2），默认精度 6、上限 18；`-0` 保留 `-0.000000`；超出 u128 饱和；
   - `%#x`→`0xff`、`%#X`→`0XFF`、`%#o`→`010`、`%#05x`→`0x0ff`、`%.3d`→`007`、`%.0d` 0→空、`%#.0o` 0→`0`；有精度时整数忽略 `0` 标志；未知转换输出 `printf: %<c>: invalid format character\n` rc 1，格式串以 `%` 结尾输出 `printf: '%': missing format character\n` rc 1。
4. **`type` 内建**（`cmds.rs` 新增 `cmd_type`，插在 `cmd_which` 后，注册到 `BUILTINS` 的 `which` 之后）
   - `type [-a] [-t] [-p] [--] name...`：默认 `name is a shell builtin` / `name is aliased to 'value'` / `name is /Novus/bin/name.nuc`；`-t` 打 `alias`/`builtin`/`file`；`-a` 列全部匹配；`-p` 仅应用路径（内建/别名无输出但不算未找到，rc 0）；未找到 `type: name: not found` rc 1 并继续处理后续名字；未知选项 `type: -x: invalid option` + `type: usage: type [-apt] name [name ...]` rc 2；无参数 rc 0。
5. **`alias` 名字校验**（`cmds.rs::cmd_alias` 定义分支）：含 `/` → `alias: <name>: invalid alias name\n` rc 1；>16 字节 → `alias: <name>: name too long (max 16 bytes)\n` rc 1（防 `set_alias` 静默截断）；空名（`alias =y`）→ `alias: =y: invalid alias name\n` rc 1；`1x`、`a.b` 照 bash 接受。
6. **裸括号与行中止**（`scan.rs::check_syntax` 增加顶层 `(` / `)` 报 `unexpected token '('` / `unexpected token ')'`；`mod.rs` 新增 `abort_line: bool`，`run_line_with` 在每条语句后检查，算术/`${x:?}` 拒绝语句后同一行余下语句不再执行）

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_454` **+137 条**（348 → **485**）：算术 38（含 9 条算术错误、1 条行中止后恢复）/ 裸括号语法 5 / `${}` 族 17 / `printf` 60 / `type` 11 / `alias` 6。另有一批边界在探针里核对（`$#` 进算术、`${#}`、`%f` 舍入、`%b` 宽度与精度、`%#05x`、`%zu`、`printf '%'` 等）。
- `scripts/shell-scan-selftest.rs` `check_syntax` **+8 条**（116 → **124**）：`$((1+2)))`、`(a)`、`a)`、`echo $(echo x) (echo y)` 报错；`$((1+2))`、`'(a)'`、`\(a\)`、`"(a)"` 不变。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 485 checks, 0 failures`、`[SHELL-SCAN-TEST] 124 checks, 0 failures`。
- 反向对照 `C:\msys64\tmp\rev454`（复制 `apps/src`、`lib/novuslib-rs/src/crypto` 与两个新用例，再用 `git archive HEAD apps/src/shell` 整目录覆盖为第 453 批版本）：
  - exec：`[SHELL-EXEC-TEST] 485 checks, 131 failures`（算术当命令替换/建文件、`${}` 字面、`printf`/`type` 未找到、`alias` 不校验、裸括号照打）；
  - scan：`[SHELL-SCAN-TEST] 124 checks, 4 failures`（4 条括号语法错全部漏报）。
- 54（192.168.1.54）：上传 7 个文件（`apps/src/shell/{arith,cmds,mod,parse,scan}.rs` 与两个 selftest）。直接跑 `bash scripts/shell-exec-selftest.sh` → `[SHELL-EXEC-TEST] 485 checks, 0 failures` `EXEC_RC=0`；`bash scripts/shell-scan-selftest.sh` → `[SHELL-SCAN-TEST] 124 checks, 0 failures` `SCAN_RC=0`。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T00:19:54+08:00`，第 53 行 `apps: nsh 259704 bytes`（453 批 235784，+23920）；`out/NOVUS.EFI` 6,196,927 B md5 `364dd2ac802780355b0d2dc1398b9df7`；`out/novus-live-1.6.0.iso` 72,988,672 B md5 `a3186c0f0f09885a8d69feabeb7d1f50`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh - 0.164s`、第 180 行 `[PASS] shell-exec-selftest.sh - 1.365s` 在列。

## 五、本轮没做到的

- `%e` / `%E` / `%g` / `%G` 未实现（走到 `invalid format character` rc 1）；`%f` 只做定点、精度上限 18、大数靠 u128 饱和（超过约 3.4e38 输出饱和值而非正确舍入）。
- 算术：`y++`/`--y` 等自增减未实现（报 operand expected）；变量值递归求值有深度上限；算术错误 bash 非交互会退出整个 shell，nsh 只中止当前行、保持 shell 存活（交互等效）；`nsh: arithmetic error:` 与 `nsh: NAME:` 的消息格式是自行定义（非 bash 原文）。
- `${x#pat}`/`${x%pat}`/`${x:offset:len}` 未实现（仍按字面输出）；`:=` 回写只支持名字 ≤16 字节、不能写位置参数。
- `type` 只认别名/内建/`KNOWN_APPS` 应用三类（没有 PATH 搜索，nsh 本身也没有 PATH 概念）；`printf` 的 `\uHHHH` 在格式串按 UTF-8 字符处理（本机 bash 实测把 `\u4E2D` 原样输出，GNU printf 才转字符，这里跟的是 GNU 语义）；`printf '%d' ''` 报 invalid number，部分 shell 会静默输出 0。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme、3) kernel/fs 降级路径、4) 非理想设备用例、5) KI-13/KI-14、6) 长会话键盘失灵本轮均未动；本轮无 UI 改动，按 434–453 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲；反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 13`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；HEAD 为第 453 批 `8bce86f2b73c5e4c74e1d918f241ce3b2df62b90`（`%G?` = `G`）。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；另 nsh 这边继续待做：`$( (cmd) )` 子 shell、`${x#pat}`/`${x%pat}`、`echo $$`、`set -e/-x`、`$[1+2]`、`%e/%g`、`command -v`、`2>file` 真分离。