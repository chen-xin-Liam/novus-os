# 第 641 批：`grep` 选项/正则诊断与 GNU grep 3.7 对齐

日期：2026-12-27

## 上游同步

开工与提交前各执行一次 `git fetch upstream main`：`FETCH_HEAD` 仍为 `ba89a01`，`git rev-list --count HEAD..FETCH_HEAD` 为 0，无新提交，本轮无需 merge。

## 本批方向

承接第 640 批差分扫描留下的 grep 差异，对 `grep` 的选项诊断、模式解释和共享正则引擎的 grep 语法做 GNU grep 3.7 对齐。差分矩阵（`/tmp/g641/matrix.py`，nsh MemFS 与 GNU grep 3.7 `LC_ALL=C` 同夹具，stdout+stderr+rc 逐字节比较，共 329 项）在旧实现中检出：

- 无效短选项/未知长选项/缺参/非法 `--directories` 等诊断仍用旧 `usage: grep [OPTION]... PATTERN [FILE]...`，缺 GNU 的 `Usage:` + `Try 'grep --help' for more information.` 两行；
- 长选项歧义候选表序与 GNU `longopts` 不一致（`--c` 少了 `'--colour'`，`--d` 顺序为 dereference/device/directories 错误）；
- `-m` 不支持 `+N`/负数（GNU 负数为不限次数，`-0` 为 0）与大数饱和；`-A/-B/-C/-NUM` 不支持 `+N`/`-0` 与大数饱和；
- `-e/--regexp` 参数内嵌换行未按 GNU 拆成多条模式（含尾部/开头空模式）；
- grep 误用了 sed 的 `\n`/`\t`/`\xHH` 等转义解码，GNU grep 把这些按字面传给正则引擎（如 `a\nb` 匹配 `anb`、`a\x62b` 匹配 `ax62b`）；
- 正则编译错误一律输出 `grep: Invalid regular expression`，缺 GNU regerror 分类（Unmatched ( or \(、Unmatched ) or \)、Unmatched [, [^, [:, [., or [=、Invalid range end、Invalid character class name、Invalid collation character、Invalid back reference、Trailing backslash、Invalid content of \{\}、Regular expression too big、Unmatched \{）；
- grep 的 ERE 语法比 sed 宽松：开头 `* + ?` 与 `{n}` 作为空前缀量词忽略、未闭合/非数字 `{...}` 按字面 `{`、非法数值区间仍报 Invalid content/too big；BRE 允许堆叠量词、开头/边界后的 `\{...\}` 按字面；`[z-a]` 等倒置范围此前被静默忽略；
- GNU `--color=BAD` 可观察行为是向 stdout 打印帮助并 exit 0，旧实现报错 rc=2；
- 正则引擎的特定错误此前只有小写 `invalid regular expression`，sed 的 backref/range/collation 诊断也未对齐 GNU sed。

## 修改内容

### 1. `apps/src/shell/sed.rs`（5254→5407 行，MD5 `3a1a3cea78499c31cd5dbcc54a764075`）

1. **grep 专用编译入口**：新增 `pub(super) compile_grep_re(pat, extended, dst)`；与 `compile_re` 共用 `compile_re_mode(..., grep, decode)`，grep 路径不做 `decode_pattern`（原始字节直接解析，长度受 `PAT_MAX` 限制），并启用 `ReParser.grep` 语法标志。sed/nl/csplit/expr/tac 等既有调用方保持原语法模式。
2. **GNU grep 正则语法**：
   - ERE 开头 `*`/`+`/`?` 忽略（等价空前缀量词，`*` 可匹配空串）；开头合法 `{m,n}` 同样忽略，孤立/非法 `{` 按字面。
   - 新增 `grep_ere_interval`：未闭合或含非数字字符的 `{...}` 判 Literal（按字面 `{` 继续解析）；纯数字/逗号但空内容、多逗号、倒置区间报 `Invalid content of \{\}`；超 32767 报 `Regular expression too big`；支持 `{,}`/`{,n}`/`{m,}`。
   - 边界/锚点（`^ $ \b \B \< \> \` \'`）后的量词在 grep 模式下忽略；BRE 允许 `a**`/`a*\{2\}`/`a\{1\}\{2\}` 等堆叠重复、开头与边界后的 `\{...\}` 按字面。
3. **正则错误分类**（GNU regerror 文案，sed 一并受益）：
   - 未闭合 `(`/`\(` → `Unmatched ( or \(`；BRE 孤立 `\)` → `Unmatched ) or \)`；
   - 非法反向引用（未闭合/越界/跨分支）→ `Invalid back reference`；
   - 尾随反斜杠 → `Trailing backslash`；
   - 括号表达式：倒置范围及与等价类/排序类组合成范围 → `Invalid range end`；未知 POSIX 类 → `Invalid character class name`；多字节/空排序类与等价类 → `Invalid collation character`；未闭合类：仅 `[`/`[^` 报 `Invalid regular expression`，其余报 `Unmatched [, [^, [:, [., or [=`；
   - 节点/分支/分组上限 → `Regular expression too big`。
4. **默认错误串**统一为首字母大写 `Invalid regular expression`；`decode_pattern` 解析失败仍返回原小写串以免影响既有 sed `\c` 测试。

### 2. `apps/src/shell/search.rs`（3196→3286 行，MD5 `b6b21729075eb6859f8c6bfcd29dc48f`）

1. **Usage/Try 诊断**：`GREP_USAGE` 改为 `Usage: grep [OPTION]... PATTERNS [FILE]...\nTry 'grep --help' for more information.\n`，全部缺参/未知选项/歧义/无模式/`--directories` 非法参数诊断自动带新两行。
2. **长选项表序**：`GREP_LONG_OPTS` 调整为 GNU getopt_long 表序（`context` 在 `color/colour` 前，`devices/directories/dereference-recursive`，`include` 在 `ignore-case` 前，`unix-byte-offsets` 与 `version` 位置等）；歧义候选仅抑制 `fixed-strings`（保留 `--color`/`--colour` 同列），`--c`/`--co`/`--d`/`--b`/`--f`/`--i`/`--l`/`--n`/`--r`/`--w` 等候选串及顺序与 GNU 一致。
3. **`--color` 非法参数**：改用 `GREP_HELP` 输出并返回 0（对齐 GNU grep 3.7 可观察行为；帮助正文仍为 nsh 版本）。
4. **`-m/--max-count`**：新 `parse_grep_max` 支持可选 `+`/`-`；负非零为不限（`None`），`-0` 为 0，`+N` 同 N，超大数按 `usize` 饱和，空/非数字/仅符号报 `invalid max count`。
5. **`-A/-B/-C/-NUM` 及长上下文选项**：新 `parse_grep_ctx` 支持 `+N`、`-0`/`-00` 视为 0、负非零报 `<原串>: invalid context length argument`、超大值饱和。
6. **内嵌换行模式**：新增 `grep_add_inline_patterns`，`-e` 与 `--regexp` 值按 `\n` 拆分，逐段入模式表（含开头/结尾/连续换行产生的空模式；空模式匹配所有行），总模式数仍受 `GREP_PATS=8` 上限约束。
7. **正则错误输出**：grep 编译循环改用 `compile_grep_re`，`Err(msg)` 原样输出 `grep: <msg>\n` 并 rc=2。

### 3. `scripts/shell-exec-selftest.rs`（17918→18418 行，MD5 `49f92f07327f766a0985bdb3637fdc9e`）

- 更新 36 条旧断言：20 条 grep usage 断言替换为新 `Usage:` + `Try` 两行；1 条 `sed.bad_regex`；8 条 sedref 反向引用断言改为 `sed: Invalid back reference`；7 条 sedcls 断言改为 `Invalid collation character` / `Invalid range end`（均已与 GNU sed 4.8 核对一致，其中 `sed.bad_regex` 为 `s/[a/b/` 现报 `Unmatched [, ...`）。
- 新增 `test_shell_posix_641_grep_diagnostics_regex` 共 163 项检查（1 条夹具 + 162 条差分用例）：覆盖内嵌换行 `-e`、grep 原生转义、ERE/BRE 语法与全部错误分类、`Usage:`/`Try` 与长选项歧义表序、`-m`/`-A` 符号与溢出、`--color` 非法参数帮助字节数（3821）与首行、二进制消息及 `--include/--exclude/--exclude-dir` 递归回归；期望均由 nsh 探针捕获并与 GNU grep 3.7 `LC_ALL=C` 逐字节核对后固化；main 中紧随 640 注册。

## 验证

- **nsh release 构建**：`cargo build --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警。
- **探针差分**：`/tmp/g641/matrix.py` 共 329 项，321 项与 GNU grep 3.7 逐字节一致；余 8 项均为已说明边界/环境差异（`/dev/null` MemFS 不存在、2 条故意未闭合引号脚本错误、3 条 `--color=BAD` 帮助正文因缺 `-P`/GNU 页脚而有 221 字节差、`2>/dev/null` 不支持、管道下 nsh 二进制诊断与 stdout 同流导致排序差异）。原 `/tmp/g641/sweep.py` 156 项中的真实差异（除 help/version 品牌边界与 MemFS `/dev` 外）全部清零。
- **shell-exec**：9466→**9629 checks，0 failures**（单独 `scripts/shell-exec-selftest.sh` 实测）。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9629/0）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13、`scripts/check_proccalls.py` 46/46。
- 本批无 UI 改动，无需 QEMU 截图。

## 已知边界

- `--help` 正文保持 nsh 版本（3821 字节）：未实现 `-P/--perl-regexp` 故不列该项，也不带 GNU bug 反馈页脚；`--version` 保持 `grep (Novus OS nsh) 1.0`。因此 `--color=BAD` 打印帮助时字节数/正文与 GNU 3.7 有差，但“stdout 打印帮助且 exit 0”的行为一致。
- `-P/--perl-regexp` 未实现（仍为无效选项；`--p` 前缀解析与 GNU 不同）。
- 递归遍历输出顺序依赖 nsh FS 的目录项顺序，未强制 GNU ext4 readdir 顺序；测试中递归多结果命令经 `sort` 归一。
- nsh 命令诊断与 stdout 共用同一 sink（shell 层不支持独立 stderr 重定向），管道过滤时诊断出现位置与 GNU 不同，属既有行为。
- 正则引擎为 C locale 单字节实现，保留节点/分支/分组上限（超限报 `Regular expression too big`）；grep 模式未实现 glibc 的 locale 多字节 collation。
