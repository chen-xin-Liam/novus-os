# 第 489 批：nsh `cut` 补齐 GNU 扩展并修复分隔参数被当成文件名

## 问题

第 488 批的 `cut` 只实现 POSIX 常用选项 `-b/-c/-f/-d/-s`，常见的 GNU 用法仍不可用：

- `cut --complement -d: -f2`、`cut --output-delimiter=X -d: -f1,3`、`cut -z -b1`
  以及 `--fields/--bytes/--characters/--delimiter/--only-delimited/--zero-terminated`
  长选项均会报非法选项；
- 更实际的缺陷出现在选项参数分离写法上：`cut -d : -f 2`、`cut -b 1,3` 会得到
  `cut: -d: no such file` / `cut: -b: no such file`。原因是解析循环消费下一个 argv
  作为参数时把 `i` 指向了参数下标，循环末尾的 `mask |= 1 << i` 标记的是参数而不是
  选项本身，导致 `-d`/`-b` 等选项文本被当作文件参数继续尝试打开。长选项分离参数同样受影响。

## 改法（`apps/src/shell/cut.rs`，+202/-31，698 行，21347 B）

- `CutOpts<'a>` 增加 `complement: bool`、`out_delim: Option<&'a [u8]>`、`term: u8`
  （默认 `\n`）。新增 `slot(n)`：普通模式返回命中的区间下标，`--complement` 时返回
  未被任何区间覆盖的位置（统一槽位 0）；`selected()` 基于 `slot().is_some()`。
- `parse_list` 只合并重叠区间（`r.start <= last.end`），不再把相邻区间合并，保留
  GNU `--output-delimiter` 的区间边界语义：`-b1,2` 输出 `aXb`，`-b1-2,2-3` 合并为
  连续区间输出 `abc`，`-b1-2,4-5` 输出 `abXde`；字段模式仍按输入字段顺序逐字段输出。
- 字节/字符模式：`CutLine` 记录上一位置是否选中及区间槽位；配置 `--output-delimiter`
  时只在选中区间切换处插入分隔串，`--complement` 产生的连续未覆盖段视为一个区间，
  遇到被排除的位置断开后才再次插入（`-b1,3 --complement --output-delimiter=X` →
  `bXde`，`-b1,2 --complement --output-delimiter=X` → `cde`）。
- 字段模式：`write_field_sep` 在选中字段之间输出 `--output-delimiter` 指定的字符串，
  未指定时保持输出输入分隔符 `-d`；尾分隔符空字段仍可被选中并参与补充分隔处理。
- `-z/--zero-terminated`：内存管道 `cut_mem` 与文件描述符 `cut_fd` 的扫行终止字节改为
  `\0`，`finish` 也以 `\0` 结束每行；无终止符的最后一段仍补一个 `\0`，空输入不产生输出。
- 新增长选项：`--fields`、`--bytes`、`--characters`、`--delimiter`、
  `--output-delimiter`（均支持 `=值` 与分离参数两种写法），`--complement`、`--only-delimited`、`--zero-terminated`；`-n` 作为 GNU 过时选项接受并忽略。
  未知长选项与缺参数返回 rc=2 并打印更新后的 usage；长选项与短选项重复指定 LIST 仍报
  `only one type of list may be specified`（rc=1），长选项多字符 delimiter 同样报错。
- 修复选项参数掩码：循环开始保存 `opt_i = i`，消费分离参数后同时标记选项与参数下标；
  短选项与长选项都修正，`cut -d : -f 2`、`cut --fields 2 --delimiter :` 不再把选项当文件。
- usage 更新为
  `usage: cut -b LIST | -c LIST | -f LIST [-d DELIM] [-s] [--complement] [--output-delimiter=STRING] [-z] [file...]`，
  同步更新第 488 批两个 usage 断言。

## 用例（`scripts/shell-exec-selftest.rs`，+59/-3，5444 行，289476 B）

新增 `test_shell_posix_489` 共 32 组：字段/字节/字符 `--complement`、空补集字段、
`--complement --only-delimited`、补集区间与 `--output-delimiter`、字段自定义/分离输出
分隔符、字节/字符区间输出分隔符（相邻、重叠合并、多区间、逆序）、`-z` 字节/字段/抑制
无分隔符行/无终止符末段/文件输入、`--zero-terminated`、长选项 `=` 与分离参数写法、
`-n` 兼容、短选项分离参数（`-d : -f 2`、`-b 1,3` 回归）、未知长选项、缺参数、重复 LIST、
长选项多字符 delimiter。

## 证据

- 反向对照（保留新测试，将 `apps/src/shell/cut.rs` 回退到第 488 版）：
  `[SHELL-EXEC-TEST] 2290 checks, 34 failures`（`/tmp/sel489_before.out`）：32 个新用例全部
  失败（长选项被报 `invalid option -- '-'`，`--output-delimiter`/`--fields` 分离写法被当文件，
  `-z`/补集输出不符）；另有 2 个旧第 488 批断言因测试已更新为含新选项的 usage 而旧程序仍输出旧
  usage 失败。
- 修后：`[SHELL-EXEC-TEST] 2290 checks, 0 failures`（`/tmp/sel489.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan489.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`（`/tmp/nsh489_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，
  **180 PASS / 0 FAIL**（`/tmp/checkhost489.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 48`，上游 main
  无新提交（`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- `--output-delimiter=` 空串在本实现中按无分隔输出（GNU coreutils 8.32 将其当作 NUL 字符，
  属于未文档化边界行为）；`cut -c` 仍按字节处理（与 GNU 8.32 当前环境一致）。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，无 EFI md5；
  提交无 GPG 签名。
- 待办清单 1)、2)、3)、5)、6) 本批未动。
