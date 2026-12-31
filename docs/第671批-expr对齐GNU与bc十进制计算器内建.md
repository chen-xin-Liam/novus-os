# 第 671 批：expr 对齐 GNU 与 bc 十进制计算器内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **16 个独立缺陷**（全部位于 `expr`），并按手册新增 **`bc` 十进制计算器内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- `expr` 仍位于 `apps/src/shell/cmds.rs`，本轮把参数解析、语法解析、诊断与求值语义逐项对齐 GNU coreutils 8.32（`LC_ALL=C`，`argv0=expr`）。
- 按开发手册新增 `apps/src/shell/bc.rs`（541 行，无堆静态输入缓冲区），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("bc", cmd_bc)`，`apps/src/shell/mod.rs` 加 `mod bc;`，`apps/src/shell/help.rs` 增加 `bc` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 16 个 expr 真实缺陷

1. **`--help` 内容不完整**：原只有两行短 usage；现嵌入 GNU coreutils 8.32 `argv0=expr` 逐字节帮助文本 **2221 字节**（MD5 `602512feece11ac77bc20baac59333fe`），并立即返回 0。
2. **`--version` 被当普通操作数输出**：现输出 nsh 品牌串 `expr (Novus OS nsh) 1.0` 并返回 0。
3. **长选项唯一前缀缺失**：现支持 `--h`/`--he` 命中 help、`--v`/`--ve`/`--ver` 命中 version，且精确匹配优先。
4. **`--help foo`/`--version foo` 仍输出帮助/版本**：GNU 仅在选项为唯一参数时才识别；带额外操作数时按操作数处理并报 `expr: syntax error: unexpected argument 'foo'`、rc=2。
5. **带等号形式误识别**：`--help=1`、`--version=1`、`--he=1`、`--=x` 按 GNU 作为普通操作数字符串输出，不再当作帮助/版本。
6. **`--` 边界错误**：`expr -- --help` 现输出 `--help`（rc=0），`expr --` 报 `missing operand` 与 Try 页脚（rc=2），`--help = --help` 计算为 `1`。
7. **一元 `+ TOKEN` 语法缺失**：新增 `parse_primary` 分支，`expr +` 报 `syntax error: missing argument after '+'`（rc=2），`expr + match` 输出 `match`，`expr + /` 输出 `/`，`expr + 1 = 1` 输出 `1`。
8. **链式比较只解析一次**：`parse_cmp` 改为左结合循环；`expr 1 = 1 = 1`、`1 = 2 = 0`、`1 < 2 < 3`、`2 < 1 = 0` 均按 GNU 逐级比较。
9. **`substr` 非整数 POS/LENGTH 诊断错误**：GNU 不报 `non-integer argument`，而是返回空串并 rc=1；`substr abc x 1`、`substr abc 2 x`、`substr abc 2 1x` 现逐字节对齐。
10. **`substr` 超大合法数值溢出**：`substr abc 1 999999999999999999999` 原无法处理；现按 strtoumax 风格饱和解析，输出 `abc`、rc=0；越界 POS 返回空串、rc=1。
11. **非法正则诊断大小写错误**：`expr match abc '['` 现报 GNU 原文 `expr: Invalid regular expression`（大写 I），rc=2。
12. **括号缺失诊断缺上下文**：`expr '(' 1 + 2` 现报 `expr: syntax error: expecting ')' after '2'`，rc=2。
13. **括号边界处理错误**：单独的 `)` 原被当普通字符串成功输出；现报 `expr: syntax error: unexpected ')'`、rc=2；`expr '('` 报 `missing argument after '('`；`expr '(' ')'` 报 unexpected `')'`。
14. **缺参诊断引用错误 token**：`match`/`index`/`substr` 在中途缺参时现按 GNU 引用最后已解析 token（`expr match a` → `after 'a'`、`expr substr a 1` → `after '1'`、`expr index a` → `after 'a'`）。
15. **i64 整数溢出报错**：`EVal`/`eval_int` 升级为 `from_i128`/`i128`；`expr 9223372036854775807 + 1` 现输出 `9223372036854775808`，rc=0。
16. **前导 `+` 被错误当整数**：GNU 算术/比较/退出码判定不接受前导 `+`（`+0` 为非零真值、`+0 + 1` 报非整数）；现从 `eval_int` 移除前导 `+` 分支，`expr +0` 输出 `+0`、rc=0，`expr +0 + 1` 报 `expr: non-integer argument`、rc=2，`expr +0 = 0` 输出 `0`、rc=1。

明确边界：`expr` 算术为 128 位有符号整数，不实现 GNU 任意精度 bignum；超出 `i128` 的算术仍会报非整数/溢出。正则、`match`、`substr`、`index`、`length`、`|`、`&` 等其余行为保持原实现并随本轮回归验证。

## 按开发手册新增功能：`bc` 十进制计算器内建

`apps/src/shell/bc.rs` 为无堆静态实现（输入缓冲 4096 字节、32 个变量、变量名 15 字节、最多 12 位小数、128 位有符号数值），按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- 十进制数（整数/小数，超过 12 位小数截断）、`+ - * / % ^`、一元 `+/-`、括号；`^` 右结合，支持整数指数 0..100。
- 变量赋值 `a=expr`（默认值 0，跨语句保留）、特殊变量 `scale`（0..12，控制除法结果小数位）；`scale = N` 赋值，单独 `scale` 读取。
- 以换行或 `;` 分隔语句，每条表达式语句输出一行；`print expr` 不输出换行；`quit` 结束当前输入。
- 注释 `# ...` 与 `/* ... */`；文件参数逐个读取并在文件间共享变量，`-` 读标准输入；无文件时读 stdin。
- 选项：`-q/--quiet`、`-i/--interactive`（兼容接受）、`-h/--help`、`-v/--version`、`--`；未知选项报 `bc: invalid option -- 'x'` 并返回 1。
- 错误诊断：`bc: divide by zero`、`bc: overflow`、`bc: syntax error: expected expression`、`bc: syntax error: unexpected token`、`bc: number too large`、`bc: scale must be an integer between 0 and 12`、`bc: exponent must be integer 0..100`、`bc: can't open file <path> (<errno>)`，均返回 1。
- 输出格式：整数直接输出，带小数保留 scale 位；绝对值小于 1 的小数以 `.` 开头（如 `scale=4;1/3` → `.3333`），保留除法结果的尾零（`scale=2;5/2` → `2.50`）。

明确边界：不支持函数、数组、`if`/`while`/`for`、数学库（`-l`）、比较/逻辑运算符、多表达式 `print a,b`；数值范围受 128 位限制，小数最多 12 位；`-q/-i` 仅为兼容接受，不改变非交互输出。

## 测试与差分

- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_671_expr_bc` **102 条断言**（expr 53 条、bc 49 条），checks 12833 → **12935**，0 failures；并更新 3 条 616 批旧 `expr` 断言（帮助首行 `Usage`、`expecting ')' after '2'`、`Invalid regular expression`）以匹配 GNU 行为。
- GNU coreutils 8.32 差分：**112 项** expr 用例，108 项逐字节一致，4 项 `--version`/`--v`/`--ve`/`--ver` 为约定的 nsh 品牌串差异，**bad=0**。
- bc 自测覆盖注册/which/type、帮助/版本/非法选项、四则/括号/优先级/一元/小数、scale 除法与错误、幂及右结合、取余、除零、变量/跨语句、`;`/换行/注释/块注释/print/quit、语法与数字溢出、i128 算术、管道链、文件/多文件共享变量/缺失文件/`-`/`-q`/`--`/重定向/命令替换。

## 工程验证

- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：12833 → 12935 checks，0 failures（新增 102 条断言，更新 3 条旧断言）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass（含 shell-exec 12935 checks、shell-scan 196 checks、shell-path、python-unittest 等）。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/bc.rs`（新增） | 541 | `fd8369146f63b4416be5bafd8e062413` |
| `apps/src/shell/cmds.rs` | 14620 | `df11a5efeea199d0e01d5ffb5fac513b` |
| `apps/src/shell/help.rs` | 75 | `1180aeec58b97430165c7dc0e903f19e` |
| `apps/src/shell/mod.rs` | 2014 | `7f51026740b172d7312dd4f2771aea68` |
| `scripts/shell-exec-selftest.rs` | 23237 | `c36390bdc2d822e76bf5f5d1eee85bd7` |
| `ROADMAP.md` | 433 | `8269309e7738cbb5a08bd0e390b6c268` |
| `docs/系统能力完成度总表.md` | 1141 | `65e335945ad7ee2c262343e5ff9e97f9`（第 671 批行 hash `022C1C35A100F0621496D62C397208FB`） |
