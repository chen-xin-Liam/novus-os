# 第 672 批：xargs 对齐 GNU findutils 4.8.0 与 dc 逆波兰计算器内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **16 个独立缺陷**（全部位于 `xargs`），并按手册新增 **`dc` 逆波兰十进制计算器内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- `xargs` 仍位于 `apps/src/shell/xargs.rs`，本轮以本机 GNU findutils 4.8.0 为参照（`LC_ALL=C`）逐项对齐帮助、长选项、分隔符解析、数值解析、警告与运行语义。
- 按开发手册新增 `apps/src/shell/dc.rs`（571 行，无堆静态输入缓冲区），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("dc", cmd_dc)`，`apps/src/shell/mod.rs` 加 `mod dc;`，`apps/src/shell/help.rs` 增加 `dc` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 16 个 xargs 真实缺陷

1. **`--help` 只有短 usage**：现嵌入 GNU findutils 4.8.0 `LC_ALL=C` 逐字节帮助文本 **3121 字节**（MD5 `b693c71472e6b641a8d3861f4b49ba31`），命中立即输出并返回 0。
2. **长选项唯一前缀缩写缺失**：支持 `--h`/`--he`/`--hel`/`--vers`/`--versi`/`--max-a`/`--max-l`/`--max-ch`/`--max-p`/`--del`/`--arg`/`--nu` 等唯一前缀，且精确匹配优先。
3. **长选项歧义候选错误**：按 GNU glibc `longopts` 顺序建立 18 项顺序表（null/arg-file/delimiter/eof/replace/max-lines/max-args/open-tty/interactive/no-run-if-empty/max-chars/verbose/show-limits/exit/max-procs/process-slot-var/version/help），`--m` 列 4 项、`--n` 列 2 项、`--=x` 列全表，并保留完整原参数体含 `=值`（`--ve=1` 报 `'--ve=1'`）。
4. **无参长选项仍接受 `=值`**：`--null=`、`--verbose=1`、`--exit=1`、`--no-run-if-empty=1`、`--interactive=1`、`--open-tty=1`、`--help=1`、`--version=1`、`--show-limits=1` 均按规范长名报 `xargs: option '--<canon>' doesn't allow an argument` 并附 Try 页脚。
5. **缺参长选项诊断不统一**：`--max-args`、`--max-chars`、`--max-procs`、`--delimiter`、`--arg-file`、`--process-slot-var` 缺参时统一报 `xargs: option '--<canon>' requires an argument` 与 Try 页脚；短选项缺参保持 `option requires an argument -- 'n'`。
6. **`--help`/`--version` 未立即退出**：现解析命中即输出退出，`xargs --help foo` 仍输出帮助 rc0，`xargs --version foo` 输出品牌版本 `xargs (Novus OS nsh) 1.0` rc0；`--bogus --help` 仍先报未知选项。
7. **`decode_delim` 八进制解析错误**：旧实现忽略首个八进制数字且只消费最多 3 位，导致 `\400` 被误接受、`\130` 解析错；现从 `arg[1]` 起消费全部连续八进制数字，值超过 `0377` 优先报 `character values must not exceed 377.`，再判尾随字符；`\0123` 得 `S`、`\130` 得 `X`、`\012` 得 LF、`\40` 与 `\040` 得空格。
8. **分隔符转义边界错误**：`\8`/`\9` 消费 0 位并报 trailing；`\x` 最多 2 位十六进制、0 位时值 0 后判尾随；简单转义 `\n/\t/\r/\a/\b/\f/\v/\\` 忽略尾随字符（`\tx` 为 tab、`\nfoo` 为 LF、`\\xyz` 为反斜杠）；单 `\` 分隔符被接受；未知 `\qx` 报 generic `Invalid escape sequence`。
9. **巨大数值被判非法**：`parse_dec` 溢出改为饱和到 `usize::MAX`；`-n`/`-L` 传入 `999999999999999999999` 或 `18446744073709551616` 不再报 invalid number，rc0 正常。
10. **`-l` 数值诊断误用 `-L`**：`-l0`、`-lx`、`--max-lines=0`、`--max-lines=x` 统一用 `-l` 诊断；短 `-L` 保持 `-L`。
11. **`-n` 与 `-l/--max-lines` 冲突警告错误**：`-n -l`、`-n --max-lines` 现报 `xargs: warning: options --max-args and --max-lines/-l are mutually exclusive, ignoring previous --max-args value`；`-n1 -L1` 保持 `--max-args and -L`，`-L1 -n1` 保持 `--max-lines and --max-args/-n`。
12. **`-E` 与 `-0/-d` 同用缺警告**：解析后若 EOF 字符串非空则输出 GNU 原文 `xargs: warning: the -E option has no effect if -0 or -d is used.` 加一个空行；`-E ''`、`-e`、`--eof` 无值不警告。
13. **空替换提前报 `command too long`**：`--replace=` 与 `-I ''` 不再预先报错；空输入 rc0，无 initial args 的裸命令逐项运行 rc0（如 `printf 'a\nb\n' | xargs --replace= echo`），存在 initial args 时才报 `xargs: command too long` rc1；`-i` 同样移除早期检查。
14. **`--process-slot-var` 未实现**：新增 `slot_var`，在 `exec_line` 保存旧值、`set_var(VAR, b"0")`、执行后恢复或 `del_var`；空变量名在读取输入前报 `xargs: failed to unset environment variable : Invalid argument` rc1；子进程可读到 `$VAR=0` 且外层恢复。
15. **`--show-limits` 未实现**：向 stderr 输出 GNU 六行限值（环境 0、POSIX 上限 2097152、最小上限 4096、实际可用 2093056、命令缓冲区 131072、最大并行度 2147483647），输出顺序在命令 stdout 前。
16. **长选项解析分散**：改为 `LONG_NAMES` 表驱动加 `take_long_arg`/`print_show_limits`/规范名辅助，统一处理唯一前缀、精确优先、歧义、无参拒绝和缺参诊断。

明确边界：`-P N>1` 仍明确报 `parallel execution (-P N) is not supported` rc1；`-p`/`-o`/`--interactive`/`--open-tty` 仍报不支持 rc1；`-- -z` 未知命令由 nsh shell 报 `-z: command not found` 而非 GNU `xargs: -z: No such file or directory`；`-s` 巨大值的 GNU warning 钳制与 `-P` 超过 `2147483647` 的专属诊断未照搬；`--show-limits` 数值为固定推导而非实时环境统计。

## 按开发手册新增功能：`dc` 逆波兰十进制计算器内建

`apps/src/shell/dc.rs` 为无堆静态实现（输入缓冲 4096 字节、栈上限 64、最多 12 位小数、128 位有符号数值），按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `dc [OPTION]... [FILE]...`；`-e/--expression=SCRIPT`（分离、`-eSCRIPT`、`--expression=`）、`-f/--file=FILE`（分离、`-fFILE`、`--file=`）、`-h/--help`、`-V/-v/--version`、`--`、`-` 表示 stdin；无输入读 stdin；多入口按序共享栈、寄存器与 scale。
- 十进制数（整数/小数，`_` 前缀为负，小数最多保留前 12 位）；`+ - * / % ^` 为 RPN（弹 b 再弹 a 压入 a op b）；`/` 与 `%` 受 scale 控制，默认 0；除零、非整数或越界指数、i128 溢出分别报 `dc: divide by zero`、`dc: exponent must be integer 0..100`、`dc: numeric overflow`。
- 栈与输出：`p` 打印栈顶不弹、`n` 打印并弹无换行、`f` 从顶到底打印全栈、`c` 清栈、`d` 复制栈顶、`r` 交换栈顶两项、`z` 压入栈深度；空栈报 `dc: stack empty`。
- 精度与寄存器：`k` 弹栈设置小数精度 0..12（非法报 `dc: scale must be integer 0..12`）、`K` 压入当前 scale；`sX`/`lX` 存读单字节寄存器 X（ASCII 33..126，未初始化默认 0，越界/缺名报 `dc: invalid register`）。
- 输入语言：`#` 行注释、`q` 立即退出 rc0；`[` 报 `dc: strings are not supported`，其他非法字符报 `dc: invalid command`。
- 选项与诊断：未知短选项 `dc: invalid option -- 'Q'`、未知长选项 `dc: unrecognized option '--bogus'`、缺参 `dc: option requires an argument -- 'e'` / `dc: option '--expression' requires an argument` 加 Try 行、缺失文件 `dc: can't open file NAME (No such file or directory)`。
- 输出格式：整数与 `0` 直接输出；小数小于 1 带前导点（如 `.333`、`-.5`、`.5000`），按目标 scale 补尾零。

明确边界：不支持字符串宏、数组、条件/循环与系统库；数值为 i128，小数最多 12 位，输入缓冲 4096 字节；`-e`/`-f` 多入口共享同一状态。

## 测试与差分

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_672_xargs_dc` **155 条断言**（xargs 95 条、dc 60 条），并更新旧 `xargs.help` 为 `xargs --help | head -1` 首行并新增 `xargs.help.bytes`=3121；checks 12935 → **13090**，0 failures。
- GNU findutils 4.8.0 差分：旧 106 项矩阵与扩展 65 项矩阵在最后空替换修正后，真实行为项一致；残留项为已知边界（`--version` 品牌串、`-P2` 不支持、`-p/-o` 不支持、`-- -z` shell 诊断、`-t` stdout/stderr 采集拼接顺序、`--show-limits` 固定数值与流顺序）。
- `dc` 自测与手工探针覆盖安装/注册/`which`/`type`/`help dc`、帮助/版本/非法选项、RPN 算术与优先级、scale 精度与错误、幂与取余、除零/溢出、栈操作、寄存器、注释/quit、`-e`/`-f`/多入口/文件/`-`/`--` 与缺失文件诊断。

## 工程验证

- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：12935 → 13090 checks，0 failures（新增 155 条断言）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/xargs.rs` | 1810 | `f1532d43efd3e0a81fa60dc4bbb86e00` |
| `apps/src/shell/dc.rs`（新增） | 571 | `02d14f6b2ce503e87ee22313764dc74e` |
| `apps/src/shell/cmds.rs` | 14622 | `33436544016dcebda6ff1abd2a5d4a46` |
| `apps/src/shell/help.rs` | 76 | `300c1cc0c72e197fd32fb2494119f2b1` |
| `apps/src/shell/mod.rs` | 2015 | `98862ff7f9ad6e1e001a0b88859886b2` |
| `scripts/shell-exec-selftest.rs` | 23487 | `a7a2460e6ba278572493e912eb1e7b10` |
| `ROADMAP.md` | 433 | `7516557472468af9b95f4e6baca46777` |
| `docs/系统能力完成度总表.md` | 1142 | `6fbae342dc5c49f40a074e52d5425e11`（第 672 批行 hash `52F6EF743C325FA499E385D5338C0C57`） |