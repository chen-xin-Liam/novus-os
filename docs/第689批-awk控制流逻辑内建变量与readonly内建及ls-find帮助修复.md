# 第 689 批：awk 控制流/逻辑/内建变量、ls/find 帮助修复与 readonly 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查

## 本轮范围

1. 修复 compact `awk` 子集中的循环控制流、do-while、三元运算、逻辑运算与真假值、幂运算、`printf %c` 数值字符转换及内建变量可见性。
2. 修复 `ls`/`find` 帮助已宣称但 `--help`/`--version` 未实现的问题。
3. 按 `templates/shell-command/README.md` 开发手册新增 `readonly` 内建，并在变量赋值、临时环境赋值、`export`、`unset`、`read` 路径执行只读保护。

## 修复缺陷（共 12 项行为族）

### awk（10 项）
1. **`break` 关键字未实现**：`for`/`while` 循环中 `break` 被当成普通表达式忽略，`BEGIN{for(i=1;i<=3;i++){if(i==2) break; print i}}` 仍输出 `1 2 3`；现 `exec_block` 识别 `break` 关键字设置 `State::flow=1` 并中断当前循环，嵌套循环只中断内层。
2. **`continue` 关键字未实现**：`continue` 同样被忽略；现设置 `flow=2`，`while`/`do-while` 回到条件判断，`for` 仍执行 step 表达式后再判断条件（符合 awk/C 语义）。
3. **`do { ... } while(cond)` 循环未实现**：此前只执行 body 首语句且忽略条件，`BEGIN{i=0; do {i++;} while(i<3); print i}` 输出 `0`；现解析 `do` 语句/块与尾部 `while(...)`，先执行一次 body 再求值条件，并支持 `break`/`continue`/`next` 与 100000 次防死循环保护。
4. **三元运算符 `?:` 未实现**：`(1>2)?"a":"b"` 此前输出 `0`；现新增最低优先级条件表达式，支持嵌套右结合 `0?1:2?3:4`。
5. **逻辑运算符 `&&`/`||` 未实现**：`(0 || 1)` 此前输出 `0`；现新增 `&&`/`||` 优先级层与真假值归一化，支持与比较/拼接/函数参数组合。
6. **字符串真假值与 `!` 语义错误**：此前条件与 `!` 均按 `to_num` 判断，非数字字符串 `"a"` 被当作假、`!"a"` 输出 1；现新增 `truthy()`，空串为假、非空串为真（`"0"` 也按 awk 字符串为真），数值按非零为真，统一用于 `if`、`for`、`while`、`do`、`?:`、`&&`、`||` 与 `!`。
7. **`**` 幂运算符未支持**：`2**3` 此前被拆成乘法与非法一元运算输出 `03`；现与 `^` 同样右结合并支持 `2**3**2`、`2^3**2`、`-2**2`。
8. **awk `printf %c` 数值语义错误**：此前复用 shell `printf_format` 将数值 65 当字符串 `"65"` 取首字符输出 `6`，`printf "%c%c\n",65,66` 输出 `66`；现为 awk printf 增加 `%c` 数值参数预处理，数值按字符码转单字节输出 `AB`，字符串参数仍取首字符，宽度/对齐标志保持有效。
9. **`FS` 内建变量不可见且 `-v FS` 被覆盖**：`awk -F: 'BEGIN{print FS}'` 此前输出 `0`，`-v FS=,` 的分隔符也不生效；现 `get_var("FS")` 返回当前分隔字节，`-F` 解析时立即写入 `State::fs` 而不再在选项解析后覆盖 `-v FS`，BEGIN 中读取 FS 与字段切分一致。
10. **`RS`/`SUBSEP`/`OFMT`/`CONVFMT` 默认内建值缺失**：此前读取均落到未定义变量输出 `0`；现 `RS` 默认换行、`SUBSEP` 默认 `\x1c`、`OFMT`/`CONVFMT` 默认 `%.6g`，用户显式赋值后优先返回用户值。

### ls、find（2 项）
11. **`ls --help`/`--version` 被当作未知选项**：帮助主题已宣称但实现报 `ls: unrecognized option '--help'`；现 `--help` 输出用法说明 rc0、`--version` 输出 `ls (Novus OS nsh) 1.0`，`--` 之后的 `--help` 仍按文件名处理。
12. **`find --help`/`--version` 被当作未知谓词**：此前报 `find: unknown predicate '--help'` rc2；现识别 `--help`（输出 usage 与常用谓词摘要 rc0）与 `--version`（输出 `find (Novus OS nsh) 1.0`），`--` 后不再解释为选项。

## 按开发手册新增功能（1 项）

- `readonly [-p] [NAME[=VALUE]]...` 内建（`apps/src/shell/cmds.rs` 新增 `cmd_readonly` 与 `READONLY_USAGE`，`BUILTINS` 注册 `("readonly", cmd_readonly)`；`apps/src/shell/mod.rs` 的 `Var` 新增 `readonly` 属性及 `is_var_readonly`/`mark_var_readonly` 方法；`apps/src/shell/help.rs` 新增 `readonly` 主题）：
  - `readonly NAME=VALUE` 赋值并标记只读，`readonly NAME` 创建并标记为空只读变量；重复标记无赋值幂等 rc0，对已只读变量再次赋值报 `readonly: NAME: readonly variable` rc1。
  - 保护路径：裸赋值与命令前缀临时赋值 `NAME=...` 报 `nsh: NAME: readonly variable` rc1 且保持原值；`export NAME=...` 报 `export: NAME: readonly variable` rc1，`export NAME` 仅设置导出属性仍允许；`unset NAME` 报 `unset: NAME: cannot unset: readonly variable` rc1；`read NAME` 报 `nsh: NAME: readonly variable` rc1；`del_var` 内部也拒绝删除只读变量。
  - `readonly -p` 按 `declare -r NAME="value"` 输出只读变量并按 export 规则转义特殊字符；非法标识符报 `not a valid identifier` rc1，非法选项报 `invalid option` 并输出 usage rc2，支持 `--`、`--help`、`--version`。
  - `which readonly`/`type readonly` 识别为 shell builtin，`help readonly` 输出 `Usage: readonly [-p] [NAME[=VALUE]]...`。

## 测试与差分

- 主机 GNU 差分（probe 重建 exit=0）：以 `/home/user/.novus-tools/novus-probe` 对 GNU awk 5.1.0、coreutils 8.32、findutils 4.8.0、bash 5.1.16 差分验证 `break`/`continue`/`do-while`/`?:`/`&&`/`||`/字符串真假值/`**`/`%c`/`FS`/`-v FS`/`RS`/`OFMT` 与 `readonly` 赋值、导出、删除、读取、`-p` 输出行为；`ls --version` 与 `find --version` 按 nsh 自身版本文案断言。
- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_689_awk_flow_readonly_help` / `n689.*` 48 条断言，更新 2 条 `r670.awk.help` MD5/字节数断言（456→529 字节，MD5 7aba3640f3cae5a5d9536591a56c7dba）；checks 14138→14186，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/awk.rs` | 1621 | `5ab80184407e2225bc54a14038d65f54` |
| `apps/src/shell/cmds.rs` | 18130 | `a8d7d70b0d24ac7205d1bbb54f5fa4b9` |
| `apps/src/shell/help.rs` | 96 | `1a98f693342d41a20fee6bec40a0a524` |
| `apps/src/shell/mod.rs` | 2251 | `1f117106c6d4b0e5e560773d74f7ef25` |
| `apps/src/shell/search.rs` | 3322 | `22eae8acd700c0383a1e47fac41afedb` |
| `scripts/shell-exec-selftest.rs` | 25446 | `32fb89eca2ea1c87b9b304bac3a7b1a5` |
