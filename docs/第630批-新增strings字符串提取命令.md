# 第 630 批：新增 `strings` 字符串提取命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 192`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（HEAD 前序为 `276069284d8eafff3f443393896044ccd7cd5206`）。

## 新增内容

1. **`apps/src/shell/strings.rs`**（710 行，MD5 `2d29c3f174c6f9fe3a234a0c35d04282`）——GNU binutils `strings` 2.38 常用子集的无堆实现
   - **流式扫描**：4 KiB `ByteStream` 文件/标准输入读取 + 最多 4 字节前瞻 `Window`，按当前编码的码元大小解码，当前偏移即字符串起始字节偏移；无效码元只前进 1 字节重新同步（复刻 GNU `-e b/l/B/L` 在未对齐数据中仍可重新找到字符串的行为）。无堆分配。
   - **字符集与编码**：支持 `-e s/S/b/l/B/L`（7 位、8 位、16 位大/小端、32 位大/小端）；默认可打印字符为制表符 `0x09` 与 `0x20..0x7e`，`-w` 额外接受 `\n`（`0x0a`）到 `\r`（`0x0d`），`-S` 额外接受 `0x80..0xff` 原始字节；多字节编码按码元计最小长度，输出该码元对应的单字节可打印字符。实测与 GNU 对 UTF-16LE/BE、UTF-32LE/BE、错位字节、组合/高字节与 `-w` 16/32 位空白码元的输出一致。
   - **无界字符串输出**：确认前的字符最多缓存 `STR_CAP = 65536` 字节；长度达到 `-n` 后立即输出文件名/偏移前缀与缓存内容，之后继续直接流式输出剩余字符直到终止符并写输出分隔符，因此超长字符串不需要堆或大缓冲（已用 10893 字节数字串验证 `-n 5000`）。
   - **输出格式**：`-f/--print-file-name` 在每个字符串前输出 `文件名: `（标准输入为 `{standard input}: `，文件名按操作数原样输出）；`-t/--radix={o,d,x}` 与 `-o` 在文件名前缀之后输出 7 列右对齐的当前位置（十进制/八进制/小写十六进制）加一个空格，多次指定时最后一个生效；`-s/--output-separator` 按字面字节作为字符串分隔符（默认换行，允许空串，支持 `=` 或分离参数），不解释反斜杠转义。
   - **选项解析**：支持 `-a/--all`（接受，默认即扫描整个文件）、`-f`、`-n N/--bytes=N`（支持 `-n4`、`--bytes=4`、分离参数；解析前导空白、可选正负号、前导零；非法尾随字符报 `strings: invalid integer argument X`；数值为 0 报 `strings: invalid minimum string length 0`）、`-t`、`-o`、`-w/--include-all-whitespace`、`-e`、`-s`、`-h/--help`、`-v/-V/--version`、`--`。长选项支持 GNU getopt_long 风格唯一前缀（`--print`、`--in`、`--al`、`--vers` 等），短选项支持簇（`-af`、`-fw`、`-fn3`、`-eS`、`-s,`）；选项可出现在操作数之后（getopt 置换）。
   - **文件与标准输入**：无操作数读取标准输入；操作数中的 `-` 按 GNU 行为在混排时跳过，若仅有 `-` 操作数则输出帮助并返回 rc=1；缺失文件报 `strings: 'X': No such file`，目录报 `strings: Warning: 'X' is a directory` 并继续后续文件，最终 rc=1；多个文件按顺序扫描并逐个关闭描述符。文件标签使用操作数原文。
   - **诊断**：GNU binutils 风格选项错误（`strings: invalid option -- 'z'`、`strings: unrecognized option '--bad'`、`strings: option '--all' doesn't allow an argument`、`strings: option requires an argument -- 'n'`、`strings: option '--bytes' requires an argument`）后输出帮助，rc=1；非法 `-t`/`-e` 值直接输出帮助 rc=1。帮助文本沿用 GNU 选项说明至版本行，版本输出 `strings (Novus OS nsh) 1.0\n`。
   - **明确未实现并拒绝**：`-d/--data`（仅扫描数据段）、`-T/--target`（BFD 目标格式）、`-U/--unicode`（UTF-8 Unicode 显示策略）、`@<file>` 响应文件均输出 `strings: option|response file ... is not supported by nsh strings` 并 rc=1，不静默退化为整文件扫描或忽略。

2. **注册**
   - `apps/src/shell/mod.rs`（2005 → 2006 行，+1 行，MD5 `d00cb9750b0f05291b1ab5ef4ffcea92`）：声明 `mod strings;`。
   - `apps/src/shell/cmds.rs`（13205 → 13207 行，+2 行，MD5 `c67bcca882aed6cfc315f2f271ee92a4`）：导入 `cmd_strings` 并在 `BUILTINS` 注册 `("strings", cmd_strings)`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（14324 → 14622 行，+298 行，MD5 `6c6f204fc34c299324535f6737365f50`）：新增 149 项 `nstrings.*`（统一 `/tmp/t630` 隔离目录，夹具用分块 `printf` 构造，避免 nsh 单参数 255 字节上限），覆盖默认/`-a`/`--all`/`-f`、`-t d/o/x`/`-o`、多文件与 `-f`、空文件/NUL/短串切分、`-n` 1..6 与各写法（附加、`--bytes=`、分离、前导空白/`+`/前导零、非法/空/符号）、`-w` 与 CR/LF/TAB/VT/FF、255 字节偏移三位基数、六种编码与错位/空白/最小长度、分隔符（`:`、空、`XYZ`、字面 `\n`、长选项空值）、长选项前缀、短选项簇、操作数后选项、`--`、标准输入、`-f` 标准输入标签、`-` 混排/纯 `-`、缺失/目录/混排诊断、选项错误首行与退出码、帮助/版本、全部明确拒绝项，以及 10893 字节长串的流式确认与 `-n 100000` 零输出。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 192`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`strings.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-630.log`）。
- `bash scripts/shell-exec-selftest.sh`：**8019 → 8168 checks（+149），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch630.rc=0`，日志 `/home/user/.novus-tools/check-host-630.log`）。
- GNU 差分（宿主机 GNU binutils 2.38 `/usr/bin/strings`，probe 重建后逐命令比较退出码与 stdout+stderr 合流输出）：
  - 99 例有效用例（默认/`-a`/`--all`/`-f`/`-t d,o,x`/`-o`、`-n` 1..6 及各形式、`-w`/`--include-all-whitespace`、CR/LF/TAB/VT/FF、255 偏移三基数、`-e` 六编码与错位/空白/最小长度、`-s`/`--output-separator`、长选项前缀、短选项簇、操作数后选项、`--`、多文件、标准输入、`-` 混排）退出码与合流输出全部逐字节一致（其中全 0..255 字节表的 3 例在修正夹具 `%` 转义后重跑一致）；另补 4 例全 0..255 字节表在 `-w`/`-n 1` 与基数组合下全部逐字节一致（有效用例合计 103 例）。
  - 文件缺失、目录警告、混排失败、`-n` 非法值、`-` 仅操作数、短/长选项错误首行及退出码与 GNU 一致；完整帮助页脚（GNU 的 supported targets/报错地址）与 `--version` 品牌为预期差异。
  - 明确未实现的 `-d/--data`、`-T/--target`、`-U/--unicode`、`@file` 在 nsh 中明确报错拒绝（详见上方实现说明）；`-n` 超大值（>65536）可接受并扫描但不确认字符串，与 GNU 对普通短文件的空输出一致。
- 夹具构造期间发现 nsh `printf` 会把 `%` 当格式字符，测试与差分脚本已按 `%%` 转义（非 `strings` 代码问题）。

## 已知边界

- `-d/--data`（按 BFD 数据段筛选）、`-T/--target`、`-U/--unicode` 和 `@<file>` 响应文件未实现并明确报错 rc=1；默认 `-a/--all` 扫描整个文件。
- 确认字符串前的缓存上限为 65536 字节；`-n` 大于 65536 的输入会被接受并扫描，但不会确认/输出任何字符串（普通短文件与 GNU 一样无输出，超长串与 GNU 不一致）；负值/溢出的 `-n` 采用饱和到无符号大数而不复刻 GNU 的分配失败消息。
- 帮助页省略 GNU 的 supported targets 与 bug 报告地址尾部；版本输出为 nsh 品牌；此外诊断与 stdout 共用单一 Sink，重定向时随 stdout 写入目标。
- 与 GNU 一样，单独 `-` 操作数不表示标准输入：混排时跳过，全部为 `-` 时输出帮助 rc=1；标准输入通过无操作数方式读取。
- 无 UI 改动，未做 QEMU 截图。