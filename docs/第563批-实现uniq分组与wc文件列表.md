# 第 563 批：nsh `uniq --group` 与 `wc --files0-from` 实现

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`febe591cce3b3041eb645819aca568cf35007a93`（第 562 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 124`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/uniq.rs`：897 行、27397 B，MD5 `20bf67dbf8d6425436577125a04778a0`（+114 行）。
- `apps/src/shell/cmds.rs`：9187 行、314362 B，MD5 `e1e268976dc6c584d87584487d057012`（+380/-4 行）。
- `scripts/shell-exec-selftest.rs`：10495 行、685663 B，MD5 `fc7e23959dc311860a5c251543f363b4`（+100 行）。

## 修复项

1. **`uniq --group[=METHOD]`**：GNU `uniq` 支持按相邻等价行分组输出并插入空记录，此前 nsh 把它当作未知长选项拒绝。现在新增 `group` 状态（`separate`/`prepend`/`append`/`both`，默认 `separate`），支持：
   - `--group` 默认 `separate`，`--group=separate|prepend|append|both` 以及 GNU 唯一前缀缩写（`--group=s`、`--group=b`、`--group=sep` 等）；多个 `--group` 以最后一个为准；
   - `separate` 仅在组间插入一个空记录，`prepend` 在首组前加空记录，`append` 在末组后加空记录，`both` 首尾均加且组间仍只有一个空记录；
   - 空输入不输出任何记录；无结尾换行的最后一行仍输出终止符；`-z` 使用 NUL 作为行终止符和分组分隔符；
   - 分组比较复用现有 `-i`、`-f`、`-s`、`-w` 键逻辑；
   - `--group` 与 `-c/-d/-D/-u`（含 `--all-repeated`）互斥，输出 GNU 同款诊断与 rc1；非法/歧义参数输出 `invalid argument`/`ambiguous argument` 与四个有效方法列表；
   - 新增 `run_uniq_group`，不经过去重路径，逐行流式输出同一比较键下的所有原始行。
2. **`wc --files0-from=F`**：此前 `wc` 完全拒绝该选项；现在实现 GNU 8.32 语义：
   - 支持 `--files0-from=LIST` 与 `--files0-from LIST`，`LIST` 为 `-` 时从标准输入读取 NUL 分隔文件名列表；文件列表按 NUL 切分，允许末项无结尾 NUL，空列表输出为空且 rc0；
   - 在打印第一条结果前读取完整名单到固定 arena（64 KiB / 1024 个名字，沿用 `sort --files0-from` 的无分配器做法），按名单中所有常规文件 `stat` 大小之和求列宽；目录、`-` 等非正则项套用最小宽度 7；单名字单数值列宽度 1；
   - 依次处理名单中的文件并累计 `total`；名单中的 `-` 在列表来自普通文件时读取标准输入并显示名字 `-`；名单来自标准输入（`--files0-from=-`）时禁止 `-`，逐条输出 `when reading file names from stdin, no file name of '-' allowed`；
   - 空文件名输出 `wc: <LIST>:<序号>: invalid zero-length file name` 并跳过；缺失文件输出 `wc: <name>: No such file or directory`；目录输出 `wc: <name>: Is a directory` 并打印一行 0 计数；只要名单项数 > 1 就输出 `total`（包括全部失败/空名的名单），rc 按 GNU 保留 1；
   - 列表源不存在/为空参数/为目录：分别输出 `wc: cannot open '<LIST>' for reading: No such file or directory`、`wc: <LIST>: read error: Is a directory` 并 rc1；
   - `--files0-from` 与普通文件操作数混用报 `wc: extra operand '<op>'` + `file operands cannot be combined with --files0-from` + `Try 'wc --help'`（rc1）；缺少参数输出 `wc: option '--files0-from' requires an argument`（rc1）。
3. **新增自测**：`shell-exec` 增加 19 条 `uniq.group.*`/`uniq.dashdash_file` 用例与 19 条 `wc.f0.*` 用例，覆盖默认/四种方法/前缀缩写/组合冲突/非法参数、NUL 列表、空列表、空名、缺失项、目录、stdin 列表、`-` 限制及与普通操作数冲突等。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5605 checks, 0 failures`（上批 5567，+38；日志 `/home/user/.novus-tools/shell-exec-563c.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-563.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-563.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-563.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- GNU coreutils 8.32 差分（`LC_ALL=C`）：
  - `/home/user/.novus-tools/fuzz_uniq563.py`：700 组 `--group` 方法/缩写/组合冲突/`-z`/`-i`/`-f`/`-s`/`-w` 场景 **0 差异**（日志 `fuzz-uniq563.log`）。
  - `/home/user/.novus-tools/fuzz_wc563.py`：33 组列表文件、stdin 列表、空名、缺失文件、目录、`-` 限制、`-c/-l/-w/-L/-m` 与 `total` 场景 **0 差异**（日志 `fuzz-wc563.log`）。
  - 额外 35 组对照中仅 1 组差异：名单里出现含换行的文件名时，GNU 的 `wc: 'a b'$'\n''c'$'\n': ...` shell-escape 引号风格与 nsh 的原始字节诊断不同；文件打开/计数逻辑一致。

## 边界与未完成项

- `uniq` 仍不支持 GNU 长选项缩写（除 `--group`/`--all-repeated` 参数值缩写外）与 `--help`/`--version`；在 `--group` 模式下不应用 `-c/-d/-D/-u`，与 GNU 互斥诊断一致。
- `wc --files0-from` 名单 arena 上限为 64 KiB / 1024 项，超过时输出 `wc: too many file names`/`wc: file name too long`（GNU 动态分配）；含换行等特殊字符的文件名诊断未做 shell-escape 引号；`wc` 普通模式（非 files0）对目录/缺失文件仍保持 nsh 既有的跳过不打印 0 行语义。
- 其他扫描发现但未在本批处理的差异：`nl -b/-h/-f pBRE` 正则编号风格仍报不支持（需要整行缓冲与正则引擎接入）、`fold -w0`/`nl` 等部分非法参数的诊断措辞和 `--help` 链接与 GNU 不同；均属诊断/未实现特性，不影响已支持路径。
- 本批无 UI 改动，未做 QEMU 截图；当前为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。