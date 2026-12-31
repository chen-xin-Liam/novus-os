# 第 509 批：nsh `sort` 新增 `-V/--version-sort`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch509.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 69`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 508 批 `3ed86ccc028848d5f69a8dac05b248620af5e1b6`（`nsh: sort 新增 -h/--human-numeric-sort`）。

## 修复与功能

### `sort`：补齐 `-V/--version-sort`（含键修饰符 `V`）

- 文件：`apps/src/shell/sort.rs`（1891 行、53406 B，MD5 `9c7812c0aee3e1128a32cc0343ef1510`；`+179/-6`）。
- 此前 `sort -V`、`sort --version-sort` 与 `-k2,2V` 均报 `invalid option -- 'V'` / `stray character in field spec`。现按 GNU coreutils 8.32 `lib/filevercmp.c` 完整移植（注意 8.32 与 gnulib master 新版行为不同，本批以宿主 GNU 8.32 为准）：
  - `version_match_suffix`：复刻 8.32 `match_suffix`，找出 `(\.[A-Za-z~][A-Za-z0-9~]*)*$` 文件后缀起点；两侧切掉后缀后前缀相同则恢复完整串再比一次。
  - `version_order` / `verrevcmp`：数字优先、字母按字节值、`~` 排在字母之前但排在同前缀结束之前（`1.0~rc1 < 1.0`），其他字节在字母之后；数字段跳过前导零后按长度/逐位比较，前面数字相同时用首个不同位比较。
  - 8.32 的空串、`.`、`..` 与隐藏文件特殊顺序：空串 < `.` < `..` < 其他以 `.` 开头 < 普通名字（隐藏文件名先去掉首个 `.` 再参与后缀/版本比较，如 `..a < .A < .a`）。
  - 结尾 `result == 0 ? strcmp(a,b) : result` 的 raw `strcmp` 兜底：因此 `file01` 与 `file1`、`a01` 与 `a1` 在 GNU 8.32 里不相等，`sort -Vu` 不去重且稳定排序也按原始字节序（`a01 < a1`）。
  - 全局 `-V`、长选项 `--version-sort`、键内 `V` 修饰符全部接通；与 `-n/-g/-h` 冲突沿用 nsh 既有“后出现的排序选项生效”规则并清除其余标志；`-u/-r/-c/-C/-s` 通过现有比较入口自动生效。更新模块文档、`SORT_USAGE` 与 `--help` 的 `-V, --version-sort` 行。

## 验证

- `scripts/shell-exec-selftest.rs`（7333 行、443059 B，MD5 `be80b587a78585bd773b4087f436ff26`；`+55/-1`）：main 增加 `test_shell_posix_509(&mut h)` 调用，函数末尾新增 23 项 `h.expect`，同步更新 `SORT_USAGE` 常量；`bash scripts/shell-exec-selftest.sh`：`RUN_RC=0`、`[SHELL-EXEC-TEST] 3588 checks, 0 failures`（上一批 3565，`/tmp/sel509_run1.log`）。
  - 用例覆盖：版本号/预发布/后缀（`v1.10/v1.2/v1.2a/v1.2.1/1.0~rc1/1.0/1.0.0`）、文件名与大小写/前导零（`File3<file1~a<file001<file01<file1<file1.0<file2<file10`）、`.`/`..`/隐藏文件顺序、文件后缀恢复（`foo.a < foo.a1 < foo.bar < foo1 < foo.1`）、`-k2,2V`、`-Vr`、`-Vs` 下 `a01<a1` 的 raw tie-break、空行、`-Vu` 去重（相同串去重、`file01/file1` 不去重）、`-Vc` 有序/乱序、`-VC` 静默、`--version-sort`、`--version-sort=1` 诊断、`--help` 行与 `--version`，以及 `-V/-n`、`-V/-h`、`-k2,2Vn/nV` 的后者生效。
  - 所有正常排序与 unique/check 用例的期望输出均用宿主 GNU coreutils 8.32 `LC_ALL=C sort -V...` 实跑对照；比较函数按 coreutils-8.32 源码 `lib/filevercmp.c` 逐条对齐。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan509.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总（`/tmp/nsh509_build_final.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost509.log`），其中 `shell-exec-selftest.sh` 8.916s 通过且为 `3588 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem509.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc509.log`）。

## 已知边界

- 与 GNU 8.32 的差异：GNU 把 `-V` 与 `-n/-g/-h` 视作互斥并报 `options '-nV' are incompatible`（rc=2），nsh 延续第 506/508 批约定采用“后出现者生效”。
- 版本比较按 GNU coreutils 8.32 旧版 `filevercmp` 实现（`file01 != file1` raw tie-break、非 0 返回值）；未跟随 gnulib master 的新版相等语义，也未实现 `-M/--month-sort`、`-R/--random-sort`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #508 已交付、等待验收；nsh `awk` 仍缺。
