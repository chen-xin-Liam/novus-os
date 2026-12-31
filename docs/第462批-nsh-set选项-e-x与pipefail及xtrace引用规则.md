# 第 462 批：nsh `set` 支持 `-e`/`-x`/`-o pipefail`、`-o`/`+o` 列表与 xtrace 引用规则

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测，`probe462a~r.sh`）

第 461 批之后 `set` 只认 `--` 与位置参数，任何 `-` 选项一律 `set: invalid option -- 'X'`（见旧用例 `pos.set.badopt` 用 `set -x` 断言报错），`eval 'false; echo in'`、`false || true`、`set -o pipefail; false | true` 这些脚本常用写法全都得不到 shell 语义：

- **`-e`（errexit）缺失**：`set -e; false; echo after` 在 bash 交互/脚本里都以 1 结束且不打印 `after`；`set -e; echo a; false; echo b` 只到 `a`；AND-OR 列表里只有最后一个命令触发：`false || true`、`false && echo yes` 不退出，`true && false; echo after` 退出，`true && false || echo rec; echo after` 继续；管道看最后阶段 `false | true` 不退出、`true | false` 退出，`set -o pipefail` 下 `false | true` 退出；`eval 'false; echo in'` 既中止 eval 又让外层退出，但外层是豁免上下文（`eval 'false; echo in' || echo rec; echo after`）时 bash 输出 `in` 与 `after` 并 rc=0（连 eval 里再 `set -e` 也一样）；**`$(...)` 默认不继承 `-e`**（`set -e; echo "$(false; echo in)"; echo after` 输出 `in`、`after` rc0；显式 `$(set -e; false; echo in)` 则替换为空且外层 echo 仍 rc0）；裸赋值状态取最后一个命令替换状态（`set -e; v=$(set -e; false; echo in); echo after` 以 1 退出）。
- **`-x`（xtrace）缺失**：bash 每条命令先打 `+ args` 再执行，前缀 `+` 个数随 `$(...)` 与 `eval` 嵌套递增（`echo $(echo sub)`：`++ echo sub` / `+ echo sub`；`eval 'echo ev'`：`+ eval 'echo ev'` / `++ echo ev`；`echo "$(eval 'echo deep')"`：`++ eval 'echo deep'` / `+++ echo deep` / `+ echo deep`）；`$(...)` 内 trace 打到终端而不是进捕获值；`$(...)` 继承 `-x` 但内部的 `set +x`/`set -e` 在替换结束恢复（`echo "$(set +x; echo in)"; echo out; set +x` → `++ set +x` / `+ echo in` / `in` / `+ echo out` / `out` / `+ set +x`）；别名展开只 trace 展开后的命令不 trace 别名本身；前缀赋值逐条 trace（`g=1 h="a b" echo z` → `+ g=1`、`+ h='a b'`、`+ echo z`）；`export` 作为赋值内建先 trace 命令行再逐条追加 `+ name=value`（空值 `+ d=`）；重定向不显示在 trace 里，重定向失败、命令不存在都先打 trace；`set -x` 自身关闭前不 trace，`set +x`、`set -o xtrace`、`set -` 都会被 trace。
- **xtrace 引用规则（穷举 ASCII 33–126 实测）**：`% + , - . / 0-9 : = @ A-Z _ a-z` 以及非首字节的 `#`/`~` 原样；首字节 `#`/`~` 与空格和 `! " $ & ' ( ) * ; < > ? [ \ ] ^ \` { | }` 用单引号，内嵌 `'` 写成 `'\''`（`a'b` → `'a'\''b'`），空串 `''`；含控制字节（<0x20 或 0x7f）或非法 UTF-8 高字节用 ANSI-C `$'...'`：`\a \b \t \n \v \f \r \E` 用短转义，其余控制字节与坏高字节用三位八进制（`\001`、`\177`、`\200`），合法 UTF-8（含中文）在 `$'...'` 内原样透传；赋值值空时只打 `name=`，非空按同一引用规则（`y='a b'`、`w=$'a\tb'`）。
- **`-o pipefail` 与 `-o`/`+o` 列表缺失**：bash `set -o` 无参数按 `%-15s\t%s` 列出开关状态（`errexit        \toff`），`set +o` 每项一行 `set -o name`/`set +o name`；未知 `-o` 名报 `set: badopt: invalid option name` rc2；`-eo pipefail`、`-exo pipefail`、`+eo pipefail`、粘连与簇写法按 getopt；`-` 单独/后接位置参数时关闭 xtrace 不影响位置参数（`set -- a b; set -` 保持 `2 a`，`set - b c` 设 `$1=b $2=c`）；`set -e x y`、`set -e -- c d` 同时开选项并设置位置参数，`set a b -e` 因首词非选项三者全成位置参数；`set -e`、`set -o` 不带位置词时不改位置参数，`set --` 才清空。

## 二、改法

### 1. `apps/src/shell/mod.rs`：选项状态、xtrace 队列与 `set -e` / pipefail

- `Shell` 新增字段：`opt_e`、`opt_x`、`opt_pipefail`（`pub`，供 `cmd_set` 读写）、`e_suppress`（当前处于 `&&`/`||` 豁免上下文）、`trace_depth`（`$()` 与 `eval` 各加 1）、`trace_buf`（`[u8; TRACE_MAX]`，`TRACE_MAX = 2048`）、`trace_len`、`last_subst`（最近一次 `$(...)` 的状态，移入 `Cmd::subst_status`）。`Cmd` 新增 `subst_status`，`finish_subst` 把 `run_subst` 的返回值记到 `shell.last_subst`。
- xtrace 辅助方法：`trace_utf8_len`、`trace_push/trace_puts/trace_prefix`（`trace_depth + 1` 个 `+` 加空格）、`trace_quote`（按 bash 规则三选一：裸词 / 单引号 / ANSI-C `$'...'`）、`trace_assignment`、`trace_command`（先逐条打前导 `NAME=value`，再打命令行；命令行首词命中未在展开中的别名时只打前导赋值就返回，由别名展开后的内层 `run_line` 打印展开后的命令；`export` 命令行后再逐条打 `NAME=value` 参数）、`flush_trace`（仅 `sdepth == 0` 时把队列写到 `out` 并清空，保证 `$()` 内的 trace 不会写进捕获缓冲）。
- `run_stages`：解析前清 `last_subst`，解析后 `cmd.subst_status = self.last_subst` 并先 `flush_trace(out)`（把展开 `$(...)` 期间排队的 `++` 行先打出来）；在算术/`${x:?}`/超长/坏 fd 检查之后、重定向处理之前，若 `opt_x` 则 `trace_command(&cmd)` + `flush_trace(out)`；循环内记录最右非零阶段 `pipefail_status`，函数末尾 `opt_pipefail && n > 1 && pipefail_status != 0` 时返回它，否则返回最后阶段状态。
- `run_subst`：保存 `exit_code` 之外再保存 `opt_e/opt_x/opt_pipefail`，进入时 `opt_e = false`（bash 默认不继承 errexit）、`trace_depth += 1`，退出时全部还原（`$(set +x)`、`$(set -e)` 不泄漏到外层，`-x`/pipefail 继承）。
- `run_line_with`：每条语句前用 `sep_kind(line, sep)` 预判 `exempt = kind == 2 || kind == 3`；执行时 `e_suppress = outer_supp || exempt` 并还原（`eval` 递归时继承豁免上下文）；语句结束后若 `opt_e && !e_suppress && !exempt && self.last != 0` 则 `self.exit_code = Some(self.last)` 并中止本行（之后 `run_line` 与其他入口看到 `exit_code` 直接返回该状态，交互终端据此退出）。

### 2. `apps/src/shell/cmds.rs`：`cmd_set` 重写与赋值状态

- `cmd_set` 按字符簇解析 `-`/`+` 前缀：`e`/`x` 各置 `opt_e`/`opt_x`；`o` 取选项名（簇内剩余如 `-opipefail`、下一 argv 如 `-o pipefail`；都没有时 `-o` 打三行表格 `%-15s\t%s`、`+o` 打 `set -o`/`set +o name` 行并 `return 0`，不动位置参数），名字支持 `errexit`/`pipefail`/`xtrace`，未知输出 `set: <name>: invalid option name\n` rc2；其他字母沿用 `set: invalid option -- 'X'\n` rc2；单独的 `-` 只把 `opt_x` 置 false 并继续解析后续词（`set - b c` 的 `b c` 成为位置参数）；`--` 与首个非选项词开始把余下词收入 `args` 并标记 `saw_positional`，循环后仅 `saw_positional` 时 `set_positional`（`set -e`、`set -o`、`set -` 不改位置参数，`set --` 清空）。
- `cmds::run` 的纯赋值分支返回 `cmd.subst_status` 而不是常量 0，使 `x=$(false)`、`v=$(set -e; false; echo in)` 的状态与 bash 一致（`set -e` 能据此退出）；前缀赋值+命令仍返回命令自身状态（并透传 `sub.subst_status`）。
- `cmd_eval` 在调用 `run_line_inherit` 前后 `trace_depth += 1/-= 1`，eval 内的 trace 前缀多一级且选项改动按 bash 留在当前 shell。
- `split_assignment` 改为 `pub(crate)` 供 `mod.rs` 的 `trace_command` 复用。

### 3. `apps/src/shell/parse.rs`

- `finish_subst` 保存 `run_subst` 返回值到 `shell.last_subst`，由 `run_stages` 复制进 `Cmd::subst_status`。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_462` **+113 条**（1054 → **1167**），并把 453 批的 `pos.set.badopt` 从 `set -x` 改成 `set -q`（`-x` 已是合法选项）：

- `seto.*` 24：`-o` 默认/开 `errexit` 后表格、`+o` 命令列表、`-eo pipefail; set +o; set +eo pipefail`、`set -exo pipefail; echo hi; set +exo pipefail` 的簇与 trace、`set -o xtrace`/`set +o xtrace` trace、`-o badopt`、`-q`、`-eq`、`-` 单独/后接位置参数/保持位置参数/关 xtrace、`set -e x y`、`set -e -- c d`、`set a b -e`、`set -e` 与 `set -o` 保持位置参数、`set -e --` 清空、`set -o > /dev/null` 不清位置参数。
- `setx.*` 43：基本行列与 `set +x`/`set -x` 重复/`set -o xtrace`/`set -- 1 2`/`set` 列表/未找到命令/重定向失败/`< /dev/null`；引用规则覆盖空串、空格、内嵌单引号、双引号、安全字符集、`#`/`~` 首字节与非首字节、20 个元字符中的 17 个代表、反斜杠、中文、`$'a\tb'`、`$'a\nb'`、`$'\001'`、`$'\177'`、七个命名转义 `\a\b\f\n\r\t\v`、`$'中\tx'`；赋值/前缀赋值/`export` 普通/含空格/无值/空值/前缀+export/别名/别名含赋值/别名参数带空格；流水线 2/3 阶段；`$(echo sub)`、`$(...)` 赋值（普通与含空格值）、`eval`、`eval` 嵌套在 `$()`、两层 `$()`、`$(set +x; echo in)` 选项保存恢复、`$(echo a; echo b)` 多行捕获值的 `$'a\nb'` trace。
- `sete.*` 35：`false` 直接退出/中间退出、`||` 两侧、`&&` 右侧失败/左侧失败豁免/中间失败后还有 `&&` 豁免、`||` 恢复、`false || false`、`false && true || echo rec`、管道两向与 pipefail、`eval` 失败/成功/外层豁免（含 eval 内再 `set -e`）、`set -x` 与 `false` 的 trace、`exit 5`/`exit 5` 前有输出/`exit 0`/`false && exit 5` 不执行、`<` 与 `>` 重定向失败、`read < /dev/null` EOF 触发与 `|| true` 豁免、`set +e` 关闭、`command false`、跨行持续、`set -e; true; echo ok`。
- `sete.subst.*`/`pf.*` 11：`$(...)` 内 `false` 不退出外层（直接 echo 与赋值两种）、`$(set -e; false)` 在内层退出（赋值触发外层 `-e`，echo 参数则仅替换为空）、pipefail 状态回调 `$?`（最后阶段、右侧、中间、两处失败、全成功、单命令不受影响、`+o pipefail` 关闭恢复默认）。

期望值均来自本机 msys bash 5.3 C.utf8 `probe462a~r.sh` 实际输出（错误行按 nsh 既有格式去掉 `bash: `/脚本名前缀），退出码/输出逐条一致。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：exec `[SHELL-EXEC-TEST] 1167 checks, 0 failures`（1054 → 1167，+113）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`。
- 反向对照 `C:\msys64\tmp\rev462`（`git archive HEAD apps/src/shell` 取第 461 批源码 + 462 新 selftest，`scripts` 内为 462 夹具）：exec `[SHELL-EXEC-TEST] 1167 checks, 104 failures`（夹具 `fails_shown < 40` 只打印 40 行明细，其余计入总数；首条 `FAIL seto.list.off ... out="set: invalid option -- 'o'\n"`，`sete.*`/`pf.*` 因无 `-e`/pipefail 状态不符失败；`rev462_full.out` 仅 40 行 FAIL 明细 + 汇总）。
- 54（192.168.1.54）：上传 `apps/src/shell/mod.rs`（60439 B）、`apps/src/shell/cmds.rs`（244181 B）、`apps/src/shell/parse.rs`（87339 B）、`scripts/shell-exec-selftest.rs`（159926 B，4 个文件）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T04:25:14+08:00`，第 70 行 `apps: nsh 290376 bytes`（461 批 285952，+4424）；`out/NOVUS.EFI` 6,227,647 B md5 `98e33beefdd220568e20f469dfd0662e`（461: 6,223,551 B `9388719b3a10eddb9a33fffec5de36dd`）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `dcb102ab42f8ee05b4edf3ea710358f3`。
- 54 全套 CI：`CI_RC=0`，**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（`[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（`[SHELL-EXEC-TEST] 1167 checks, 0 failures`）。

## 五、本轮没做到的

- `set -u`/`set -o nounset` 未实现（本轮计划下一批单独做，含未绑定变量报错、`${x:-def}` 等豁免、`$(...)` 内错误不污染捕获值）；当前 `set -u` 仍报 `set: invalid option -- 'u'`，`set -o nounset` 报 `set: nounset: invalid option name`。`set -o` 只列 nsh 支持的 3 个选项（bash 还有 hashall、braceexpand 等）。
- xtrace 与命令/错误共用 `out` sink（nsh 尚无 stderr 分离），所以 `eval '...' > file`、别名展开的命令带 `> file` 时 trace 会随 stdout 写进文件，而不是像 bash 那样留在终端；`trace_buf` 上限 2048 字节，单个嵌套展开链超出后多余的 trace 字节被丢弃（不截断已排队行、不影响执行）。
- `set -e` 未处理 bash 的 `inherit_errexit` shopt（无 shopt）、`set -E` errtrace、`!` 管道取反（nsh 无 `!`）；别名 trace 的“不显示自身”按交互 bash（默认展开别名）验证，非交互 bash 默认不展开别名与 nsh 既有行为不同，未改。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–461 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 21`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 461 批 `1dbc0ea4fd536f1ba522fe2c423d1cf8375934aa`。
- 本批划掉 nsh 待办中的：`set -e/-x` 与 `-o pipefail`、`-o`/`+o` 列表；顺带修掉裸赋值不反映 `$(...)` 状态（`x=$(false)` 之前恒为 0）。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`set -u`（下一批）、`$( (cmd) )` 子 shell、`echo $$`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u`）、`test` 权限/链接/时间戳类、`${v@P}`、`${!}`/`${!*}` 空前缀、`~user`、`$"..."` 的 gettext 查找。