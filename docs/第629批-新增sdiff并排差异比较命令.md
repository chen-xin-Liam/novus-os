# 第 629 批：新增 `sdiff` 并排差异比较命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 191`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（HEAD 前序为 `5b1c861a9c42cb2c33e467eae4b72613af8f426f`）。

## 新增内容

1. **`apps/src/shell/diff.rs`**（3077 → 4025 行，+953 行，MD5 `7a87fab1f3842b56705c37b0ef7a40a8`）——复用 diff 引擎的 GNU sdiff 并排差异比较
   - **共享引擎**：不新建模块，在现有 `diff` 命令上扩展 `Mode::SideBySide`；sdiff 与 `diff` 共用静态 `STORE`、`compute_diff`、`load_side`、`compare_pair`、目录扫描与 `-a/-b/-B/-d/-E/-i/-W/-Z/--strip-trailing-cr` 等比较选项，未改动普通 diff 的既有输出与退出码契约。
   - **并排布局**：逐项复刻 GNU diffutils 3.8 `src/diff.c` / `src/side.c` 的列宽计算：`t = -t ? 1 : tabsize`，`tpg = t + 3`，`unaligned = (w >> 1) + (tpg >> 1) + (w & tpg & 1)`，`off = unaligned - unaligned % t`，`half = (off <= 3 || w <= off) ? 0 : min(off - 3, w - off)`，`col2 = half ? off : w`，分隔标记列宽 `(half + col2 - 1) / 2`；默认 `width=130`、`tabsize=8`。`print_half_line` 处理制表符、回车、退格（输出 `\x08`）、换页、UTF-8 字符显示宽度与超宽截断；`tab_from_to` 在非 `-t` 时按 tab 填充且仅在 `tabstop < out_bound` 时输出制表符。
   - **输出规则**：公共行两侧并排，变更行按左侧/右侧标 `|`、`<`、`>`，公共行中单侧补充行标 `(`、`)`；文件末尾缺换行时将左侧缺失分隔符写为 `/`、右侧缺失写为 `\`；右侧为空时不补多余 padding；`-B` 下空行变更按 GNU 侧栏显著性定义忽略并以线性配对公共区；`-l/--left-column` 只输出左列并用 `(` 标记；`-s/--suppress-common-lines` 隐藏公共行；`-t/--expand-tabs` 展开 tab。
   - **选项解析**：支持 `-a`、`-b`、`-B`、`-d`、`-E`、`-H`（接受无操作）、`-i`、`-Z`、`-W`（忽略全部空白）、`-w NUM/--width=NUM`、`--tabsize=NUM`、`-l/--left-column`、`-s/--suppress-common-lines`、`-t/--expand-tabs`、`--strip-trailing-cr`、`--diff-program=diff`、`--help`、`-v/--version`、`--`。长选项支持 GNU getopt_long 风格唯一前缀匹配，歧义时按 GNU longopts 声明顺序列出候选；支持短选项簇（如 `-it`、`-lt`、`-st`）、选项与操作数混排、操作数之后继续识别选项；数值接受可选前导 `+` 与前导零；`width/tabsize` 为 0、非十进制、负数或超过 `SDIFF_MAX_NUM = 1_000_000` 时按 `diff: invalid width 'X'` / `diff: invalid tabsize 'X'` 加 Try 提示返回 rc=2。
   - **命令语义与诊断**：缺操作数 `sdiff: missing operand after 'X'`、多余操作数 `sdiff: extra operand 'X'`、坏短选项/坏长选项/缺参数/带参无参长选项均带 `sdiff: Try 'sdiff --help' for more information.`，退出码 2；文件缺失与目录错误沿用 GNU sdiff 委托 diff 的 `diff:` 前缀诊断。`- -` 两边标准输入时只读一次 stdin，左右均复制同一份数据并原样并排输出 rc=0。目录比较复用 diff 目录扫描，转发选项后追加 `-y --`，目录头与 GNU 一致（如 `diff -t -y -- d1/a d2/a`）。版本输出 `sdiff (Novus OS nsh) 1.0`。
   - **明确未实现的选项**：`-I/--ignore-matching-lines` 报 `sdiff: option '-I' is not supported by nsh sdiff` rc=2；`-o/--output` 交互合并报 `sdiff: interactive merge (-o) is not supported by nsh sdiff` rc=2；`--diff-program` 仅接受 basename 为 `diff`，其他程序报 `sdiff: subsidiary program 'X' is not supported by nsh sdiff` rc=2。均不静默忽略。

2. **注册**
   - `apps/src/shell/cmds.rs`（13204 → 13205 行，+1 行，MD5 `ec4a551408aaa093186d22f19bb96ceb`）：改为导入 `cmd_diff, cmd_sdiff`，在 `BUILTINS` 注册 `("sdiff", cmd_sdiff)`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（14151 → 14324 行，+173 行，MD5 `8f792eea4f86bc2204d015082bdc2151`）：新增 86 项 `nsdiff.*`（84 项主用例 + 2 项双边 stdin `nsdiff.stdin_both` / `nsdiff.stdin_both_t20`），统一 `/tmp/t629` 隔离目录，覆盖默认输出、`-t`、自定义/极小宽度、长行截断、tabsize、长选项前缀与歧义、`-l/-s/-lt/-st`、相同/空文件、无末尾换行、空白行、tab、UTF-8、二进制、`-a`、`-i/-B/-b/-W/-Z/--strip-trailing-cr`、文件内 CR/退格/换页、目录头、缺失文件、操作数与选项错误、被拒选项、非法 width/tabsize、`+20`/`020`、`--`、help 与 version。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 191`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on；`diff.rs` 新增代码零 warning，日志 `/home/user/.novus-tools/nsh-release-629.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7933 → 8019 checks（+86），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch629.rc=0`，日志 `/home/user/.novus-tools/check-host-629.log`）。
- GNU 差分（宿主机 GNU diffutils 3.8 `/usr/bin/sdiff`，probe 重建后逐命令比较退出码与 stdout+stderr 合流输出）：
  - 首轮 82 例中 **79 例逐字节一致**，仅 3 例为上述有意不支持项（`-I`、`-o`、`--diff-program=cat`）；覆盖默认/`-t`/宽度/小宽度/长行截断/tabsize/前后缀长选项/`-l/-s/-lt/-st`/相同/空文件/无末尾换行/空白行/tab/UTF-8/二进制/`-a`/`-i/-B/-b/-W/-Z/--strip-trailing-cr`/文件内 CR/退格/换页/目录头/缺失/操作数与选项错误/歧义与缺参/非法 width/tabsize/`+20`/`020`/选项排列/`--`/help/version 等。
  - 追加 14 例边界差分：非法 UTF-8 字节、截断 UTF-8、组合字符（宽度 0）、宽字符超宽截断、控制字符（`\x01`/`\x7f`）、右侧文件内 CR、选项簇与 `-w=20` 等，**14/14 逐字节一致**。合计 96 例，93 例逐字节一致，3 例为明确未实现选项的诊断差异。
  - 另手工验证 `printf 'a\nb\n' | sdiff - f`、`sdiff f -`、`sdiff - -`（含 `-t -w 20 - -`）与 GNU 一致。
- selftest 新增 86 项期望均由 probe 与 GNU 逐例核对后写入。

## 已知边界

- `sdiff` 与 `diff` 共用 128 KiB 文件 / 4096 行 / 8192 hunk 的静态 `STORE`，超出按 diff 既有超限诊断报错 rc=2；无堆分配。
- `-I/--ignore-matching-lines`、`-o/--output` 交互合并、非 `diff` 的 `--diff-program` 未实现并明确报错拒绝；`-H` 被接受但无操作（GNU 兼容占位）。
- `width`/`tabsize` 上限为 1,000,000（安全上限，避免超长输出）；超出按 GNU 非法数值文案拒绝。
- 普通 `diff` 未新增 `-y`，以保留既有 `ndiff.bad_opt` 合约（`diff -y a b` 必须报 `diff: invalid option -- 'y'`）；并排能力由独立 `sdiff` 提供。
- 与项目其他命令一致，诊断与 stdout 共用单一 Sink，重定向时随 stdout 写入目标；无 UI 改动，未做 QEMU 截图。