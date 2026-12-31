# 第 455 批：nsh 模式裁剪 `${x#pat}`/`${x%pat}`、替换 `${x/pat/rep}`、切片 `${x:off:len}`、大小写 `${x^}`/`${x,}`、`$[expr]` 与 `command` 内建

## 一、问题（对照本机 msys bash 5.2 实测）

第 454 批补上了 `${NAME:-word}` 族，但花括号参数展开其余大头仍是字面量，且 `command` 未实现：

- **模式裁剪是字面量**：`x=abcabc; echo ${x#a*c}` 原样打出 `${x#a*c}`（bash 打 `abc`）；`#`/`##`/`%`/`%%` 四种都不认，路径取目录/取文件名 `${p%/*}`、`${p##*/}` 这种 nsh 自己写脚本最常用的写法用不了。
- **模式替换是字面量**：`${x/b/X}`、`${x//[bc]/X}`、`${x/#a/S}`、`${x/%d/E}` 全部原样输出。
- **切片是字面量**：`${x:2}`、`${x:2:3}`、`${x:-2}`（带负偏移写 `${x: -2}`）都不认；`${@:2}` 取位置参数从第 2 个起也不认。
- **大小写变换是字面量**：`${x^}`、`${x^^}`、`${x,}`、`${x,,}` 不认。
- **bash 旧式算术展开 `$[expr]`** 原样输出（bash 仍支持并展开为算术结果）。
- **没有 `command` 内建**：`command -v foo`、`command -V foo` 都是 `command: command not found` rc 127；`command echo hi` 也跑不了，没法绕过同名别名/函数调用内建或应用。
- **模式里带引号的变量应按字面匹配**：`p='a*'; x='a*b'` 时实际 bash 行为是未加引号的 `${x#$p}` 把 `$p` 展开成模式 `a*`（结果 `*b`），而 `${x#"$p"}` 里引号让 `*` 变字面量（结果 `b`）；实现必须能区分「模式字节」与「字面字节」。

## 二、改法

1. **带字面掩码的 glob 匹配**（`apps/src/shell/path.rs` 新增 `pub fn pat_match(pat, lit: &[bool], name)` 与 `pat_match_impl`）
   - 与现有 `glob_match` 同语义（`*`、`?`、`[...]`/`[!...]`/`[^...]`、范围，按 UTF-8 标量步进），但 `lit[i] == true` 的字节按字面字符比较（`*`/`?`/`[` 不特殊）；`pat` 与 `lit` 等长。
2. **参数展开扩展**（`apps/src/shell/parse.rs::expand_var` 的 `${` 分支，在 454 批默认值块之后、普通 `${NAME}` 之前）
   - 新增 `param_value`，把「取名/位置参数/`@`/`*`」从默认值块提出来共用；新增 `find_top(body, target)` 在跳过 `\`、单双引号、`${...}`/`$(...)` 嵌套的前提下找顶层目标字节；新增 `pat_expand` 展开模式 word 并返回 `(bytes, lit)`、`pat_dollar` 处理模式里的 `$VAR`/`${...}`/`$(...)`/`$((...))`、`pat_trim_prefix`/`pat_trim_suffix` 按 UTF-8 字符边界列表 `boundaries` 求最短/最长匹配。
   - **裁剪** `${NAME#pat}` / `##` / `%pat` / `%%`：`#` 取最短前缀、`##` 最长前缀、`%` 最短后缀、`%%` 最长后缀；未设变量结果为空；空模式返回原串。`${x##*/}` = `bin`、`${x%/*}` = `/usr/local`、`${x%.*}` = `a.b`、`${x%%.*}` = `a`、`${x#*.}` = `b.c`、`${x##*.}` = `c`、`${x##*}` = 空、`${x%%*}` = 空。
   - **替换** `${NAME/pat/rep}`、`//`（全局）、`/#`（前缀锚定）、`/%`（后缀锚定）：`find_body_slash` 在顶层找 `/` 把 body 切成 `pat` 与 `rep`；`#`/`%` 锚定分支前缀取最长、后缀取最小 start；非锚定全局匹配跳过零长匹配（`x=abc; ${x//b*/X}` = `aX`，`${x//x*/X}` = `abc`）；空模式非锚定原样返回（`${x/}` = `abc`）；`rep` 由 `append_rep` 展开，跟 bash 5.2 语义：未转义且未加引号的 `&` 替换为匹配文本、`\&` 是字面 `&`、`\\` 是字面 `\`；替换完不再把 `/g` 当标志（`${x//b/X/g}` 的 rep 是字面 `X/g`）。`pat` 及 `rep` 里都能展开 `$var`/`${...}`/`$(...)`/`$((...))`，双引号包裹的变量按字面匹配（`${x/"$p"/X}`）。
   - **切片** `${NAME:off}`、`${NAME:off[:len]}`、`${@:n}`/`${*:n}`：`find_top_colon` 找顶层冒号；`eval_int` 用 `arith::eval` 求 offset/len（故 `${x:1+1}` = `c`、`${x: 2 - 1 }` = `bc`、`${x::2}` = `ab`、`${x:}` = 原串）；负 offset 从尾部算、越界得空串（`${x: -10}` 空）；负长度表示从尾部截掉（`${x:2:-1}` = `cde`，`${x:1:-2}` = `bcd`），算完 `end < start` 报 `set_arith_err("substring expression < 0")` 中止整行 rc 1；算术语法错原样冒泡（`${x:1+}` → `operand expected`）；`${@:n}`/`${*:n}` 按位置参数列表切片且索引 0 是 `nsh`（`set -- aa bb cc` 时 `${@:0:2}` = `nsh aa`、`${@: -1}` = `cc`、空参数时 `${@:0}`/`${@: -1}` 都是 `nsh`）。
   - **大小写** `${NAME^pat}` / `^^` / `,pat` / `,,`：默认模式 `?`（每字符），`^`/`,` 只改首个匹配字符，`^^`/`,,` 改所有匹配字符；只对 ASCII 字母做大小写（`x=a1b` → `A1B`）；`${y^}` 对已大写输入不变（`y=HELLO` → `HELLO`）。
   - **`$[expr]`**：在 `$` 分支里紧接 `$?` 之后处理，`s[0]=='['` 时调 `arith::eval` 取到 `]`，成功 `push_i64`、失败 `set_arith_err`；单引号内仍是字面。
3. **`command` 内建**（`apps/src/shell/cmds.rs` 新增 `cmd_command`，插在 `cmd_type` 之后，注册到 `BUILTINS` 的 `type` 之后；把 `run()` 尾部拆出 `run_direct()`，跳过别名表后执行内建/`cmd_aliases`/`sinfo::spawn_name`/未找到 127，`cmd_command` 与 `run` 共用）
   - `command [-p] [-v|-V] [--] name...`：`-p` 接受并忽略（nsh 无 PATH）；`command` 无参数 rc 0；`--` 结束选项；
   - `-v`：别名 → `alias n='v'`；内建 → 名字；应用（`KNOWN_APPS`）→ `/Novus/bin/n.nuc`；未找到静默 rc 1（`command -pv echo` 照打 `echo`）；
   - `-V`：`n is a shell builtin` / `n is /Novus/bin/n.nuc` / `n is aliased to 'v'` / 未找到 `command: n: not found` rc 1（不写 `not a shell builtin` 那套 bash 长句）；
   - 未知选项：`command: -<c>: invalid option` + `command: usage: command [-pVv] command [arg ...]` rc 2；
   - 执行时绕过别名表（`alias echo='echo fake'; echo hi; command echo real` → `fake hi` / `real`）；`command` 执行别名名查不到原命令时按普通未找到处理（`c: command not found` rc 127）；重定向与管道与其他内建一致（`command ls / > /dev/null; echo $?` → 0）。

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_455` **+80 条**（485 → **565**）：裁剪 `trim.*` 18 / 替换 `rep.*` 16 / 切片 `sub.*` 11 / 大小写 `case.*` 6 / `$[expr]` `br.*` 6 / `command` `cmd.*` 23（含别名绕过、`-v`/`-V` 与错误路径、管道）。
- 结果：`[SHELL-EXEC-TEST] 565 checks, 0 failures`；`[SHELL-SCAN-TEST] 124 checks, 0 failures`（scan 无改动）。
- 全部 455 新用例的期望值先在本机 msys bash 5.2（`expand_aliases`）里逐条实测对照（临时脚本 `C:\msys64\tmp\probe455*.sh`，未入库）。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 565 checks, 0 failures`（485 → 565，+80）、`[SHELL-SCAN-TEST] 124 checks, 0 failures`。
- 反向对照 `C:\msys64\tmp\rev455`（复制 `rev454` 的旧源码树，即第 453 批 `apps/src/shell`，换上 455 的两个 selftest）：exec `[SHELL-EXEC-TEST] 565 checks, 209 failures`（裁剪/替换/切片/大小写/`$[expr]` 全按字面输出、`command` 未找到）；scan `[SHELL-SCAN-TEST] 124 checks, 4 failures`（453 批尚无裸括号检查）。
- 54（192.168.1.54）：上传 4 个文件（`apps/src/shell/{parse,path,cmds}.rs`、`scripts/shell-exec-selftest.rs`）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T00:44:23+08:00`，第 62 行 `apps: nsh 269128 bytes`（454 批 259704，+9424）；`out/NOVUS.EFI` 6,206,655 B md5 `e30f370b348157f798665366b1d455aa`；`out/novus-live-1.6.0.iso` 73,005,056 B md5 `cc7062bdbb3adb99552fad8b2dbe6f94`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh - 0.214s`、第 180 行 `[PASS] shell-exec-selftest.sh - 1.366s`，其日志末行分别为 `[SHELL-SCAN-TEST] 124 checks, 0 failures`、`[SHELL-EXEC-TEST] 565 checks, 0 failures`。

## 五、本轮没做到的

- `rep` 的 `&` 替换只认未转义 `&` 与 `\&`，未处理 bash 的 `\` 转义 `\` 与 `\&` 之外的边界；`pat` 中未实现 `extglob`（`@(a|b)` 等）；
- `${NAME@Q}`/`@U`/`@E` 等 `@` 变换、`${!x}` 间接展开、`${!prefix*}` 前缀名展开、`${NAME^^[a-z]}` 之外带区域/Unicode 的大小写映射都没做（大小写只做 ASCII）；
- `${@:n:len}` 只做了基础切片，未做 bash 里 `set --` 参数含空格的边界逐条核对（已在 harness 里覆盖常见形态）；`$[expr]` 未做旧式 `$[x++]` 等副作用；
- `command` 只实现了 `-p/-v/-V`，未实现 `-a`（bash 无此选项）、未做 `exec` 语义；`-V` 文案是自定义简洁格式而非 bash 原文；
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–454 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲；反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 14`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；HEAD 为第 454 批 `2f89b6099c59d24126cf2e461ec41e67e00e0099`。
- 本批划掉 nsh 待办：`${x#pat}`/`${x%pat}`、`${x:offset:len}`、`${x/pat/rep}`、`${x^}`/`${x,}`、`$[1+2]`、`command -v`（含 `command -V` 与绕过别名执行）。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`read` 内建、`2>file` 真分离、`${!x}` 间接展开/`${x@Q}`。