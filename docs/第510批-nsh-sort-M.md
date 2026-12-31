# 第 510 批：nsh `sort` 新增 `-M/--month-sort`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch510.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 70`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 509 批 `dfa4ae7b806a12cd54c97dc8071e8981c011c5fa`（`nsh: sort 新增 -V/--version-sort`）。

## 修复与功能

### `sort`：补齐 `-M/--month-sort`（含键修饰符 `M`）

- 文件：`apps/src/shell/sort.rs`（1973 行、56034 B，MD5 `734b3a5d16b14a06e33313c06708a1b6`；`+92/-10`）。
- 此前 `sort -M`、`sort --month-sort` 与 `-k2,2M` 均报 `invalid option -- 'M'` / `stray character in field spec`。现按 GNU coreutils 8.32 `src/sort.c` 的 `getmonth` / `monthtab` 实现：
  - `month_value`：跳过前导空白（空格/Tab 等 `is_blank` 字符），把接下来 3 个字节按 ASCII 大小写不敏感匹配英文月份缩写（`JAN`=1 … `DEC`=12），不足 3 个字符或前缀未知返回 0（未知）；第 3 个字母之后的内容全部忽略，因此 `JANUARY`、`JANX`、`JAN1`、` DEC-25` 均可识别，`JA`/`FOO`/空行/数字为未知。
  - `cmp_month`：仅比较 `month_value(a) - month_value(b)`；月份相同时返回 0，交给现有键链/整行 raw last-resort 比较或 `-s` 稳定次序。
  - 全局 `-M`、长选项 `--month-sort`、键内 `M` 修饰符全部接通；与 `-n/-g/-h/-V` 冲突沿用 nsh 既有“后出现的排序选项生效”规则并清除其余排序标志（解析处互斥清除 `month`）；`-r/-u/-s/-c/-C/-k/-t` 通过现有比较入口自动生效。更新模块文档、`SORT_USAGE` 与 `--help` 的 `-M, --month-sort` 行。

## 验证

- `scripts/shell-exec-selftest.rs`（7387 行、446389 B，MD5 `3caf818d28617779f04fadc71af947eb`；`+55/-1`）：main 增加 `test_shell_posix_510(&mut h)` 调用，函数末尾新增 25 项 `h.expect`，同步更新 `SORT_USAGE` 常量；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3613 checks, 0 failures`（上一批 3588，`/tmp/sel510_run1.log`）。
  - 用例覆盖：混合大小写/未知行/空行/前导空格排序（`\nfoo\nfoo\nJAN\njan\nFEB\nMAR\nAPR\n  sep\nDEC\n`）、前缀与前 3 字母后截断（`JAN/JANX/JANUARY/janx`、`JAN1/JAN9/FEBxx/FEB/DEC-25`）、12 个月全序、前导空白、未知值走 raw 次序、`-Mc` 有序/乱序、`-MC` 静默、`-Mr`、`-Ms` 稳定保留 `Jan` 在 `JAN` 前与默认 raw tie-break 的 `JAN` 在 `Jan` 前、`-k2,2M` 与 `-k2,2Mr`、`--month-sort`、`-Mu` 去重（`JAN/jan/JANX` 合并为 1 行）、`--month-sort=1` 诊断、`--help` 行与 `--version`，以及 `-M/-n`、`-M/-V`、`-k2,2Mn/nM` 的后者生效。
  - 所有正常排序与 unique/check 用例的期望输出均用宿主 GNU coreutils 8.32 `LC_ALL=C sort -M...` 实跑对照；比较函数按 coreutils 8.32 `getmonth` 逐条对齐。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan510.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh510_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost510.log`），其中 `shell-exec-selftest.sh` 9.075s 通过且为 `3613 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem510.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc510.log`）。

## 已知边界

- 与 GNU 8.32 的差异：GNU 把 `-M` 与 `-n/-g/-h/-V` 视作互斥并报 `options '-Mn' are incompatible`（rc=2），nsh 延续第 506/508/509 批约定采用“后出现者生效”。
- 月份匹配只覆盖英文 12 个月缩写（与 C locale 的 GNU `sort -M` 一致），不含本地化月份名；超过 3 字母的月份名只按前 3 字母归类；未实现 `-R/--random-sort`、`--debug`、`--files0-from`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #509 已交付、等待验收；nsh `awk` 仍缺。