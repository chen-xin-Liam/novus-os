# 第 637 批：`numfmt` 补全 `--format`、长选项唯一前缀缩写、`--debug` 诊断 + GNU help 原文

日期：2026-12-27

## 上游同步

开工执行 `git fetch upstream main`，`upstream/main` 从第 636 批的 `5bff4cb` 前进到 `d33c7c4b751211791eb683083cd45905fac0f218`（`git rev-list --left-right --count upstream/main...HEAD` 为 `2 200`）。2 个新提交：

- `0921bb2 feat(ui): KDE Plasma inspired Alt+Space launcher shortcut`（新增 `graphics/nd_shortcut.h`、`scripts/launcher-shortcut-selftest.c/.sh`，改 `wm/novus-wm/nwm.c`、`graphics/nd.h`、`nd_demo.c`，并在 `scripts/ci_host.py` 注册新测试）
- `d33c7c4 Merge pull request #79`

`git merge --no-ff upstream/main` 仅一处冲突：`scripts/ci_host.py`（我方含 `shell-scan-selftest.sh`/`shell-exec-selftest.sh` 两个条目及注释，上游新增 `launcher-shortcut-selftest.sh`）——两条目都保留解决，merge 提交 `ee86c08`（`merge upstream/main into fix/nightly-bugfixes (batch 637 sync)`）。

## 本批方向

第 636 批 `numfmt` 差分收尾时在文档里明确记了三处 GNU 缺口：① `--format` 未实现；② 不支持长选项唯一前缀缩写；③ 无 `--debug`。本轮把这三处从“已知边界”变成实现，并把 `--help` 换成 GNU 原文；顺带在 637 差分扫描中把探针矩阵扫出来的 4 类既有真实差异一并修掉。

被否决候选：`nproc/uptime/chmod/mkfifo`（需新增内核 syscall）；`ptx`（复杂度高、非本轮重点）。

## 修改内容

### 1. `apps/src/shell/numfmt.rs`（1149 → 1695 行，MD5 `8c758102c95e22190395e67b34c0edaa`）

以 GNU coreutils 8.32 `src/numfmt.c` 为参考逐项实现（全部经 `/usr/bin/numfmt` 在 `LC_ALL=C` 下逐字节差分确认）：

1. **`--format=%[0]['][-][N][.][N]f` 完整实现**（`parse_format`）：
   - 定位第一条非 `%%` 的 `%`；`%%` 在 prefix 里按 GNU 的 `prefix_len` 计数原样拷贝（`a%%b%5f` → `a%%   12`）；无 `%` 报 `format '<f>' has no % directive`。
   - 依次解析空格、`'`（置 grouping）、`0`（零填充标志）、宽度（strtol，含负号左对齐、溢出报 `invalid format '<f>' (width overflow)`）、`.` 精度（负数/空白/`+`/溢出报 `invalid precision in format '<f>'`，`%.f` 合法为 0）、指令必须以 `f` 结尾（否则 `invalid format '<f>', directive must be %[0]['][-][N][.][N]f`）、后缀里出现第二个 `%` 指令报 `format '<f>' has too many % directives`、`%` 后直接结束报 `format '<f>' ends in %`。
   - 宽度语义：显式宽度覆盖 `--padding`（无论先后）；`%05f` 的零填充只作用于数字部分（符号在宽度内、单位字母与 `--suffix` 在宽度外再被空格 padding）；`%-Nf` 负宽左对齐。**padding 对齐是粘性的**（GNU 的 `padding_alignment` 只会变成 LEFT）：`--padding=-10 --padding=10 --format=%5f 1234` → `1234 `，与 GNU 一致。
   - 精度语义（`double_to_human` 的 `user_precision` 分支）：无缩放按 `10^-P` 用 `--round` 舍入后打印 P 位小数；有 `--to` 时舍入位数 `MIN(power*3, P)`、舍入后进位（`999.999` `%.2f --to=si` → `1.00K`）、再按 P 位补零（`%.10f --to=si 1234567` → `1.2345670000M`）。
   - prefix/suffix 包裹：只在转换成功时打印；非法数字原样回写、不带前后缀。
   - `--grouping` 与 `--format` 同时给报 `--grouping cannot be combined with --format`（优先级在 debug no-op 提示之前，与 GNU 相同）。
   - 零填充/空格 padding/符号/尾随单位统一收敛到新函数 `emit_number` 与 `emit_scaled_digits`。
2. **长选项唯一前缀缩写**（`long_lookup` + `LONG_OPTS` 表，顺序与 GNU `longopts` 一致含隐藏的 `-debug`）：精确匹配优先，唯一前缀命中生效（`--grou/--form=.../--padd=.../--del=: --fie=2/--hea/--ro=...` 等）；多前缀命中报 `option '<argv元素>' is ambiguous; possibilities: '--x' '--y'` + `Try` 行（候选按 GNU 表序，只列匹配项）；0 命中 `unrecognized option '<argv元素>'`；无参选项带 `=值` 报 `option '--<规范名>' doesn't allow an argument`（`--help=x/--version=x/--grouping=1` 均 rc=1 且不打印正文）；有参选项缺参 `option '--<规范名>' requires an argument`。`--header` 保持可选参数（只认 `=N`），`--header 2` 里的 `2` 是操作数。
3. **`--debug` 诊断**（全部 `numfmt: ` 前缀、无 `Try` 行、不单独改 rc）：`no conversion option specified`（无非转换选项时，早于 format 解析）、`--format padding overriding --padding`（`parse_format` 内覆盖前）、`grouping has no effect in this locale`（C locale 恒空）、`--header ignored with command-line input`（有操作数时）、`failed to convert some of the input numbers`（结束时且有任意转换失败，含 warn/fail/ignore）。`--debug` 也可缩写为 `--deb`；`---debug`（GNU 隐藏 dev-debug）在歧义列表里照 GNU 列出，本实现按 `--debug` 静默别名处理（不输出 devmsg，见已知边界）。
4. **`NUMFMT_HELP` 换 GNU 8.32 原文**（argv0=`numfmt`、`LC_ALL=C`，4508 字节）：补 `Mandatory arguments to long options...` 段、`--debug/--format` 条目、`UNIT options`/`FIELDS`/`FORMAT` 三段说明、`Exit status` 段与示例 8 条、四行 GNU 链接。
5. **空格分字段模式按 GNU `next_field/process_line` 重写**（差分扫描新发现的既有 bug）：每字段文本含前导空白；非末字段后固定输出一个空格并只吞掉一个分隔字节（多余空白归下一字段）；`auto_padding` 宽度取整段字段文本（含前导空白，`field>1` 或有前导空白时）；分隔符为 `' '`、`'\t'`、`'\n'`（GNU `field_sep`，故 `-z` 记录里的换行也能分字段）。修复 `printf '1 2' | numfmt --format=%.1f --field=2` 从 `12.0` 变为 GNU 的 `1 2.0`。
6. **非法字段原样回写**：转换失败时回写整段原始字段文本（含前导空白）而不是按 auto 宽度补空格——修 `printf '   \n' | numfmt --to=si --invalid=warn` 等 3 项。
7. **`invalid number` 分类修正**：开头就没有数字的 token（`x1`、`K1`、`K`、空串）报 `invalid number: 'x1'`，不再误报 `invalid suffix in input`（GNU `simple_strtod_int` 的 `!found_digit` 分支）。
8. **`multiple field specifications`**：重复 `--field` 报错 rc=1（此前后者覆盖前者）。
9. **GNU 尺寸守卫**（`size_guard`/`report_size_err`/`write_g`）：未缩放输出且 `指数 + 精度 > 18`（LDBL_DIG）报 `value/precision too large to be printed: '<%Lg>/<P>' (consider using --to)` 或 `value too large to be printed: '<%Lg>' (consider using --to)`；指数 > 26 报 `value too large to be printed: '<%Lg>' (cannot handle values > 999Y)`；输入整数/小数各自超过 27 位有效数字报 `value too large to be converted`。三种都走对应 `--invalid` 模式（abort rc=2 立即退出、fail rc=2 回写原文、warn 报错回写 rc=0、ignore 静默回写 rc=0，debug 汇总行一致）。
10. **`quote()` 转义对齐**：新增 `quote_to` 按 GNU C locale 的 quotearg 规则把 `'`、`\`、`\a\b\f\n\r\t\v` 转义、其余不可打印/高位字节转 3 位八进制（`\342\210\222`），全部诊断（`invalid number/suffix/field value/invalid argument/format ...` 等）统一使用。
11. **stdin 末段处理**：最后一条不带分隔符的记录若 abort 转换失败直接返回（不再漏打 `--debug` 汇总行）。

### 2. `scripts/shell-exec-selftest.rs`（16048 → 16298 行，MD5 `a12d6d1fd34fcea874bda30555e716de`）

新增 `test_shell_posix_637_numfmt_format`，**79 项** `numfmt637.*` 用例（全部先在探针与 `/usr/bin/numfmt`（`LC_ALL=C`）逐字节比对一致后落为期望）：

- `--format` 正确路径 30 项：宽度/左对齐/零填充/空格/分组标志/精度 0·2·7·10 位、`%8.1f`/`%08.1f`/`%5.2f --suffix`/`%-8.2f`、`%%` 前缀与后缀、负值舍入、`--round=nearest/down`、`--from=si --to=iec`、`--to-unit=K`、stdin 字段/分隔符/auto-padding 两例、非法数字 warn。
- `--format` 诊断 9 项：无指令、`%` 结尾、`%5` 结尾、非法指令、`%.+2f`、双指令、宽度溢出、`--grouping` 冲突、带 `'` 的格式串转义。
- `--format` 与 `--padding` 交互 4 项；长选项前缀/歧义/无参带值/缺参/未知/`--field` 重复 15 项；`--debug` 六种提示 6 项；本批行为修复 11 项（`invalid number` 两例、空格分隔保持与 auto 宽度、失败回写原文两例、`quote` 转义、精度/尺寸守卫 4 例、28 位溢出）；`--help` 首行/末行/字节数 3 项。

## 验证

- 上游同步：`upstream/main=d33c7c4b751211791eb683083cd45905fac0f218`，merge 提交 `ee86c08`，冲突仅 `scripts/ci_host.py` 注册表新增条目。
- nsh release 构建：`BUILD_RC=0`，仅既有 5 条 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`numfmt.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-637.log`）。
- GNU 差分（探针 `/home/user/.novus-tools/novus-probe`，参考侧 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - `diff637.py`（新特性矩阵）：**217 项中 215 项一致**；剩余 2 项为有意差异（`--version` 品牌串、`---debug` 不输出 devmsg）。
  - `sweep637.py`（既有选项回归矩阵 59 选项组 × 26 输入）：**1508 项 0 项不符**。
  - `diff637b.py`（边界/随机格式串/交互）：**304 项中 302 项一致**；剩余 2 项为既有边界（见下）。
- `bash scripts/shell-exec-selftest.sh`：**8862 → 8941 checks（+79），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- `bash drivers/reference/tests/run-all.sh`：**all driver tests passed**（含上游新增 `test_bus_irq`/`test_net_e1000`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS / 0 FAIL**（较 636 的 180 多出上游新增 `launcher-shortcut-selftest.sh`；`/home/user/.novus-tools/ch637.rc=0`，日志 `/home/user/.novus-tools/check-host-637.log`）。
- 本批无 UI 改动，未做 QEMU 截图。

## 已知边界

- **小数点后固定 6 位存储**：`Parsed.micro` 为 10^-6 定点，输入小数超过 6 位时第 7 位起与 GNU（long double）有差（如 `--format=%.7f 1.23456789` GNU `1.2345679`、本实现 `1.2345670`）；`--format` 精度超过 `PREC_CAP`（64）时按 64 处理。
- **27 位整数舍入边界**：GNU 用 80 位 long double，`999999999999999999999999999`（27 个 9）被舍入到 `1e27` 触发 999Y 上限；本实现按精确整数判指数 26，输出 `1000Y`。
- `---debug`（GNU 隐藏开发开关）只列入歧义候选、按 `--debug` 静默别名处理，不输出 GNU 的 devmsg 明细；`--debug` 的 `large input value ...: possible precision loss` 提示未实现（需逐位计数，属既有精度边界）。
- `--from` 的“数字与后缀间允许空白”（GNU `12 K`）在自定义 `-d` 分隔符下本实现仍不接受；`1.-2` 这类小数部分带符号的输入仍归为后缀错误而非 `invalid number`（均为既有差异）。
- 长选项/格式串缓冲上限：`--format` 整串 160 字节、前后缀各 64 字节，超出报 `format string too long`；操作数上限 64、字段区间 `MAX_RANGES`=16（GNU 动态内存无上限）。
- `--version` 输出 nsh 品牌串而非 GNU 版本串（有意差异，沿用既有约定）；`--help` 已与 GNU 8.32 原文逐字节一致（4508 字节）。
- 第 636 批遗留的 `nl -bpBRE` 简化正则边界本轮未动。