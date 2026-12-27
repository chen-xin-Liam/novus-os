# 第 642 批：`cut` 对齐 GNU coreutils 8.32（列表解析、诊断、同分隔符与 -z EOF）

日期：2026-12-27

## 上游同步

开工时执行 `git fetch upstream main`（SSH 私钥 `/home/user/.ssh/id_ed25519_zcy`）：`upstream/main` 仍为 `ba89a01`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做 `cut` 的差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。旧实现与 GNU 的差异集中在：

- `cut --help` 不是 GNU 完整帮助文本（缺 Mandatory arguments 说明、GNU 帮助页脚与 ranges 说明）；
- `set_fields` 列表解析与诊断不符：空白处理、`-0`/`1--2`/`1-2 ` 等边界、非法 token 的引用起点、`u64::MAX` 溢出上限及 `field number` / `byte/character offset` 文案；
- 文件打开/目录错误使用小写 `no such file` / `is a directory`，且不做 GNU shell-escape 文件名引用（空格、`:`、引号、`$`、`*`、高位字节等）；
- 字段分隔符等于记录终止符（如 `cut -d $'\n' -f2`）时，GNU `cut_fields` 有缓冲首字段/末尾换行/非分隔行的流式行为，旧实现按普通行处理完全不一致；
- `-z`（NUL 记录终止符）下，记录在物理 EOF 前以字段分隔符结尾且选中其后的空字段时，GNU 因 `prev_c == line_delim`（0）抑制末尾 NUL，旧实现会多输出一个 NUL。

## 修改内容

### 1. `apps/src/shell/cut.rs`（787→1202 行，MD5 `7af4a025b30095f3f78575a7b7f17380`）

1. **GNU `--help` 原文**：`CUT_HELP` 替换为 GNU coreutils 8.32 在 `LC_ALL=C` 下的完整帮助（1847 字节，MD5 `6f50710690b7697da30a915e7adfa0b4`，与 `/usr/bin/cut --help` 逐字节一致）。
2. **列表 token 引用 `quote_to`**：按 GNU `quote()` 的 C locale 规则实现单引号包裹、`'`/`\`/控制字符的 C 转义与三位八进制，用于 `set_fields` 错误 token（如 `1a` 只报 `'a'`、`1.0,2` 报 `'.0,2'`、控制字符/tab/换行转义）。
3. **`parse_list` 移植 GNU `set_fields`**：
   - `MAX_POS` 提升为 `u64::MAX`，实际可接受上限为 `u64::MAX-1`（值等于 `u64::MAX` 或累积溢出报 too large）；
   - 处理 `-0`（invalid decreasing range）、`1- 2`（空白结束开区间再解析 2）、`1-2 `（尾部空白使后续空项报 fields are numbered from 1）、`- 1`（invalid range with no endpoint: -）、`1--2`/`1-2-3`（invalid field range）、非法 token 从首个坏字节起引用、`TooLarge` 只截取连续数字段；
   - `CutLine` 中位置/字段号自增改为 `saturating_add`，避免超大位置回绕；
   - 错误诊断统一为 GNU 文案：`field number` / `byte/character offset` + `quote_to` + ` is too large`，`invalid field value` / `invalid byte/character position`，空端点 `invalid range with no endpoint: -`；保留 `MAX_RANGES=32` 固定上限。
4. **同等分隔符流式路径**：新增 `CutByteSrc<'a>`（内存切片或 fd、单字节 pushback、`pos()`、`copy_to()` 支持 fd `lseek` 重放）与 `cut_fields_same_delim`，直接移植 GNU `cut_fields` 在 `delim == term` 时的算法：`buffer_first_field = suppress ^ !print_kth(1)`、首字段缓冲与非分隔行打印、末尾换行/空字段/EOF 判定、自定义 `--output-delimiter`；`cut_mem` 与 `cut_fd` 顶部在字段模式 `delim == term` 时分派到该函数。
5. **GNU shell-escape 文件名引用**：新增 `file_error` 与 `put_filename`，模拟 GNU `quotef`（`shell_escape_quoting_style` + colon 强制引用）：安全普通名裸输出；空格、`:`、`!`、`"`、`$`、`&`、`()`、`*`、`;`、`=`、`<`、`>`、`[`、`^`、`` ` ``、`|`、`?`、`\`、控制/高位字节、首字符 `#`/`~`、孤立 `{`/`}` 等按 GNU 规则引用；仅含撇号且其余字节兼容时用双引号（如 `"a'b"`）；高位/控制字节用 `''$'...'` 分块；文件打开/目录错误改用 `No such file or directory` / `Is a directory`，`err_read` 保持 `cut: <name>: read error`。
6. **`-z` EOF 尾部空字段终止符**：`CutLine` 增加 `delim_count` 计数；在字段模式下若 `term == 0`、`delim != term`、记录无终止符（`!has_nl`）、记录恰好以一个分隔符结尾（`at_field_start` 且 `delim_count == 1`）且 `suppress ^ !selected(1)` 为真（GNU 的 `buffer_first_field` 路径），抑制末尾 NUL，对齐 GNU `prev_c == line_delim` 判定。

### 2. `scripts/shell-exec-selftest.rs`（18418→18534 行，MD5 `f97a98049d067987b5cf6e3ec37a8016`）

- 更新 2 条旧文件错误断言为 GNU 文案：`cut.missing` → `cut: /nope_cut: No such file or directory`，`cut.dir` → `cut: /: Is a directory`。
- 新增 `test_shell_posix_642_cut_gnu_parity`（1 条夹具 + 62 条差分用例，共 63 项检查，main 中紧随 641 注册）：覆盖 `--help` 字节数/尾行/Mandatory 行、列表解析 22 项（空白/非法字符/溢出/引用/空项）、文件名 shell-escape 8 项（空格、`:`、单双引号、`$`、`*`、UTF-8、目录）、同分隔符 `-d $'\n'` 13 项（stdin/文件、`-s`、`--output-delimiter`、空输入）、`-z` EOF 空尾部字段 16 项（stdin/文件、无 NUL 结尾、有 NUL 结尾、`-s`、新分隔符与输出分隔符）。期望均由 GNU coreutils 8.32 `LC_ALL=C` 实测并与 nsh 探针逐字节核对。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警。
- **探针差分矩阵**（`/tmp/g642`，nsh 探针与 GNU coreutils 8.32 `LC_ALL=C` 同夹具同命令，stdout+stderr+rc 逐字节比较）：
  - `cutdiag.cases` 106 项：104 项一致，2 项差异均为有意保留的 `cut --version` / `cut --ve` 的 nsh 品牌串；
  - `cutdata.cases` 117 项：117/117 一致；
  - `same.cases` 67 项（含大量 `-d $'\n'`、`-z -d ''`）：67/67 一致；
  - `zdry.cases` 54 项：54/54 一致；
  - `zempty.cases` 7 项：7/7 一致；
  - `fuzz.py` 498 项随机 `-b/-c/-f` 选项与夹具组合：498/498 一致；
  - `-z` 专项随机矩阵 630 项（19 种含 NUL/缺失末尾 NUL/空字段输入 × 5 种分隔符 × 21 种列表 × `-s`/`--output-delimiter` 组合）：630/630 一致；
  - 合计 1479 项比较，1477 项逐字节一致，余 2 项为上述 `--version` 品牌差异；`cut --help` 1847 字节与 GNU 原文 MD5 完全一致。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9692 checks，0 failures**（641 批 9629 → 9692，+63）。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9692/0）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `cut --version` / `cut --ve` 保持 `cut (Novus OS nsh) 1.0` 品牌串（有意不与 GNU version 正文一致），`--help` 已与 GNU 8.32 逐字节一致。
- 字段列表仍保留 `MAX_RANGES=32` 固定区间上限（GNU 动态扩容）；分段数超过上限时按既有提示报错。
- 文件读取中错误 `cut: <name>: read error` 保持既有文案（未模拟 GNU 的 `error reading` 细分类）；未对非常规 fd/不可 seek 输入做 GNU 同等的非 seek fallback 专项差分。
- 差分探针基于 MemFS/C locale 单字节语义；未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。`+`/`-` 选项排列与 GNU getopt 置换行为沿用既有实现（本批未改动选项层）。
