# 第 460 批：nsh `read` 支持自定义 `$IFS`、`$*` 按 IFS 首字符连接、`${var:-word}` 引号与 `~` 展开

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测，`probe460a~h.sh`、`diff460.py`）

第 459 批之后继续扫 nsh 的参数/内建缺口，用临时探针（`C:\msys64\tmp\novus-probe.exe`）确认了四类偏差：

- **`read` 只按空白分列，完全忽略 `$IFS`**：`printf 'x:y:z\n' | IFS=: read a b` 在 bash 里 `a=x b=y:z`，nsh 输出 `[x:y:z][]`；`IFS= read a b` 在 bash 里整行进 `a`、`b` 为空，nsh 仍按空白拆；`IFS=: read` 的 `::` / `x:y:` / `x::y` / 多字节分隔 `IFS=中` / 转义分隔符 `x\:y` / `IFS=' :'` 混合空白与非空白分隔符等全部不对；`IFS=: read` 无变量名时 nsh 甚至没有把整行留给 `REPLY` 的分列语义验证。
- **`$*` / `${*}` 永远用空格连接位置参数**：bash 里连接符是 `$IFS` 的第一个字符——`IFS=:; set -- p q; echo "$*"` → `p:q`，`IFS=;` → `pq`，`IFS='中:';` → `p中q`；nsh 一律 `p q`。
- **`${NAME:-word}` / `:+` / `:=` / `:?` / `${NAME/pat/rep}` 的 `word` 不处理引号**：`unset x; echo A${x:-"a b"}Z` bash 输出 `Aa bZ`（引号去掉），nsh 输出 `A"a b"Z`（把引号当字面）；`'a b'`、`a\ b`、`$"hi $v"` 同理。
- **`word` 里的 `~` 不展开**：`unset x; echo A${x:-~}Z` bash 输出 `A/Users/aliceZ`（夹具 HOME），`${x:-~/z}` → `/Users/alice/z`；nsh 原样 `~`。
- 顺带发现模式侧：`${w%$'*'}`、`${w#$'a'}`、`${w#$"$p"}` 里 `$'...'` / `$"..."` 在 `pat_expand` 中不被识别，`$'*'` 被当成字面 4 字符而不是 `*`。

## 二、改法

### 1. `apps/src/shell/cmds.rs`：`cmd_read` 按 bash 的 `get_word_from_string` / `strip_trailing_ifs_whitespace` 实现 IFS 分列

对照 bash 源码 `builtins/read.def`（775–925 行）与 `subst.c`（2837–2949 行）：

- 取 `IFS`：未设置 → 默认 `" \t\n"`；**设为空串 → 不分列**（整行给第一个变量，其余为空）。
- 闭包 `utf8_seq_len(b)`、`sep_len_at(pos)`（当前位置是 IFS 字符则返回其 UTF-8 字节数，多字节分隔符 `中` 按整字符匹配）、`blank_at(pos)`（is-IFS-whitespace：` `、`\t`、`\n` 且属于当前 IFS）、`word_at(pos)`（取一个词，返回 `(词, 新位置)`）：
  - `word_at` 从当前位置扫到分隔符或行尾；若不是 raw 模式，转义反斜杠对下一个字节生效（`x\:y` 不在此处切开，由前面读行阶段的反斜杠处理决定 `\:` 是否保留，与 bash `read` 一致）。
  - 词后跳过一个分隔符（多字节按 `sep_len_at`），再跳过连续的 IFS 空白；如果刚跳过的分隔符本身是空白、且紧跟着一个非空白的 IFS 字符，则把这个非空白分隔符也算作分隔一并吃掉，再跳后续空白（对应 bash 里 `IFS=' :'` 时 `x : y` 的 ` : ` 视为一个分隔）。
  - 只有 `IFS` 恰好等于默认 `" \t\n"` 时，开头才跳前导空白；自定义 `IFS=:` 时开头的 `:` 是分隔符（`::` → 空字段），但 `IFS=' :'` 里开头的空白仍按默认规则跳过（bash 对「首分隔符是空白」同样处理）。
- 分列主循环：前 `n-1` 个变量取 `word_at`；最后一个变量按 bash 1015–1030 行分支：若已经到行尾（`pos >= blen`）则取空串；否则先 `word_at` 得 `t`，若后面还有内容（`pos < blen`，即还有分隔符）则重新取「剩余整段」再剥掉尾随的 IFS 空白（无论该空白是否被反斜杠转义，等价 bash `strip_trailing_ifs_whitespace`），否则用 `t`。
- `REPLY` 路径（无变量名）保持原样：整行原样进 `REPLY`，不分列。
- 新增 `fn utf8_seq_len(b: u8) -> usize`（ASCII 1、首字节 `0xC0..=0xDF` 2、`0xE0..=0xEF` 3、`0xF0..=0xF7` 4，其余 1），供 `sep_len_at` 用。

### 2. `apps/src/shell/parse.rs`：`$*` 按 IFS 首字符连接

- `push_positional_all` 增加 `star: bool` 参数：`star` 为真时取 `$IFS`（未设置按 `" \t\n"`，空串则不插任何连接符）的首字符（多字节按 `char_len`）作为连接符；`$@`（`star=false`）仍用单空格。两处调用（`$@`/`$*` 与 `${@}`/`${*}`）按 `seg[j]==b'*'` / `seg[ns]==b'*'` 传入。

### 3. `apps/src/shell/parse.rs`：`expand_word` 支持引号、`$"..."`、`$'...'` 与词首 `~`

- 新增 `expand_word_dq(shell, word, start, w, q, wlen) -> usize`：双引号体内 `"` 结束；`\` 仅对 `is_dq_escape` 字符或换行去掉反斜杠，其余保留（`"a\nb"` → `a\nb`）；`$(` 走 `finish_subst(..., true)`，其余 `$` 走 `expand_var(..., true)`；普通字节 `push_char(..., true)`。
- 重写 `expand_word`：
  - 非 `quoted` 且词首为 `~` 或 `~/` 时用 `HOME` 展开（`HOME=/` 时跳过 2 字节，与 `finish_word` 同规则）；外层调用传 `quoted=true` 时不展开（`echo "[${x:-~}]"` → `[~]`，与 bash 一致）。
  - 循环处理：`$'...'` → `push_ansi_c`；`$"..."` → `expand_word_dq(k+2)`；`$(` → 子命令；`$var` → `expand_var`；`'...'` → 字面去引号、标 `quoted=true`；`"..."` → `expand_word_dq`；`\x` → 去掉反斜杠、标 `quoted=true`；其他字节按 `quoted` 标记。
  - 产出字节带 `quoted=true` 时不参与 glob（`${x:-"*"}` → `*`）。
- 新增 `pat_dquote(shell, word, start, pat, lit, plen) -> usize`（原 `pat_expand` 的 `"..."` 分支抽出，遇到结束 `"` 前进一位后返回）；`pat_expand` 的 `"` 分支改为调 `pat_dquote`；`$` 分支新增 `$'...'`（`push_ansi_c` 到临时缓冲后逐字节 `pat_push(..., true)`，修 `${w%$'*'}`）与 `$"..."`（`pat_dquote(k+2)`）。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_460` **+84 条**（889 → **973**）：

- `readifs.*` 42：`IFS=:` 的基本/三分列/空字段/前导分隔/尾随一分隔与两分隔/仅分隔符 2 个 3 个/单变量保整行/缺变量/无分隔符/空行/空白保留在字段内与字段尾；`IFS=' :'` 的 `x : y :` / ` : a : : b : ` / ` a : b : c ` / 单变量 ` : x : ` / `x  :  ` / ` :x` 单双变量 / 纯空白 / `x:y:  `；`IFS=` 不分列（双变量、单变量）；`REPLY` 不分列（`IFS=:`、`IFS=`）；转义 `x\:y:z` 非 raw 与 `-r`、`x:y\ `、`x:y : z\ `、`-r` 尾反斜杠；多字节 `IFS=中` 四项、`IFS=中:` 混合；前缀赋值 `IFS=:` 后恢复、`IFS=:` 持久、`unset IFS` 回默认、`IFS=$'\t'`。
- `star.*` 9：默认空格、`IFS=:` 与 `$@` 对比、`IFS=`、`IFS='中:'` 多字节首字符、`${*}`、空位置参数、单参数、赋值后设 IFS、未加引号 `echo [$*]`。
- `word.*` 29：`"a b"` / `'a b'` / `a\ b`、`${v:+"q $v"}`、`$"hi $v"`、`"a\"b"`、`"a\\b"`、`"a\nb"` 保留反斜杠、`'a\n'` 保留、`$'a\tb'`、`'$(echo sub)'` 不展开、`~`、`~/z`、外层双引号内 `~` 不展开、`'a'"b"c\ d` 混拼、外层双引号内 `"a b"` 与 `$"hi"`、`"$(echo sub)"`、`"$ x"`、`'$ x'`、`x=1` 下 `:+"alt"` 与 `:+'alt'`、`"$a"` 与 `'$a'`、`"*"` 不 glob、`${a/*/'q r'}`、`${a/b/"&"}` 引号 `&` 为字面、`${x:?"bad thing"}` rc1 输出 `nsh: x: bad thing\n`、`echo ok` 恢复。
- `pat.*` 4：`${w%$'*'}`、`${w#$'a'}`、`${w#$"$p"}`、`${w#"$q"}`。

期望值全部来自本机 msys bash 5.3 C.utf8：结构化差分脚本 `C:\msys64\tmp\diff460.py` 273 例（nsh 用 `printf ... | IFS=... read ...` 使变量在当前 shell 可见，bash 用 `read ... <<< 'line'` 避免管道子 shell）仅 3 例差异——2 例是 `HOME` 值不同（bash `/home/张辰宇` vs 夹具 `/Users/alice`，测试按夹具写）、1 例是测试串自身引号拼坏两边都 rc2；另手工补测 18 例（含 `-r` 尾反斜杠、`IFS=$'\t'`、`${a/b/"&"}`、外层引号内 `~`/`"`/`$"`、`${x:?\"bad thing\"}`、转义空白尾随、` :x`、多字节分隔）中 17 例完全一致，`${x:?...}` 的报错前缀 bash 是 `bash:`（-c 非交互直接 exit 127）nsh 是 `nsh:`，按 nsh 既有格式断言。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 973 checks, 0 failures`（889 → 973，+84）、`[SHELL-SCAN-TEST] 144 checks, 0 failures`（本批未改 scan.rs）。
- 反向对照 `C:\msys64\tmp\rev460c`（`git archive HEAD apps/src/shell` 取出第 459 批源码 + 460 新 selftest）：exec `[SHELL-EXEC-TEST] 973 checks, 66 failures`（40 个用例失败，首条 `FAIL word.sq: line="unset x; echo A${x:-'a b'}Z" out="A'a b'Z\n" (want "Aa bZ\n")`；`readifs.*`、`star.ifs.*`、`word.dq/sq` 等全部命中，预期）。
- 54（192.168.1.54）：上传 `apps/src/shell/parse.rs`、`apps/src/shell/cmds.rs`、`scripts/shell-exec-selftest.rs`（3 个文件）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T03:19:28+08:00`，第 72 行 `apps: nsh 284568 bytes`（459 批 281600，+2968）；`out/NOVUS.EFI` 6,222,015 B md5 `cdfb7bdf8e501ca10479f20d7ff68f85`；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `0b709991179d31f0e5eec79fab5cdb58`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh`（`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（末行 `[SHELL-EXEC-TEST] 973 checks, 0 failures`）。

## 五、本轮没做到的

- `expand_word` 内引号一律按「未加引号语境」处理，未复刻 bash 在外层双引号内再出现 `'` 或 `\` 的历史怪异行为：`echo "[${x:-'a b'}]"` bash 输出 `['a b']`（单引号保留为字面），nsh 输出 `[a b]`；`echo "[${x:-a\ b}]"` bash 保留反斜杠、nsh 去掉。这条差异只在「外层已用 `"..."` 包住 `${...}`」且 word 内再嵌引号/反斜杠时出现，常见写法 `echo "${x:-default word}"` 两边一致；
- `IFS` 未设置时 `echo "$IFS"` 在 nsh 仍输出空（bash 输出 ` \t\n`），`read` 内部按默认 `" \t\n"` 处理；`read` 的自定义选项 `-d/-n/-t/-a/-p/-u` 未做；非 raw 模式下尾随单个反斜杠在 nsh 读行阶段就被丢弃（bash 会续行）；
- `$*` 未加引号时 nsh 仍不做字段拆分（既有设计，`echo [$*]` → `[p:q]`，bash → `[p q]`）；`~` 只支持词首 `~`/`~/`，不支持 `~user`、`~+`、`~-`；`${x:-~}` 中 `~` 的展开依赖 `HOME` 变量，夹具设为 `/Users/alice`；
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–459 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲，反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 19`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工时 HEAD 为第 459 批 `9606f0852fd5affd59fa8d24e8efd0fae83d3b2a`；收尾前再次 fetch 仍 `0 19`。
- 本批划掉 nsh 待办中的：`read` 自定义 IFS、`$*` 按 IFS 首字符连接、`${var:-word}` 的引号/`$"..."`/`~` 展开、模式里的 `$'...'`/`$"..."`。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-d/-n/-t/-a/-p/-u`）、`test` 权限/链接/时间戳类、`${v@P}`、`${!}`/`${!*}` 空前缀、`~user`、`$"..."` 的 gettext 查找。