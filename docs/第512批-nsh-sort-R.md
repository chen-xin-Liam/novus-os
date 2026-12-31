# 第 512 批：nsh `sort` 新增 `-R/--random-sort` 与 `--random-source`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch512.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 72`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 511 批 `95a17eb25aaf686096b5ba910493f75e86392707`（`nsh: sort 新增 --files0-from`）。

## 修复与功能

### `sort`：补齐 `-R/--random-sort`、键修饰符 `R` 与 `--random-source=FILE`

- 文件：`apps/src/shell/sort.rs`（2403 行、68895 B，MD5 `c70db878ce9ff7fc161fed7eb5d0b5a8`；`+223/-7`）；`apps/src/shell/md5sum.rs`（873 行，MD5 `5ccfc866999193dc7bf11a3811533a7f`；`+5/-4`，仅把内置 `Md5` 及其 `new/update/finish` 提升为 `pub(super)`、加 `#[derive(Clone)]` 供同 crate 的 `sort` 复用，不改变 `md5sum` 行为）。
- 此前 `sort -R` / `--random-sort` 报 `invalid option -- 'R'`，`--random-source` 报 `unrecognized option`，键内 `R` 报 `stray character in field spec`。现按 GNU coreutils 8.32 `compare_random` / `random_md5_state_init` 实现：
  - 全局 `-R`、长选项 `--random-sort`、键内 `R` 修饰符接通；与 `-n/-g/-h/-M/-V` 冲突沿用 nsh 既有“后出现的排序选项生效”规则并清除其余排序标志（各分支同时清除 `random`）。
  - 随机键比较 `cmp_random`：以 16 字节种子初始化 MD5 状态，比较 `MD5(seed || key)` 的 16 字节摘要（字节序按 `memcmp`）；摘要相同（同键或碰撞）回退到原始键字节 `cmp_raw`，随后走既有键链 / 整行 last-resort / `-s` 稳定 / `-u` 去重逻辑。键切片沿用既有 `key_range`（含键起始前导空白，与 GNU `-k2,2` 一致）。
  - `--random-source=FILE` 与 `--random-source FILE` 读取文件前 16 字节作为种子；重复指定相同路径允许，不同路径报 `sort: multiple random sources specified`（rc=2）。来源缺失/空参数报 `sort: open failed: PATH: No such file or directory`（空参数按 GNU 显示 `''`），不足 16 字节报 `sort: 'PATH': end of file`，目录报 `sort: 'PATH': read error: Is a directory`；`--help`/`--version` 仍优先退出不访问种子文件。
  - 未给 `--random-source` 时不再依赖 `/dev/urandom`：用 RTC 本地时间字段、进程 pid 与进程内递增计数器混合 MD5 生成本次 16 字节种子，使不带参数的 `sort -R` 也能工作且重复调用有差异（非密码学随机源，仅用于打乱顺序）。
  - 更新模块文档与 `--help` 的 `-R, --random-sort`、`--random-source=FILE` 两行；`SORT_USAGE` 原本已含 `R`。

## 验证

- `scripts/shell-exec-selftest.rs`（7522 行、455357 B，MD5 `5b1853084ff8d19bdfaa7723da7d8795`；`+73/-0`）：main 增加 `test_shell_posix_512(&mut h)` 调用，新增 29 项 `h.expect`；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3669 checks, 0 failures`（上批 3640，`/tmp/sel512_run1.log`）。
  - 用例覆盖：固定 16 字节种子（`00..0f`）排序 6 行数据得到 `zeta gamma beta alpha epsilon delta`、重复执行确定性一致、`--random-sort` 长选项、`--random-source FILE` 分写参数、全零种子得到 `epsilon zeta gamma beta delta alpha`、`-k2,2` 与显式键修饰 `-k2,2R` 得到 `x b1 z c2 y a1`、`-k2,2` 分组 `x 1 y 1 z 2`、`-Rs` 同键保留输入次序、`-Ru` 去重得到 `b a`、与 `--files0-from` 组合、同路径重复指定、不同路径重复报错、种子缺失/空参数/不足 16 字节/目录、`--random-source` 缺参数、`--random-sort=1` 不允许参数、`-R -n` 与 `-n -R`、`-k2,2Rn` 与 `-k2,2nR` 的后者生效、无种子回退下的排列与 `-u` 去重，以及 `--help` 两行、`--version` 绕过缺失种子文件。
  - GNU 行为对照：固定种子下的各排序结果、`-k2,2` 分组与键前导空白、`-Rs`、`-Ru`、`--files0-from` 组合、重复/缺失/空参数/短文件/目录/缺参数/不允许参数文案、`--version` 绕过均以宿主 GNU coreutils 8.32 `LC_ALL=C sort -R --random-source=...` 实跑核对；期望值同时用 Python `hashlib.md5(seed + key)` 独立复算。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan512.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh512_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost512.log`），其中 `shell-exec-selftest.sh` 8.859s 通过且为 `3669 checks, 0 failures`（`out/ci/host/shell-exec-selftest.sh.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem512.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc512.log`）。

## 已知边界

- 与 GNU 8.32 的差异：GNU 把 `-R` 与 `-n/-g/-h/-M/-V` 视作互斥并报 `options '-nR' are incompatible`（rc=2），nsh 延续既有约定采用“后出现者生效”；GNU 未给 `--random-source` 时读系统随机设备，nsh 用 RTC/pid/计数器混合 MD5 生成非密码学种子；GNU `--random-source=-` 也是按普通文件 `-` 打开（nsh 同样不把 `-` 当 stdin）。
- 仍受既有 256 KiB / 8192 行容量与 64 KiB 标签区限制；未实现 `--debug`、`--compress-program`、`--parallel` 等。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #511 已交付、等待验收；nsh `awk` 仍缺。