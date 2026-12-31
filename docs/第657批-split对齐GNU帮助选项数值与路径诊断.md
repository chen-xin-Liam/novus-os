# 第 657 批：split 对齐 GNU coreutils 8.32 帮助、选项/数值解析与路径诊断

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 656 批提交 `6a85b285cf72dc0ef5967c68a382ec1eab840905`。

## 本批方向

本机 `/usr/bin/split` 属于 GNU coreutils 8.32。既有 `split` 具备按字节/行/行字节/块数拆分、过滤命令、后缀与分隔符等基础能力，但选项层和边界行为与 GNU 存在多处差异：帮助文本不完整；长选项未按 GNU 声明顺序排列且歧义候选不全，缺少隐藏的 `---io-blksize`；数值解析只接受部分前导空白、不接受 `+`，后缀长度上限、字节大小上限、`-n` 块数边界与溢出诊断不准确；起始后缀值、分隔符等诊断未按 GNU `quote()` 引用；路径经归一化后导致尾斜杠、`.`、空操作数与字面 `~` 的错误分类和 GNU 不一致；输出打开失败与 verbose/filter 中的文件名引用格式不统一。本批按 GNU coreutils 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/split.rs`（1402 → 1720 行，MD5 `7b78dbcca2332e6cd07acc03334fc2a5`）

- **完整 GNU 帮助与长选项顺序**：
  - 新增完整 `SPLIT_HELP`，规范化程序名为 `split` 后在 `LC_ALL=C` 下为 2390 字节、MD5 `169acb3125798a95838d913da8a08d9b`，与 GNU 8.32 逐字节一致，补齐 `With no FILE...`、Mandatory arguments、`-e/--elide-empty-files`、`--filter`、`-n/--number`、`-t` 两行说明、`-u/--unbuffered`、`--verbose` 两行说明、`SIZE` 参数与 `CHUNKS` 说明，以及 GNU 帮助页脚；`--version` 保留 nsh 品牌串 `split (Novus OS nsh) 1.0`。
  - 长选项候选按 GNU 声明顺序严格排列为 `bytes, lines, line-bytes, number, elide-empty-files, unbuffered, suffix-length, additional-suffix, numeric-suffixes, hex-suffixes, filter, verbose, separator, -io-blksize, help, version`；`--=`/`--=x` 输出完整 16 项歧义候选，`--h` 输出 `'--hex-suffixes' '--help'`、`--l` 输出 `'--lines' '--line-bytes'`、`--s` 输出 `'--suffix-length' '--separator'`、`--v` 输出 `'--verbose' '--version'`，均附 `Try 'split --help'`。
- **隐藏选项 `---io-blksize`**：
  - 支持完整名、唯一缩写、`=值` 合并写法、`---=1` 缩写和分离参数；合法值接受 C 空白与 `+` 前导，支持 `K/KB/KiB` 等大小后缀；非法值输出 `split: invalid IO block size: <quote_to>`，值为 0 追加 `: Numerical result out of range`，溢出或超过 `u64::MAX-4096` 追加 `: Value too large for defined data type`；`--io-blksize` 仍按未知选项拒绝。值合法时忽略 IO 块大小（不分配 GNU 同规模缓冲区），保持功能等价。
- **统一数值解析与边界**：
  - 数值前导空白改为完整 C `isspace` 集合并接受可选 `+`，拒绝尾随空白和仅含符号等输入；所有数值错误统一使用 `quote_to` 引用原值。
  - `-a/--suffix-length` 上限对齐 `u64::MAX/8 = 2305843009213693951`；`-a 0` 仍按默认宽度 2；支持宽度 64、65 及更长后缀，运行时按需生成，不再受 64 字节缓冲限制；`-a 255` 输出完整 `<name>: File name too long` 并保持 verbose 的前置 `creating file` 顺序。
  - `-l/--lines` 支持 `u64` 最大值；`-b/-C/--bytes/--line-bytes` 上限对齐 `INT64_MAX`，`0Z`/`0Y`/`0ZB`/`0KB`/`0KiB` 报 `Numerical result out of range`，`1Z` 与 `9223372036854775808` 报 `Value too large for defined data type`，`1kB` 合法并按 1000 处理。
  - `-n` 的 `l/`、`r/` 前缀与分量支持前导空白、分量间空白和 `+`；超过 `u64` 解析期报 `Value too large`；接近 `INT64_MAX`/`u64` 上限的块数在打开输入并确定文件大小后再校验，保持 GNU 的错误优先级（文件缺失先报打开失败，stdin 不可定长先报 `cannot determine file size`）。
- **起始后缀值解析**：
  - `--numeric-suffixes=` 与 `--hex-suffixes=` 空值按 0 处理；numeric 仅接受纯数字，hex 仅接受小写 `0-9a-f`；`+5`、空白、`0x`、`FF`、`+f`、换行等输出 `split: <quote_to>: invalid start value for numerical|hexadecimal suffix` 并附帮助提示。
  - 起始值溢出根据有效数字位数与后缀宽度判断，运行期按 GNU 输出 `split: numerical suffix start value is too large for the suffix length`（hex 同样校验）。
- **诊断引用与输出错误格式**：
  - 数值、分隔符、起始值、额外操作数统一复用 `super::cut::quote_to`（单引号内转义 `\'`、`\n`、`\t`、`\\`、`\001` 等）；输入打开失败使用 `super::cut::put_filename_always`（`quoteaf` 始终引用），按 GNU 输出分段引用 `'a'$'\n''b'`、双引号单引号路径等。
  - 目录/无法确定大小、输出打开失败、verbose `creating file`、filter 的 `executing with FILE=` 与 `with FILE=..., exit` 统一使用 `put_filename`（`quotef`）语义；输出打开失败改为 GNU 格式 `split: <quotef>: <strerror>`；filter 临时日志同样使用统一引用，并补充 `errno_text` 映射。
- **路径处理与内部重构**：
  - 新增 `abs_raw_path` 与 `lexical_path_error`（从 `truncate.rs` 移植语义），移除 `Shell::abs_path` 的 `~` 展开与 `Normalize`：`f/`、`f/.` 报 `Not a directory`，空操作数报 `No such file or directory`，字面 `~` 按缺失路径处理，目录输入分别报 `Is a directory` / `cannot determine file size: Is a directory` 并正确引用。
  - `OutSet` 改为按基数计算需要位数的 `suffix_fits()` 与直接写入缓冲的 `fill_suffix()`，移除旧 `suffix_ok` 的 64 字节限制；`open_at` 重写为原始路径 + 词法检查 + `openat` errno 映射。
  - 新增 `BufSink`、`errno_text`、`cannot_open_read`、`output_open_err`、`too_long_announce`、`take_width`、`take_lines`、`take_size`、`take_separator`、`parse_uint_ws`、`parse_size_ws`、`parse_suffix_start`、`set_mode` 等辅助函数；`NumberSpec`/`Mode` 增加生命周期参数以保留原始 `-n` 文本用于延后诊断。

### `scripts/shell-exec-selftest.rs`（20141 → 20364 行，MD5 `7b34e0e15320060e7133081cc399438d`）

- 调用处新增 `test_shell_posix_657_split_gnu_parity(&mut h);`。
- 文件末尾新增 `test_shell_posix_657_split_gnu_parity`（70 条 `expect_out` 断言含 setup，总计比基线多 70 checks），覆盖：帮助 MD5/2390 字节/缩写/尾行/单位说明；`--version` 品牌串；`--=`/`--=x`/`--h`/`--l`/`--s`/`--v` 歧义候选顺序；`--io-blksize` 未知与 `---io-blksize` 合并/缩写/分离参数、合法值、非法值、0、溢出与特殊字符引用；宽度 64/65 文件名创建、255 超长文件名错误、空白与 `+` 宽度、宽度上限溢出；`-l`/`-b` 空白/TAB、`+`、`INT64_MAX` 上限、`0Z`/`1Z`/`i64` 溢出；`-n` 空白、`l/ 2`、`1/2`、巨大块数与缺失输入优先级；`--numeric-suffixes=` 空值/超长起始值、hex 大写与换行非法起始值；`quote_to` 对单引号/换行/控制字符的引用；输入打开失败的换行/单引号/控制字符 `quoteaf`；尾斜杠、空操作数、字面 `~`、`f/.`、换行目录名；输出打开失败、verbose 与 filter 中换行/单引号文件名的 `creating file`、`executing with FILE=`、`with FILE=..., exit` 诊断。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/split` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，比较 stdout+stderr、退出码与生成结果）：
  - 选项矩阵 33 项：`opts total 33 diffs 2`，仅剩 `--version` 与 `--vers` 两项品牌串差异（nsh 统一品牌串 vs GNU 版权横幅），属已知边界。
  - 数值矩阵 155 项：`num total 155 diffs 5`，其中 `-a 64`/`--suffix-length=64`/`-a 65`/`--suffix-length=65` 4 项为 nsh `ls` 对超长文件名的显示截断（已用 `test -e` 验证实际 64/65 长度文件存在），`--hex-suffixes=ff -b 2 f o` 1 项为 GNU 8.32 自身生成 `of8/of9/off` 乱序的异常行为，nsh 保持合理顺序 `off` 后报 exhausted，未照抄。
  - 路径矩阵 54 项：`paths total 54 diffs 0`。
  - 诊断矩阵 102 项：`diag total 102 diffs 2`，仅剩上述 `-a 64`/`-a 65` 的 `ls` 显示截断差异。
  - 补充矩阵 120 项：`extra total 120 diffs 2`，分别为测试环境 `ls` 多列布局差异（`nl\n dir`）与 `-a 65` 的 `ls` 显示截断，均非 split 行为差异。
- `scripts/shell-exec-selftest.sh`：10497 checks，0 failures（基线 10427）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/nsh_build_657.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `split --version`（及唯一前缀）保留 nsh 品牌串 `split (Novus OS nsh) 1.0`，不复制 GNU coreutils 长版权横幅。
- GNU 8.32 在 `--hex-suffixes=ff -b 2 f o` 下会生成乱序后缀（`of8/of9/off`）；nsh 按正常递增到 `off` 后报 exhausted，不复刻该 GNU 自身异常行为。
- `---io-blksize` 接受合法值但不分配对应 IO 缓冲区；GNU 在极大合法值（如 `9223372036854775807`）下会触发内存耗尽，nsh 选择忽略该值并在合理内存下完成拆分。
- 超过 512 字节输出名前缀的超宽 `-a` 走 `split: file name too long` 回退；常见 `-a 255` 已按 GNU 输出完整文件名与 `File name too long`。
- nsh `ls` 对超长文件名（如 `-a 64`/`-a 65` 生成物）存在显示截断/多列布局与 GNU 的差异，不影响 split 实际创建的文件。
- nsh VFS 不暴露完整 `errno`，除已分类的缺失/非目录/目录/权限/超长/空间不足/溢出等外无法进一步细分；单参数长度仍受 shell 层 255 字节上限约束。
