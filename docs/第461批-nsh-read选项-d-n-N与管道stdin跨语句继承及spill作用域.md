# 第 461 批：nsh `read` 支持 `-d`/`-n`/`-N`/`-s`，管道 stdin 跨语句继承与 spill 作用域修复

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测，`probe461a~e.sh`）

第 460 批之后 `read` 只认 `-r`，其余选项一律 `read: -x: invalid option`；同时用探针（`printf ... | eval 'read ...; read ...'`）确认了 `eval` 的输入继承缺陷：

- **`-d delim` 缺失**：`printf 'a:b\n' | read -d : x` nsh 报 `-d: invalid option`；bash 用 `:` 而不是换行做行结束符（`delim` 取参数首字节，空参数 `-d ''` 表示 NUL；`\\:` 转义不分割、`-r` 时不处理反斜杠；EOF 未遇到分隔符时 rc=1，尾随换行由既有的 IFS 空白规则剥掉）。
- **`-n nchars` 缺失**：bash 读够 n 个字符或遇到行分隔符（以先到者为准）就停，rc=0；EOF 先到则 rc=1 且已读字符仍赋值；转义字符计 1 个字符、`\`+换行续行不计；UTF-8 按字符计数（`printf '中文abc\n' | read -n 2 x` → `中文`）。
- **`-N nchars` 缺失**：bash 精确读 n 个字符，不认分隔符（换行也计数并保留），并清空 IFS（不分列、整段进第一个变量、其余变量置空），rc=0 读满、EOF 先到 rc=1；`-N` 与 `-n` 同时出现按出现顺序后者覆盖前者语义（`ignore_delim` 只在 `-N` 置位）。
- **`-s` 缺失**：bash 在非终端输入下是 no-op；nsh 从来回显输入，接受即可。
- **计数 0、数字解析与 NUL 字节**：bash 5.3 `read -n 0 x` / `read -N 0 x` 立即返回 rc=0、不消耗输入、把变量置空（`probe461d z1~z5`）；计数接受 `+3`/`03`/`-0`，拒绝 `abc`/`3x`/`-1`/溢出（`read: <arg>: invalid number` rc=1）、`0x3`（`read: 0x3: invalid hex number` rc=1）；选项缺参数 rc=2（`read: -d: option requires an argument` + usage）；`-d:`/`-n2` 粘连与 `-rn3`/`-sd :` 簇写法按 getopt 取值；输入里的 NUL 字节在分隔符不是 NUL 时被跳过（`printf 'a\0b\n' | read x` → `ab`）。
- **`eval` 内多条语句不共享管道输入**：`printf 'abcdefg' | eval 'read -n 2 x; read -n 2 y'` 在 nsh 里第二条 `read` 永远拿到空输入——`run_line_with` 对每个语句都 `inh.take()`，`run_statement` 又把继承流移进局部 `stdin` 后丢掉，第一条语句没读完的尾段不会还回去。
- **顺带发现的潜在崩溃**：把 stdin 顶回继承槽后，`printf 'abcdefg' | eval 'read -n 2 x; read -n 2 y'` 触发夹具 panic `index out of bounds: the len is 65 but the index is 65`——`run_statement` 结束时无条件 `clear_spill()`，而 `spill_live` 是 `Shell` 全局单槽，`eval` 内层语句结束时把外层管道刚写入、正在被读的 spill 临时文件 unlink 了，节点数组前移让外层 `Stdin` 的 fd 指向失效节点。

## 二、改法

### 1. `apps/src/shell/cmds.rs`：`cmd_read` 选项解析与读循环

对照 bash 源码 `builtins/read.def`（`internal_getopt`、`pass_next`/`got_a_character` 循环、EOF 时的 `retval`、`ignore_delim` 对 `ifs_chars` 的清空）：

- 选项按字符簇解析：`r` 置 raw、`s` 接受为 no-op、`d`/`n`/`N` 取参数——簇内剩余字节（`-d:`、`-n2`、`-rn3`）或下一个 argv（`-d :`、`-sd :`），缺参数输出 `read: -X: option requires an argument` + 新 usage `read [-rs] [-d delim] [-n nchars] [-N nchars] [--] [name ...]` rc=2；`--` 结束选项；非法字符（如 `-q`）输出既有格式并带新 usage rc=2。
- 新增 `fn read_count(s: &[u8]) -> Option<usize>`：等价 `legal_number` 的 int 范围——可选 `+`/`-`、纯十进制、`0..=0x7fffffff`，负非零拒绝；`0x`/`0X` 前缀走 `invalid hex number`，其余 None 走 `invalid number`，均 rc=1。
- `-d` 取参数首字节（空参数为 `0x00`）；`-N` 置 `ignore_delim`；`nlimit: Option<usize>`；`nlimit == Some(0)` 直接跳过读循环，返回 rc=0，变量按空输入赋值（`-N 0` 走 `ignore_delim` 赋值分支）。
- 读循环（`'outer: loop`）：
  - 读 1 字节；非 raw 遇到 `\\` 则读下一字节，下一字节是 `\n` 则续行（不计数、不入缓冲），否则该字节记为转义字面量 `escaped=true`。
  - 非转义字节先判分隔符：普通模式 `\n`、`-d` 为首字节；命中则 `got_delim=true` 并退出；未命中时 `b == 0 && delim_opt != Some(0)` 跳过（`read.def` 的 `if (c == '\0' && delim != '\0') continue;`）。
  - 入缓冲后，UTF-8 首字节按 `utf8_seq_len(b)` 直接从输入续读剩余字节（等价 `read_mbchar`，不判分隔符/转义），整串只算 `nr += 1`；`nlimit` 达到 `nr >= lim` 退出。
  - rc = `got_delim || nlimit == Some(0)` → 0；否则 `at_eof` → 1；否则（`-n`/`-N` 读满计数）→ 0。
- 赋值：无变量名仍整行（含 `-N`/`-d`）进 `REPLY` 不剥空白；`ignore_delim`（`-N`）把整段写入第一个变量、其余变量置空（bash 清空 `ifs_chars` 后不分列）；其余走第 460 批的 IFS 分列。

### 2. `apps/src/shell/mod.rs`：继承 stdin 跨语句续读 + spill 作用域按语句隔离

- `run_line_with` 由 `inh.take()` 改为 `inh.as_deref_mut()`，每条 `;`/`&&`/`||` 语句（`eval`、别名展开值里的多条命令）都拿到同一个继承流。
- `run_statement` 拆成 `run_statement` + `run_stages`：
  - `run_statement` 取继承流，记录 `stdin_fd`、`saved_stdin`（`< file` / `< /dev/null` 时用 `core::mem::replace` 把原继承流存起，占位换成文件流或空流），调用 `run_stages`；随后统一收尾：关闭 `stdin_fd`、`clear_spill()`、单命令（`n == 1`）时把 `saved_stdin` 换回 `stdin` 并把未读尾段写回继承槽（`*slot = stdin`）；管道（`n > 1`）不写回，因为其流是已用完的 spill。
  - `run_stages` 是原阶段循环（`cmds::run(self, &cmd, stdin, ...)` 改传 `&mut Stdin`）。
  - spill 作用域：进入 `run_statement` 时 `let saved_spill = self.spill_live; self.spill_live = 0;`，退出时 `clear_spill(); self.spill_live = saved_spill;`——内层语句（`eval`/别名）只清理自己的 spill，不再 unlink 外层管道的临时文件，退出时把外层指针还原。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_461` **+81 条**（973 → **1054**），并更新既有 `read.err.opt` 的 usage 期望为新格式：

- `readn.*` 24：`-n 3` 基本/遇换行提前停/恰好 3 字无换行 rc0/EOF rc1 仍赋值/输入短于计数遇换行 rc0/`-n 2` 遇换行 rc0、`eval` 连续两次 `read -n 2`（跨语句继承）、`\`+换行续行、`-n2` 粘连、`-rn3` 簇、转义空格、`\:` 字面、`-r` 保留反斜杠（`a\:`）、`-n 3 x y` 分列、`-n 5 x y`（`a b c`→`a`/`b c`）、`-n 4 x y z`、`中文`按字符计数、`\`+多字节（`\中x` 计 2 字）、`-n 0` 不耗输入且置空、`-n +3`、`-n 03`、`-n -0`、`-n 5 -d :`、NUL 跳过且不计数。
- `readN.*` 16：`-N 3` 基本、跨换行保留 `\n` 并连续两次、EOF rc1、恰好 3 字 rc0、`a\n` 不足 3 字 rc1 保留换行、不分列（`a b c\n`→`a b`/空）、保留前导空格（`  a `/空）、`-N 5 x y` 部分含换行且 y 空、`-N3` 粘连、转义空格、`-r -N 3`（`a\ `）、续行、`\:`、`-N 0` 不耗输入、`中文`按字符、`--` 后接名字。
- `readd.*` 26：`-d :` 基本/多字符行/`-d:` 粘连/`-d xy` 取首字节/分列 `x y`/多空白分列/EOF rc1 仍分列、`eval` 连续三次读 `a:b:c`（`1 rc=0 x=[a]`/`2 rc=0 y=[b]`）、`one:two:three` 三读 rc1、第四读空 rc1、`a:\n` 后第二读 rc1 空、`\:` 不分割（`x=a:b`，下一读 `y=c` rc1）、`-r -d :`（`x=a\`）、自定义分隔下保留行内换行、EOF 无分隔剥尾随换行（`a\nb`、`a\n\n`→`a`）、全空白→空、`\n`→空、单字段 `x y`（y 空）、`--` 后名字、`IFS=' '` 保留 `y\nz`、`IFS='<>'` 保留尾随换行、`-d ''` NUL 分隔、跨语句两次 NUL 读、无 NUL 时 rc1 分列、`-sd :` 簇。
- `reads.*` 3：`-s`、`-sr`、`-sn` 均接受并正常读。
- `read.nulskip` 1：普通 `read` 跳过 `\0`（`a\0b\n`→`ab`）。
- 错误 11：`-d`/`-n`/`-N` 缺参数（rc2 + usage）、`-n abc`、`-n 0x3`（invalid hex number）、`-N ''`、`-n -1`、`-n 99999999999999999999`、`-rnd :`（簇内 `n` 吃掉 `d` → `d: invalid number`）、`-rq x`（invalid option + 新 usage）、`echo ok` 恢复。

期望值全部抄自本机 msys bash 5.3 C.utf8 `probe461a~e.sh` 的实际输出（错误行按 nsh 既有格式去掉 `bash: `/脚本名前缀）；退出码/输出均一致。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 1054 checks, 0 failures`（973 → 1054，+81）；`[SHELL-SCAN-TEST]` 本批未改 `scan.rs`，54 CI 复核 `144 checks, 0 failures`。
- 反向对照 `C:\msys64\tmp\rev461`（`git archive HEAD apps/src/shell` 取第 460 批源码 + 461 新 selftest）：exec `[SHELL-EXEC-TEST] 1054 checks, 81 failures`（首条 `FAIL read.err.opt` 旧 usage，次条 `FAIL readn.basic ... out="read: -n: invalid option\n... rc=2 x=[]\n"`；夹具 `fails_shown < 40` 最多打印 40 行 FAIL 明细，其余只计入总数）。
- 54（192.168.1.54）：上传 `apps/src/shell/cmds.rs`、`apps/src/shell/mod.rs`、`scripts/shell-exec-selftest.rs`（3 个文件）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T03:43:39+08:00`，第 70 行 `apps: nsh 285952 bytes`（460 批 284568，+1384）；`out/NOVUS.EFI` 6,223,551 B md5 `9388719b3a10eddb9a33fffec5de36dd`（460: 6,222,015 B `cdfb7bdf8e501ca10479f20d7ff68f85`）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `667b783d7ad42a31a63f83026a007af0`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh`（`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（末行 `[SHELL-EXEC-TEST] 1054 checks, 0 failures`）。

## 五、本轮没做到的

- `read` 仍未做：`-t`（超时需时钟/告警中断，夹具无法模拟慢输入）、`-a`（nsh 无数组）、`-p`（提示符只在 tty 下打印）、`-u`（无用户 fd 表）、`-e`/`-i`（readline）；`read -n` 的计数在 nsh 值上限 64 字节处仍按既有 `set_var` 截断；`-N` 对应的 `read_mbchar` 只按 UTF-8 首字节长度续读，未处理非法序列的宽字符回退（按 1 字符计）。
- 管道 stdin 继承只在单命令语句（`n == 1`）写回；`eval 'cat | wc'` 这类含管道的内层语句结束后继承流仍按旧行为丢弃；`IFS` 未设置时 `echo "$IFS"` 仍输出空。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–460 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 20`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 460 批 `7c50892503b6a5e8d08da15dd0959d999b30d9fd`。
- 本批划掉 nsh 待办中的：`read` 的 `-d`/`-n`/`-N`/`-s` 选项；并顺带修掉 `eval`/多命令别名内 stdin 不续读与嵌套语句清掉外层 spill 两个执行层缺陷。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u`）、`test` 权限/链接/时间戳类、`${v@P}`、`${!}`/`${!*}` 空前缀、`~user`、`$"..."` 的 gettext 查找。