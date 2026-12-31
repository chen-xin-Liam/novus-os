# 第 616 批：新增 `expr` 表达式求值命令并补齐 sed 正则捕获接口

日期：2026-12-24

## 动机

POSIX 脚本里常用 `expr` 做整数算术、比较、字符串长度/截取/查找和 BRE 匹配
（如 `expr "$name" : '\(.*\)\.'`、`expr $n + 1`），此前 shell 没有该命令，
运行会得到 `command not found`。本批新增内置 `expr`，并复用 `sed` 的 BRE 引擎
补齐“从 0 锚定匹配并取捕获组”的接口。

## 修改

`apps/src/shell/cmds.rs`（13159 行，MD5 `5cd15b092992ca11d3eec48b0aa985f6`，
+352/-1）：

1. **值模型与递归下降解析**
   - 新增 `EVal`（固定 512 字节栈值）、`eval_int`（可选 `+/-` 十进制并检查 i64
     溢出）、`eval_truthy`（空串或整数 0 为假，其他非空为真）。
   - `ExprParser` 按 POSIX 优先级解析：`\|` 逻辑或、`&` 逻辑与、比较
     `< <= = == != >= >`、`+ -`、`* / %`、`:` / `match`，括号 `\( ... \)`
     改变结合顺序；两侧均为整数时比较按数值，否则按字节字典序。
   - 除零输出 `expr: division by zero` rc=2；整数溢出 / 非整数算术输出
     `expr: integer overflow` / `expr: non-integer argument` rc=2；缺失操作数、
     多余参数（`syntax error: unexpected argument '<arg>'`）、运算符后缺参
     （`syntax error: missing argument after '<op>'`）、缺 `)`（`syntax error:
     expecting ')'`）、非法 BRE（`expr: invalid regular expression`）均 rc=2。
2. **字符串与匹配函数**
   - `length S`、`index S T`（1 起始，未找到输出 0 rc=1）、`substr S P L`
     （1 起始；越界/位置或长度小于 1 输出空串 rc=1）、`match S RE`。
   - `S : RE` 与 `match S RE` 使用 BRE 从开头锚定匹配：无捕获组时匹配成功输出
     匹配长度（如 `expr abc : a` → `1`），有捕获组时输出第 1 组内容；带捕获组
     但未匹配/组未参与时输出空串 rc=1，无捕获组未匹配输出 `0` rc=1，与 GNU
     `expr` 行为一致。
3. **输出与状态**
   - 结果原样输出（保留 `00`、`+2` 等字面形式）并换行；整体值为假时 rc=1，
     为真时 rc=0，语法/算术错误 rc=2。
   - 支持 `--` 结束选项（`expr -- -1` → `-1`）与 `--help`；已在 `BUILTINS`
     注册 `("expr", cmd_expr)`。

`apps/src/shell/sed.rs`（5254 行，MD5 `03014e0608ac3dcab342277f52ffbac3`，+18）：

- 新增 `re_has_groups(prog)` 与 `re_capture_at(prog, line)`：后者从偏移 0 锚定
  匹配，有捕获组返回第 1 组区间（未参与返回空区间），无捕获组返回整体匹配区间，
  无匹配返回 `None`。

`scripts/shell-exec-selftest.rs`（12781 行，MD5 `c5272f366f7aae2d942cc409e83ed951`，
+55）：

- 新增 `test_shell_posix_616_expr`（38 项）：算术/优先级/括号/负数/`--`、除零与
  取模零、非整数、缺失/多余参数与缺右括号、数值与字符串比较、`|`/`&`、BRE 匹配
  长度/捕获组/match/带组未命中/无组未命中/组未参与/非法正则、length/substr/
  index 及越界、0/00/+2/非空字符串真假状态、`--help`。

## 验证

- 上游同步：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 177`，
  上游 `main` 无新提交（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。
- nsh 构建：`BUILD_RC=0`（仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-616.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7218 → 7256 checks（+38），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-616.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch616.rc=0`，日志 `/home/user/.novus-tools/check-host-616.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `expr 1 + 2 \* 3` → `7`；`expr \( 1 + 2 \) \* 3` → `9`；
    `expr 10 % 3` → `1`；`expr -5 + 2` → `-3`；`expr 0 \| 5` → `5`。
  - `expr abc : a` → `1`；`expr abc : "a\(b\)"` → `b`；
    `expr abc : "b\(c\)"; echo rc=$?` → 空行 + `rc=1`；
    `expr length abcde` → `5`；`expr substr abcde 2 3` → `bcd`；
    `expr index abcde cd` → `3`；`expr index abcde z; echo rc=$?` → `0` + `rc=1`。
  - 错误：`expr 1 / 0` 输出 `expr: division by zero` rc=2；
    `expr 1 + a` 输出 `expr: non-integer argument` rc=2；
    `expr 1 2` 输出 `expr: syntax error: unexpected argument '2'` rc=2。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `length`/`index`/`substr` 的位置与长度参数按 `parse_primary` 读取，不展开为
  完整子表达式（通常脚本直接传字面量/变量展开结果）；`EVal` 上限 512 字节，
  超长操作数会被截断。
- 仅支持 BRE（`\(...\)` 捕获组），不支持 ERE；不提供 `expr --version`。
- `re_capture_at` 使用调用方的栈上 `ReProg`，不做跨调用缓存。
