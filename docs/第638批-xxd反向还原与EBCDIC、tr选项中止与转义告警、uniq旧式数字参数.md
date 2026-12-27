# 第 638 批：`xxd` 反向还原 `-r` 与 EBCDIC `-E`、`tr` 选项中止/转义告警、`uniq` 旧式 `-N`/`+N`

日期：2026-12-27

## 上游同步

开工执行 `git fetch upstream main`，`upstream/main` 从第 637 批的 `d33c7c4` 前进到 `ba89a01`，共 8 个提交：

- `2e3a90c feat(arm64): portable UEFI surface, ARM64 entry and CI portability gate`
- `12bb05b style(arm64): clang-format the ARM64 entry and follow the moved uefi.h`
- `a60027c fix(build): exempt the ARM64 targets from the x86 toolchain guard`
- `ea29944 Merge pull request #80 from chen-xin-Liam/feat/arm64-port-baseline`
- `b260522 docs(acceptance): add a test guide and close 30 evidence-backed items`
- `8b7e655 Merge pull request #81 from chen-xin-Liam/feat/acceptance-batch4`
- `1b67fc0 docs(acceptance): close 30 more items across BSOD, filesystem and test engineering`
- `ba89a01 Merge pull request #82 from chen-xin-Liam/feat/acceptance-batch5`

`git merge --no-ff upstream/main` **无冲突**，提交 `0ca2d1c`（`merge upstream/main into fix/nightly-bugfixes (batch 638 sync)`，父 `2825fb4`、`ba89a01`）。上游带来 `arch/arm64/*`、`include/uefi/uefi.h` 迁移、`scripts/arm64-portability.sh`、`scripts/check_arm64_image.py`、`docs/测试指南.md`、`docs/ARM64 移植说明.md` 等，未改 `apps/src/shell`，与本批无交集。

## 本批方向

用差分扫描把 617–637 批未逐项核对的 shell 文本工具（tr、expand、unexpand、fold、paste、comm、join、cut、uniq、seq、rev、tac、strings、od、xxd、truncate、fmt、factor、sum、cksum、basenc）与 GNU coreutils 8.32 / vim xxd v8.2.3600 做一次系统比对（`LC_ALL=C`，stdout+stderr+rc 逐字节）。扫描结果：expand/fold/paste/comm/join/cut/seq/rev/tac/fmt/factor/sum/cksum/basenc/od 0 差异；strings 仅多一行 binutils “supported targets”（忽略）；truncate 仅 `ls -l` 展示格式（非命令问题）；expand/fold/uniq 的 “no such file” vs GNU “No such file or directory” 为全仓既有文案差异（不动）。**真实缺口集中在 tr、xxd、uniq 三个命令**：xxd 的 `-r`/`-E` 尚未实现（第 631 批明确返回 “not supported”），tr 有 4 项差异（选项遇操作数不中止、`-A`、结尾反斜杠与 `\400`/`\777` 告警、`parse_set` 非 GNU 结构），uniq 缺过时 `-N`/`+N`。本轮把这 3 个命令补齐并对齐。

## 修改内容

### 1. `apps/src/shell/xxd.rs`（1023 → 1260 行，MD5 `02bdfbb1aa16f4ddf4a5ebcbeafb41e2`）

以 vim `xxd.c` v8.2.3600 为参考，删除第 631 批的 `unsupported()`：

1. **`-r` 反向还原 / 补丁模式**（`run_reverse`，逐行移植 `huntype()`）：
   - 普通带地址 dump（含 `-c/-g/-u/-d/-e/-b/-o` 产生的 dump）、`-p` 纯十六进制（跳过空格/`\t`/`\n`；所有模式全局跳过 `\r`）、乱码行逐行跳过、不完整末行与孤立半字节按 GNU 处理。
   - `-s` 作为基址（支持负数、`0x` 十六进制、正负十进制）；地址列跳变时向前补 `\0`；文件输出可 `lseek` 时回跳原地补丁（输出以 `O_WRONLY|O_CREAT` 打开、**不截断**，非反向模式仍 `O_TRUNC`）；stdout 等不可 seek 输出回跳报 `xxd: Sorry, cannot seek backwards.` 并返回 5。
   - `-c 0` 恢复该模式默认列数 16（同 GNU）；`-c` 负数或 >256 报 `xxd: invalid number of columns (max. 256).`。
   - `-r` 与 `-e`/`-b`/`-i` 组合报 `xxd: Sorry, cannot revert this type of hexdump` 并返回 255；`-l`/`-o`/`-a` 在反向模式被忽略（同 GNU）。
   - 新增单字节读取 `ByteIn::next_byte` 与 `hex_val()`；结束按 `out.failed`→3、输入错误→2、成功→0 返回。
2. **`-E` EBCDIC 字符列**：新增 `ETOA64: [u8; 192]` 表（vim `xxd.c` 的 `etoa64[]`，ASCII 64–255 → EBCDIC 码）；`write_ascii` 在 `ebcdic` 下 `b<64 → '.'`，否则 `ETOA64[b-64]`，仅当结果 `>31 && <127` 显示否则 `.`。只影响 Normal/Bits/Endian 的字符列，`-p`/`-i` 不受影响。

### 2. `apps/src/shell/tr.rs`（约 740 → 1092 行，MD5 `ae2b4f19341a61a6e59010b94237d038`）

以 GNU coreutils 8.32 `src/tr.c` 为参考：

1. **选项遇首个操作数即停**（GNU optstring 前导 `+`）：`tr a -b` 把 `-b` 当 SET2、`tr a b -- c` 把 `--` 当操作数；新增 `only_operands` 状态机。
2. **`-A`**（AIX 兼容选项，空操作）加入短选项解析。
3. **`--help` 换 GNU 8.32 原文**（argv0=`tr`，2565 字节），补全 `-c/-C/-d/-s/-t` 各段、字符类/等价类/`[c*n]` 说明、四行 GNU 链接。
4. **转义解析 `unquote` 重写**（配合 `EStr { b, esc }`，上限 `MAX_ESPEC=2048`）：`\\ \a \b \f \n \r \t \v`；八进制 1–3 位，三位值 ≥256 时按 GNU 告警
   `tr: warning: the ambiguous octal escape \<ddd> is being interpreted as the 2-byte sequence \0<d1d2>, <d3>` 并只消费两位（第三位作普通字符）；结尾孤立 `\` 告警 `tr: warning: an unescaped backslash at end of string is not portable` 且输出未转义 `\`；其他 `\c` 输出 `c` 并标记为转义字节（不参与 `[c*n]`/范围等构造）。
5. **`parse_set` 按 GNU `build_spec_list` 重写**（新增 `put_printable_char/str`、`star_digits_closebracket`、`find_bracketed_repeat`/`RepRes`，删除旧 `read_char`/`parse_class`）：
   - 字符类 `[:name:]`、等价类 `[=c=]`：空名报 `missing character class name '[::]'` / `missing equivalence class character '[==]'`；非法类名按 GNU 回退到 `[c*n]` 或报 `invalid character class '<printable>'`；等价类操作数非单字符报 `equivalence class operand must be a single character`。
   - 重复构造 `[c*]`/`[c*n]`：计数支持八进制/十进制，非法或溢出报 `invalid repeat count '<digits>' in [c*n] construct`，无界重复沿用既有 `n_indefinite`/`unbounded_pos` 逻辑。
   - 范围 `a-z` 端点反向报 `range-endpoints of '<c1>-<c2>' are in reverse collating sequence order`；被转义的字符（`a\-z`、`\--a`、`\[a*3]` 等）不再当构造成员。
   - 类/等价类后紧接 `-z` 的旧测试改为 GNU 行为：`tr '[:alpha:]-z' X` 合法 rc=0（旧版报 “range cannot use a character class endpoint”）。

### 3. `apps/src/shell/uniq.rs`（952 → 993 行，MD5 `b0ce16cc6a0c201d81d09833db6bfa5b`）

对齐 GNU `uniq` 过时数字语法（POSIX 之外但 GNU 保留）：

1. **过时 `-N`**：短选项簇里的数字按十进制累加进 `skip_fields`（`-1`、`-2`、`-12`、`-1c`、`-c -1` 等）；`-f/--skip-fields` 设置值后置 `sfo_new`，其后首个数字从 0 重新累加（`-f1 -2` → 跳过 2 字段；`-1 -2` → 跳过 12 字段）。
2. **过时 `+N` 操作数**：全十进制数字的 `+N` 参数作为 `skip_chars`（同 `-s N`），不再当文件名；`--` 之后仍按文件名处理（`!only_operands`）。

### 4. `scripts/shell-exec-selftest.rs`（16298 → 16595 行，MD5 `d5ddfc074aa58f9c213b1c768db99efc`）

新增 `test_shell_posix_638_xxd_reverse_tr_uniq_obsolete`，**95 项** `xxd638.* / tr638.* / uniq638.*` 用例（全部先在探针核对并由 `/usr/bin/xxd`、`/usr/bin/tr`、`/usr/bin/uniq` 在 `LC_ALL=C` 下交叉校验一致后落为期望）：

- `xxd638.*` 52 项：`-E` 13 项（`-E`/`-g 4`/`-e`/`-b`/`-p`/`-i`/`-c 5`/`-u`/`-a`/`-l 4`/`-s 3`/`-d`/`-o 0x10`）；`-r` 成功路径 26 项（普通 dump、`-c 4`、`-p` 含空格/制表/乱码/空输入/部分行/`\r\n`/地址列混 ASCII、gap 前跳补零、`-s` 负数/0x10/4、`-e`/`-b`/`-d`/`-u` 产生的 dump、`-l` 忽略、`-o 0x10` dump、`-c 0` 默认列数）——输出写到文件再 `xxd -p` 转纯 ASCII 以便比对；`-r` 文件补丁 8 项（新文件、`-p`、原地覆盖、扩展、回跳、负 `-s`、gap 补零、`-r -b` 类型错误）；错误路径 5 项（`-r -e`/`-r -b`/`-r -i`/include dump 报 255、`-c 300`）。
- `tr638.*` 25 项：选项中止（`a -b`、`a b -- c`、`-d a -b`、`-d a --`、`a --help`）、`-A`/`-Ac`、`--help` 全文、结尾 `\` 两种、`\400`/`\777` 告警、合法八进制、转义字符（`a\-z`、`\--a`、`[a\*3]`、`\[a*3]`）、`[:*]`/`[:a*]`/`[::]` 回退、`[=ab=]`/`[==]`/`[::]`、非法重复 `[a*09]`/`[a*`、类后接 `-z`。
- `uniq638.*` 18 项：`-1`、`-2`、`-10`、`-0`、`-f1 -2`、`-1 -f2`、`-1 -2`、`-12 -c`、`-1c`、`-c -1`、`+1`、`+2`、`+0`、`+1 -c`、`-s2 -1`、`-1 -s2`、`--skip-fields=1 -2`、`-1 --count`。
- 同时把 3 条被新能力推翻的旧断言更新为 GNU 行为：`tr.class_range_error` → `tr.class_range_followed_by_dash`（rc=0 输出 `XXXX0`）；`nxxd.unsupported_r` → `nxxd.reverse_roundtrip`（`xxd f.bin | xxd -r > out.bin; xxd -p out.bin` → `68656c6c6f20776f726c64`）；`nxxd.unsupported_E` → `nxxd.ebcdic_E`（验证 EBCDIC 字符列）。

## 验证

- 上游同步：`upstream/main=ba89a01`，merge 提交 `0ca2d1c`，**无冲突**。
- nsh release 构建：`BUILD_RC=0`，仅既有 5 条 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`xxd.rs`/`tr.rs`/`uniq.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-638.log`）。过程中新增的 1 条 `xxd.rs` `n3` 未读 warning 已改 `let mut n3: i32;` 消除。
- GNU 差分（探针 `/home/user/.novus-tools/novus-probe` 按 638 代码重建，参考侧 `LC_ALL=C`）：
  - tr 全量差分 `sweep_tr.py`：**79/79 一致**（含 `--help` 全文、选项中止、`\400`/`\777`/结尾 `\` 告警）。
  - xxd `-E`：**13/13 一致**；xxd `-r` stdin：**35 项中 34 一致**（余 1 项为 nsh 255 字节行上限无法构造超长输入，非行为差异）；xxd `-r` 文件：**9/9 一致**。
  - uniq 35 项：**32 一致**，其余 3 项仅差既有 “no such file” vs GNU “No such file or directory” 文案（全仓既有差异，不动）。
- `bash scripts/shell-exec-selftest.sh`：**8941 → 9036 checks（+95），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- `bash drivers/reference/tests/run-all.sh`：**all driver tests passed**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS / 0 FAIL**。
- 本批无 UI 改动，未做 QEMU 截图。

## 已知边界

- 宿主机没有 GNU `column`，该命令未做 GNU 对照（沿用既有实现）。
- 宿主机 `strings` 比 binutils 多一行 “supported targets” 的差异未处理（非命令行为问题）。
- nsh `run_line` 单条脚本 255 字节上限：`xxd -r` 反向模式解析超长 dump 行这一项无法在 selftest/探针中直接构造（探针差分 1 项因此未测），真实 shell 输入路径按代码逻辑与 GNU `huntype()` 一致。
- `uniq` 文件不存在等错误提示用 nsh 既有文案 “no such file” 而非 GNU “No such file or directory”（全仓既有约定）。
- `uniq` 过时 `+N` 操作数只识别纯十进制数字（未实现 GNU `xstrtoumax` 的空白/加号容忍等边角）；`--` 之后的 `+N` 作文件名。
- `tr` 的 `--version` 输出 nsh 品牌串（既有约定）；`--help` 按 argv0=`tr` 的 GNU 原文（2565 字节）逐字节一致。
- `xxd -r` 反向模式仅支持普通 dump 与 `-p` 纯十六进制（与 GNU 相同，`-e/-b/-i` 的 dump 会报 255 拒绝），不含二进制/位模式反向。