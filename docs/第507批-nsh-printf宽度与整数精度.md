# 第 507 批：nsh `printf` 解除 4096 宽度/精度硬截断，修复整数精度零填充被静默丢弃

## 开工检查

- 开工先执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch507.log`，`FETCH_RC=0`），再比对 `git rev-list --left-right --count upstream/main...HEAD` 得到 `0 67`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 506 批 `8609fa7d2d3ddfc0b3356d0f2bfa6415b23476ec`（`nsh: 补齐 md5sum 转义/-z 与 sort -g/检查模式`）。

## 修复与功能

### `printf`：解除宽度/精度解析的 4096 硬截断，流式输出精度零填充

- 文件：`apps/src/shell/cmds.rs`（8378 行、287680 B，MD5 `08e09635985f45917ac5cda7c71eada1`；`+42/-24`）。
- 真实缺陷 1：格式串字面宽度、`*` 宽度、字面精度、`*` 精度在解析时全部被 `min(4096)` 截断，`printf '%10000s' x` 只输出 4096 列，`printf '%.10000s' ...` 等超过 4096 的字段规格静默变短，与 POSIX/GNU 不符。现在在 `put_n` 前新增 `PF_FIELD_LIMIT = 1_000_000`，只作为防失控输出的安全上限（`put_n` 按 32 字节块流式写，不占缓冲区）；字面宽度/精度逐步累加时即 `.min(PF_FIELD_LIMIT)`，`*` 宽度与 `*` 非负精度改为 `min(PF_FIELD_LIMIT)`。
- 真实缺陷 2：整数转换的精度零填充只在 `pad + dlen <= 24` 时拼进 24 字节数字缓冲，否则静默丢弃全部前导零，例如 `printf '%.100d' 1` 旧输出 `1` 而不是 100 位。现在 `pf_int` 不再把精度零写进 `buf`，改为计算 `prec_pad = p.saturating_sub(dlen)`，再按 left/zero/默认分支流式输出前缀、精度零、数字本体和宽度空格；有精度时按 C 规则强制关闭 `0` flag（`%012.5d` 用空格补齐宽度），无精度时 `0` flag 仍将宽度零填充写在符号/`0x` 前缀之后。
- 顺带修复：`#` 八进制前缀只在 `prec_pad == 0 && (dlen == 0 || buf[0] != b'0')` 时补前导 `0`，避免精度已补零时多输出一个零（如 `%#.10000o` 长度为 10000 而非 10001）；`*` 宽度为负时用 `w.unsigned_abs() as usize`，对 `i64::MIN` 不再经 `wrapping_neg()` 变成巨大宽度，并同步置 left。
- 未改动浮点 `%f/%e/%g` 的精确算法与 `%f` 精度上限 18，也未改动 `printf -v` 的 4096 字节写入缓冲边界。

## 验证

- `scripts/shell-exec-selftest.rs`（7219 行、436241 B，MD5 `2fb22a78f674ae1e731f9a79ce1fbfe8`；`+47`）：main 在 `test_shell_posix_506` 后调用 `test_shell_posix_507`（函数行 7180，26 项 `h.expect`），新增 26 项检查：
  - 小精度参考：`%.3d`、`%.0d`、`%5.3d`、`%08.3d`、`%#.5o`、`%#.0o`、负数精度、`%*d`、负 `*` 精度、`%*c`；
  - 超过 4096 的宽度：`%10000s`、`%-10000s`、带精度的 `%s`、`%010000d`、`%10000d`、`%#010000x`、`%c`、`%q`、`%b`、`%*s`，以及负 `*` 宽度；用管道 `wc -c` 验证精确输出 10000 字节；
  - 超过 4096 的精度：`%.10000d`、`%.10000x 0xff`、`%#.10000o`、`%#.10000x`（长度 10002）、`%.*d` 配合 `tail -c 3` 验证尾部 `123`、`%.10000d 0`；
  - 宽度+精度+flag 组合：`%12.5d`、`%-12.5d`、`%012.5d`、`%12.3s`、`%#12.5x`、`%#-12.5x`。
- 期望值先与宿主 GNU coreutils 8.32 `LC_ALL=C` 的 `printf` 行为对照；自测期间修正了两处用例期望笔误（`%.10000x ff` 的十六进制数改为 `0xff`；非法 flag 顺序 `%12.5#x` 改为 `%#12.5x`），实现未因此改动。
- `bash scripts/shell-exec-selftest.sh`：`EXEC_RC=0`、`[SHELL-EXEC-TEST] 3540 checks, 0 failures`（上一批 3514，`/tmp/sel507_script.out`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan507.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`dot`/`ifs_len`/`in_word`/`item_len`/`on`）与汇总，无新增警告（`/tmp/nsh507_build_final.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost507.log`），其中 `shell-exec-selftest.sh` 9.574s 通过且为 `3540 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem507.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc507.log`）。

## 已知边界

- `PF_FIELD_LIMIT = 1_000_000`：超过 100 万的宽度或精度会被钳制到 100 万（防止 `%999999999d` 级别输出失控），而此前上限是 4096；超大字段仍是流式输出，不会分配大缓冲。
- 浮点转换 `%f/%e/%g` 的精度上限仍为 18；`printf -v` 变量捕获仍受 4096 字节缓冲上限约束，输出超长会报变量过长而非静默截断。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #506 已交付、等待验收；nsh `awk` 仍缺。
