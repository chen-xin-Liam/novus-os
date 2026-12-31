# 第 453 批：nsh 语法检查、位置参数 `set`/`shift`、`echo -e \uHHHH`、`alias` 输出格式与 `ls` 排序

## 一、问题（探针实测，`scripts/probe-tmp453.rs` 53 行）

把第 450 批的端到端夹具复制成探针，喂进一批对照 bash/POSIX 应当报错或应当展开的行，修前输出：

- **语法错误全部被当成“能跑”**：`echo 'abc` → `abc\n` rc 0；`echo "abc` → `abc\n` rc 0；`echo $(echo a` → `$(echo a\n` rc 0；`echo a; ; echo b`、`; echo a`、`echo a |`、`| echo a`、`echo a &&`、`echo a ||`、`echo a && ; echo b`、`echo a;; echo b` 全部 rc 0 并把剩下的片段照跑（`echo before; echo a &&` 会先把 `before` 打出去）。
- **`$#` / `$@` / `$*` / `${#}` 是字面量**：`echo $#` → `$#`；`echo $@` → `$@`；只有 `$1` 因为按变量名 `"1"` 去查反而恰好为空。没有 `set`、`shift` 内建（`set: command not found`）。
- **`echo -e '\u0041\u4e2d'` 打成字面** `\u0041\u4e2d`，`\U0001F600` 同样。
- **`alias` 输出不能原样粘回**：`alias` / `alias -p` 打 `p1='echo 1'`（这是赋值不是 alias 命令）；`alias -- p='echo 2'` 报 `invalid option -- '-'`。
- **`ls` 按目录返回顺序排**：`mkdir -p /p; touch /p/c /p/a /p/b; ls /p` → `c  a  b`（创建顺序），`ls -R` 的子目录顺序也一样。

## 二、改法

1. **行级语法检查**（`apps/src/shell/scan.rs::check_syntax` + `mod.rs::run_line_with`）
   - `scan.rs` 新增 `check_syntax(line) -> Option<&'static str>`，复用本模块的“引号 / 反斜杠 / `$( ... )` 是不可拆单元”规则（`skip_subst`、`skip_unit` 同款扫描）：
     - 单引号、双引号未闭合 → `unterminated single quote` / `unterminated double quote`；`$(` 未闭合（含双引号内）→ `unterminated $(`；
     - `;` `&&` `||` `|` 出现在行首/另一个分隔符之后 → `unexpected token ';'` / `';;'` / `'|'` / `'&&'` / `'||'`；
     - 行尾悬空 `|` / `&&` / `||` → `unexpected end of file`；行尾 `;`、`&` 合法；
     - `<` `>`（含 `>>`、`>&1`、`>&-`、`<&0`）只作运算符跳过，不计入命令词。
   - `run_line_with` 在截注释之后、执行任何语句之前调用它，命中就向 `out` 写 `nsh: syntax error: <说明>\n`、`self.last = 2` 并返回 2——整行一条都不跑（`echo ran > /syn.txt; echo a &&` 不会建文件）。`$( ... )` 内层行同样经过 `run_line_with`，所以替换内部也会被检查。
2. **位置参数**（`mod.rs` + `parse.rs::expand_var` + `cmds.rs`）
   - `Shell` 增 `pos: [[u8; 64]; 8]`、`pos_len`、`pcount`，方法 `set_positional(&[&[u8]])`（按字节拷贝，因为实参指向解析 scratch）、`positional(idx)`（1 起）、`positional_count()`、`shift_positional(n)`（`n > pcount` 时不动并返回 false）。
   - `parse.rs` 在 `$?` 之后处理：`$#` → 个数；`$@` / `$*` → 各参数用一个空格连接（`push_positional_all`）；`$0` → `nsh`；`$1`..`$9` → 对应位置参数（未设为空，不再按数字变量名查）；花括号分支加 `${#}`、`${@}`、`${*}`、全数字名 `${1}`..`${99}`（`${0}` 为 `nsh`）以及 `${#NAME}`（变量值字节长度）。
   - `cmds.rs` 新增 `cmd_set`：无参按存储顺序列 `NAME=value`；有参（可带 `--`）替换整个位置参数表；其它 `-x` 选项报 `set: invalid option -- 'x'` 退 2。`cmd_shift [n]`：默认 1；非数字 `shift: X: numeric argument required` 退 2；`n > $#` 打 `shift: shift count out of range` 退 1 且参数不动；多于一个操作数退 1。两者注册在 `exit` 之后。
3. **`echo -e` 的 `\uHHHH` / `\UHHHHHHHH`**（`cmds.rs::echo_escaped` + `put_utf8`）
   - 读取 1–4 / 1–8 位十六进制（`\U0001F600` → 😀，`\u4e2d` → 中，`\u12b` 读满 3 位 → U+012B）；没有十六进制位时保留 `\u` / `\U` 两字节；码点超过 U+10FFFF 或落在代理区时输出 U+FFFD 而不是非法 UTF-8；`-E` 仍整体关闭。
4. **`alias --` 与 bash 输出格式**（`cmds.rs::cmd_alias`）
   - 选项扫描和操作数循环都接受 `--` 结束选项；列出和单个查询都输出 `alias name='value'`（可直接粘回 shell 重新定义别名，而不是变成一次变量赋值）；`-p`、非法选项、未知名字退出码不变。
5. **`ls` / `ls -R` 排序**（`cmds.rs::ls_list`、`ls_walk`）
   - 不再按 readdir 返回顺序输出：每轮 `opendir`→扫一遍→`close`，挑出“比上次输出的名字大”的最小一项打印，直到没有（空目录第一轮就不打印任何东西）；`-l` 的长格式与 `-R` 的子目录遍历同样按名字排序（`-R` 每层先选下一个子目录、关掉父目录描述符后再列出并递归，同时仍然最多占一层一个描述符）；不设固定条目表，目录多大都不截断，名字缓冲 64 字节（`fs::DirEntry` 最多 57）。

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_453` **+79 条**（269 → **348**）：语法错误 27 / 位置参数与 `set`/`shift` 26 / `echo -e \u` 12 / `alias` 6 / `ls` 排序 8。
  另改 8 条既有断言：
  - `alias.set`、`alias.query`、`alias2.p`、`alias2.p.operand`、`unalias.order`、`unalias.multi`：期望从 `p1='echo 1'` 改为 `alias p1='echo 1'`；
  - `comment.dollar.hash`：`echo x$#y` 由 `x$#y` 改为 `x0y`（`$#` 现在是位置参数个数 0，`#` 仍在词中不作注释）；
  - `comment.pipe`：`echo a | # note` 由 rc 0 `a\n` 改为 rc 2 `nsh: syntax error: unexpected end of file\n`（注释吃掉行尾后剩悬空管道，bash 同样报语法错）。
- `scripts/shell-scan-selftest.rs` 新增第 6 组 `check_syntax` **+39 条**（77 → **116**）：合法 20 / 错误 19。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 348 checks, 0 failures`、`[SHELL-SCAN-TEST] 116 checks, 0 failures`；本机 msys 跑两份原脚本 `EXEC_SH_RC=0`（348/0）、`SCAN_SH_RC=0`（116/0）。
- 反向对照 `C:\msys64\tmp\rev453`（复制 `apps/src`、`lib/novuslib-rs/src/crypto`、两个新用例，再用 `git show HEAD:` 覆盖 `apps/src/shell/{scan,parse,mod,cmds}.rs` 为第 452 批版本）：
  - exec：`[SHELL-EXEC-TEST] 348 checks, 66 failures`（夹具只打印前 40 条：语法类把错误行当正常执行、`set/shift: command not found`、`\u` 字面、`alias` 旧格式、`ls` 按创建序）；
  - scan：旧 `scan.rs` 编译新用例失败 `error[E0432]: unresolved import scan::check_syntax`。
- 54（192.168.1.54）：上传 6 个文件后直接跑 `EXEC_RC=0`（348/0）、`SCAN_RC=0`（116/0）；后台 `run_build.sh` → `BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-21T23:37:10+08:00`，`apps: nsh 235784 bytes`（452 批 230576，+5208）；`out/NOVUS.EFI` 6,173,375 B md5 `86830ba5a4557c75ef0adeccf3fca3fa`；`out/novus-live-1.6.0.iso` 72,972,288 B md5 `8b620f0399f981ea5c1af06643799b48`。
- 54 全套 `run_ci.sh`：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；`[PASS] shell-scan-selftest.sh - 0.164s`（日志末行 116/0）、`[PASS] shell-exec-selftest.sh - 1.115s`（日志末行 348/0）在列。

## 五、本轮没做到的

- `$@` / `$*` 不做字段切分（nsh 的任何展开都不分词），`"$@"` 无参数时产生一个空词而不是零个词；位置参数最多 8 个（`POS_MAX = 8`，第 9 个起丢弃），每个最多 64 字节；`$10` 仍读作 `$1` 后跟字面 `0`。
- `set -e` / `set -x` 等选项未实现，明确报 `invalid option` 退 2；`set` 列变量按插入顺序而非字母序。
- `$((...))` 算术仍未实现：`echo $((1+2))` 里 `$(` 被当命令替换，`(1+2)` 作为命令执行（既有行为，本轮未改）。
- `echo $$` 仍是字面 `$$`（`Shell` 没有可读的 pid）；`printf` / `type` / `command` / `read` 仍非内建。
- 语法检查不覆盖“重定向后缺目标”（行尾 `>`、`2>&`）和 `if`/`for`/`while`/`case` 复合命令（nsh 不支持，按普通词处理）；`alias` 名字合法性未校验。
- `ls` 多个操作数之间不排序；`-R` 的排序靠每层多次重扫目录（O(n²) 次 readdir，小目录可接受）；`ls -a` 下 `.` `..` 的出现与顺序取决于 VFS readdir。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme、3) kernel/fs 降级路径、4) 非理想设备用例、5) KI-13/KI-14、6) 长会话键盘失灵本轮均未动。本轮无 UI 改动，按 434–452 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲；反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 12`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；临时索引 `ix453` 核对开工前工作区无遗留改动。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 降级路径；4) 宿主机用例补非理想设备；5) UI/交互层可截图缺陷（KI-13/KI-14）；6) 长会话反复开关窗口后键盘失灵；另 nsh 这边继续待做：`2>file` 真分离（要拆 stdout/stderr 两个 Sink）、`$((...))` 算术、`echo $$`、`printf`/`read` 等内建。