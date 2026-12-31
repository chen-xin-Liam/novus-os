# 第 688 批：awk 控制流/函数/printf、find -quit、test -t、ps 选项修复与 return 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查

## 本轮范围

1. 修复 compact `awk` 子集的解析/执行缺陷：打印语句、取反与正则匹配、表达式拼接、条件/循环控制流、内建函数、幂运算与 `printf` 额外参数。
2. 修复 `find`、`test`、`ps` 中帮助已宣称或与 POSIX/GNU 语义不符的行为。
3. 按 `templates/shell-command/README.md` 开发手册新增 `return [n]` 内建，并与第 687 批 `source`/`.` 闭环。

## 修复缺陷（共 14 项行为族）

### awk（9 项）
1. **`printf` 语句此前完全不生效**：`exec_block` 没有 `printf` 分支，`awk 'BEGIN{printf "%d\n", 3}'`、`printf("%d\n",3)` 与 `printf "hi\n"` 全部无输出；现解析格式串与逗号参数并调用共享 `printf_format`，支持括号调用形式、`%d`/`%s` 等格式与单参数无逗号形式。
2. **取反规则模式 `![...]` 不生效**：`awk '!/a/' file`、`awk '!/a/ {print}'`、`awk '! /a/'` 此前仍按正向规则匹配；规则解析剥离前导 `!` 并记录 `re_neg`，在 `pattern_true` 对匹配结果取反（默认打印动作与显式动作均生效）。
3. **正则匹配运算符 `~`/`!~` 缺失**：`$1 ~ /a/`、`$1 !~ /a/`、`$1 ~ "a"`、`$1 !~ "a"` 此前在比较层无法识别；现支持字面量正则与动态字符串/表达式右操作数，并处理 `!~` 优先级。
4. **表达式与赋值缺少字符串拼接**：`x=x y`、`x=x 2`、`x="a" "b"` 此前只保留左值；新增 `parse_concat` 与 `State::concat_vals` 静态暂存槽，数字转十进制后与字符串并按 awk 规则拼接，`print` 相邻项同样走统一拼接。
5. **`if`/`else` 条件分支失效**：`if(0) print "a"` 仍执行、`if(0)...else...` 两个分支都执行；重写语句执行器，支持单语句/花括号块、`else if`、嵌套块与条件求值。
6. **`for`/`while` 循环未实现**：`for(i=1;i<=3;i++)` 与 `while(i<3){...}` 此前要么不执行、要么循环变量不更新；新增 C 风格 `for(init;cond;step)` 与 `while(cond)` 支持，初始化/步进表达式支持 `=`/`+=`/`-=` 与前后缀 `++`/`--`，并带 100000 次防死循环保护。
7. **内建函数调用被当成未知变量/输出 0**：`length("abc")` 此前输出 `0abc`，`toupper`/`substr`/`index`/`int`/`split` 等均失效；现实现 `length()`/`length(str)`/`length(expr)`、`toupper`、`tolower`、`substr(s,m[,n])`、`index(s,t)`、`int(x)`（未实现的 `split` 仍返回 0）。
8. **幂运算 `^` 缺失且优先级错误**：`2^3` 此前在 `2` 处截断输出 `2`；新增右结合 `^`，并修正一元负号优先级使 `-2^2 = -4`、`(-2)^2 = 4`。
9. **`printf` 多余参数重复套用格式并破坏后续解析**：`awk 'BEGIN{printf "%d %d\n", 1, 2, 3}'` 此前会按 shell printf 语义再次套用格式输出 `3 0`；现按格式转换数截断多余参数只输出一行；同时数值字面量消费小数部分使 `print int(3.9), int(-3.9)` 正确解析为 `3 -3`。

### find、test、ps（5 项）
10. **`find -quit` 未实现**：此前报 `find: unknown predicate '-quit'` rc2；现注册 `-quit` 动作并在执行后立即终止整棵遍历（`find dir -print -quit` 打印首项、`find dir -type f -quit` 静默 rc0、`find dir -name f -print -quit` 打印首个匹配），同步更新 usage 与既有断言。
11. **`test -t FD` 未实现**：此前 `test -t 1` 报 `test: -t: unary operator expected` rc2；现将 `-t` 纳入一元运算符，按输出 sink 的 tty 状态判断 fd 1（非 tty 测试环境返回 1，单参数 `test -t` 仍按非空串返回 0，非法/负数 fd 返回 1）。
12. **`ps -p PID` 被忽略**：帮助宣称 `-p PID select processes by PID`，但此前始终输出全部进程；现支持 `-p N`、`-pN`、`-p 1,2` 与重复 `-p` 过滤，无匹配只输出表头并返回 rc1。
13. **`ps` 非法选项静默成功**：`ps --bad`/`ps -x`/`ps -p` 此前全部忽略并 rc0；现识别短/长选项并报 `ps: unrecognized option '--bad'`、`ps: invalid option -- 'x'`、`ps: option requires an argument -- 'p'` 附 usage 并 rc2，同时支持 `ps --help`。
14. **`ps -f` 格式未生效**：此前 `-f` 仍输出默认表格；现输出 `USER PID PPID STATE NAME` 全格式表头与行（-ef/-eA 等短选项簇可组合解析）。

## 按开发手册新增功能（1 项）

- `return [n]` 内建（`apps/src/shell/cmds.rs` 新增 `cmd_return` 并注册 `("return", cmd_return)`；`apps/src/shell/help.rs` 新增 `return` 主题；`apps/src/shell/mod.rs` 的 `Shell` 新增 `source_depth` 与 `return_req` 字段）：
  - 仅允许在 `source`/`.` 执行的脚本内使用；顶层 `return` 报 `return: can only \`return' from a function or sourced script` 并 rc2，不终止外层 shell。
  - `return` 无参沿用上一条命令状态 `$?`；`return N` 返回 `N mod 256`（含负数与 `--` 分隔符）；非数字参数报 `return: <arg>: numeric argument required` 并终止脚本 rc2；多余参数报 `return: too many arguments` 并 rc1。
  - 在脚本任意位置（包括同一行的 `;` 之后）触发后立刻停止后续行/语句，状态回传给 `source` 调用点；嵌套 `source` 的 `return` 只退出内层，外层继续执行。
  - `which return`/`type return` 识别为 shell builtin，`help return` 输出 `Usage: return [n]`。

## 测试与差分

- 主机 GNU 差分（probe 重建 exit=0）：以 `/home/user/.novus-tools/novus-probe` 对 GNU awk 5.1.0、findutils 4.8.0、coreutils 8.32、bash 5.1.16 差分验证 `printf`/取反规则/`~`/拼接/`if`/`for`/`while`/内建函数/`^`/`-quit`/`test -t`/`return` 语义；`ps` 因 nsh 进程表与宿主不同，按 nsh 自身进程 1/2 与错误诊断断言。
- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_688_awk_find_test_ps_return` / `n688.*` 73 条断言，更新 2 条 `find` usage 断言；checks 14065→14138，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/awk.rs` | 1490 | `4f8d3d312bc6f98accfd538b7326b873` |
| `apps/src/shell/cmds.rs` | 17983 | `88096524ba12a7aabcbc83cb4f712ce8` |
| `apps/src/shell/help.rs` | 95 | `9715c367cd549f0c1461b61433e71f26` |
| `apps/src/shell/mod.rs` | 2224 | `db7e5d0daeaf774e79226f0ae2e6f17a` |
| `apps/src/shell/search.rs` | 3313 | `236105451934e5de114cdb70c6bf3099` |
| `scripts/shell-exec-selftest.rs` | 25381 | `b61e0cc976cd2bc81add960986bf5d3e` |
