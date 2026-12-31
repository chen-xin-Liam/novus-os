# 第 451 批：nsh 补上注释、`${NAME}`、`NAME=value` 赋值、`echo -E` / `\xHH`、`unalias`，并改正 head/tail 对目录的报错

## 问题

第 450 批给 `apps/src/shell/` 搭好宿主机端到端夹具后，探针里记下了一批"不是本批缺陷、但确实缺"的 shell 基本行为。本轮对着 POSIX shell 的日常写法逐条补上，六处都是用户一敲就撞上的：

**一、`#` 注释完全不认（`apps/src/shell/scan.rs`、`mod.rs`）。**
`echo a # note` 把 `# note` 当普通参数打出来；`echo a; # x` 把 `#` 当命令名执行并退 127（`#: command not found`）；带注释的脚本第一行注释就报错。POSIX 2.3 规定：只有位于**词首**的未引用 `#` 才开始注释，`a#b`、引号内、`\#`、`$#` 都是字面量。

**二、`${NAME}` / `${?}` 按字面打印（`apps/src/shell/parse.rs::expand_var`）。**
`echo ${HOME}/x` 输出 `${HOME}/x`。花括号写法是脚本里把变量紧挨着名字字节的唯一办法（`${HOME}x` 不等于 `$HOMEx`），`$VAR` 支持了，`${VAR}` 没支持。

**三、`NAME=value` 被当成命令名（`apps/src/shell/cmds.rs::run`）。**
`FOO=bar` 单独一行 → `FOO=bar: command not found`，rc=127；`LC_ALL=C grep x f`、`TMPDIR=/temp cp a b` 这类前缀赋值同样整行失败、后面的命令根本不跑；`HOME=/x; echo $HOME` 输出空。POSIX：无命令的赋值修改当前 shell；前置赋值只对那一条命令生效，之后恢复原值（或恢复成未定义）。

**四、`echo -E` 与 `\xHH`、`\v`、`\f` 缺失（`apps/src/shell/cmds.rs::cmd_echo` / `echo_escaped`）。**
`echo -E 'a\tb'` 把 `-E` 当未知选项、打成字面 `-E a\tb`（GNU echo 与 bash 内建都认 `-E`，含义是关闭转义）；`echo -e '\x41'` 打出四个字符 `\x41`；`\v`、`\f` 原样带反斜杠输出。

**五、没有 `unalias`（`cmds.rs` / `mod.rs`）。**
`alias` 能定义、能查询，但没有任何办法删掉一个名字：打错的 alias 整个会话都在，且因为别名展开先于内建查找，同名时连内建都调不回来。`unalias ll` 报 `unalias: command not found`。

**六、`head`/`tail` 对目录说"no such file"（`cmds.rs::head_file` / `tail_file` / `tail_file_bytes`）。**
这个 VFS 上目录能 `open` 成功、只有读失败，于是 `head -n 1 /dir` 落进 open 失败分支，报 `head: /dir: no such file`（rc=1）。`cat` 早先已改为先 `stat` 再报 `is a directory`，`head`/`tail` 没有跟上。

## 改法

- **注释**：`scan.rs` 新增纯函数 `comment_start(line) -> usize`，返回词首未引用 `#` 的下标（行首/空白/未引用 `; | & < > ( )` 之后才算词首；引号串、`\` 转义、`$( ... )` 用现成的 `skip_unit` 整体跳过，替换内部的 `#` 留给替换自己的行扫描）。`mod.rs::run_line_with` 开头 `let line = &line[..comment_start(line)];`，语句切分、管道切分与词法分析器都看不到注释内容。
- **`${}`**：`parse.rs::expand_var` 在 `$?` 分支之后加花括号分支：`${?}` 走同一个 `push_int`；`${NAME}` 扫变量名字节直到 `}`，展开为 `get_var(NAME)`（未定义展开为空）；`${` 后没有合法名字或没有 `}` 时只回退发出 `$` 本身，余下字节按字面走，未闭合的 `${NOPE` 原样输出。
- **赋值**：`cmds.rs` 新增 `split_assignment(word) -> Option<(name, value)>`（首字节 `_` 或字母、名字 ≤ 16、其余为字母数字下划线）。`run()` 开头吃掉连续的 `NAME=value` 词：全部都是赋值 → 逐个 `set_var` 并返回 0；后面还有命令 → 把原值（长度、存在与否）存进栈上 `[Save; MAX_ARGS]`，`set_var` 新值，用偏移后的 `Cmd` 递归 `run()`（别名展开、重定向、内置/外部查找照旧），返回后**逆序**恢复（`P=1 P=2 env` 恢复回原值而不是中间值 `P=1`），未定义过的 `del_var`。命令名 `$VAR` 仍在解析期展开，保持"赋值发生在展开之后"的 POSIX 次序。
- **echo**：选项扫描加 `b'E' => eflag = false`（与 `-e` 同处按从左到右生效，`-eE` 关、`-Ee` 开）；`echo_escaped` 加 `\f`(0x0c)、`\v`(0x0b) 与 `\xHH`（一或两位十六进制，无十六进制位时保留字面 `\x`）。
- **unalias**：`mod.rs` 新增 `Shell::del_alias(name) -> bool`（前移补位，保留定义顺序）与 `Shell::clear_aliases()`；`cmds.rs` 新增 `cmd_unalias`（`unalias -a`、`unalias name...`，未知名字报 `unalias: NAME: not found` 退 1，无参退 2 并打 usage，未知选项退 2），登记进 `BUILTINS`（`alias` 之后；`help` 动态列 `BUILTINS`，自动出现）。
- **head/tail 目录**：`head_file`、`tail_file`、`tail_file_bytes` 在 `fs::open` 前先 `fs::stat`，`MODE_DIR` 报 `head: X: is a directory` / `tail: X: is a directory` 退 1，与 `cat` 的既有行为一致。

## 用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_syntax`，**+60 条断言**（147 → **207**），六组：

- 注释（12 条）：`echo a # note` 只打 `a`；`a#b`、`'#x'`、`\#x`、`x$#y`、`"a # b"` 保持字面；`echo a && echo yes # done`、`echo a; # note`、`echo a | # note` 注释前照常执行；整行注释 `# only a note` 不执行任何命令且不依赖上一条状态（紧随一条成功语句之后，rc=0 输出空）；`false; # note` 保留 rc=1；`echo #notcomment` 打空行（`#` 是词首，被当注释切掉）。
- `${}`（7 条）：`${HOME}`、`${HOME}/x`、`${NOPE}.`→`.`、`"${USER}!"`、`export BX=1; echo ${BX}2 $BX2`→`12`（`${BX}` 紧邻 `2` 能展开、`$BX2` 是另一个变量）、`${?}`→`1`、未闭合 `${NOPE` 原样。
- 赋值（15 条）：`FOO=bar; echo $FOO`；`A=1 B=2`；`Z9=v env | grep Z9=`（无命令赋值对 `env` 可见）；`P=temp echo hi; echo [$P]`→`hi`、`[]`（临时）；`P=temp env | grep P=`（对命令可见）；`HOME=/tmp env | grep HOME; echo $HOME`→`HOME=/tmp` 后回 `/Users/alice`；`P=old; P=new echo $P; echo $P`→`old`、`old`（展开早于赋值）；`P=1 P=2 env | grep P=; echo [$P]`→`P=2`、`[old]`（重复名逆序恢复）；`Q=t env | grep Q=; echo [$Q]`→`[]`（原不存在的恢复成未定义）；`P=1 false`→`$?`=1、`P=1 true`→0（状态透传）；`P=1 sh_hi there` 别名照常展开；`X2=v X=1 echo [$X]`→`[]`；`1A=x` 不是合法名字、仍走 command not found 退 127；`echo a=b` 不受影响。
- echo（12 条）：`-E 'a\tb'` 字面、`-e` 制表、`-nE` 无换行且字面、`-e -E` 关、`-Ee` 开、`\x41\x42`→`AB`、`\x4g`→0x04 + `g`、`\x1b[1m`→ESC+`[1m`、孤立 `\x` 保留字面、`\v`→0x0b、`\f`→0x0c、`\061\062`→`12`。
- unalias（10 条）：未知名字消息与 rc=1；无参 usage rc=2；`-z` 非法选项 rc=2；`alias a1 a2 a3; unalias a2; alias` 列表按定义顺序剩 `a1`、`a3`；被删的 `hz` 不再展开（rc=127）；删后 `alias w` 报 not found；`unalias m1 m3` 一次删多个；`unalias -a` 清空；清空后重新 `alias q=...` 可用。
- head/tail（4 条）：`head -n 1 /dir`、`tail -n 1 /dir`、`tail -c 1 /dir` 都报 `is a directory` rc=1；`head /nope` 仍是 `no such file` rc=1。

`scripts/shell-scan-selftest.rs` 新增第 5 组 `comment_start`，**+18 条**（54 → **72**）：行首、缩进、空白后、`;`/`&&`/`||`/`|`/`>` 之后、词中 `a#b`、引号内、转义 `\#`、`$#`、`$( ... )` 内（外层视作整体，返回行长）、`echo a #` 行尾、空串。

## 证据

- 本机（Windows，msys bash 直接跑脚本）：
  - `bash scripts/shell-scan-selftest.sh` → `[SHELL-SCAN-TEST] 72 checks, 0 failures`，`SCAN_RC=0`；
  - `bash scripts/shell-exec-selftest.sh` → `[SHELL-EXEC-TEST] 207 checks, 0 failures`，`EXEC_RC=0`。
- **反向对照**：`C:\msys64\tmp\rev451` 镜像本轮源码，把 `apps/src/shell/{scan,parse,mod,cmds}.rs` 换回 `git show HEAD:`（`c1a9d3367`）的版本，两份新用例对旧源码重编：
  - `shell-exec-selftest.rs`：`[SHELL-EXEC-TEST] 207 checks, 48 failures`。按组：注释 7（`comment.trailing/after.and/after.semi/only/false.semi/pipe/arg`）、花括号 6（`brace.home/suffix/undef/quoted/adjacent/status`）、赋值 13（`assign.bare/multi/bare.env/prefix.temp/prefix.visible/prefix.restore/prefix.expand.before/prefix.dup/prefix.gone/prefix.status/prefix.status0/prefix.alias/prefix.not.expanded`）、echo 9（`echo.cap.E/nE/eE.order/Ee.order/hex/hex.one.digit/hex.esc/esc.vt/esc.ff`）、unalias 10（`unalias.missing/missing.rc/usage/badopt/order/stops.expansion/query/multi/all/redefine`）、head/tail 3（`head.dir/tail.dir/tailc.dir`）；其余 12 条是"旧实现本来就对"的守护断言（如 `comment.mid.word`、`comment.quoted`、`brace.unclosed`、`assign.invalid`、`echo.e.tab`、`echo.octal.zero`、`head.missing`）。
  - `shell-scan-selftest.rs`：旧 `scan.rs` 无 `comment_start`，编译即失败 `error[E0432]: unresolved import scan::comment_start`。
- 54 上（`rustc 1.100.1`，`PATH=$HOME/.cargo/bin:$PATH TMPDIR=/tmp`）：`SCAN_RC=0`（72/0）、`EXEC_RC=0`（207/0）。
- 54 全量构建：`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-21T22:39:55+08:00`；日志第 25 行 objcopy `nsh`、第 40 行 `apps: nsh 227976 bytes`（450 批 224672，+3304 字节，确认 nsh 由本轮源码重建）。
- 镜像：`out/NOVUS.EFI` 6,165,183 B md5 `d0a0e9420b260e7b08c7071fc1053290`（450 批 `8f960b7c…`）；`out/novus-live-1.6.0.iso` 72,955,904 B md5 `170856428eb02a4f6be074b76ed0e151`（450 批 `5f4a0cfd…`）。
- 54 全套 `scripts/ci_host.py`：`CI_EXIT=0`、**180 PASS / 0 FAIL**（用例脚本数不变，仍 180），在列 `[PASS] shell-scan-selftest.sh - 0.164s`（日志末行 `72 checks, 0 failures`）、`[PASS] shell-exec-selftest.sh - 1.065s`（日志末行 `207 checks, 0 failures`）；`grep -c '^\[FAIL\]' ci.log` = 0。

## 本轮没做到的

- 本轮无 UI 改动，按 434–450 口径未做 QEMU 截图，也未在 QEMU 的 nsh 窗口里实敲验证；证据是宿主机 207 + 72 条断言与 48 条反向对照。
- 反向对照只在本机 Windows 跑，54 上未重跑（同一份源码对同一份用例）。
- 注释与 `$( ... )` 的交互取"外层视作整体、内层自己扫描"：`echo $(echo a # hi)` 会执行 `echo a`（内层在 `#` 处截断），而 bash 会报替换未闭合；单行脚本里罕见，未对齐。
- 前缀赋值对 `nuomi`/外部注册应用（`sinfo::spawn_name` 路径）只改了 shell 自己的变量表，未验证被启动应用能否看到（宿主机夹具不覆盖 spawn）。
- 仍未修的功能缺口（450 批探针记录）：`ls` 每项尾随空格；非交互 `history` 为空；`~` 不展开为 HOME（仅 `cd`/路径解析认 `~`）；`echo -e` 的 `\uHHHH`/`\UHHHHHHHH`、`\1`–`\7` 无前导 0 的八进制未加。

## 上游同步与待办

- 开工 `git fetch upstream main` → `git rev-list --left-right --count upstream/main...HEAD` = `0 10`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`）；开工时 `git status`（临时索引）无遗留修改、无未推送半成品。
- 待办清单进度：本轮把 450 批探针记下的 nsh 缺口（`echo -E`、`unalias`、`${}`、赋值、注释、head/tail 目录报错）清掉 6 项；未动 1) 8 MiB 系统卷 staging 后空间；2) 浏览器其它 scheme 缺口；3) `kernel/sched.c`/`ahci.c`/`fs/*` 的降级路径；4) 非理想设备用例；5) UI 可截图缺陷 KI-13/KI-14；6) 长会话键盘彻底不来（`graphics/nd_input.c`）。
- 提交：`c1a9d3367` 之上的单父提交，`--force-with-lease` 推 `git@github.com:zcy20130330/novus-os.git` 的 `fix/nightly-bugfixes`，自动更新 PR #39。