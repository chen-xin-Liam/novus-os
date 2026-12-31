# 第 511 批：nsh `sort` 新增 `--files0-from`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch511.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 71`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 510 批 `77e3a969b1990718b0ab6d8185aeadfe499589e2`（`nsh: sort 新增 -M/--month-sort`）。

## 修复与功能

### `sort`：补齐 `--files0-from=F`

- 文件：`apps/src/shell/sort.rs`（2187 行、62418 B，MD5 `a332809a3f2ae009ec2c27547b0a79b3`；`+233/-19`）。
- 此前 `sort --files0-from=F` 报 `unrecognized option '--files0-from'`。现按 GNU coreutils 8.32 行为实现：
  - `--files0-from=F` 与 `--files0-from F` 均读取文件 `F` 中的 NUL 分隔输入文件名列表；`F` 为 `-` 时从标准输入读取列表；列表末尾缺少 NUL 的最后一个名字也被接收。
  - 先把全部名字存入独立静态标签区（64 KiB 数据 + 8192 个 span），再统一校验：空列表报 `sort: no input from 'F'`，空名字报 `sort: F:N: invalid zero-length file name`（N 为 1 起始序号），名字 `-` 报 `sort: when reading file names from stdin, no file name of '-' allowed`；校验顺序与 GNU 一致（先校验完整列表，再打开目标文件，所以 `missing\0\0` 先报第 2 项空名字）。
  - 列表来源打开失败：不存在/空参数报 `sort: open failed: F: No such file or directory`（空参数按 GNU 显示 `''`），目录或读失败报 `sort: cannot read file names from 'F'`；目标文件缺失沿用原 `sort: cannot read: NAME: No such file or directory`。
  - 与命令行操作数混用报 `sort: extra operand 'X'` + `file operands cannot be combined with --files0-from` + `Try 'sort --help' for more information.`（rc=2）；`--files0-from` 缺参数报 requires an argument；`--help`/`--version` 仍优先退出，不访问列表文件。
  - 列表来源为 `-` 时标准输入被名字流占用，因此与 GNU 一样禁止列表项 `-`；`-z` 仍只影响排序输入行的分隔符（名字列表始终按 NUL 分隔）。
  - 新增独立 `LabelStore` 保存所有来源标签（普通命令行文件、`-`、files0 名字），`run_check` 通过 `label_bytes(src)` 输出原始来源名与行号；`-r/-u/-z/-o/-k/-t/-M/-V/-c/-C` 等既有能力对 files0 输入自动生效。更新模块文档与 `--help` 的 `--files0-from=F` 两行说明。

## 验证

- `scripts/shell-exec-selftest.rs`（7449 行、450622 B，MD5 `b90d87d2e398f34943a7ebe0f54e1251`；`+62/-0`）：main 增加 `test_shell_posix_511(&mut h)` 调用，新增 27 项 `h.expect`；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3640 checks, 0 failures`（上批 3613，`/tmp/sel511_final.log`）。
  - 用例覆盖：普通列表排序、`--files0-from F` 分写参数、列表从标准输入 `-` 读、末项无 NUL、`-r`、`-u`、`-z`、`-o`、重复文件名、`-Mc` 检查模式输出 `sort: sdec511:2: disorder: JAN`、`-MC` 静默、`-Mc` 有序、空列表、首项/次项空名字、单独 `-`、有效名后跟 `-`、`missing\0\0` 校验优先于打开目标、列表来源缺失、空参数 `--files0-from=`、列表来源为目录、目标文件缺失、额外操作数、缺参数、`--help` 行与 `--version` 绕过缺失列表文件。
  - GNU 行为对照：以上列表顺序、空名字行号、`-` 禁止文案、额外操作数/缺参数/缺来源/目录/空参数文案及 `--version` 绕过均以宿主 GNU coreutils 8.32 `LC_ALL=C sort --files0-from=...` 实跑核对。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan511.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh511_build_final.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost511.log`），其中 `shell-exec-selftest.sh` 8.914s 通过且为 `3640 checks, 0 failures`（`out/ci/host/shell-exec-selftest.sh.log`）；随后仅在模块文档注释补一句说明并重建 nsh 复跑 selftest，仍为 `3640 checks, 0 failures`（`/tmp/sel511_final.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem511.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc511.log`）。

## 已知边界

- 名字列表与来源标签受固定静态容量限制：名字列表标签区 64 KiB、最多 8192 个来源（超出报 `sort: too many input file names`），单个文件名字长度上限 `PATH_MAX`（超出报 `sort: file name too long`）；GNU 动态分配无此上限。
- 输入数据仍受既有 256 KiB / 8192 行容量限制；未实现 `-R/--random-sort`、`--debug`、`--compress-program`、`--parallel` 等。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #510 已交付、等待验收；nsh `awk` 仍缺。