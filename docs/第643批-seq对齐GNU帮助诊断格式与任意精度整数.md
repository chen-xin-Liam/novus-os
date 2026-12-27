# 第 643 批：`seq` 对齐 GNU coreutils 8.32（帮助、诊断、负零、NaN/Inf、十六进制与任意精度整数）

日期：2026-12-27

## 上游同步

开工时执行 `git fetch upstream main`（SSH 私钥 `/home/user/.ssh/id_ed25519_zcy`）：`upstream/main` 仍为 `ba89a01`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做 `seq` 的差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。旧实现与 GNU 的差异集中在：

- `seq --help` 缺少 GNU 帮助页脚（`GNU coreutils online help`、翻译报告地址、`Full documentation` 与 `info '(coreutils) seq invocation'`）；
- 数字解析不接受 `strtold` 允许的前导空白、`inf`/`infinity`、`nan(...)` 与十六进制浮点 `0x...`，`nan` 报错文案不是 GNU 的 `invalid 'not-a-number' argument: ...`；
- 负零被当成正零输出（`seq -0 0`、`seq -w -0.0 0.5 1`、`seq -f '%a' -0 0` 等都会丢负号）；
- `-f` 格式不识别 GNU 允许的 `'` 分组标志，`%LLg` 被误当合法而 GNU 报 `unknown %L directive`，`%g%` 报 `ends in %` 而 GNU 报 `has too many % directives`，格式/操作数诊断不做 GNU `quote()` C-locale 转义，且 `-w` 与非法格式同时出现时错误顺序与 GNU 相反（GNU 先校验格式再报冲突）；
- 全数字操作数缺少 GNU `seq_fast` 任意精度整数快速路径，超过 `i128` 的大整数（如 40~60 位、`u128::MAX` 附近）被误报 `invalid floating point argument`；
- 负号后仅 `.` 的操作数（`seq -.. 3`、`seq -. 3`）被当作选项簇报 `invalid option`，GNU 按负数操作数交给 `scan_arg` 报 `invalid floating point argument`；
- `inf` 在有限空范围（`seq inf 1`、`seq 1 -inf`、`seq inf -inf`、`seq 1 1 -inf`、`seq 1 inf -inf`）应输出空且 rc=0，旧实现误报非法参数。

## 修改内容

### 1. `apps/src/shell/seq.rs`（867→1257 行，MD5 `4adf09f7f58a65f0393e3e5ce9849e13`）

1. **GNU `--help` 原文**：`SEQ_HELP_USAGE` 替换为 GNU coreutils 8.32 在 `LC_ALL=C` 下的完整帮助（1528 字节，MD5 `b459e20d6273af989373e799b5504058`，与 `/usr/bin/seq --help` 逐字节一致）。
2. **操作数解析对齐 `scan_arg`/`xstrtold`**：
   - `Dec` 增加 `precision`、`prec_inf`、`neg_zero`、`inf` 字段；`parse_dec` 改为 `Result<Dec, NumErr>`，区分非法浮点与 NaN；
   - 接受前导 C-locale 空白（空格、`\t`、`\n`、`\r`、`\v`、`\f`），仍拒绝尾部空白；
   - 识别大小写不敏感的 `inf`/`infinity`（带符号）并设置 `inf`，识别 `nan`/`nan(...)`（payload 仅 ASCII 字母数字或 `_`，空 payload 合法）并返回 `NumErr::Nan`；
   - 识别 `0x`/`0X` 十六进制浮点：复用 `cmds::pf_float_parse` 的精确转换，拒绝尾随字节；按 GNU `scan_arg` 规则对十六进制 operand 置 width=0、precision 为 0（无 `.` 且无小写 `p`）或 INT_MAX（出现 `.` 或小写 `p`，默认改走 `%g`）；
   - 保留十进制原始缩放精度（最多 18 位小数）并把负零记录为 `neg_zero`；
   - `numeric_operand_start` 改为 `-` 后为数字或 `.`（不再要求 `.` 后还有数字），与 GNU 主循环的负数前置判断一致。
3. **GNU `quote()` 诊断**：复用 `cut::quote_to`（改为 `pub(super)`），用于 invalid floating point argument、`invalid 'not-a-number' argument`（`not-a-number` 与参数分别引用）、`invalid Zero increment value`、`extra operand` 及 `format ...` 各类错误；tab/换行/撇号/反斜杠按 C locale 转义。
4. **`-f` 格式解析重写为 GNU `long_double_format` 两阶段扫描**：
   - 前缀扫描直到首个真实 conversion，无转换报 `has no % directive`；后缀扫描再遇任何真实 conversion（含尾部裸 `%`）报 `has too many % directives`；
   - flag 集合补齐 `'`（C locale 下不分组，直接忽略）；长度修饰符只允许单个 `L`（`%LLg` 报 `unknown %L directive`）；
   - 宽度/精度/转换字符诊断顺序与 GNU 一致；`-w` 冲突检查移到格式校验之后，保持 GNU 先报格式错误。
5. **`seq_fast` 任意精度整数快速路径**：新增 `seq_fast_digits`（512 字节本地缓冲、左右留白处理进位、`cmp_digit_bytes`、`trim_leading_zeros`、`fast_step_value`），在无 `-w`/`-f`、分隔符为单字节、操作数全为 ASCII 数字（三操作数时步长 1..=200）时直接按十进制字符串递增输出，支持 40~60 位乃至 `u128/i128` 以上整数（最多 510 位，超过回退通用解析）与自定义单字节分隔符；前导零按 GNU 规则裁掉。
6. **Inf/NaN 与负零行为**：
   - `scan_arg` 失败统一走 `seq_scan_arg`；
   - Inf operands 用扩展比较 `dec_cmp` 判断 `(step<0 ? first<last : last<first)`，空范围直接 rc=0 无输出；非空无限范围以 `seq: number out of range` rc=1 防护（见已知边界）；
   - `format_fixed`/`write_padded`/`seq_render` 增加 `neg_zero` 参数，负零首项在默认、`-w`、`-f` 下均保留负号；`-w` 负零补零时把 `-` 留在最左；
   - 默认 `%g` 路径（`prec_inf`，十六进制含 `.`/小写 `p` 或其它 operand precision INT_MAX）经 `seq_render` 调 `seq_emit_float('g')`；十六进制 precision=0 的低精度显示用 `div_round_half_even` 对 scaled 值做 half-even 舍入，并让 extra-number 检查与 GNU 对齐。
7. **长选项表与错误顺序**：`opts` 数组按 GNU 表序改为 `equal-width, format, separator, help, version`；多余操作数、缺操作数、格式校验顺序按 GNU 调整。

### 2. `apps/src/shell/cut.rs`（1202 行，MD5 `bb47e3fb908518c3f3c9546dc5dfecc8`）

- 仅将 `quote_to` 可见性由私有改为 `pub(super)`，供 `seq` 复用；实现未变。

### 3. `apps/src/shell/cmds.rs`（13585 行，MD5 `0d9793ccff8c8f125e6f6cf3c5411306`）

- 仅将 `PfFloat` 与 `pf_float_parse` 改为 `pub(super)`，供 `seq` 解析十六进制浮点/Inf/NaN；实现与既有 printf 路径未变。

### 4. `scripts/shell-exec-selftest.rs`（18534→18770 行，MD5 `06ca19efe98e377d1b63b31c12c972be`）

- 新增 `test_shell_posix_643_seq_gnu_parity`，main 中紧随 642 注册；共 119 项检查，覆盖：
  - GNU `--help` 字节数 1528/tail/翻译地址/长前缀缩写（4 项）；
  - `-f` 格式 `'` flag 五种转换、`%g%`/`%LLg`/`%%`/`%%%`/`%%%g`/空/裸 `%`/`%.`、tab/换行/撇号/反斜杠引用、`-w` 先格式后冲突（24 项，含 4 条 `-w` 顺序）；
  - 操作数/额外操作数/零步长 quote 引用（7 项）；
  - NaN 诊断 12 项（大小写、符号、payload、前导空白、作为 increment/last/单操作数、`-f` 下、未闭合/非法 payload/尾随字符）；
  - Inf 空范围 10 项（含 `-- -inf` 降序空范围、`-w`、`-s`、`-f`）与非空无限范围防护 1 项；
  - 前导空白与尾部空白拒绝 5 项；
  - 负零 14 项（整数/小数/-00、`-w` 三种、`-f %g/%a/%.2f`、`-- -0`、正向步长）；
  - `seq_fast` 大整数 7 项（40 位区间、`u128::MAX` 边界、`i128` 边界、步长 200 两个、60 位逗号分隔、前导零大数）；
  - 十六进制 22 项（整数、`p` 指数、小数、负指数、`0x1 0.5 3` 混合精度、`p60` 的 `%g`、大写 `P` 的整数/小数/舍入边界、负数 `-0x10`、`-w`）；
  - 选项/操作数边界 13 项（`-..`/`-.`/`-.5`/`-`/空串、长前缀缺参、`--format=` 缺操作数、`--help=x`、`-f`/`-s` 缺参、操作数后 `-f` 成为多余操作数）。
- 期望均由 GNU coreutils 8.32 `LC_ALL=C` 实测并与 nsh 探针逐字节核对。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警。
- **探针差分矩阵**（`/tmp/g643`，nsh 探针与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - 新功能/诊断矩阵 `cases4.txt` **120/120 逐字节一致**（覆盖 `--help` 全文、`-f` flag 与全部格式错误引用、操作数 quote、NaN 诊断、Inf 空范围、前导空白、全部负零、8 组大整数、20 组十六进制、选项/操作数边界）；
  - 原扩展诊断矩阵 `cases3.txt` 227 项：214 项一致，13 项差异 = 4 条 `--version`/`--v` 品牌串 + 1 条 `seq inf -1 1`（GNU 无限输出超时，nsh 防护）+ 8 条 >18 位小数/long double 二进制舍入/极端指数边界（见已知边界）；较本批开工前 54 项差异减少 41 项；
  - 原基础/危险过滤矩阵 `cases2.txt` 203 项：196 项一致，7 项计数差异 = 1 条 `--version` 品牌 + 1 条双方均超时的 `seq 1 1e-18 2`（非语义差异）+ 5 条 >18 位小数/极长小数精度边界；较开工前 24 项差异减少 17 项。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9811 checks，0 failures**（642 批 9692 → 9811，+119）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9811/0）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `seq --version` / `--v` / `--ver` / `--vers` 保持 `seq (Novus OS nsh) 1.0` 品牌串（有意不与 GNU version 正文一致），`--help` 已与 GNU 8.32 逐字节一致。
- 十进制算术仍为精确 `i128` 定点，`MAX_SCALE=18`：超过 18 位小数或极小指数（`0.30000000000000000001`、`1e-19`/`1e-20`、`1e-999`、`1e-999999999999999999999`）仍报 `invalid floating point argument` 或被截到 18 位（如 `seq -f '%.20f' 0.1 0.2` 输出 18 位）。GNU 使用 80-bit `long double`，在 `1e38`/`1e39` 等边界呈现二进制舍入值，本实现按精确十进制输出，属固有表示差异。
- 非空无限范围（如 `seq inf -1 1`、`seq 1 2 inf`）GNU 会无限输出，本实现以 `seq: number out of range` rc=1 做防护，不复刻无限流；空范围 Inf 用例已完全对齐。
- `seq_fast` 本地缓冲上限 510 位数字，超过时回退通用定点解析（超过 `i128` 会报非法浮点）；GNU 动态内存可无限扩展。
- 未复刻 GNU `seq_fast` 第二快速路径在“大写 `P` 十六进制小数步长且 precision=0”时的无限输出缺陷（`seq 0 0X1P-2 1`）：nsh 走通用格式化输出 `0 0 0 1 1`（与 GNU 显式 `-f '%.0f'` 行为一致）。
- 十六进制浮点值超出 `i128` 或小数位数超过 18 时回退报非法；差分探针基于 C locale 单字节语义，未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。