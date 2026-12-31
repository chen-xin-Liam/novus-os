# 第 520 批：nsh `sed` 新增 hold space 命令 `h/H/g/G/x`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch520.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 80`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 519 批 `93227a74c02236a5c00752b97fcb1269a82c4779`（`nsh: sed 新增 -i[SUFFIX]/--in-place 原地编辑与备份`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：hold space 命令 `h`/`H`/`g`/`G`/`x`

- 文件：`apps/src/shell/sed.rs`（2645 行、83490 B，MD5 `b0116d4ea5bb2a30ed0c90f6f8a04f17`）；`scripts/shell-exec-selftest.rs`（8026 行、492409 B，MD5 `0c0eda389ff1481bc3338e09783e8280`）。
- 此前脚本遇到 `h/H/g/G/x` 报 `sed: unsupported command`，需要多行缓存/交换的脚本（如 `sed -n '1h;2H;3x;p'`、`sed '1h;$G'`）无法运行。现按 GNU sed 语义补齐：
  - 静态存储新增 `hold: [u8; PAT_MAX]` 与 `hold_ptr()`，`run_script` 每次执行维护 `hlen` 保存 hold space 字节长度；hold space 不携带原输入行换行标志，仅保存内容字节。
  - 新增命令 `C_HOLD`（`h`：用 pattern space 替换 hold space）、`C_HOLD_APPEND`（`H`：在 hold space 后追加换行符再追加 pattern space，hold 为空时同样产生前导换行，与 GNU 一致）、`C_GET_HOLD`（`g`：用 hold space 替换 pattern space，空 hold 清空 pattern）、`C_GET_HOLD_APPEND`（`G`：在 pattern space 后追加换行符再追加 hold space）、`C_EXCHANGE`（`x`：借助 `tmp` 缓冲交换 pattern 与 hold 内容及长度）。
  - 解析器支持带地址/否定前缀的任意组合（如 `3x`、`$x`、`1!g`）；`h/H/g/G/x` 可与 `s///`、`p`、`d`、`a/i/c`、`y`、`q`、`-n`、`-i` 混用；append 类操作超过 `PAT_MAX`（16384 字节）时报 `sed: hold space too long` 或 `sed: pattern space too long` 并返回 rc=1，不截断。
  - hold space 生命周期与 GNU 对齐：普通多文件处理共享同一份输入流，hold space 跨文件保留；`-i` 原地模式每个文件单独调用 `run_script`，hold space 按文件重置（与 GNU `sed -i` 等价于逐文件独立处理一致）。
  - pattern space 通过 `G` 变为多行后，`p` 与自动输出沿用 `emit_piece` 的原始行终止符逻辑；无结尾换行的最后一行与 hold 操作组合保持既有输出规则。
- 模块顶部文档同步把 `h H g G x` 列入支持命令，并从“不支持”列表移除 hold-space。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_520(&mut h)` 调用，新增 18 项 `h.expect`（setup 与 17 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3940 checks, 0 failures`（上批 3922，`/tmp/sel520_run2.log`）。
  - 用例覆盖：`1h;2H;3x;3p` 多行缓存、`H;$x;$p` 空 hold 首次 `H` 的前导换行与三行缓存、`1h;2G;p` 追加多行、`1h;2g;p` 替换、`1x;2x;p` 交换周期、`1h;2x;3x;3p` 链式交换、`x` 后 `g` 取回、`2g` 清空 pattern 输出空行、`h;g;p`、`1h;$G` 自动输出、`g` 后 `s///` 替换、`G` 与 `p` 组合、两文件 `sed '1h;$G'` hold 跨文件保留、`-i '1h;$G'` 单文件改写、`-i` 多文件 hold 按文件重置；期望输出与宿主 GNU sed 实跑逐字节一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan520.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh520_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost520.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3940 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem520.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc520.log`）。

## 已知边界

- `sed` 仍不支持分支标签（`:`/`b`/`t`/`T`）、`r`/`w`/`e` 命令、`{...}` 命令组与 POSIX collating locale；本批只补 hold-space 五个命令。
- hold/pattern 追加超过 16384 字节时明确报错并停止，不提供动态扩容。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
