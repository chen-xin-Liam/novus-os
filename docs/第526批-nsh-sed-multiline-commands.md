# 第 526 批：nsh `sed` 新增 `P`/`D`/`n`/`N` 多行命令

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch526.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 86`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 525 批 `f8e5c2362229169979cb9c91721a88133a291644`（`nsh: sed 新增 R/W 命令并修复 -z hold space 分隔符`）；无冲突、无未推送半成品。

## 修复与功能

### 抽离周期末 pending 刷新（`flush_pending`）

- 文件：`apps/src/shell/sed.rs`（3411 行、111219 B，MD5 `f462c61729afa415906991912a1f8286`）；`scripts/shell-exec-selftest.rs`（8319 行、511870 B，MD5 `83556e9118c9bb856f90d504a1104d56`）。
- 将原先内嵌在 `run_script` 周期末的 pending 循环（处理 `a`、`r`、`R` 排队输出、`-z` 分隔符、缺失文件静默/目录报错 rc=4、无结尾换行拼接）抽成 `flush_pending(shell, script, pending, npending, out, ost, rt, runtime_rc)`，普通周期末、`n` 与 `D` 三处复用同一实现，避免多行命令提前刷新 pending 时出现语义分叉。
- 新增命令常量：`C_PRINT_FIRST = 26`（`P`）、`C_DELETE_FIRST = 27`（`D`）、`C_NEXT = 28`（`n`）、`C_APPEND_NEXT = 29`（`N`）；解析器新增 `b'P'`/`b'D'`/`b'n'`/`b'N'`，与现有地址、否定、范围、`{...}` 命令组、`-n`/`-z`/`-i` 组合。

### `P`：输出 pattern space 首行

- 在 pattern 中查找首个 `r.term`（普通 `\n`、`-z` 为 `\0`）：找到则用 `emit_piece(..., &cur[..k], true)` 输出该记录并补一个终止符；没有内部终止符则整段输出并沿用当前 `r.nl`（最后一行无换行时不补终止符，空行输出单个终止符）。
- 对齐 GNU 实测：`N;P` 输出 `a\n`、`N;P;P` 重复输出首行、`1h;2{G;P}` 输出 `b\n`、`printf 'a' | sed -n 'P'` 输出无换行 `a`、`-z` 输出 `61 00`；`sed 'P'` 自动输出模式下每行输出首行再输出整行。

### `N`：追加下一条输入记录

- 有下一条记录时检查 `plen + 1 + add > PAT_MAX`，超限输出 `sed: pattern space too long (limit 16384 bytes)` 并返回 rc=1；否则在当前 pattern 后追加 `r.term`（`-z` 为 NUL）与下一条内容，递增 `li`，更新 `r.lineno`/`r.is_last`/`r.nl`，并清除 `subst_flag`。
- 已无下一条记录时不立刻返回错误：仅置 `r.quit = true` 跳出命令循环且保持 `r.deleted = false`，让周期末自动输出（非 `-n`）与 pending 按原顺序完成，随后结束所有输入；与 GNU 实测一致：`printf 'a\n' | sed 'N'` 输出 `a\n`、`sed -n 'N;p'` 无输出、`N` 后 `=` 输出 `2`、`N` 后 `$p` 不命中、`-z` 输出 `61 00 62 00`、`N` 清除此前 `s///` 的 `t` 标志、`a X;N` 在末行先自动输出再输出 `X`。

### `n`：输出当前 pattern 并载入下一条

- 执行 `n` 时若开启自动输出（非 `-n`）先用当前 `r.nl` 输出当前 pattern；随后立即调用 `flush_pending` 并清空队列，清除 `subst_flag`。
- 有下一条记录时载入到 pattern，更新 `plen`/`r.lineno`/`r.is_last`/`r.nl`，但不重启脚本、不清空 `grp_active` 命令组栈，继续执行后续命令（行号地址已变为新行）；与 GNU 实测一致：`sed 'n;s/b/B/'` 输出 `a\nB\nc\n`、`sed -n 'n;p'` 输出 `b\n`、`sed -n '1{n;p}'` 输出 `b\n`、`1a X;1n` 输出 `a\nX\nb\n`、`-n` 下 `1a X;1n;p` 输出 `X\nb\n`。
- 没有下一条记录时先完成当前输出/pending 刷新，再置 `r.deleted = true; r.quit = true` 跳出并退出，避免周期末重复自动输出；`printf 'a\n' | sed 'n'` 输出单次 `a\n`，`-n 'n;p'` 无输出，`printf 'a' | sed 'n'` 保留无换行 `a`。

### `D`：删除 pattern 首行并重启脚本

- 找到首个 `r.term` 时把 pattern 从头部到含该终止符的记录整体前移删除（`core::ptr::copy` 处理重叠），先调用 `flush_pending` 并清空 pending，再清除 `subst_flag`、重置 `gdepth = 0` 与 `next_ci = 0` 从脚本开头重启当前周期，不自动输出。
- pattern 中没有内部终止符时等价于 `d`（置 `r.deleted = true`，周期末照常刷新 pending 后进入下一条输入）。
- 与 GNU 实测一致：`sed -n 'N;D;p'` 无输出、`sed 'D'` 无输出、`sed 'N;D'` 在 3 行输入仅输出末行 `c\n`、`sed -n 'N;P;D'` 输出 `a\nb\n`、`1a X;N;D` 在 3 行输入输出 `X\nc\n`、在 2 行输入输出 `X\nb\n`。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_526(&mut h)` 调用，新增 35 项（setup 与 34 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4098 checks, 0 failures`（上批 4063，`/tmp/sel526_run.log`）。
  - 用例覆盖：`P` 基本/两次/多行/无换行/`-z`/自动模式/后接 `d`；`N` 拼接/末行自动/末行 `-n`/`-z`/行号/`$`/清除替换标志/后接 `a`/末行带 pending；`n` 基本/`-n`/末行/末行 `-n`/末行无换行/清除替换标志/带 pending/`-n` 下 pending/后接 `a`/无换行末行/命令组内/后接 `N`；`D` 循环/空/自动输出/与 `P` 组合/pending 刷新与 2 行场景。期望全部来自宿主 GNU sed 8.32 实跑输出。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan526.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh526_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost526.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4098 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem526.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc526.log`）。

## 已知边界

- `sed` 仍不支持 `e` 执行命令与 POSIX collating locale；`N` 超过 `PAT_MAX` 直接报错不扩容。
- `n` 载入下一行后保留命令组栈且不重启脚本，与 GNU 的组内继续执行一致；`D` 重启脚本但不清除范围地址的 `in_range` 状态，跨脚本重启的复杂范围组合未单独覆盖。
- `P`/`D` 以 `r.term` 判定 pattern 内部记录边界，pattern 中不含 `r.term` 时的行为已按 GNU 实测处理。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
