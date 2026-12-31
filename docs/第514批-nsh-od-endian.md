# 第 514 批：nsh `od` 新增 `--endian`、`--help/--version`、传统有符号格式与 `-t a` 高位屏蔽修复

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch514.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 74`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 513 批 `e4c4f0b686d1c6a6673a6a3124e75801fe0d9d17`（`nsh: od 新增 -S/--strings 可打印字符串转储`）。

## 修复与功能

### 1. `od --endian={big|little}` 字节序交换

- 文件：`apps/src/shell/od.rs`（1575 行、48647 B，MD5 `4eb1846f3caa29566cc5d6b4e3d0d00b`；`+150/-10`）。
- 此前 `--endian` 报 `unrecognized option`。现按 GNU coreutils 8.32 实现：
  - 长选项必需参数，支持 `--endian=big`、`--endian=little`、分写 `--endian big` 及 GNU 唯一前缀 `b`/`l`；大小写敏感，非法值报 `od: invalid argument '...' for '--endian'` 并列出 `Valid arguments are:\n  - 'little'\n  - 'big'\n` 与 Try help；空值报 `od: ambiguous argument '' for '--endian'`；缺参数沿用 `option '--endian' requires an argument`。重复指定后者生效。
  - `Plan` 新增 `swap`，按宿主字节序设置（x86_64 小端下 `big` 需交换、`little` 不交换）；仅在格式化数值类型（`d/u/o/x`）且字段尺寸 >1 时反转字段内字节，`a/c` 单字节类型与 `-S/--strings` 不受影响；对尾部不足一个字段的零填充按 GNU `PRINT_FIELDS` 规则连同字段整体反转（如 5 字节文件 `--endian=big -tx4` 得到 `01020304 05000000`）。`-j` 跳过与 `-N` 限长在交换前生效，重复块抑制仍比较原始输入块。
  - 更新 `--help` 文本中的 `--endian={big|little}` 行。

### 2. 补齐 `od --help` 与 `--version`

- 此前 `od --help` / `--version` 报 `unrecognized option`。现解析器识别两个无参长选项并存入 `Plan`，`cmd_od` 在创建 `SourceState`、跳过输入与打开文件之前直接输出并 rc=0，因此 `od /nope --help`、`od /nope --version` 不会被缺失文件干扰；`--help=1` / `--version=1` 报 `option '--help' doesn't allow an argument` 类错误。
- `--help` 输出 Usage、功能说明、`-A/-j/-N/-S/-t/-v/-w`、`--endian`、`--help/--version`、传统格式别名及 TYPE/SIZE 说明；`--version` 输出 `od (Novus OS nsh) 1.0`。

### 3. 传统有符号别名与 `-t` 尺寸字母/直接拼接

- 新增 GNU 传统短选项：`-s` = `-t d2`、`-i` = `-t d4`（decimal ints）、`-l` = `-t d8`（decimal longs）；此前分别报 `invalid option`。
- `parse_type_arg` 支持整数尺寸字母 `C`(1)/`S`(2)/`I`(4)/`L`(8)（如 `-t dC`、`-t xS`、`-t xI`、`-t xL`）；`aC`/`cS` 等仍按 GNU 报 `invalid character 'C' in type string 'aC'`，未知字母 `dQ` 报 invalid character，数字 `d9` 仍报 9-byte integral type 不支持。
- 支持 GNU 的连续类型规格直接拼接写法（`-t dCdS`、`-t d2u2`），在尺寸字母/数字后遇到下一类型起始字母继续解析，不再误报 invalid character；逗号分隔的既有扩展保留。

### 4. 修复 `od -t a` 命名字符未忽略最高位

- 发现并修复真实兼容性 bug：GNU `od -t a` 的 named character 规定忽略最高位（`0xff` 应显示 `del`、`0x80` 应显示 `nul`），而此前 `named_repr` 直接按原字节索引，导致 `0xff` 输出 `377`、`0x80` 输出 `200`。现入口先执行 `b & 0x7f` 再映射名称/空格/可打印字符/`del`，与 GNU `od -An -ta` 实跑一致。

## 验证

- `scripts/shell-exec-selftest.rs`（7713 行、466927 B，MD5 `c7fb486913319ab3635a5a26a80c21fe`；`+98/-0`）：main 增加 `test_shell_posix_514(&mut h)` 调用，新增 49 项 `h.expect`；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3768 checks, 0 failures`（上批 3719，`/tmp/sel514_run4.log`）。
  - 用例覆盖：`--endian=big/little` 在 `tx2`/`tx4`/`tx1`/`tc`/`t uC`/`t xL` 与 `-S` 下的行为、`-j1`/`-N4`、多文件拼接、`--endian big` 分写、唯一前缀 `b`/`l`、重复后者生效；非法值/大写/空值 ambiguous/缺参数完整文案；`dC/dS/dI`、`xC/xS/xI/xL`、`dC` 与 `dS` 多类型、`dCdS`/`d2u2` 直接拼接、`aC`/`cS`/`dQ`/`d9` 错误、`-s/-i/-l` 别名；`-ta` 对 `0xff`/`0x80` 的高位屏蔽与混合字节；`--help` Usage/关键行/绕过缺失文件、`--version`及绕过缺失文件、`--help=1`/`--version=1` 拒绝参数。
  - GNU 行为对照：上述字节序输出、多类型输出、尺寸字母/别名输出、`-t a` 高位结果及全部错误文案均以宿主 GNU coreutils 8.32 `LC_ALL=C od` 实跑核对。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan514.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh514_build_final.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost514.log`），其中 `shell-exec-selftest.sh` 通过且为 `3768 checks, 0 failures`（`out/ci/host/shell-exec-selftest.sh.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem514.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc514.log`）。

## 已知边界

- `od` 仍未实现浮点类型 `f`/`f4`/`f8`/`f16` 与传统 `-f`、`z` hexl 尾注、`--traditional` 的旧式 OFFSET/LABEL 操作数；逗号分隔类型规格是 nsh 既有扩展（GNU 报 invalid character ','），本批新增的连续拼接写法与 GNU 对齐。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #513 已交付、等待验收；nsh `awk` 仍缺。
