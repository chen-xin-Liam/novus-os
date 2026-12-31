# 第 456 批：nsh 新增 `test`/`[` 条件内建、`eval`、`:` 空操作与 `read` 行读取内建

## 一、问题（对照本机 msys bash 5.2 逐条实测）

第 455 批补齐了花括号参数展开与 `command`，但 nsh 连最基本的条件判断和脚本粘合命令都没有：

- **没有 `test` / `[`**：`test -f /Novus/bin/nsh.nuc`、`[ -d /Users ]`、`[ "$a" = "$b" ]`、`[ 1 -lt 2 ]` 全部 `command not found` rc 127。`[ -f x ] && echo yes` 这种基本写法在 nsh 里根本跑不起来。
- **没有 `eval`**：`cmd='echo hello'; eval $cmd`、`eval "x=5"` 都是 `eval: command not found` rc 127。
- **没有 `:`**：`: ${x:=default}`、`; :` 之类占位命令报 `: command not found`。
- **没有 `read`**：`printf 'a b c\n' | read x y` 报 `read: command not found` rc 127，脚本没法把一行输入拆进变量。

## 二、改法

1. **`test` / `[` 内建**（`apps/src/shell/cmds.rs` 新增 `test_is_unary`/`test_is_binary`/`test_int`/`test_apply_unary`/`test_apply_binary`/`Tester`/`test_run`/`cmd_test`/`cmd_bracket`，注册到 `BUILTINS` 的 `:` 之后）
   - `[` 要求最后一个参数是 `]`，否则 `[: missing ']'\n` rc 2；`[ ]` 为假 rc 1；报错前缀随调用名（`test:` 或 `[:`）。
   - 按 bash 的参数计数快捷规则处理 0–4 个词，再落到 POSIX 文法（`!`、`( )`、`-a`、`-o`、主词）：
     - 0 词假 rc 1；1 词非空为真；2 词 `! x` → `x` 为空；`OP x` 单目；否则 `<a0>: unary operator expected` rc 2；
     - 3 词 `A OP B` 二元比较、`A -a B`/`A -o B` 两词真假与/或、`! A B` 取反、`( A )` 括号；否则 `<a1>: binary operator expected` rc 2；
     - 4 词 `!` 后接三词表单、`( A B )` 两词表单；其余走文法解析；解析完还有剩余词 → `too many arguments` rc 2；缺操作数 → `argument expected`；缺 `)` → `')' expected`；括号嵌套上限 16 层。
   - 单目：`-e`/`-a` 存在、`-f` 普通文件（`fs::MODE_FILE`）、`-d` 目录（`fs::MODE_DIR`）、`-s` 大小 >0（都走 `shell.abs_path` + `fs::stat`）；`-n` 非空、`-z` 为空、`-o name` 恒假（nsh 无 shell 选项）。nsh 的 `fs::Stat` 只有 size+mode，没有权限位/符号链接/时间戳，所以 `-r/-w/-x/-L/-b/-c/-p/-S` 与 `-nt/-ot/-ef` 不做假答案，按"unary/binary operator expected"报错。
   - 双目：`=`/`==`/`!=` 字节相等；`<`/`>` 字节序比较；`-eq -ne -lt -le -gt -ge` 十进制 `i64`（可选 `+`/`-`、前导零按十进制 `010 -eq 10`、负数累计到 `i64::MIN`、溢出拒绝），非法整数 `<arg>: integer expected` rc 2。
   - 二元前瞻优先于单目（`-n = -n` 是两个字符串比较而不是对 `=` 做单目）。
2. **`eval` 内建**（`cmd_eval`，`mod.rs` 的 `Shell` 新增 `eval_depth: usize` 字段并初始化）
   - `eval [--] [arg ...]`：参数用单个空格拼成一行，在本 shell 里走 `run_line_inherit` 执行，故赋值、`cd`、`exit` 都留在当前 shell；无参数或 `eval --` 返回 0；`exit` 从 eval 里退出的是整个 shell；
   - 拼接行上限 `EVAL_LINE_MAX = 512` 字节，超了报 `eval: command too long\n` rc 2 而不是截断；嵌套上限 `EVAL_DEPTH_MAX = 8`，超了报 `eval: nesting too deep\n` rc 1（`x='eval "$x"'; eval "$x"` 不会把内核栈打穿）。
3. **`:` 内建**（`cmd_colon`，始终返回 0，不解释任何参数，参数里的展开在解析阶段已经发生）
4. **`read` 内建**（`cmd_read`，`READ_LINE_MAX = 512`，`read_is_ident`）
   - `read [-r] [--] [name ...]`：从当前 `Stdin`（管道上一段输出或 `< file`）逐字节读到换行；没有名字时整行（保留首尾空白、处理反斜杠）写 `REPLY`；有名字按未转义的空格/Tab 切分：前 n-1 个名各取一个域，最后一个名取余下全部（去掉尾部空白），名字多出来置空；只有一个名字时得到整行（去首尾空白）；
   - 不带 `-r`：反斜杠引用下一个字节（`a\ b` 的域是 `a b`、`\\` 是一个反斜杠），反斜杠-换行是续行（吞掉两字节继续读下一行）；`-r` 保留反斜杠、不续行（`a\` 后换行即结束该行）；
   - 换行结尾 rc 0；EOF rc 1（末尾无换行的半行仍赋值）；空行 rc 0 置空；EOF 时变量置空 rc 1；
   - 先校验变量名再读：非标识符（首字节非字母/`_`，后续含 `-` 等）→ `read: <name>: not a valid identifier\n` rc 1（所以 `read x -r` 的 `-r` 被当名字拒绝，与 bash 一致）；超过 nsh 16 字节名字上限 → `read: <name>: name too long (max 16 bytes)\n` rc 1；未知选项 `read: -q: invalid option` + `read: usage: read [-r] [--] [name ...]` rc 2；值由 `set_var` 存仍受 64 字节上限约束；
   - 不读取自定义 `IFS`，固定按空格/Tab 切分；超 512 字节的行会截断存储但会继续吞到换行保持流对齐。

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_456` **+149 条**（565 → **714**）：`test.*` 84 / `br.*` 11 / `ev.*` 21 / `colon.*` 6 / `read.*` 26 / `t456.setup` 1。期望值与文案依据本机 msys bash 5.2 探针（`C:\msys64\tmp\probe456*.sh`，未入库）实测后，按 nsh 的报错措辞（写到输出流、不带 `bash:` 前缀）定稿；`read` 的管道赋值用例利用 nsh 管线各段共用同一 `Shell` 的特点，直接验证变量留在当前 shell。
- 结果：`[SHELL-EXEC-TEST] 714 checks, 0 failures`；`[SHELL-SCAN-TEST] 124 checks, 0 failures`（scan 无改动）。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 714 checks, 0 failures`（565 → 714，+149）、`[SHELL-SCAN-TEST] 124 checks, 0 failures`。
- 反向对照 `C:\msys64\tmp\rev456`（复制 `rev454` 的旧源码树后用 `git archive HEAD apps/src/shell` 换成第 455 批源码 + 456 两个 selftest）：exec `[SHELL-EXEC-TEST] 714 checks, 147 failures`（`test`/`[`/`eval`/`:`/`read` 全部 `command not found` rc 127）；scan `[SHELL-SCAN-TEST] 124 checks, 0 failures`。
- 54（192.168.1.54）：上传 3 个文件（`apps/src/shell/{cmds,mod}.rs`、`scripts/shell-exec-selftest.rs`）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T01:07:48+08:00`，第 61 行 `apps: nsh 275032 bytes`（455 批 269128，+5904）；`out/NOVUS.EFI` 6,212,287 B md5 `38ccf9caa1b735a07a12b346d7726aae`；`out/novus-live-1.6.0.iso` 73,005,056 B md5 `8d9e7d474931950052f30defff72d6d0`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh - 0.164s`、第 180 行 `[PASS] shell-exec-selftest.sh - 1.466s`，其日志末行分别为 `[SHELL-SCAN-TEST] 124 checks, 0 failures`、`[SHELL-EXEC-TEST] 714 checks, 0 failures`。

## 五、本轮没做到的

- `test` 不支持权限/链接/时间戳类测试（`-r -w -x -L -h -b -c -p -S -u -g -k -O -G`、`-nt -ot -ef`），也没有 `[[ ... ]]` 关键字形式（`[[` 仍是普通命令名）；
- `read` 不读自定义 `IFS`、不支持 `-p/-t/-n/-N/-d/-u/-a/-s/-e` 等 bash 选项；续行时行长受 `READ_LINE_MAX=512` 截断；变量值仍受 64 字节上限约束（`set_var`）；`read` 在交互终端里会被当作从空 stdin 读（QEMU 交互输入流不接入 builtin 的 `Stdin`），只适合管道或 `< file`；
- `eval` 拼接行上限 512 字节、嵌套 8 层；`eval` 的错误信息沿用 nsh 的 `nsh: syntax error: ...`，不是 bash 的 `unexpected EOF while looking for matching`；
- `test` 对 3 词 `A -a B` 只看两词是否非空（与 bash 的 3 词兼容规则一致），超过 4 词才走完整文法；括号嵌套超过 4 词时 nsh 比 bash 更宽松（bash 对 `test ( ( x ) )` 会报错，nsh 求值为真）；
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–455 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲；反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 15`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；HEAD 为第 455 批 `1445dbb0eb0c0424780d130a493adcf864f6cfc3`。
- 本批划掉 nsh 待办清单中的：`test`/`[` 条件判断、`eval`、`read` 内建、`:` 空操作。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`${!x}` 间接展开/`${x@Q}`/extglob。