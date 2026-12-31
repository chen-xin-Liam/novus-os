# 第 508 批：nsh `sort` 新增 `-h/--human-numeric-sort`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch508.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 68`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 507 批 `f652216ab60e0b1e4016a31a6afa105e4218014d`（`nsh: 解除 printf 4096 宽度/精度截断并修复整数精度零填充丢失`）。

## 修复与功能

### `sort`：补齐 `-h/--human-numeric-sort`（含键修饰符 `h`）

- 文件：`apps/src/shell/sort.rs`（1718 行、48239 B，MD5 `e0882b9da3f8e2d0c1cc302c7994fd20`；`+103/-5`）。
- 此前 `sort -h`、`sort --human-numeric-sort` 与 `-k2,2h` 均报 `invalid option -- 'h'` / `stray character in field spec`，而 `sort --help` 的选项摘要里也没有人类可读数字排序。现在按 GNU coreutils 8.32 的 `human_numcompare` 实现：
  - 新增 `human_unit_order`，对应 GNU `find_unit_order` + `traverse_raw_number`：跳过数字后取紧跟的单位，`K/k`=1、`M`=2、`G`=3、`T`=4、`P`=5、`E`=6、`Z`=7、`Y`=8；只有数字部分出现大于 `'0'` 的数字才启用单位（`0K` 单位序 0、`0.5K` 单位序 1）；负数返回负的单位序；仅 `k/K` 大小写等价，`m/g/t/p/e/z/y` 等小写后缀按未知后缀处理；支持 `.5K`、`1.K`、`1KB`/`1Ki` 这类后缀后还有字符的写法（只看数字后第一个字符）。
  - 新增 `cmp_human`：先跳过多余前导空白，比较单位序；单位序相同时调用现有 `cmp_num` 比较忽略后缀的十进制数值（因此 `1536K` 排在 `1.0001M` 前，`2G` 排在 `3000M` 后，与 GNU 一致）。
  - 全局 `-h`、长选项 `--human-numeric-sort`、`-k` 键定义内的 `h` 修饰符全部接通；与 `-n`/`-g` 的优先级沿用 nsh 既有“后出现的排序选项生效”规则并同步清除其余标志；`-u`、`-r`、`-c/-C`、`-s` 等通过现有比较入口自动生效。
  - 更新模块文档、`SORT_USAGE` 与 `--help` 的 `-h, --human-numeric-sort` 行。
- 修复的既有缺口：`sort --help` 只列了 `-n`/`-g`，与 GNU 常用的 `-h` 不对齐，用户按 GNU 习惯写 `sort -h`/`-k2,2h` 直接失败；现在可用。

## 验证

- `scripts/shell-exec-selftest.rs`（7279 行、439939 B，MD5 `f0f29a09ab1d135e98e4f003889b0814`；`+61/-1`）：main 增加 `test_shell_posix_508(&mut h)` 调用（函数末尾新增 25 项 `h.expect`），同步更新 `SORT_USAGE` 常量；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3565 checks, 0 failures`（上一批 3540，`/tmp/sel508_run1.log`）。
  - 用例覆盖：单位序与数值序（`0/0K/1K/1.5K/2K/100K/1536K/0.5M/1M/1.0001M/2M`）、全单位链 `K/M/G/T/P/E/Z/Y` 与未知小写后缀、负数单位序和 `-0K`、小数/科学计数/`.5K`/`1KB`/`1Ki`、`+` 前缀无效数在 `-s` 下的稳定顺序、长选项、`-k2,2h`、`-hr`、`-k2,2h -r`（局部键选项屏蔽全局 `-r`）、`-hc` 乱序/有序、`-hC` 静默、`-hu` 去重（含 `1K/1k` 与 `1K/1KB`）、`-n/-h` 与 `-g/-h` 及键内 `hn/nh` 的后者生效、`--human-numeric-sort=1` 诊断、`--help` 行与 `--version`。
  - 所有正常排序用例的期望输出同时用宿主 GNU coreutils 8.32 `LC_ALL=C sort -h` 实跑对照；算法细节按 GNU 8.32 `src/sort.c` 的 `human_numcompare`/`find_unit_order` 核对。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan508.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh508_build_final.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost508.log`），其中 `shell-exec-selftest.sh` 8.709s 通过且为 `3565 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem508.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc508.log`）。

## 已知边界

- 与 GNU 8.32 的差异：GNU 把 `-h` 与 `-n`/`-g` 视作互斥并报 `options '-hn' are incompatible`（rc=2），nsh 延续第 506 批 `-n/-g` 的约定采用“后出现者生效”；其余 `-h` 比较语义与 GNU 对照一致，包括单位序优先导致的 `1536K < 1.0001M`。
- `-h` 只识别 `K/k M G T P E Z Y`，不支持 GNU 新版的 `R/Q` 单位；未实现 `sort -V/--version-sort`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #507 已交付、等待验收；nsh `awk` 仍缺。
