# 第 517 批：nsh `od` 实现 `--traditional` 旧式 OFFSET/LABEL 操作数、兼容模式限制与 GNU 传统短格式别名

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch517.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 77`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 516 批 `49247a67d0ba8e97c1515eba58a13d22421f2aac`（`nsh: od 新增浮点类型 f/-f 并修复多类型字段对齐`）；上一轮无冲突、无未推送半成品。

## 修复与功能

### `od`：`--traditional` 旧式 OFFSET/LABEL 操作数与地址样式

- 文件：`apps/src/shell/od.rs`（2178 行、67771 B，MD5 `00f3c448f6036272e028a7b864383dd6`）；`scripts/shell-exec-selftest.rs`（7901 行、483949 B，MD5 `03a7354e2415c1479dcab0ad1bee26ca`）。
- 之前 `od` 把旧式操作数统统当作文件名：`od --traditional file 4 100`、POSIX 旧式 `od file +4` 都会尝试打开 `4`/`100` 报 `No such file or directory`。现按 GNU coreutils 8.32 `od.c` 的 `parse_old_offset` 与 operand 处理分支实现：
  - `parse_old_offset`：跳过可选前导 `+`；`0x`/`0X` 前缀按十六进制，其余按八进制；支持单个后缀 `b`（×512）或 `B`（×1024）；拒绝非法数字、非法字符、空串、溢出及带 `.` 的输入（GNU 8.32 帮助虽提到 `.`，实际一律按非法操作数拒绝，本实现与实跑一致）。
  - 操作数解析：`--traditional` 下按 GNU 三分支处理 1/2/3 个操作数——单操作数允许 `+OFFSET`；双操作数在传统模式下若两者都能解析为旧偏移则视为 `OFFSET LABEL`，否则把第二个数字当作 `OFFSET`、第一个保留为文件；三操作数在传统模式下视为 `FILE OFFSET LABEL`。非传统模式仅在未使用现代选项（`!modern`）时启用 POSIX 旧式 `FILE [[+]OFFSET]`，使用了 `-N`/`-t`/`-j`/`-A`/`-v`/`-w`/`-S` 或现代长选项后不再把尾部数字当偏移。`--help`/`--version` 跳过操作数校验。
  - 兼容模式限制：`--traditional` 解析后仍多于一个文件时报 `od: extra operand '<ops[1]>'\nod: compatibility mode supports at most one file\nTry 'od --help' for more information.\n` 并返回 rc=1（报错引用的操作数字符串与 GNU 一致：`extra`、2 偏移加额外参数时引用原始 `ops[1]`）。
  - 地址样式：新增 `AddrStyle::{Std,None,Paren,Label}`。无 LABEL 时保持 `-A` 设置的标准/空地址；有 LABEL 时按 GNU `format_address_label` 输出 `标准地址 (伪地址)`，伪地址 = 首个打印字节对应地址 + `LABEL - OFFSET`（回绕减法），每块递增；`-An` 与 LABEL 同时出现时 GNU 强制改回八进制并输出 `(真地址)` 括号形式，本实现同样处理。多类型第二行起地址缩进仍按普通 `addr_len`（不含 LABEL 宽度），与 GNU 一致；`--strings` 地址行也接入同一地址样式。

### `od`：GNU 传统/过时短格式别名

- 按 GNU `od.c` `CASE_OLD_ARG` 表补齐/核对过时格式短选项：`-D` = `u4`、`-e`/`-F` = `fD`（double，GNU 源码 `case 'F'` 贯穿到 `'e'`，实跑 `-F` 与 `-e` 均按 8 字节 double 输出）、`-H`/`-X` = `x4`、`-I`/`-L` = `dL`、`-O` = `o4`、`-B` = `o2`、`-h` = `x2`；既有 `-a/-b/-c/-d/-f/-i/-l/-o/-s/-x` 保持不变。

### `--help` 与模块文档

- `--help` 首部补充 GNU 第二、第三形式用法行：`od [-abcdfilosx]... [FILE] [[+]OFFSET[.][b]]` 与 `od --traditional [OPTION]... [FILE] [[+]OFFSET[.][b] [+][LABEL][.][b]]`；增加 OFFSET/LABEL 语义与 `0x`/`b` 后缀说明行及 `--traditional` 选项说明（首行 `Usage: od [OPTION]... [FILE]...` 保持不变）；模块顶部文档同步说明 `--traditional` 与过时短别名。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_517(&mut h)` 调用，新增 42 项 `h.expect`（setup 与 41 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3873 checks, 0 failures`（上批 3831，`/tmp/sel517_run3.log`）。
  - 用例覆盖：`--traditional` 下 `OFFSET LABEL` 在八/十/十六进制地址与 `-An` 括号地址、`-N0` 空输出地址、多类型 `-tx1 -tc` 第二行缩进、伪地址小于偏移/回绕、单 `OFFSET` 八进制及 `+`/`0x`/`+0x`/`00`/`+10` 写法、`-tc` 字段间距、传统 stdin 带 LABEL 与仅 OFFSET、无现代选项的 POSIX `od file 4` / `od file +4` 旧语法；兼容模式 `extra operand` 诊断（两个文件、四个操作数、非法八进制 `8`、`0x`、`abc`、带点 `4.`）与 `2b` 跳过越界 `cannot skip past end of combined input`；过时短别名 `-D/-e/-F/-H/-X/-I/-L/-O/-B/-h` 输出与 GNU 逐字节一致；`--help` 三形式与 OFFSET/LABEL 说明行 grep 检查。所有期望输出来自宿主 GNU coreutils 8.32 `od` 实跑按字节生成（`/tmp/odt.bin` = `0123456789ABCDEF`、`/tmp/od8.bin` = `01..08`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan517.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`NSH_BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh517_build3.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost517b.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3873 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem517.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc517.log`）。

## 已知边界

- `od` 仍不支持 GNU x86_64 的 16 字节 `long double`（`fL`/`f16`）：明确返回 `this system doesn't provide a 16-byte floating point type` 诊断，不做错误近似。
- 传统偏移的 `.` 后缀按 GNU 8.32 实际行为（拒绝）处理，不按帮助文本推断。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
