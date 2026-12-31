# 第 658 批：csplit 对齐 GNU coreutils 8.32 帮助、选项/后缀、模式校验与输出计数

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 657 批提交 `7d93fb625d4b2fdbece31b9f00391c179b7680bc`。

## 本批方向

本机 `/usr/bin/csplit` 属于 GNU coreutils 8.32。既有 `csplit` 具备按行号/正则切分、重复计数、后缀格式与空段省略等基础能力，但选项与边界行为多处偏离 GNU：帮助缺 GNU 页脚，长选项不支持缩写且歧义候选不全；`-n` 数值解析与范围不符，后缀格式校验/渲染有 bug（`%%` 误报、`%.0d` 丢数字、非打印字节未转义）；pattern 的引号、偏移与缺失定界符诊断未按 GNU 引用，regex 偏移不接受无符号数字；重复语法校验不完整且错误地允许同一 pattern 后连续多个 `{...}`；所有控制记录在切分前未预校验，导致非法后置模式仍产生输出/计数；运行期错误未补写余段计数，目录输入与 `-k` 行为不符，错误与计数输出顺序也与 GNU 不同。本批按 GNU coreutils 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/csplit.rs`（约 1128 → 1504 行，MD5 `cc0e7e78e50a839c41927f8ea3f50ab3`）

- **完整 GNU 帮助与品牌保留**：
  - 补齐 `CSPLIT_HELP` 的 GNU 帮助页脚与全部选项说明，规范化程序名 `/usr/bin/csplit`→`csplit` 后为 1546 字节、MD5 `cde577564a0e0e63cc375f6bca12496d`，与本机 GNU 8.32 输出逐字节一致；`--version` 保留 nsh 品牌串 `csplit (Novus OS nsh) 1.0`。
- **GNU 长选项顺序与缩写**：
  - 按 GNU 声明顺序建立 `LONG_OPTS`：`digits, quiet, silent, keep-files, elide-empty-files, prefix, suffix-format, suppress-matched, help, version`；支持唯一前缀缩写（`--hel`、`--h`、`--v`、`--vers`、`--d`、`--p`、`--q`、`--k`、`--e` 等）。
  - `--=`/`--=x` 输出完整 10 项歧义候选，`--s` 输出 `'--silent' '--suffix-format' '--suppress-matched'`，`--su` 输出 `'--suffix-format' '--suppress-matched'`；`--su=%d` 等带值歧义仍在诊断中原样保留参数；无参选项带 `=值` 报 `option '--canonical' doesn't allow an argument`，缺参报规范名 `requires an argument`；未知选项保留原始参数。
  - `--suffix-format`/`-b` 校验延后到缺操作数检查之后，对齐 GNU 的 `csplit --suff in 2`→`missing operand after '2'`、`-b xyz in`→`missing operand after 'in'` 以及 `-b xyz missing 2`→格式错误优先于打开失败；多次 `-b` 以最后一次为准。
- **数值解析 `-n/--digits`**：
  - C `isspace` 全集合前导空白、可选 `+`/`-`、拒绝尾随字符；`-0`/`-00` 按 0 接受；正数上限 `INT_MAX`，超限和绝对数值溢出统一报 `Value too large for defined data type`；负数非零按 GNU 8.32 实测阈值区分：绝对值 ≤ `1073741824` 报 `Numerical result out of range`，≥ `1073741825` 报 `Value too large for defined data type`；语法错误只报 `invalid number: <quote_to>`。
- **后缀格式校验与渲染 `-b/--suffix-format`**：
  - `FmtErr` 区分无转换（`missing % conversion specification in suffix`，修复 `%%` 误报）、转换不完整（`missing conversion specifier in suffix`，如 `%`、`%5`、`%.`）、非法转换字符（可打印字符原样、非打印/换行/制表符按三位八进制 `\012`/`\011` 输出）、非法标志（`%#d`→`invalid flags in conversion specification: %#d`，`#` 仅允许 `o/x/X`）、多于一个转换（`too many % conversion specifications in suffix`）和超大宽度/精度（溢出或 >16,000,000 时报 `memory exhausted`）。
  - 支持 `d/i/u/o/x/X`、`%%`、`-`/`0`/`#` 标志、宽度与精度；修复 `%.0d` 在索引 0 输出空数字（配合 `%5.0d` 输出 5 个空格）；`render_name` 缓冲 1024 字节，保留完整 `quotef` 格式超长名诊断。
- **Pattern 解析与诊断**：
  - 行号模式接受 C 前导空白与 `+`，拒绝尾随空白；`u64` 溢出报 `invalid pattern`，`0`/`+0`/`00` 保持原始参数无引号报 `line number must be greater than zero`。
  - 正则偏移接受可选符号（GNU 接受 `/c/1`、`/c/00`、`/c/-0` 等无 `+` 写法），正值上限 `i64::MAX`、负值最小 `-2^63`，越界/非法报 `integer expected after delimiter`；未闭合 delimiter 保持原始参数无引号报 `closing delimiter '/' missing`；其余无效 pattern、match not found、line out of range、重复错误与 invalid regular expression 统一复用 `quote_to`（含单引号/换行转义）。
- **重复计数与前置整批校验**：
  - 解析 `{*}`、`{ 1}`、`{+1}`、`{0}`，拒绝 `{-1}`/`{x}`（`'{x'}': integer required between '{' and '}'`）、缺 `}`（`'{1': '}' is required in repeat count`）、溢出；仅允许一个重复紧跟 pattern，后续 `{...}` 按 GNU 报 `invalid pattern`（如 `2 {2} {1}` 报 `'{1}': invalid pattern`）。
  - 新增 `Group` 与 `parse_groups`：在打开输入后、实际切分前整批解析并校验全部控制记录，按 GNU 语义仅比较相邻行号模式的基础行号（忽略中间的 regex 与重复展开），在切分前输出同号 warning 或更小行号错误，因此后置非法/更小行号模式不会产生任何输出或计数。
- **输出计数顺序、余段与目录输入**：
  - `State` 增加 `sizes/nsizes`，`emit_piece` 不再即时打印大小而记录；新增 `flush_sizes` 在诊断之后统一输出，匹配 GNU 管道下 stderr 诊断先于 stdout 计数的合并流顺序；成功路径计数顺序不变。
  - `keep_remainder` 改为运行期错误时无论是否 `-k` 都先写出余段并记录大小，再由 `cleanup` 决定是否删除（`-k` 保留），对齐 `csplit in 2 99`、`/zzz/` 等错误仍打印已完成段与余段计数；前置校验失败保持零输出。
  - 目录输入延迟到控制记录校验之后处理：校验通过时按 GNU 生成空首段（计数 0，`-z` 省略，输出打开失败先报打开错误），再报 `csplit: read error: Is a directory`，非 `-k` 删除；`csplit d abc` 先报非法 pattern 而非读错误。
  - 保留空文件 `input disappeared` 且留下空 `xx00` 的 GNU 特殊行为。
- **路径与引用**：
  - 新增 `abs_raw_path`/`lexical_path_error`/`cannot_open_read`/`output_open_err`/`errno_text`/`quote_to`/`put_filename` 风格诊断：目录输入、`f/`、`f/.`（Not a directory）、空操作数、字面 `~`、换行/单引号文件名引用均对齐；输出前缀失败按 `quotef` 报 `csplit: <prefix><idx>: <strerror>`；`-n 255` 输出完整超长文件名 `File name too long`。
  - 移除 `Shell::abs_path` 归一化，保持原始路径词法语义。

### `scripts/shell-exec-selftest.rs`（20364 → 20726 行，MD5 `1db57d3fdd65b6c37a43faf6c2d94c6f`）

- 调用处新增 `test_shell_posix_658_csplit_gnu_parity(&mut h);`。
- 文件末尾新增 `test_shell_posix_658_csplit_gnu_parity`，共 119 条 `expect_out` 断言（较基线净增 119 checks），覆盖：帮助 1546 字节/尾行/缩写、版本品牌串、`--help=1`/`--version=1` 拒绝参数、`--=`/`--=x`/`--s`/`--su`/`--su=%d` 歧义候选与顺序、`--suff` 消费操作数及延后校验、`--pref`/`--dig`/`--q` 缩写、短选项缺参；`-n` 空值/`+`/空白/TAB/`-0`、负数边界 `-1073741824`/`-1073741825`、超出 `INT_MAX` 与巨数、尾随垃圾；`-b` `%.0d`/`%5.0d`/`%%`/`%`/`%5`/`%a`/`%#d`/`% d`/换行与换行标志/`%d%d`/`%o`/`%#o`/`%x` 索引 10 十六进制/`%#x`/`%i`/超大宽度耗尽与多次 `-b` 优先级；行号前导空白与 `+`、尾随空白、正则无符号/零/负零偏移、偏移上下界溢出、零行原始诊断、最大/溢出 u64、缺失 delimiter（含换行）、pattern 单引号/换行引用、非法正则；重复 `{ 1}`/`{+1}`/`{}`/`{x}`/`{-1}`/`{1`/顶层 `{2}`/相邻两个重复/溢出；前置校验无输出、同号 warning 顺序、行号更小、后置零/非法、运行期余段计数与 `-k`、清理、重复行号越界；目录读错误/保留/静默/省略/非法 pattern/更小行号/输出打开失败/子目录输出；`f/`、`f/.`、空操作数、字面 `~`、换行与单引号缺失文件、换行目录名；输出前缀失败、换行/单引号/空格前缀引用、`-f d/`、空前缀和 `-n 255` 完整超长文件名错误。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/csplit` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，比较 stdout+stderr、退出码、生成文件与计数）：
  - 主矩阵 111 项：`TOTAL 111 DIFFS 4`，4 项均为 `--version`/`--v`/`--vers`/`--v in 2` 的品牌串差异（nsh 统一品牌 vs GNU 版权横幅）。
  - 广度矩阵 239 项：`TOTAL 239 DIFFS 6`，其中 3 项为 `--v`/`--vers` 品牌串；2 项（`pat_missing_apos`、`rep_regex_start`）测试命令本身引号未闭合，nsh 与 bash 均报语法错误而文案不同，不涉及 csplit；1 项 `-n 253` 在带工作目录前缀时生成 255 字节文件名，nsh VFS 全路径 256 上限拒绝而 GNU Linux PATH_MAX 成功，为已知 VFS 边界。
  - 补充矩阵 29 项：`TOTAL 29 DIFFS 0`（覆盖多次 `-b`、`--su=%d`、空输入、目录、偏移无符号/零、重复错误引用、`-z` 空段省略等）。
  - 计数/顺序/预校验矩阵 60 项：`TOTAL 60 DIFFS 0`（覆盖 `-k d`、目录空段计数、前置校验零输出、余段计数、warning 与计数顺序、`2 {2} 5`、`2 {2} 2`、`2 {2} 1`、目录非法模式优先等）。
  - 四组合计 439 项，429 项逐字节一致；其余 10 项中 7 项为版本品牌串（含重复项）、2 项为测试命令语法错误文案、1 项为 VFS 路径上限边界，csplit 自身无未解释行为差异。
- 帮助文本：规范化后 1546 字节、MD5 `cde577564a0e0e63cc375f6bca12496d`，与 GNU 8.32 逐字节一致。
- `scripts/shell-exec-selftest.sh`：10616 checks，0 failures（基线 10497）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/release_658.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `csplit --version`（及唯一前缀 `--v`/`--vers`）保留 nsh 品牌串 `csplit (Novus OS nsh) 1.0`，不复制 GNU coreutils 长版权横幅。
- nsh VFS 全路径上限 256 字节：`-n 253` 在带较长工作目录前缀时无法创建 255 字节文件名，而 Linux GNU 在 PATH_MAX 下可成功；`-n 255` 的超长名错误已按 GNU 完整文件名输出对齐。
- 超大后缀宽度/精度（如 20 位数）在 GNU 触发 `memory exhausted`；nsh 在解析阶段对溢出或 >16,000,000 的宽度/精度直接报同一文案，避免真实大内存分配。
- 正数 `-n` 在 `INT_MAX` 以内按 GNU 接受（如 `1073741825` GNU 会尝试分配巨量缓冲直至被系统杀死，不在测试范围）；负数非零阈值已按 GNU 8.32 实测边界 `1073741824/1073741825` 对齐。
- 输入内容仍受 64KiB / 4096 行 / 1024 输出文件静态上限约束；VFS errno 有限（缺失/非目录/目录/权限/超长/空间不足等分类）；单参数长度受 shell 层 255 字节上限约束。
- 无 Windows 构建脚本、EFI/ISO 镜像、EFI md5 与 GPG 签名验证条件，未做对应验证。
