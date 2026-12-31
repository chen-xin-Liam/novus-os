# 第 556 批：nsh `sed` 实现 `--posix` 模式与 `q`/`r` 未终止行输出语义

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`449780172698543b70eb1a30f88d0042e3881e1d`（第 555 批）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 116`，上游 `main` 无新提交（`upstream/main=96dc81bfd9076fa1250e268b41187e35958d48a0`）。

## 修改文件

- `apps/src/shell/sed.rs`：5195 行、178338 B，MD5 `1336a6242adbdd78dcab5e4400bf2368`。
- `scripts/shell-exec-selftest.rs`：10122 行、648614 B，MD5 `ed4d831a29fcccee26168bc92ff4240b`。

## 修复项

1. **`--posix` 选项解析**：`cmd_sed` 新增 `posix` 局部状态并加入 `LONG_NAMES`（支持唯一前缀 `--pos`，`--posix=x` 报 `option '--posix' doesn't allow an argument`），传入 `ParseCtx` 与每个 `SedCmd`；可与 `-n`/`-E`/`-z`/`--sandbox` 组合。
2. **POSIX 正则禁用 GNU 扩展**：`ReParser` 新增 `posix` 字段。`. parse_atom` 在 POSIX 下跳过 `gnu_kind` 的 `\+`/`\?` 量词与 `\b`/`\B`/`\<`/`\>`/`\w`/`\W`/`\s`/`\S`/`\``/`\'` 特殊节点，全部回退为去反斜杠后的字面字符；`is_alt_sep` 在 BRE 下不把 `\|` 当分支，ERE 的 `|` 保留；`\xHH`/`\oNNN`/`\dNNN`/`\cX` 与常见转义仍按 GNU 支持（`s/a\+/X/` 匹配字面 `a+`、`s/\w/X/g` 匹配字面 `w`、`s/a\|b/X/` 匹配字面 `a|b`）。
3. **`s` 旗标限制**：POSIX 下 `i`/`I`/`m`/`M`/`e` 全部报 `unknown option to \`s'`，`g`/`p`/数字/`w` 仍可用，旗标顺序与重复诊断不变。
4. **地址语法限制**：`/re/I`、`/re/M` 在 POSIX 下不消费修饰符（落入命令解析报 unsupported command，GNU 报 unknown command `I`/`M`）；首地址 0（`0p`、`0,1p`、`0,/b/p`、`0~2p`）报 `invalid line address 0`；`1,0p`/`2,0p`/`1,+1p` 中 `+N`/`~N` 第二地址在 POSIX 下报 `unexpected \`,'`；`first~step` 不再解析，`3~2p` 将 `~` 留给命令解析报错；`/a/ p` 等带空格命令仍合法。
5. **文本命令与 `l` 限制**：POSIX 下 `a`/`i`/`c` 跳过空白后必须紧跟反斜杠，否则报 `expected \\ after \`a', \`c' or \`i'`，脚本 EOF 处 `a\\` 报 `incomplete command`，`a\\X`、`a\\ X`、`a\\<换行>X` 合法；`l` 不接受数字宽度，`l5`/`l 5` 报 `extra characters after command`，`l`/`l; p` 正常。
6. **扩展命令禁用**：POSIX 下 `Q`/`T`/`F`/`W`/`R`/`z`/`e`/`v` 一律报不支持并 rc=1（GNU 报 unknown command，nsh 沿用现有 `sed: unsupported command` 文案）；`w` 与 `s///w` 仍允许。
7. **替换大小写转换禁用**：`append_repl` 新增 `posix` 参数，POSIX 下 `\u`/`\U`/`\l`/`\L`/`\E` 不生效而输出去反斜杠后的字母本身（`s/a/\u&/`→`ua`、`s/a/\U&/`→`Ua`、`s/a/\E/`→`E`），普通模式保持原行为，`\0`/`\&`/`\n`/`\t`/`\xHH` 不受影响。
8. **POSIX `N` 在 EOF 不自动打印**：`C_APPEND_NEXT` 的 EOF 分支在 `c.posix` 时置 `r.deleted=true` 并 `r.quit=true`，`printf 'a' | sed --posix 'N'` 输出为空（普通模式仍输出 `a`），`N;s/a/X/p` 等跨行场景与 GNU 对齐。
9. **`q` 在 `-n` 下补齐挂起终止符**：`C_QUIT` 在无自动打印但已有未终止输出时补 `ost.term`，修复 `printf 'a' | sed -n 'p;q'` 输出 `a\n`（`-z` 下补 NUL，`Q` 仍不补）；普通模式 `p;q` 与带换行输入行为不变。
10. **`r` 执行时结束未终止输出**：`r`（`C_READ`）在读取目标文件前先补齐挂起终止符，即使文件不存在、为空或为目录也会结束当前未终止 pattern 输出（`printf 'a' | sed 'r /nonexist'`→`a\n`、`printf 'a' | sed -z 'r /nonexist'`→`a\0`、`-n -e 'r /nonexist' -e p`→`a\n`）；`R` 保持既有按行读取行为不变，目录错误仍返回 rc=4。

## 验证

- 新增 `test_shell_posix_556`：130 条用例覆盖上述十项，全部先在宿主 GNU sed 4.8（`LC_ALL=C`）逐项对照；成功用例 stdout 逐字节一致，失败用例 rc 与错误文案按 nsh 既有文案校验；`shell-exec` 结果 `[SHELL-EXEC-TEST] 5350 checks, 0 failures`（上批 5220，新增 130）。
- POSIX 定向差分：187 组手工用例（选项、BRE/ERE 扩展退化、`s` 旗标、替换大小写、地址 0/相对地址、`a/i/c`、`l` 宽度、禁用命令、`N` EOF、`q` 终止符、文件 `r/R/w/W`、`--sandbox` 组合）`rc` 与成功输出 0 不一致。
- POSIX 随机差分：1200 组随机脚本/输入 1199 组完全一致；剩余 1 组为 `-z 'l;G;s/a/X/w /dev/stdout'` 中 GNU `l` 走 stdio 缓冲而 `w /dev/stdout` 独立写入导致的输出先后次序差异，nsh 按命令执行顺序输出，语义一致。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-556.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-556.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-556b.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46（日志 `/home/user/.novus-tools/memcalls-556.log`、`/home/user/.novus-tools/proccalls-556.log`）。

## 边界与未完成项

- `sed` 仍有已知边界：`--debug` 未实现（GNU 输出 SED PROGRAM/PATTERN/COMMAND 轨迹）；`--help`/`--version` 文本与 GNU 不同；`s///e` 时 GNU stdout/stderr 分离而 nsh 单 Sink 合流；`/dev/stdout` 同时作为 `w` 目标时缓冲顺序可能与 GNU 不同；可空重复捕获组选择仍未完全对齐 GNU；`MAX_REP=128`；多字节 collating locale、GNU 错误位置前缀、`nsh awk` 未实现；POSIX 模式错误文案沿用 nsh 简化文案（如 `unsupported command`）而非 GNU 的 `unknown command`/偏移前缀。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无法运行 Windows `build_sync.cmd`、未产出 EFI/ISO 镜像与 EFI md5、无 GPG 签名。
