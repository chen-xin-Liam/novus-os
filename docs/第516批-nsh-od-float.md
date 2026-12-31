# 第 516 批：nsh `od` 新增浮点类型（`f`/`f4`/`f8`、`-f`、`F/D`）并修复多类型字段宽度对齐

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch516.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 76`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 515 批 `9d9b6112c88d5414d6f48938432aca740488f96c`（`nsh: od 新增 TYPE z 可打印字符尾注`）。

## 修复与功能

### `od`：新增浮点类型 `f`/`-f`

- 文件：`apps/src/shell/od.rs`（1909 行、58568 B，MD5 `8958b09ce3a4895686971c246c643de2`）；`scripts/shell-exec-selftest.rs`（7801 行、477861 B，MD5 `46ba6fb3c91cb28ccef2dca7c66737b8`）。
- 此前 `od -tf4`/`-f` 报 `invalid character 'f' in type string`。现按 GNU coreutils 8.32 `od.c` 的 `decode_one_format`、`PRINT_FLOATTYPE` 与 `lib/ftoastr.c` 实现：
  - `-f` 等价 `-t f4`；`-t f` 默认 8 字节 double；`f4`/`fF` 为 4 字节 float，`f8`/`fD` 为 8 字节 double；`f` 可与其它类型连续拼接（如 `-tfd`、`-tf4x1`）或带 `z` 尾注（`-tf4z`、`-tf8z`）；支持八/十/十六进制尺寸数字与 `--endian` 字段交换。
  - 非法尺寸按 GNU 格式报对应宽度错误：`-t f1`/`f2`/`f3`/`f0` 报 `od: invalid type string '...';\nthis system doesn't provide a N-byte floating point type`；`fC`/`fS`/`fI`/`fQ` 走 `invalid character` 诊断；`f4zz` 报重复 `z` 的 `invalid character 'z'`。
  - 浮点文本按 `ftoastr` 最短往返算法生成：float 从精度 6、double 从 15 起尝试 `%g` 风格格式化（绝对值小于最小正规格化数时从精度 1 起），逐位增加精度直到 `parse` 回原始位模式一致或到达上界（float 9、double 17）；按 `%g` 规则在指数 `< -4` 或 `>= prec` 时用科学计数法，否则定点，去掉多余尾随零和小数点；科学计数法指数带正负号且至少两位（如 `1e-05`、`3.4028235e+38`）；`inf`/`-inf`/`nan`/`-nan` 与符号位 `-0` 均按符号位处理。
  - 字段宽度对齐 GNU：float 单值字段总宽 16，double 单值字段总宽 25。
- 更新 `--help`：补充 `-f` 传统选项、`f[SIZE]` 类型说明及浮点尺寸字母 `F`/`D` 说明。

### 修复：多类型混排时字段宽度未按 GNU 方式分摊余量（真实对齐 bug）

- 起因：`od -tfd`（默认 f8 + d4）或 `-tf8 -td4 -w16` 中，f8 的块宽为 50，d4 的 `width_per_block` 为 48（4 × 12）；原实现按 `cellw = max_w / vpb` 向下取整令 d4 每字段 12，整行只有 48 列，首字段与 GNU 相比少 1 个空格。
- 修复：改为严格按 GNU `od.c` 公式计算：`pad_width = max_w - field_width * fields`，输出第 k 个字段时用 `field_width + floor(pad*(fields-k)/fields) - floor(pad*(fields-k-1)/fields)` 分配余量；`z` 尾注的空余字段补空格也改为 GNU 的 `blank * field_width + floor(pad * blank / fields)`。对既有等宽类型（整除场景）输出不变，对混合宽度类型（`-tfd`、`-tf8 -td4`、`-tf8z -td4`、`-tf4z -td4`）与 GNU 逐字符对齐。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_516(&mut h)` 调用，新增 37 项 `h.expect`（setup 与 36 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3831 checks, 0 failures`（上批 3794，`/tmp/sel516_run4.log`）。
  - 用例覆盖：`-tf4` 默认宽度与 `-w8` 多行、f4 特殊值（`0`、`1`、`1.5`、`1/3`、`-0`、`inf`、`-inf`、`12345678`、`0.0001`、`0.00001`、`100000`、`1000000`、`nan`、`-nan`、最小次正规数、最大 float、最小正规格化数）、`-tf4z` 全块/短块尾注、`-N1`/`-N6`/`-j4 -N4` 截断与补齐、`-f` 短选项、`-tf` 默认 double、`fF`/`fD` 尺寸字母、`--endian=big`/`little`、`-tf4x1 -w4` 与 `-tx1 -tf4 -w4` 混排、`-tf8` 的 `-w32`/`-w16`/`-N8`/`-j8 -N8`、`-tf8z` 尾注、`-tfd -N8` 混排、`-tf8z -td4 -w16 -N8`、`-tf4z -td4 -w8 -N4`、`-tf8 -td4 -w16 -N8` 部分块对齐、`f0`/`f1`/`f2`/`f3`/`fL` 浮点宽度诊断、`fC`/`fS`/`fI`/`fQ` 非法尺寸字符、`f4zz` 重复尾注、`--help` 中 `select floats`/`floating point, SIZE`/`for f, SIZE is 4 or 8` 说明行。
  - 期望输出与错误均由宿主 GNU coreutils 8.32 `od` 实跑按字节生成；另用独立宿主 Rust 程序按同一 `ftoastr` 实现与 GNU `od` 对 4020 个 f32 位模式、4018 个 f64 位模式（随机位型加边界特殊值）做差分，输出 0 处不一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan516.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh516_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost516.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3831 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem516.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc516.log`）。

## 已知边界

- `od` 仍不支持 GNU x86_64 的 16 字节 `long double`（`fL`/`f16`）：明确返回 `this system doesn't provide a 16-byte floating point type` 诊断，不做错误近似；也未实现 `--traditional` 的旧式 OFFSET/LABEL 操作数。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
