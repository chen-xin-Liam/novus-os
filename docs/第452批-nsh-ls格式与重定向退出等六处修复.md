# 第 452 批：nsh 修 `ls` 尾随空格、`which`/`alias` 退出码、`wc` 对目录、`~` 展开、`1>`/`0<`/`2>&1`/`/dev/null` 重定向，并补上 `exit`

## 问题

本轮先用 450 批搭好的端到端夹具（`scripts/shell-exec-selftest.rs`）跑了一轮 141 行的行为探针，把 `echo`、`ls`、`cd`、`which`、`wc`、`head`/`tail`、`grep`、`find`、`tree`、`alias`、各类重定向、`exit`、`history` 的输出与退出码逐条记下来对照 POSIX/bash。六类真实缺陷：

**一、`ls` 格式（`apps/src/shell/cmds.rs::ls_list`）。**
`ls /d1` 得 `a b \n`：每个条目后面都跟一个空格，最后一项也是；空目录输出单独一个 `\n`。GNU ls 是两空格分隔、末尾无空格、空目录不输出任何字节。

**二、退出码错（`cmds.rs::cmd_which`、`cmd_alias`）。**
`which nope` 打印 `nope: not found` 却退 0 —— `which foo && run` 照跑；`alias nope` 同样打印 not found 却退 0。`alias -p`（POSIX 的"列出全部别名"写法）被当成一个叫 `-p` 的别名去查，得 `alias: -p: not found`。

**三、`wc` 对目录报 no such file（`cmds.rs::cmd_wc`）。**
这个 VFS 上目录 `open` 成功、读才失败，`wc /dir` 落到 `fs::open` 失败分支，报 `wc: /dir: no such file`（第 451 批刚把 `head`/`tail`/`cat` 改成 `is a directory`，`wc` 没跟上）。

**四、普通参数里的 `~` 不展开（`apps/src/shell/parse.rs::finish_word`）。**
`echo ~` 打 `~`，`echo ~/x` 打 `~/x`，`echo a ~ b` 打 `a ~ b`。`~` 此前只在 `Shell::abs_path` 里对路径操作数展开（`cd ~`、`ls ~` 可用），而 POSIX shell 在词展开阶段就把词首未引用的 `~` / `~/...` 换成 `$HOME`。

**五、fd 前缀重定向与 `>&`（`parse.rs`、`mod.rs`、`scan.rs`）。**
- `echo a 1>/o` 把 `1` 当参数写进文件：文件内容 `a 1`（`1>>` 同理）；
- `wc -l 0</c.txt` 把 `0` 当操作数文件名，报 `wc: 0: no such file`；
- `echo a >/f 2>&1` 整句被拒：`nsh: background jobs ('&') are not supported`，rc=2（`scan.rs::has_bg_amp` 把 `>&` 里的 `&` 当后台任务标记）；
- `echo > /dev/null`、`cat < /dev/null` 报 `nsh: redirect: cannot open /dev/null`（VFS 没有 `/dev` 树）。

**六、没有 `exit` 内建（`cmds.rs`、`mod.rs`、`apps/src/bin/nsh.rs`）。**
`exit 3; echo after` 输出 `exit: command not found\nafter`，rc=0 —— 脚本里 `exit` 根本停不下来。

## 改法

- **`ls`**：`ls_list` 非长格式用 `any` 标志，条目之间打两个空格、最后一项后不打空格，只有打过至少一项才补换行（空目录零输出）；`-l` 不变。
- **退出码**：`cmd_which` 任一名未找到记 `status = 1` 并返回；`cmd_alias` 先扫一遍选项（`-p` 忽略；其它 `-` 开头的名字报 `alias: invalid option -- 'x'` 退 2），没有任何操作数就列全部别名（`alias` 与 `alias -p` 等价），未知名字退 1。
- **`wc`**：`open` 前先 `fs::stat`：`MODE_DIR` → `wc: X: is a directory` 退 1；`None` → `wc: X: no such file` 退 1；目录不计入 `total`。
- **`~` 展开**：`finish_word` 在 `redir_mode == 0` 分支、glob 判定之前，若词首是未引用（`!q[0]`）的 `~` 且词长为 1 或第二字节是未引用 `/`（`!q[1]`），用 `shell.get_var(b"HOME")` 替换 `~`（`HOME=/` 时顺手吃掉 `~/` 的斜杠，不产生 `//x`）；HOME 来的字节标为未引用（`~/x*` 仍可 glob），后续字节保留原引用掩码。`~name` 无用户表可查，保持字面（与 `abs_path` 的既有规则一致）；引号内 `"~"`、`\~`、词中 `a~/b` 不展开。重定向目标不在这里展开，仍由 `abs_path` 处理（`echo hi > ~/t.txt` 原本就可用）。
- **`parse.rs`**：`<`/`>` 前若当前词恰是一个未引用的单数字，把它当 fd 前缀消费掉（清零词缓冲，不进 argv）：
  - `<` 前缀只接受 `0`；`>` 前缀只接受 `1`；其它 fd 置 `Cmd.bad_fd = true`；
  - `N>&M` / `>&-`：消费 `&` 和后面的数字/`-`，作为描述符复制/关闭的空操作（nsh 的 stdout 与 stderr 本来就写同一个 Sink，`2>&1` 是恒等）；这样 `&` 也不再被 `has_bg_amp` 误判为后台；
  - `>&file`（`&` 后不是数字）：按输出重定向处理（合并流，两路都进该文件）；
  - `Cmd` 新增 `pub bad_fd: bool`（`Cmd::new()` 初始 `false`，前缀赋值的递归 `sub` 一并拷贝）。
- **`mod.rs`**：`run_statement` 在 `too_long` 检查之后若 `cmd.bad_fd` 则关 stdin fd、清 spill，输出 `nsh: stderr redirection is not supported (stderr shares stdout)` 并返回 2（与"后台任务不支持"同一种明确拒绝，且不再把 `2` 漏成参数）。新增 `NullSink` 与 `Shell::is_dev_null(path)`：输出重定向目标解析为 `/dev/null` 时用 `NullSink` 丢弃输出，输入重定向 `< /dev/null` 给空 `Stdin`（VFS 无 `/dev`，由 shell 自己认这个约定路径）。
- **`scan.rs::has_bg_amp`**：`&` 前一字节是 `>` 或 `<` 时跳过（描述符复制不是后台），`cmd &>file`、`a & b` 仍判后台。
- **`exit`**：`Shell` 新增 `pub exit_code: Option<i32>`；`cmds.rs` 新增 `cmd_exit` 注册进 `BUILTINS`（`false` 之后）：无参取 `last & 0xff`；有参必须是可选 `-` + 全数字，按 256 取模（`exit -1` → 255、`exit 256` → 0），非数字报 `exit: X: numeric argument required` 并退 2；多于一个操作数报 `exit: too many arguments` 退 1 且**不**退出。`run_line_with` 开头若 `exit_code` 已置则直接返回它，每条语句执行后若置位立即停止；`run_subst` 保存/恢复外层 `exit_code` 并把替换里的退出码当本次替换结果（`echo $(exit 5)` 只结束替换，外层 shell 照活）；`bin/nsh.rs` 的 console / 图形窗口 / 菜单命令三处 `run_line` 之后检查 `exit_code` 并 `sys::exit`。

## 用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_452` **+62 条断言**（207 → **269**），六组：

- `ls`（6 条）：`a  b  c\n` 两空格分隔、单文件原样、空目录零输出、`ls -l` 不变；另把 5 条既有断言（`ls.root`、`ls.recursive`、`mkdir.p`、`cp.r`、`mv.tree`）改成无尾随空格的新格式。
- `which`（4 条）：`which ls` rc 0、`which nope` rc 1、`which ls nope` 两行输出 rc 1、`which exit` 报内建。
- `wc`（4 条）：`wc /lsd` → `is a directory` rc 1；`wc /nope` → `no such file` rc 1；`wc -l /lsd /c.txt` → 错误 + `4 /c.txt` rc 1；正常文件仍 `4 /c.txt`。
- `~`（10 条）：`echo ~`、`echo ~/x`、`echo a ~ b`、`echo ~root` 字面、`"~" '~'` 字面、`\~` 字面、`a~/b` 不展开、`HOME=/tmp; echo ~/y` 跟 HOME、改回后 `~/z`、`echo hi > ~/t.txt` 重定向仍走 `abs_path`。
- 重定向（18 条）：`1>`/`1>>`/`0<`、`>/f 2>&1`、`2>&1 >/f`、单独 `2>&1`、`2>/f3` 拒绝且不建文件、`>/f2 2>/f9` 拒绝、`>&/f4`、`echo 2 > /f5` 有空格时 `2` 仍是参数、普通 `>`、`>/dev/null` 丢弃、`cat /nope >/dev/null 2>&1` 静默 rc 1、`</dev/null` 为空流（`wc -c` 得 0、`cat` 空输出）、`echo ok >/f7 2>&1` 落盘。
- `alias`（5 条）：`alias -p` 列出、`alias -p p1` 等同查询、`alias nope` rc 1、`alias -z x` rc 2、`alias p2=...; p2` 仍可用。
- `exit`（15 条）：`exit 3; echo after` rc 3 无输出、之后再喂 `echo nope` 仍 rc 3 无输出、`echo before; exit 7; echo after` 只打 `before`、`false; exit` rc 1、`exit -1` rc 255、`exit 256` rc 0、`exit abc` rc 2 及消息、`exit 1 2` 不退出并继续 `echo alive`、`echo a $(exit 5) b; echo alive` 证明替换里的 exit 不外泄、`false && exit 3 || echo alt` 走 `alt`、`true && exit 4; echo no` rc 4、别名 `q='exit 6'`、前缀赋值 `V=1 exit 9`、重置后 `echo ok`。

`scripts/shell-scan-selftest.rs` 的 `has_bg_amp` 组 **+5 条**（72 → **77**）：`echo a >/f 2>&1`、`echo a 2>&1`、`cat <&0` 不算后台；`echo a &>/f`、`echo a & echo b` 仍算。

## 证据

- 本机（Windows，msys bash 直接跑脚本）：
  - `bash scripts/shell-exec-selftest.sh` → `[SHELL-EXEC-TEST] 269 checks, 0 failures`，`EXEC_SH_RC=0`；
  - `bash scripts/shell-scan-selftest.sh` → `[SHELL-SCAN-TEST] 77 checks, 0 failures`，`SCAN_SH_RC=0`。
- **反向对照**：`C:\msys64\tmp\rev452` 镜像本轮源码，把 `apps/src/shell/{scan,parse,mod,cmds}.rs` 换回 `git show HEAD:`（`299be85e0`）的版本，两份新用例对旧源码重编：
  - `shell-exec-selftest.rs`：`[SHELL-EXEC-TEST] 269 checks, 49 failures`（夹具只打印前 40 条：`alias2` 4、`devnull` 5、`exit2` 4、`fd`/`fd0`/`fd1`/`fd2` 共 10、`ls` 2、`ls2` 2、`mkdir`/`cp`/`mv` 3、`tilde` 5、`wc2` 2、`which2` 3；旧实现下 `echo a >/f2 2>&1` 先被 `has_bg_amp` 整句拒成后台任务，旧的 `ls` 输出带尾随空格，旧 `exit` 报 command not found）。
  - `shell-scan-selftest.rs`：`[SHELL-SCAN-TEST] 77 checks, 3 failures`——`echo a >/f 2>&1`、`echo a 2>&1`、`cat <&0` 三条旧 `has_bg_amp` 返回 true。
- 54 上（`rustc 1.100.1`，`PATH=$HOME/.cargo/bin:$PATH TMPDIR=/tmp`）：`EXEC_RC=0`（269/0）、`SCAN_RC=0`（77/0）。
- 54 全量构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-21T23:15:13+08:00`；`apps: nsh 230576 bytes`（451 批 227976，+2600 字节，确认 nsh 含本轮 `bin/nsh.rs`、`shell/` 改动重建）。
- 镜像：`out/NOVUS.EFI` 6,167,743 B md5 `fd88b415660ce103a228228e9d58a0c9`（451 批 `d0a0e942…`）；`out/novus-live-1.6.0.iso` 72,955,904 B md5 `86fd89590b28156a27aea26ad49d17d6`（451 批 `17085642…`）。
- 54 全套 `scripts/ci_host.py`：`CI_EXIT=0`、**180 PASS / 0 FAIL**，在列 `[PASS] shell-scan-selftest.sh - 0.164s`（日志末行 `77 checks, 0 failures`）、`[PASS] shell-exec-selftest.sh - 1.065s`（日志末行 `269 checks, 0 failures`）；`grep -c '^\[FAIL\]' ci.log` = 0。

## 本轮没做到的

- **`2>file` / `2>>file` 没有真支持**：nsh 的 stdout 与 stderr 写同一个 `Sink`，无法只把 stderr 写进文件。本轮选择明确拒绝（rc=2，消息说明原因），不再把 `2` 漏成参数；`2>&1`、`1>&2`、`>&-`、`1>`、`1>>`、`0<`、`>&file` 已支持。若要真正分开两条流，需要把全部内建的 `out` 拆成 stdout/stderr 两个 sink，属于后续大改。
- `alias --`（用 `--` 结束选项再查以 `-` 开头的别名）未处理；`alias -p` 输出沿用 `name='value'` 格式而非 bash 的 `alias name='value'`。
- 探针里仍未修的 nsh 缺口：非交互 `history` 为空；`echo $$`、`$#`、`$1` 仍按字面/空处理（`x$#y` 有既有断言锁着字面行为）；`echo -e '\uHHHH'`/`\UHHHHHHHH` 未加；`set`/`read`/`shift`/`printf`/`type`/`command` 不是内建；`ln -s` 不支持符号链接（usage 写明只做硬链接）；`ls` 无列对齐/颜色；`echo 'unterminated`、`echo a; ; echo b` 不报语法错。
- 本轮无 UI 改动，按 434–451 批口径未做 QEMU 截图，也未在 QEMU 的 nsh 窗口里实敲验证；证据为宿主机 269 + 77 条断言与 49 / 3 条反向对照。
- 反向对照只在本机 Windows 跑，54 上未重跑。

## 上游同步与待办

- 开工 `git fetch upstream main` → `git rev-list --left-right --count upstream/main...HEAD` = `0 11`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），无需合并；开工时临时索引 `ix452` 检查无遗留修改、无未推送半成品。
- 待办清单进度：本轮继续清理 nsh 日常可用性缺陷（对应待办 2/5 之外的 shell 交互层），未动 1) 8 MiB 系统卷 staging 后空间；2) 浏览器其它 scheme 缺口；3) `kernel/sched.c`/`ahci.c`/`fs/*` 降级路径；4) 非理想设备用例；5) UI 可截图缺陷 KI-13/KI-14；6) 长会话键盘彻底不来（`graphics/nd_input.c`）。
- 提交：`299be85e0` 之上的单父提交，`--force-with-lease` 推 `git@github.com:zcy20130330/novus-os.git` 的 `fix/nightly-bugfixes`，自动更新 PR #39。