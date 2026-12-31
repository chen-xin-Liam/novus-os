# 第 487 批：nsh `wc -L` 最大显示行宽

## 问题

第 486 批补齐 `wc -m` 后，`wc` 仍不认 GNU 常用的 `-L`（最大显示宽度）：

```
$ wc -L file
wc: invalid option -- 'L'
usage: wc [-l] [-w] [-m] [-c] [file...]
```

rc=2。脚本常用 `wc -L` 找最长行，或检查文件里是否有超长行。

## 改法

- 新增 `apps/src/shell/wcwidth.rs`（295 行，21075 B），`width(cp)` 按 Unicode 15.0
  类别与 East Asian Width 计算显示列宽：控制/格式/组合/未分配码点 0 列，Wide/Fullwidth
  2 列，其余 1 列；U+00AD（软连字符）按 glibc 可打印宽度 1 处理。码点区间表共
  ZERO 871 段、WIDE 129 段，二分查找；无效 UTF-8 不进入该函数，按 0 列计。
  `apps/src/shell/mod.rs` 注册 `mod wcwidth;`。
- `apps/src/shell/cmds.rs`（+56 −13 行，285879 B）：
  - `WcSel` 增加 `max_line`，`parse_wc_flags` 接受 `L` 并置位，usage 改为
    `usage: wc [-l] [-w] [-m] [-L] [-c] [file...]`；默认无选项时行为不变。
  - `WcCount` 增加 `max_line`/`cur_line`：`wc_byte` 在解码 ASCII/合法 UTF-8 时累计列宽，
    制表符对齐到下一个 8 列制表位；`feed` 遇换行时结算 `max_line` 并清零 `cur_line`；
    `finish_line_width` 在 EOF 结算无末尾换行的最后一行。
  - `print_wc_line` 按 GNU 列序把 `-L` 放在行/词/字符/字节之后。
  - 多文件 `total` 改用 `merge_total`，其中 `max_line` 取各文件最大值（不是求和），
    与 GNU `wc -L f1 f2` 一致；文件、`-` 标准输入与管道均累计。

## 用例（`scripts/shell-exec-selftest.rs`，+29 −1 行，283066 B）

新增 `test_shell_posix_487` 共 12 组：

1. 无末尾换行 `abc` → `3`；
2. 多行 `ab\nabcd\nx\n` → `4`；
3. `a\tb\n` → `9`（1 列后跳到第 8 列）；
4. `12345678\tx\n` → `17`（第 8 列 tab 跳到 16 再 +1）；
5. `中文\n` → `4`（每字 2 列）；
6. `e` + U+0301 组合重音 → `1`（组合符 0 列）；
7. `a` + U+00AD + `b` → `3`（软连字符 1 列）；
8. `a\377b` 非法 UTF-8 → `2`（非法字节 0 列）；
9. `wc -Lc file` → 字节在前、行宽在后：`4 3`；
10. 多文件 `wc -L` 的 `total` 为最大值 4（非 5）；
11. `wc -L -` 标准输入带文件名 `-`；
12. `wc -Lq` rc=2、报 `invalid option -- 'q'`，usage 含 `[-L]`。

## 证据

- 反向对照（保留新测试，换回修前 `cmds.rs`）：`[SHELL-EXEC-TEST] 2235 checks, 13 failures`
  （12 组 `-L` 用例返回 `invalid option -- 'L'` + 第 486 批用例检查新 usage 文案），
  日志 `/tmp/sel487_before.out`。
- 修后：`[SHELL-EXEC-TEST] 2235 checks, 0 failures`（`/tmp/sel487.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan487.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`（`/tmp/nsh487_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，
  **180 PASS / 0 FAIL**（`/tmp/checkhost487.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 46`，上游 main
  无新提交（`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- 列宽表基于 Python `unicodedata` 15.0 生成，与 glibc 的 Unicode 版本若存在后续新增字符
  可能个别新码点归类不同；已覆盖 CJK、组合符、软连字符、控制符、未分配码点与非法字节。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，无 EFI md5。
- 待办清单 1)、2)、3)、5)、6) 本批未动；nsh 其它缺口（子 shell、`2>file`、`[[ ]]`、
  `read -t` 等）未动。
