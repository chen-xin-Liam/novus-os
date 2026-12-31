# 第 458 批：nsh 新增 `$'...'` ANSI-C 引用与 `$"..."` 翻译字符串

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测）

第 453 批给 `echo -e` 加了 `\uHHHH`，但 bash 脚本里更常用的 `$'...'` 引号在 nsh 里仍被拆成 `$` 字面量 + 普通单引号：

- **`$'...'` 不解码转义**：`echo $'one\ntwo'` 在 bash 输出两行，nsh 输出 `$one\ntwo`（`$` + 单引号内字面 `\n`）；`$'\u4e2d\u6587'`、`$'\x41'`、`$'\101'`、`$'\cA'`、`$'\''` 等同理（`probe458a.sh`）。
- **`$'...'` 不是词法整体**：`echo $'a;b'` 被 `scan_sep` 在 `;` 处切成两条语句（先跑 `echo $'a` 再跑 `b'`）；`$'a|b'` 被 `scan_pipe` 错切；`$'a#b'` 的 `#` 被当成注释起点；`$'a&b'` 触发“不支持后台任务”；`$'a b'` 不是单个参数；`$'*'` 仍是字面 `$*`。
- **转义后的引号提前收尾**：`$'\''` 和 `$'a\\'` 按“到第一个 `'` 为止”的旧规则会在 `\'` 的 `'` 处收尾，把后面的文本当成新引号，报 `unterminated single quote` 或错切 `;`/`|`/`&`。
- **`$"..."` 翻译字符串带 `$` 输出**：`echo $"hello"` 在 bash 是 `hello`，nsh 输出 `$hello`。

## 二、改法（`apps/src/shell/scan.rs`、`apps/src/shell/parse.rs`）

1. **`scan.rs` 新增 `skip_ansi_c(line, pos) -> Option<usize>`**（`$'` 开头，反斜杠转义下一字节，返回收尾 `'` 之后的下标；未闭合返回 `None`）与判定位 `is_ansi_c`。
   - `skip_unit` 首位识别 `$'...'`（不再落到普通单引号规则）。
   - `has_bg_amp`、`comment_start`、`scan_sep`、`scan_pipe` 的“引号/转义/`$(`”跳过条件都加入 `is_ansi_c`：`$'a;b'`/`$'a|b'`/`$'a&b'`/`$'a#b'`/`$'a'$'b c'` 作为一个整体不再被切开，`echo $'hello'` 仍会打印出内容而不是当成注释或后台。
   - `skip_subst` 在引号外遇到 `$'` 时用 `skip_ansi_c` 跳过：`$(echo $'a)b')` 里的 `)` 不再误收尾，未闭合返回 `None`（`unterminated $(`）。
   - `check_syntax` 在单引号分支之前识别 `$'...'`：`Some(p)` 视为一个词（`empty=false` 等状态同普通引号），`None` 报 `unterminated single quote`（对齐 bash 的 `unexpected EOF while looking for matching '`）。
2. **`parse.rs` 新增 `push_ansi_c(seg, i, w, q, wlen) -> usize`**：解码 `$'...'` 并把字节以 `quoted=true` 追加到当前词（不参与 glob、不做字段拆分），返回收尾 `'` 之后的下标（未闭合返回 `len`，正常由 `check_syntax` 提前拒绝）。转义规则按 bash 实测：
   - 简单转义 `\a \b \e \E \f \n \r \t \v \\ \' \" \?`；
   - 八进制 `\nnn` 最多 3 位、值取低 8 位（`\777`→0xff、`\0101`→0x08 + `1`）；十六进制 `\xHH` 最多 2 位（`\x123`→0x12 + `3`）；
   - `\uHHHH`（最多 4 位）、`\UHHHHHHHH`（最多 8 位）按 UTF-8 编码（`\u4e2d\u6587`→`中文`、`\U0001F600`→😀、`\u12345`→U+1234 + `5`）；代理区或超过 U+10FFFF 的码点输出 U+FFFD（**与 bash 的差异**：bash 输出非法 UTF-8 字节 ED A0 80 / F8 88 80 80 80，nsh 的 argv 必须合法 UTF-8，旧 `finish_word` 截断会把整个参数变空）；
   - `\cX` = `X & 0x1f`（`\c?`→0x7f），`\c\\` 连吃两个反斜杠为 0x1c，`\c` 后紧跟收尾 `'` 或到串尾时保持字面 `\c`（旧实现把收尾 `'` 当控制字符吃掉，把整行后半段吞进字符串）；
   - 无数字的 `\x`/`\u`/`\U`（如 `\u{4e2d}`）和未知字母（`\z`、`\X`、`\8`）保留反斜杠和字母；NUL（`\0`/`\x0`/`\u0000`/`\c `）只截断本单元剩余内容（`x$'a\0b'y`→`xay`）。
3. **`parse_command` 非引号状态**在 `$(` 判断之前加两个分支：`$'` → 调 `push_ansi_c` 并置 `saw_quote=true`；`$"` → 相当于 `"..."`（`i += 2; in_double = true; saw_quote = true`，单语言环境无翻译目录，`echo $"a\nb"` 与 bash 一样是字面 `a\nb`）。双引号内 `$'`/`$"` 保持字面（`echo "$'a\nb'"` 输出 `$'a\nb'`）。
4. **`expand_word`**（`${NAME:-word}` 等的 word 部分）同步识别 `$'...'`，`u=''; echo "${u:-$'d\te'}"` 输出 `d<TAB>e`。

## 三、用例

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_458` **+55 条**（762 → **817**）：`ans.plain/simple/quotes/esc.quote/backslash/echo.nl` 7、八进制/十六进制/UTF-8/U/代理/超界 9、`\cX` 控制字符 7、未知/不完整转义 4、NUL 截断 4、单参数/分隔符/注释/glob/拼接/赋值/命令替换/双引号内字面/`$(...)` 内括号/参数默认值 13、`$"..."` 5、未闭合 `$'` 语法错与恢复 4。
- `scripts/shell-scan-selftest.rs` 新增 **20 条**（124 → **144**）：`scan_sep` 4（`;`、`\'`、`&&`、`\\`）、`scan_pipe` 2（`|`、内嵌 `\'|`）、`has_bg_amp` 3（`&` 在 `$'...'` 内为假）、`check_syntax` 11（合法 7 种含 `$'a\''`、`$'\''; echo ok`、`$"x;y" && echo z`，未闭合 3 种加 `$'a\'` 报 `unterminated single quote`）。
- 期望值来自本机 msys bash 5.3 `probe458a.sh`~`probe458e.sh` 实测（除代理/超界码点用 U+FFFD 的明确差异外逐字节一致）。

## 四、证据

- 本机 rustc（`-O --edition 2021`）：`[SHELL-EXEC-TEST] 817 checks, 0 failures`（762 → 817，+55）、`[SHELL-SCAN-TEST] 144 checks, 0 failures`（124 → 144，+20）。
- 反向对照 `C:\msys64\tmp\rev458`（复制 `rev457` 后用 `git archive HEAD apps/src/shell` 换成第 457 批源码 + 458 两个 selftest）：exec `[SHELL-EXEC-TEST] 817 checks, 50 failures`（如 `FAIL ans.nul.octal: out="x$a\0by\n"`、`FAIL ans.semi: out="$a;b\n"`、`FAIL ans.space.arg: out="1 [$a b]\n"`），scan `[SHELL-SCAN-TEST] 144 checks, 6 failures`（`scan_pipe` 错切、`has_bg_amp` `$'a\'&b'` 报 true、`check_syntax` `$'a\''` 报 unterminated、`$'a\'` 未报错）。
- 54（192.168.1.54）：上传 `apps/src/shell/parse.rs`、`apps/src/shell/scan.rs`、`scripts/shell-exec-selftest.rs`、`scripts/shell-scan-selftest.rs`（4 个文件）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-22T02:07:48+08:00`，第 62 行 `apps: nsh 280312 bytes`（457 批 278136，+2176）；`out/NOVUS.EFI` 6,217,407 B md5 `ba9c79fb148f637cacb4c0426e036c4c`；`out/novus-live-1.6.0.iso` 73,005,056 B md5 `679e5f22815953acb651461bea2bdc88`。
- 54 全套 CI：`CI_EXIT=0`、`CI_RC=0`，**180 PASS / 0 FAIL**；第 179 行 `[PASS] shell-scan-selftest.sh - 0.164s`（日志末行 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh - 1.466s`（日志末行 `[SHELL-EXEC-TEST] 817 checks, 0 failures`）。

## 五、本轮没做到的

- 代理/超界码点（`\uD800`、`\U00200000`）输出 U+FFFD 而不是 bash 的非法 UTF-8 字节；八进制/十六进制产生的非法单字节（`\777`、`\xff`）仍受 `finish_word` 合法 UTF-8 截断影响，只保留第一个非法字节之前的部分；
- `$"..."` 不做真正的 gettext/消息目录查找（nsh 无 locale 目录），固定等价 `"..."`;
- 双引号内的 `$'...'`/`$"..."` 保持字面（与 bash 一致），但不支持 bash 的 `$'...'` 出现在双引号内做 ANSI-C 的方言（bash 本身也不支持）；
- `$"..."` 里没有处理 `$'...'` 作为整体在 `expand_word` 的边界（`${x:-$"..."}` 只识别了 `$'`，`$"` 会走普通 `$` 字面）；其余仍待做：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g`、`2>file` 真分离、`[[ ]]`、extglob、`read` 自定义 IFS/选项、`test` 权限/链接/时间戳类；
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–457 批口径未做 QEMU 截图、未在 QEMU nsh 窗口实敲；反向对照只在本机 Windows 跑。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 17`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；HEAD 为第 457 批 `3dd641e9e91f62e21cfe913b1e7745fc3594acbb`。
- 本批划掉 nsh 待办清单中的：`$'...'` ANSI-C 引用（连同 `$"..."` 翻译字符串）。
- 本批提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`set -e/-x`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 自定义 IFS 与 bash 选项、`test` 权限/链接/时间戳类。