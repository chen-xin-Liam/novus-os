# 第 513 批：nsh `od` 新增 `-S/--strings`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch513.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 73`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 512 批 `4d10e395050ec52597edb386e234d309e5703e43`（`nsh: sort 新增 -R/--random-sort 与 --random-source`）。

## 修复与功能

### `od`：补齐 GNU 兼容的 `-S/--strings[=BYTES]` 可打印字符串转储

- 文件：`apps/src/shell/od.rs`（1435 行、42158 B，MD5 `0ac0a3678c85ec1b6358017ffe4200a8`；`+335/-5`）。
- 此前 `od -S3 file` 报 `invalid option -- 'S'`，`od --strings file` 报 `unrecognized option '--strings'`。现按 GNU coreutils 8.32 `src/od.c` 的 `dump_strings` 与选项解析实现：
  - `-S BYTES` / `-S3`：短选项必需参数，缺参数沿用既有 `od: option requires an argument -- 'S'` + Try help；`--strings` 为可选参数，不带 `=` 时默认最小长度 3 且**不吞下一个参数**（`od --strings 3 file` 把 `3` 当作文件名），`--strings=3` 正常；`--strings=` 空值报 `od: invalid --strings argument ''`。
  - 数值解析支持十进制、八进制（前导 `0`）、十六进制（`0x`/`0X`）、前导 `+`，以及 GNU 后缀 `b`(512)、`k/K`、`m/M`、`G`、`T`、`P`、`E`、`Z`、`Y`；非法值区分 `od: invalid -S argument 'x'` / `od: invalid --strings argument 'abc'`、`od: invalid suffix in -S argument '1x'` / `od: invalid suffix in --strings argument '1x'`（`0x` 无数字、`08`、`3g` 等也落到 suffix 诊断）、`od: -S argument '...' too large` / `od: --strings argument '...' too large`（溢出与 `3Z`/`3Y` 非零乘溢出）。
  - 只要同时指定了任意显式格式类型（`-c`/`-b`/`-d`/`-o`/`-x`/`-a`/`-t` 等），在打开任何文件前报 `od: no type may be specified when dumping strings\n` 并 rc=1；strings 模式不再自动追加默认八进制类型；`-v`、`-w` 与 `-S` 组合可接受且不影响输出。
  - 字符串算法对齐 GNU：至少 `string_min` 个连续可打印 ASCII（C locale 即 `0x20..0x7e`）且以 NUL 结束的串才输出；先探测 `string_min` 个可打印字节，遇到不可打印（含 `\t`/`\x7f`/`\x80`）就消耗该字节并从其后重试；随后继续读到 NUL 才打印，再遇不可打印则放弃当前串并重试，EOF 前无 NUL 的串不输出；`-S0` 对每个字节/NUL 输出空串与字符（如 `a\0\0\0b\0` 输出偏移 0/2/3/4）；最小长度 1/2/3 等阈值同理。
  - 输出：终止 NUL 后按 `format_address(address - len - 1, ' ')` 打印起始偏移（沿用既有 `-A` 八/十/十六进制 7/7/6 位补零宽度与 `-An` 无地址前缀），后跟一个空格、原样字符串与 `\n`；实现保留控制字符转义分支。`-j SKIP` 先跳过再以 `address=skip` 开始；`-N LIMIT` 在轮首检查 `end < min || end - min <= address`，扫描尾部受 `address < end` 限制；若到达 `-N` 时还没遇到 NUL，按 GNU 用回绕地址打印已累积串（`printf 'hello\0ab\0' | od -S3 -N5` 得 `1777777777777777777777 hello`），`-N2` 不足 min 不输出。
  - 实现方式：新增 `ByteReader` 包装既有 `SourceState`/`read_more`，固定 `fs::IO_MAX` 栈缓冲按需续读并跟踪 `-N` 剩余字节，支持 stdin、多文件无缝拼接与既有缺失文件/目录诊断；新增静态 64 KiB `STRBUF`，无堆分配。超过 64 KiB 的匹配串报 `od: string too long (limit 65536 bytes)` 并 rc=1（与 GNU 动态分配的已知上限差异）。
  - 更新模块文档头说明 `-S BYTES` / `--strings[=BYTES]`。

## 验证

- `scripts/shell-exec-selftest.rs`（7616 行、461109 B，MD5 `350538f39cbe6ef123a40416a8ad4647`；`+95/-0`）：main 增加 `test_shell_posix_513(&mut h)` 调用，新增 50 项 `h.expect`；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3719 checks, 0 failures`（上批 3669，`/tmp/sel513_run3.log`）。
  - 用例覆盖：`-S3`/`-S 3`/`--strings`/`--strings=3` 基础输出、`--strings 3 file` 不吞参数、stdin 与多文件拼接、`-w4 -v` 忽略；`-An`/`-Ax`/`-Ad` 地址格式；`-S2`/`-S3` 对 `AB\tCD\0` 的差异、无 NUL 不输出、NUL 后 EOF 丢弃未终止尾串、`\x7f\x80` 非打印过滤、`-S0` 空串与单字节、`-S1`、长串；`-j2` 偏移、`-N5` 回绕地址、`-N2` 不足 min、`-N6`/`-N7` 边界；`+3`/`03`/`0x3`/`+0x3`/`3K`/`3b` 后缀、重复 `-S` 后者生效；`-Sx`/缺参数/`--strings=`/`1x`/`3g`/`0x`/超长数/`3Z` 各错误文案；`-c`/`-tx1`/`-b` 与 `-S3` 类型冲突及冲突优先于文件打开；缺失文件、缺失后继续处理下一文件、目录读错误。
  - GNU 行为对照：`-S3`/`-An`/`-Ax`/`-S2`/`-S3`/`-S0`/`-N5`/`-N2`/`-j2`、`--strings=`/`--strings=1x`/`--strings=3Z`/`--strings=999999999999999999999`/`-S3Z`、`-c -S3` 与 `--strings 3 file` 均以宿主 GNU coreutils 8.32 `LC_ALL=C od` 实跑核对；`+0x3`、`08`、`0x`、`3g` 等解析边界同对照。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan513.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh513_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost513.log`），其中 `shell-exec-selftest.sh` 通过且为 `3719 checks, 0 failures`（`out/ci/host/shell-exec-selftest.sh.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem513.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc513.log`）。

## 已知边界

- 匹配字符串超过 64 KiB 时会报 `od: string too long (limit 65536 bytes)` rc=1（GNU 动态分配，超大值最终报 memory exhausted）；本批未引入堆分配。
- GNU 对极大合法 `-S` 值（如 `3E`）在尝试分配时可能报 `memory exhausted`，nsh 仅按阈值比较流式扫描，不预分配阈值大小，因此短输入直接无输出 rc=0；`0Z`/`0Y` 视为 0，非零乘 `Z`/`Y` 报 too large。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #512 已交付、等待验收；nsh `awk` 仍缺。
