# 第 528 批：nsh `od` 新增 16 字节 x87 long double 支持

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch528.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 88`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工时 `git status --short` 仅显示本批已改的 `apps/src/shell/od.rs`，没有冲突或上一轮遗留半成品；HEAD 为第 527 批 `80b527f7167e0f25571234307f45485dc779123e`。

## 修复与功能

### `od`：`-tfL` / `-tf16` 16 字节 long double

- 文件：`apps/src/shell/od.rs`（2493 行、77261 B，MD5 `939161efa3daa859b7fafe6bb2a72d69`）；`scripts/shell-exec-selftest.rs`（8394 行、518365 B，MD5 `a8bd8d422fad0345831a61a1455ff9ef`）。
- 类型解析允许浮点 `SIZE=16`，`TypeSpec::fw()` 为 16 字节 long double 返回字段宽 30；`-f` 仍为 f4、`-tf8` 为 double，`-tfL`/`-tf16` 为 x87 80-bit long double；`--help` 同步更新为 `for f, SIZE is 4, 8 or 16, or F/D/L for sizeof(float/double/long double).`；`-t fL` 空格分隔、长选项 `--format=fL`、`-w32` 每行两个、`-z` trailer、`-N`/`-j` 截断均按 GNU 行为对齐。
- 槽格式遵循 GNU od 实测语义：16 字节槽 bytes0..7 为 64 位尾数小端，bytes8..9 为 16 位符号/指数小端，bytes10..15 padding 忽略；`--endian=big` 先反转整槽再按小端解释。`exp==0` 为 0/伪规格化，`exp==0x7fff` 按尾数区分为 `inf`/`nan`（带符号输出 `-inf`/`-nan`），零与 NaN 保留符号位；尾数最高位为 0 的非规格化编码按 GNU 输出带符号 `nan`。
- 数值格式化新增 `pow10_u128`、`digits_to_u128`、`copy_str_repr`、`scale_fixed`、`round_to_ld80`、`ftoastr_ld80`：使用约 122 位定点中间量缩放 10 的幂，采用 24 位十进制中间值与精确 80-bit 往返检验选取最短表示；科学计数法阈值按有效位数与 `exp<-4` 判定，`1e17` 输出定长 `100000000000000000`、`1e18` 输出 `1e+18`，指数至少两位；`1/3` 输出 `0.33333333333333333334`、`pi` 输出 `3.1415926535897932385`，最小次正规槽输出 `4e-4951`。格式化前用宿主 GNU od 与 438 个随机/边界有效值对照验证。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_528(&mut h)` 调用，新增 `test_shell_posix_528` 13 项（setup 与 12 项断言）；同时把旧 `od.f_err_L`（原期望 16 字节 long double 报错）替换为 `od.fL_subnormal_slot`（`/odf4_516` 前 16 字节按 `-tfL` 输出 `1.667918356153265138e-4932`），并更新 `od.f_help_size` 为新的 4/8/16 帮助文案。新用例覆盖：16 个代表性槽（0、±1、2、-0、±inf、±nan、unnormal、最小次正规、1/3、pi、1e100、1e18、1e17、1234567890123456789）逐行输出、`-t fL` 空格分隔、`-tf16`、`--format=fL`、`-w32` 双列、`--endian=big`、`-z` trailer、`-tfLx1` 混合类型对齐、`-N1`/`-j16`、`-w17` 降级警告、`-tf17` 非法类型报错；期望逐字节取自宿主 GNU od。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4141 checks, 0 failures`（上批 4128，`/tmp/sel528_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh528_build.log`），二进制 `build/rust-apps/x86_64-unknown-none/release/nsh` 生成时间晚于 `od.rs` 最后修改时间。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan528.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost528.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4141 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem528.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc528.log`）。

## 已知边界

- long double 格式化使用 24 位十进制中间值加 30 位二进制定点往返，极端 tie 采用保守奇偶判定；未实现 locale 相关的小数点/分组差异。
- `od` 仍未支持 locale 与其它 GNU 扩展；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
