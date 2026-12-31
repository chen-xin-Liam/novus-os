# 第 622 批：`fmt` 改为 GNU 最优换行算法并补齐 `-c/-t/-g` 等行为

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 184`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 184`）。

## 修复内容

修复了 `apps/src/shell/fmt.rs` 与 GNU `fmt` 的真实行为差异：旧实现只做简单贪心折行，既没有 GNU 以 `goal_width`（默认宽度 93%，`width*187/200`）为中心的最优断行代价模型，也缺少 `-c/--crown-margin`、`-t/--tagged-paragraph`，并且 `-g/--goal` 只校验不生效。例如同一输入 `one two three four five six seven eight nine ten`、`fmt -w 10`，GNU 输出 `one two / three / four five / six seven / eight / nine ten`，旧 nsh 输出 `one two / three four / five six / seven / eight nine / ten`。

1. **`apps/src/shell/fmt.rs`**（982 行，MD5 `3067d355d4b08ad07ccfc8af457d737b`）——移植 GNU coreutils `fmt.c` 的无堆实现
   - **最优换行 DP**：从后向前计算每个起始词的最小代价，使用 GNU 全部成本常量（`LINE_COST=4900`、`SHORT_COST=(n*10)^2`、`RAGGED_COST=SHORT_COST/2`、`WIDOW_COST=200^2/(len+2)`、`ORPHAN_COST=150^2/(len+2)`、`SENTENCE_BONUS=2500`、`NOBREAK_COST=360000`、`PAREN_BONUS=1600`、`PUNCT_BONUS=1600`）与 `line_cost`/`base_cost` 规则；保留 GNU 的 `while (len < max_width)` 边界语义（行宽恰好等于 `max_width` 的断点不参与候选）。
   - **`goal_width` 与 `-g/--goal`**：未指定 `-g` 时 `goal = max_width * (2*(100-7)+1)/200`（默认宽度 75 → 70，宽度 10 → 9）；指定 `-g G` 且未显式给 `-w` 时 `max_width = G + 10`，同时给 `-w` 时受 `width` 约束；`-w` 上限 2500（GNU `MAXCHARS/2`）。
   - **补齐选项**：新增 `-c/--crown-margin`（保留首两行缩进）、`-t/--tagged-paragraph`（首行缩进与后续不同）；`-g/--goal` 支持 attached/separate 参数；`-s/--split-only`、`-u/--uniform-spacing`、`-p/--prefix`、`-WIDTH`、`--`、`--help`、`--version` 保持并修正。
   - **词法/标点与句子判定**：按 GNU 解析括号开头（`([\'`"`）、结尾标点（ASCII punct）、去尾部闭合符号（`)]'"`）后的句末标点（`.?!`）；按行尾空格数/换行/EOF/`-u` 判定 `final` 并决定句后双空格与句子奖励/不断句惩罚、孤词/寡行惩罚、括号奖励。
   - **前缀与缩进**：`-p` 参数先去掉前导空格记 `prefix_lead_space`，保留含尾随空格的 `prefix_full_length`（用于前缀匹配与段落判定），再裁掉尾随空格得输出用 `prefix`；不匹配前缀的行原样透传并结束当前段落，空前缀行保留。
   - **Tab 感知**：输入空白中的 tab 使 `tabs=true`，输出缩进与词间空白按 GNU `put_space` 规则使用 tab 补齐到 8 列；`-c`/`-t`/默认段落续行缩进判定及 `set_other_indent` 与 GNU 一致。
   - **诊断对齐**：非法宽度/目标值输出 `fmt: invalid width: '<arg>'`，超上限 `fmt: invalid width: '<arg>': Numerical result out of range`（`-g` 超界也按 GNU 报 `invalid width`）；缺参数、未知选项、`Try 'fmt --help'...` 与 GNU 逐字一致。
   - **无堆边界**：静态 64 KiB 段落 arena + 2048 词元数据表 + 4 KiB 流式读缓冲；流式读文件/stdin，不再依赖逐行缓冲。超出段落/词表上限报 `paragraph too long`。

2. **回归用例**
   - `scripts/shell-exec-selftest.rs`（MD5 `8665773180ce023ec4895ec92e37f3a4`，13354 行）：更新 `fmt618.wrap10` 与 `fmt618.split_only` 为 GNU 期望；新增 `test_shell_posix_622_fmt_gnu` 共 `fmt622.*` 25 项，覆盖 `-c`/`-t`（含长选项）、`-g`（默认宽度与配合 `-w`）、句子/括号/寡妇词代价、前缀前后空格裁切与不匹配透传、tab 词间与缩进输出、多文件与 `-`/stdin 混用、`-u` 句后双空格、空行透传、无末尾换行、`-g`/`-w` 越界、非法目标、缺参数诊断。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 184`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`apps/src/shell/cmds.rs` 2 处、`apps/src/shell/parse.rs` 3 处；日志 `/home/user/.novus-tools/nsh-release-622.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7496 → 7521 checks（+25），0 failures**（日志 `/tmp/sel622.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（日志 `/tmp/scan622.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（日志 `/tmp/ref622.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch622.rc=0`，日志 `/home/user/.novus-tools/check-host-622.log`）。
- GNU 差分（宿主机 coreutils `fmt`，`LC_ALL=C`，probe 重建后逐命令执行，比较 rc 与 stdout 字节）：
  - 手工基础集 **48/48** 完全一致（含默认宽度、缩进、长词、`-s/-u/-p/-g/-c/-t`、句末标点、括号、tab、无尾换行、前缀前后空格等）；
  - 随机生成 358 组输入/选项（词表含标点/括号/引号/连字符，随机缩进/前缀/空行/tab、`-s/-u/-c/-t`、宽度 4–50、`-g` 0–width、`-p`）**358/358** rc 与 stdout 完全一致；
  - 诊断集 16 项（非法/越界宽度与目标值、缺 `-w/-g/-p/--width/--goal` 参数、未知长/短选项、负数/非数字）与 GNU 文本逐字一致；
  - 新增 25 项回归用例的期望均由 GNU fmt 实测输出生成，probe 对照 **25/25** 一致。
  - `--help` 为 nsh 品牌文案（新增 `-c/-t/-g` 说明）；`--version` 为 `fmt (Novus OS nsh) 1.0`。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- 无堆实现上限为单段落 64 KiB / 2048 词；超过时返回 `fmt: <name>: paragraph too long` rc=1（旧实现同样受 64 KiB 段落限制）。
- 不进行 GNU 的多字节/宽字符列宽处理（nsh 终端字符宽度在其他模块处理，本命令按字节列计数，与 `LC_ALL=C` 下 GNU 行为一致）。
- `-WIDTH` 缩写接受任意位置（旧 nsh 行为，GNU 仅接受首个选项）；错误文案更宽松的场景不视为回退。
- 诊断与标准输出共用 nsh 单一 Sink（与项目其他内建命令一致）。
