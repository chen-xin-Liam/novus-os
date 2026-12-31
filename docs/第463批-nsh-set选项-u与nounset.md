# 第 463 批：nsh `set` 支持 `-u`/`-o nounset` 未绑定参数报错

## 一、问题（对照本机 msys bash 5.3 C.utf8 逐条实测，`probe463_1.sh`~`probe463_4.sh`）

第 462 批之后 `set` 已支持 `-e`/`-x`/`-o pipefail`，但没有 `-u`：`set -u` 报 `set: invalid option -- 'u'`，`set -o nounset` 报 `set: nounset: invalid option name`，脚本里常见的“未定义变量立即报错并中止”完全无效，会静默展开成空串继续执行；`${#1}` 这种位置参数长度也始终是 0。对照 bash 实测，`-u` 的语义包括：

- **报错格式与作用范围**：`set -u` 下展开未设参数报 `NAME: unbound variable`、状态 1 并中止当前整行（nsh 统一采用 `nsh: NAME: unbound variable\n`、rc=1，沿用既有 `raise_xerr`/`abort_line` 机制；bash 非交互探针有的显示 rc=127，只是 shell 差异）。`$1` 报 `$1`；`${1}` 报 `1`；`${10}` 报 `10`；`${#1}` 报 `1`；`${1@Q}` 报 `1`；算术里 `$(( $1 + 1 ))` 报 `$1`；未加花括号的 `$x` 报 `x`。`${!1}` 当位置参数缺失报 `!1`，`set -- zz` 后 target 未设也报 `!1`；`r=1` 而 `$1` 缺失报 `!r`，`r=zz` 且 target 未设报 `!r`，`r` 自身未设则保持旧的 `invalid indirect expansion`；算术递归 `x=abc; echo $((x+1))` 报 `abc`。
- **默认值/替代运算符豁免**：`${x:-$y}`、`${x-$y}`、`${x=$y}`、`${x:=$y}` 在 x 未设时展开 word（此时 y 未设则报 y）；x 已设时 `:-`/`-`/`=` 不展开 word。`${x+$y}` 在 x 未设时不展开，x 设为空串时展开并报 y；`${x:+$y}` 在 x 未设或为空串时不展开，x 非空时展开并报 y；`${x:?$y}` 在 x 未设时先展开 word 报 y，`${x:?}`/`${x?}` 保持原有 `parameter null or not set`/`parameter not set`/自定义 word 错误（rc1，不改成 `unbound variable`）。
- **参数运算/匹配顺序**：`${x#$y}`、`${x/$y/z}`、`${x/$y/$z}`、`${x^^$y}`、`${x:$y}` 都是先查参数 `x`，x 未设且 `-u` 时直接报 `x`，不会先去展开 `$y`。
- **算术**：`$((0 && x))`=0、`$((1 || x))`=1、`$((0 ? x : 1))`=1、`$((1 ? 1 : x))`=1 短路不报错；`$((1 && x))`、`$((0 || x))`、`$((1 ? x : 1))` 报 `x`；`x=1` 算术赋值不报错，`x+=1` 对未设 x 报错；空串变量在算术中按 0 处理。
- **命令替换 `$(...)`**：错误不能污染捕获值。`set -u; echo "$(echo $x)"; echo after` 先报错误，再输出空行和 `after`，整行 rc0；`v=$(echo $x)` 赋值后 `$?`=1；`echo "$(echo a; echo $x; echo b)"` 输出 error + `a`（不执行 `echo b`），随后 `echo rc=$?` 得 0；两个替换各自报错；嵌套替换只报一次且外层输出空行。`set +u`/`set -u` 在 `$()` 内只影响该替换并正确恢复/继承；`$(set -u; echo $x)` 在外层未开 `-u` 时内层替换状态 1，但外层选项保持关闭。
- **特殊参数**：`$*`/`$@`/`$#`/`$?`/`$0`/`${#}`/`${@:2}`/`${#0}`/`${1#a}`/`${1%c}` 在 `-u` 下正常；`set -- abc; echo ${#1}` 应输出 3（修复此前位置参数长度不支持）。
- **控制流**：`set -u` 沿用到后续行；`false || echo $x`、`true && echo $x` 等按命令实际执行路径报错，管道 `echo $x | cat` 中未绑定展开同样使该行失败。

## 二、改法

### 1. `apps/src/shell/mod.rs`：选项状态与延迟错误队列

- 新增 `pub const PEND_ERR_MAX: usize = 512`；`Shell` 新增 `pub opt_u: bool`、`pend_err: [u8; PEND_ERR_MAX]`、`pend_len: usize`，`Shell::new` 初始化为关闭/空队列；`xerr` 注释扩展为包含 `set -u` 未绑定错误。
- 新增 `defer_xerr()`：把当前 `xerr` 格式化为 `nsh: NAME: MSG\n` 追加进 `pend_err`（容量 512 B，超出丢弃），清 `xerr`；`flush_pend_err(out)`：队列非空时写入并清空。
- `run_subst`：保存并恢复 `opt_u`（外层 `-u` 继承，替换内部 `set -u`/`set +u` 不泄漏）。
- `run_stages`：在 `flush_trace(out)` 后若 `self.sdepth == 0` 则 `flush_pend_err(out)`，让 `$()` 里排队的错误在外层命令执行前、在真正输出之前落到终端。
- `has_xerr` 分支：`sdepth > 0` 时调用 `defer_xerr()`；否则先 `flush_pend_err(out)` 再 `write_xerr(out)`；随后 `last = 1, abort_line = true, return 1`。

### 2. `apps/src/shell/cmds.rs`：`cmd_set` 支持 `-u`/`-o nounset`

- 选项簇 `b'u' => shell.opt_u = on`。
- `NAMES` 由 3 项扩为 4 项 `[errexit, nounset, pipefail, xtrace]`，`-o` 表格与 `+o` 命令列表相应列出 `nounset`（按字母序，在 `errexit` 与 `pipefail` 之间）；`-o nounset` 与 `--` 前多字母识别均支持。
- `cmd_set` 文档注释补充 `-u` 说明。

### 3. `apps/src/shell/arith.rs`

- `var_value`：先查 `shell.get_var(name)` 并记 `found`；缺失且 `shell.opt_u` 时 `raise_xerr(name, b"unbound variable")` 并返回 `Err("unbound variable")`，不再把未设变量当 0 继续算。
- `parse_dollar` 的 `$1` 路径：位置参数缺失（`found=false`）且 `sh.opt_u` 时，用 `$` 加数字拼接名称（`$1`）调用 `raise_xerr`，返回 Err。

### 4. `apps/src/shell/parse.rs`

- 所有直接读取参数的位置补 `opt_u` 检查：`$1`~`$9`（名字 `$1`）；`${NAME}`（名字 `NAME`）；`${#NAME}` 改用 `param_value`，既检查 `-u` 又顺带支持 `${#1}`/`${#0}` 位置参数长度；`${1}` 等花括号位置参数（名字为数字串，如 `1`、`10`）；`${NAME#pat}`/`${NAME%pat}` 先查参数再展开 pattern，缺失报参数名（保证 `x` 优先于 `$y`）；`${NAME/pat/rep}` 先查参数再展开 pattern/replacement；`${NAME:off:len}`（排除 `@`/`*`）先查参数再求 offset/len；`${NAME^pat}`/`${NAME,pat}` 先查参数再展开 pattern；`${name@op}` 仅对 `Q/K/U/u/L/E/A/a` 且 name 非 `@`/`*` 时检查，缺失报 name；`${!ref}` 中 ref 本身缺失且为纯数字位置参数时报 `!ref`，否则保持 `invalid indirect expansion`，ref 指向的 target 缺失且 `-u` 时也报 `!ref`；`${!prefix*}`/`${!prefix@}` 不报错；裸 `$x` 缺失且 `-u` 报 name。
- `${x:-word}`/`${x-word}`/`${x+word}`/`${x:+word}`/`${x=word}`/`${x:=word}`/`${x:?word}` 保持原分支逻辑，不直接对 x 报 nounset，word 展开仍由 `expand_word` 内的检查处理。
- 所有 `arith::eval` Err 调用点（`finish_subst` 的 `$(( ))`、`$[...]`、substring 的 offset/len）改为仅当 `!shell.has_xerr()` 时才 `set_arith_err`，避免 nounset 错误被算术错误覆盖或残留。

## 三、用例

`scripts/shell-exec-selftest.rs`：462 批的 `seto.list.*`（`-o`/`+o` 列表）、`seto.cmds.*`、`seto.nodash.off` 期望由 3 行改成 4 行（含 `nounset`）；新增 `test_shell_posix_463` **+134 条**（1167 → **1301**）：

- `nu.*` 选项开关与列表：`set -u`/`set +u`、`set -o nounset`/`set +o nounset`、`-u` 与其他选项簇组合、`-o`/`+o` 四行表、`set -u` 持久跨行、关闭后恢复、`set -u` 不影响位置参数、位置参数列表等。
- 各展开形式报错：裸 `$x`、花括号 `${x}`、`$1`~`$9`、`${1}`、`${10}`、`${#x}`、`${#1}`、`${#0}`、`${x@Q}`/`${x@U}` 等、`${!ref}`/间接 target、算术 `$((x+1))`/`$(( $1 + 1 ))`/`$[...]`/substring/递归 `x=abc`。
- 默认值/替代运算符：`${x:-$y}`、`${x-$y}`、`${x=$y}`、`${x:=$y}` 在 x 未设/已设时的展开与是否报 y；`${x+$y}`、`${x:+$y}` 在 x 未设/空串/非空时的行为；`${x:?$y}`、`${x:?}`、`${x?}` 的既有错误保持。
- 顺序与算术短路：`${x#$y}`、`${x/$y/z}`、`${x/$y/$z}`、`${x^^$y}`、`${x:$y}` 先报 x；`0 && x`、`1 || x`、`0 ? x : 1`、`1 ? 1 : x` 不报，反向路径报；`x=1`、`x+=1`、空串算术。
- `$(...)`：经典 `echo "$(echo $x)"` 错误外置 + 空行 + after、`v=$(echo $x)` 状态 1、`$(echo a; echo $x; echo b)` 中止后续、两个替换各自报错、嵌套替换、`set +u`/`set -u` 在替换内不泄漏、`$(set -u; echo $x)` 外层选项不变。
- 特殊参数与控制流：`$*`/`$@`/`$#`/`$?`/`$0`/`${#}`/`${@:2}`/`${#0}`/`${1#a}`/`${1%c}` 正常；`set -- abc; echo ${#1}`=3；`&&`/`||`/管道里按实际执行路径报错或放行。

期望值均来自本机 msys bash 5.3 C.utf8 `probe463_1.sh`~`probe463_4.sh` 实际输出（错误行按 nsh 既有格式去掉 `bash: `/脚本名前缀），退出码与输出逐条一致。

## 四、证据

- 本机 rustc（`-O --edition 2021 -A warnings`）：exec `[SHELL-EXEC-TEST] 1301 checks, 0 failures`（1167 → 1301，+134，输出 `C:\msys64\tmp\selftest463_1.out`）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan463.out`）。
- 反向对照 `C:\msys64\tmp\rev463`（`git archive HEAD apps/src/shell` 取第 462 批源码 + 463 新 selftest，脚本目录与 462 相同）：`parse.rs` 中 `opt_u` 匹配数为 0；exec `[SHELL-EXEC-TEST] 1301 checks, 139 failures`（`rev463_full.out`，首条 `FAIL seto.list.off ... out="errexit off\npipefail off\nxtrace off\n"`，`set -u` 报 `set: invalid option -- 'u'`、`set -o nounset` 报 `set: nounset: invalid option name`）。
- 54（192.168.1.54）：上传 5 个文件——`apps/src/shell/arith.rs`（25276 B）、`apps/src/shell/cmds.rs`（244649 B）、`apps/src/shell/mod.rs`（63053 B）、`apps/src/shell/parse.rs`（90295 B）、`scripts/shell-exec-selftest.rs`（176126 B）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log` 第 242 行 `exit=0`，第 241 行 `[54-build] EFI + ISO ok 2026-12-22T04:41:27+08:00`，第 69 行 `apps: nsh 293136 bytes`（462 批 290376，+2760）；`out/NOVUS.EFI` 6,230,719 B md5 `dc57ed1dadbf56db12351cf9901311a0`（462: 6,227,647 B `98e33beefdd220568e20f469dfd0662e`）；`out/novus-live-1.6.0.iso` 73,021,440 B md5 `1b31801de7ca33b6d7b5bf9bef1546c3`。
- 54 全套 CI：`CI_RC=0`，**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（`[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（`[SHELL-EXEC-TEST] 1301 checks, 0 failures`）。

## 五、本轮没做到的

- `${x:?}`/`${x?}` 在 `-u` 下仍沿用原有参数错误（`parameter null or not set`/`parameter not set`），未统一成 `unbound variable`；`${!}`/`${!*}` 空前缀间接展开仍未支持；nsh 尚无真正 stderr 分离，`set -u` 错误与 stdout 共用输出通道；延迟错误队列 `PEND_ERR_MAX=512` 字节，超出后丢弃（不截断已排队内容，不影响执行和状态）。
- nsh 其余未做项：`$( (cmd) )` 子 shell、`echo $$`、`%e/%g` printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read -t/-a/-p/-u/-e/-i`、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` gettext。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–462 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 22`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 462 批 `3712d2c450d0f224c9a6799da8b10082f2c392fe`，远端 fork `fix/nightly-bugfixes` 开工时同 SHA。
- 本批划掉 nsh 待办中的：`set -u`/`set -o nounset`；顺带修好 `${#1}`/`${#0}` 位置参数长度。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`echo $$`、`%e/%g` 等 printf 浮点、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u/-e/-i`）、`test` 权限/链接/时间戳类、`${v@P}`、`${!}`/`${!*}` 空前缀、`~user`、`$"..."` 的 gettext 查找。