# 第 450 批：nsh 首次有了端到端宿主机用例；顺手修掉 grep 每个匹配行多打一个空行、`grep -q` 未命中仍退 0、`env` 后缀 28 行裸 `=`

## 问题

`apps/src/shell/` 是系统里最大的用户态程序（`cmds.rs` 3700 多行，几十个内建命令），却一条宿主机用例都没有：`scripts/` 里只有路径折叠（shell-path）、通配符（shell-glob）、行切分（shell-scan）三个单函数用例，任何 `grep`/`head`/`tail`/`cp`/`rm` 的改动都只能靠启动 QEMU、在窗口里敲命令来验证。本批先搭一个能把真实 `Shell::run_line` 在宿主机上跑起来的内存 VFS 夹具（`scripts/shell-exec-selftest.rs`），再拿它扫一遍内建命令，第一轮就抓到三处真实缺陷：

**一、`grep` 每个匹配行后面多一个空行（`apps/src/shell/search.rs::grep_file`）。**
扫一行时先在换行符处把 `pos` 加 1（`pos` 指向下一行首），随后把 `pos` 当"行尾"传给 `take_line`。而 `emit_line` 拷贝的是 `end - start` 个字节（把行尾那个 `\n` 也拷进去），`emit_match` 再补一个换行 —— 于是换行结尾的每一行匹配都输出两份 `\n`。`grep beta f` 打印 `beta\n\n`，`grep -n a f` 变成 `1:alpha\n\n2:beta\n\n3:gamma\n\n`；只有文件最后一行没有换行时才"正常"。

**二、`grep -q` 未命中任何文件也退出 0（`apps/src/shell/search.rs::cmd_grep`）。**
文件循环末尾的提前返回条件只判 `flags.quiet`，没判这一轮是否真的命中（`hit`）。结果 `grep -q zeta f` 打开第一个文件、没找到、照样 `return 0`；`grep -q zeta f && echo hit || echo miss` 打印 `hit`。多文件时更糟：`-q` 的语义本该是"全局任一命中即 0"，现在只要给了路径就恒 0。

**三、`env`（以及不带参数的 `export`）在真变量后面打 28 行裸 `=`（`apps/src/shell/cmds.rs::cmd_env`）。**
`Shell::vars` 是定长 `VAR_MAX = 32` 的槽位数组，只有前 `vcount` 个是有效变量。`cmd_env` 遍历整个 `shell.vars.iter()`，把剩下 28 个空槽也各打出一个 `=`。`export` 无参走同一个函数，同样 32 行。

## 改法

- `apps/src/shell/search.rs`：换行分支的 `take_line(fd, start, pos, ...)` 改为 `take_line(fd, start, pos - 1, ...)`（`pos` 在上一行已 `+= 1`），注释写明 `emit_line` 拷贝 `end - start` 字节并以"含最后一个字节为行尾"计。非换行分支（文件末行无 `\n`）不动：那里 `pos == 文件长度`，`end` 本就该是 `pos`。
- `apps/src/shell/search.rs`：`if flags.quiet { return 0; }` 改为 `if flags.quiet && hit { return 0; }`，注释说明提前返回的条件是"命中"，不是"看过了第一个文件"。
- `apps/src/shell/cmds.rs::cmd_env`：`for v in shell.vars.iter()` 改为 `for v in shell.vars.iter().take(shell.vcount)`，并跳过 `v.nlen == 0` 的空槽；`export` 无参与 `env` 共用这一处，一并修好。
- 新增 `scripts/shell-exec-selftest.rs`（147 条断言）：用 `#[path]` 直接编译仓库里的真实源码 —— `apps/src/fs.rs`、`apps/src/ipc.rs`、`apps/src/novusd_proto.rs`、`apps/src/sinfo.rs`、`apps/src/tzfmt.rs` 与整个 `apps/src/shell/mod.rs` 模块树；内联 `sys` 桩提供全部 `SVC_*` 常量，并把 `sys::call(nr, ...)` 接到一个 `thread_local` 内存 VFS（`Node{name,parent,is_dir,data}` + 指向节点内的 `Fd{node,pos,flags,dir_idx}`，fd 0–2 保留、从 3 分配、卷容量 8 MiB）上，按 `fs.rs` 实际发出的系统调用号（2/27/6/9–15/20–24/54–58/62/71–81）分派；`nuomi` 模块以占位实现返回 "not available"。`Harness::run(line)` 把整行喂给真实的 `Shell::run_line`，收集 `Out` sink 的字节与返回码，`expect_out`/`expect_rc`/`check` 逐条比对并在失败时打印 `line=... rc=... out="..." (want ...)`。
- 新增 `scripts/shell-exec-selftest.sh`（仿 `shell-scan-selftest.sh`：找 rustc、从 `VERSION` 读出 `NOVUS_VERSION`/`NOVUS_VERSION_NAME` 导出、`NOVU_RELEASE_PUBKEY=""`，产物落在 `${TMPDIR:-/tmp}/novus-shell-exec/` 避开仓库中文路径），登记进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`（`shell-scan-selftest.sh` 之后）。

## 用例

`scripts/shell-exec-selftest.rs`，**147 条断言**（147 个 `h.check/expect/expect_out/expect_rc` 调用点，每个调用点计 1 条），九段：

- `test_fs_calls`（4 条）：夹具自检 —— 内存 VFS 的 `fs::open/read/stat`、写入回读、`fs::readdir` 经 `apps/src/fs.rs` 真实代码走通，保证后面失败的定位是 shell 而不是夹具；
- `test_grep`（28 条）：普通匹配、多匹配、`-n`、`-c`、`-i`、`-v`、`-l`（重复文件参数）、`-q` 命中/未命中/多文件/接 `&& echo hit || echo miss`/`echo $?`、标准输入管道、大于 4 KiB spill 文件（600 行 / 4800 B，超过 `SPILL_RAM` 4096）的普通与 `-n` 匹配 —— 直接覆盖前两个修复（修复前 `grep beta /g.txt` 得 `"beta\n\n"`、`grep -q zeta` rc=0）；
- `test_core_builtins`（17 条）：`echo hello world`、`true`/`false`、`cat`、`wc -l`、`head -n 2`、`tail -n 1`、`mkdir`、`touch`（新建与已存在）、`rm`（删除与确实消失）、`rmdir`、`cp`（内容一致）、`mv`（新路径存在）；
- `test_redir_pipe`（15 条）：`>` 写出与内容核对、`>>` 追加与内容核对、`<` 输入、管道 `cat | grep`、`&&` 两端短路与执行、`||` 两端短路与执行、转义 `;` 与 `\|`（449 批修复的回归）、`$(echo a; echo b)` 与 `$(echo 'x)y')`、大文件 `cat /bigp.txt | wc -l` 走 spill；
- `test_parser`（6 条）：单引号 / 双引号 / 空引号保留空格、引号内 `\"` 后接 `; still`、`false; echo $?` 与 `true; echo $?`；
- `test_env`（6 条）：`env` 基线 4 行、`export FOO=bar` 后 5 行、`unset FOO` 后 4 行、`export HOME=/Users/alice; export` 无参 4 行、`unset HOME; env` 的槽位交换顺序（`SHELL=nsh` 顶到被删槽位）—— 直接覆盖第三个修复（修复前每个输出后面跟 28 行裸 `=`，`export` 无参同样）；
- `test_file_tools`（19 条）：`mkdir -p /a/b/c` 后 `ls -R`、`rm -r` 递归删空、`cp -r` 目录树与内容、`mv` 目录树且源不再存在、`rm -rf /nope` 与 `rm /nope` 空操作、`rm /dir` 拒绝删目录、`touch` 多参数与 `touch -c` 不创建、`rmdir` 对文件报错且文件保留、`stat` 文件/目录/不存在；
- `test_text_tools`（18 条）：`head -c 4`、`tail -c 4`、`head -n -1`、`tail -n +2`、`wc -c`/`-w`/无参/`-l <` 重定向、`cat /nope` 报错文字与退出码、`cat` 空标准输入、`find` 的 `-name '*.txt'`/`-type f`/`-maxdepth 1`/`-type d`、`tree /dir`、`head -n 2 | tail -n 1`、`cat | wc -c`；
- `test_misc`（34 条）：`ls /`（含 `dir`、`g.txt` 且无 `.`）、`ls /nope` 报错、`ls -l /dir`、`ls -R /dir`、`which ls`（builtin）/`which nope`、`alias` 设置/查询/展开/防递归（`alias re='re -x'; re` 不挂死，rc=127）、`echo hi &` 拒绝（rc=2）、未知命令 rc=127、`date`、`tz`、`cd /dir; pwd; cd ..; pwd`、`cd` 无参回 HOME、`cd /nope`、通配 `echo /nope*`、引号内 `'*.txt'` 不展开、`echo /dir/s*`、重定向到目录报错、`cat < /nope` 报错、`cat </dir/y.md` 无空格重定向、`export FOO=bar; echo $FOO`、`echo $NOPE`、`version`、`true && echo T || echo F` / `false && echo T || echo F`、`grep zeta /g.txt; echo $?`、`echo -n hi`、`drives`、`whoami`。

## 证据

- 本机（Windows，msys bash 直接跑 `scripts/shell-exec-selftest.sh`）：`[SHELL-EXEC-TEST] 147 checks, 0 failures`，`SH_RC=0`。
- 反向对照：把 `tmp/rev450` 下 `apps/src/shell/search.rs`、`cmds.rs` 换回 `git show HEAD:` 的版本，其余不变，用同一份 `.rs` 重新编译运行：`[SHELL-EXEC-TEST] 147 checks, 22 failures`（**12 条**为 grep 输出多一个空行：`grep.file` 得 `"beta\n\n"`、`grep.file.multi`、`grep.n` 得 `"1:alpha\n\n2:beta\n\n3:gamma\n\n"`、`grep.i`、`grep.lastline`、`grep.twofiles`、`grep.stdin`、`grep.big.line`、`grep.spill.first`、`grep.spill.last`、`grep.noeol.all`、`pipe`；**4 条**为 `grep -q` 未命中仍退 0：`grep.q.miss`、`grep.q.miss.two`、`grep.q.and.skip` 打印 `hit`、`grep.q.exit.status` 打印 `0`；**6 条**为 env 输出尾随 28 行裸 `=`：`env.no.blank.assignments`、`env.baseline`、`env.after.export`、`env.after.unset`、`env.unset.first`、`export.noargs`）。
- 54 上单独试跑用例：`rustc 1.100.1`，`bash scripts/shell-exec-selftest.sh` → `[SHELL-EXEC-TEST] 147 checks, 0 failures`，`SH_RC=0`（约 1 s 编译+运行）。
- 54 全量构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-21T22:10:49+08:00`；`build.log` 第 25 行 `x86_64-w64-mingw32-objcopy -O binary .../release/nsh out/apps/nsh.bin`、第 43 行 `apps: nsh 224672 bytes`（449 批 224640，+32 字节，确认 nsh 由本轮源码重建）。
- 镜像：`out/NOVUS.EFI` 6,162,111 B md5 `8f960b7cdf30bb97e5dcb6d44bdbfcf8`（449 批 `8d6ec60b...`）；`out/novus-live-1.6.0.iso` 72,955,904 B md5 `5f4a0cfd8417b304df58f59f674cea73`（449 批 `7a922e39...`）。
- 54 全套 `scripts/ci_host.py`：`RC=0`、`CI_EXIT=0`、**180 PASS / 0 FAIL**（449 批 179），新增 `[PASS] shell-exec-selftest.sh - 1.015s  [shell-exec-selftest.sh.log]`。

## 本轮没做到的

- 夹具自带的是理想内存 VFS（写立即生效、无扇区故障、无跨进程），不覆盖真实 novusfs 的持久化/崩溃语义。
- 只有在 Windows 本机用 `NOVUS_RELEASE_PUBKEY=""` 等环境变量手工编译才算反向对照；54 上未重跑反向对照（同一份源码对同一份用例，旧实现失败数在两边理应一致，但未实测）。
- 夹具未覆盖 `apps/src/shell/update.rs`（走 `novusd` 协议）与 `nuomi` 解释器，这两块仍是占位。
- 测试中记录但未修的功能缺口：`echo -E` 不支持（按字面打印 `-E`）、`unalias` 不是内建命令；`ls /` 每项尾随一个空格；`history` 仅在 `bin/nsh.rs` 交互终端里有记录。这些不构成本轮缺陷，留待后续。

## 上游同步与待办

- 开工 `git fetch upstream main` → `git rev-list --left-right --count upstream/main...HEAD` = `0 9`，上游 main **无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），无需合并。
- 待办清单进度：本轮未动 1) 8 MiB 系统卷 staging 后空间；2) 浏览器其它 scheme 缺口；3) `kernel/sched.c`/`ahci.c`/`fs/novusfs.c`/`ntfs.c`/`ext4.c` 的 TODO；4) 非理想设备用例 —— **本轮把 nsh 的宿主机端到端用例补上，为 4) 增加了一层用户态验证基座**；5) UI/交互可截图缺陷（KI-13/KI-14）；6) 长会话键盘彻底不来（`graphics/nd_input.c`）。
- 本轮无 UI 改动，按 434–449 批口径未做 QEMU 截图；也未在 QEMU 的 nsh 窗口里实敲复现这三处（宿主机 147 条断言 + 22 条反向对照是代码级证据）。
