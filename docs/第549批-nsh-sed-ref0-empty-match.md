# 第 549 批：nsh `sed` 支持替换 `\0` 整段引用并修复全局空匹配相邻抑制

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch549.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 109`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 548 批 `4d99a6589844eb0d42e15eab62ca5c6547dc865e`（`nsh: sed 支持 q/Q 退出码参数并校验尾随字符`）；无冲突、无未推送半成品。

## 修复与功能

### 1. `s///` 替换文本支持 `\0`（整段匹配引用）

- 文件：`apps/src/shell/sed.rs`（4533 行、150829 B，MD5 `bf761d21bd6170e014dc197637c2bde3`）；`scripts/shell-exec-selftest.rs`（9527 行、592985 B，MD5 `15b6620752f33b00390459d61e6964ea`）。
- 修复前 `append_repl` 只把 `\1`–`\9` 当成捕获引用，`\0` 落到 `gnu_escape` 后按字面字符 `0` 输出；GNU sed 实测 `sed 's/a/\0/'` 输出 `a`。
- 现在 `\0`–`\9` 统一走 `caps.pair(g)`，`g=0` 引用的正是整段匹配；保留 `\U`/`\L`/`\u`/`\l`/`\E` 大小写转换、`&`、自定义分隔符、`-i` 与全局替换语义。`\01` 按 `\0` + 字面 `1` 处理（输出 `a1`），`\x30` 仍是字节转义输出 `0`，替换文本 `\\0` 仍是反斜杠加 `0`。
- 同步更新 `sed.rs` 顶部能力注释。

### 2. 修复 `g` / 数字序号替换中紧跟非空匹配的空匹配被重复替换

- 复现（先由新增 `sedref0.empty_match_global` 用例发现）：`printf 'ab\n' | sed 's/a*/[\0]/g'`，nsh 原输出 `[a][]b[]`，GNU sed 输出 `[a]b[]`；原算法在非空匹配 `a`（0..1）结束后从偏移 1 再次匹配 `a*` 得到空匹配并立即替换，随后又消费 `b` 到末尾再匹配空串。
- `do_substitute` 新增 `prev_nonempty_end`：非空匹配成功后记录其结束偏移；下一轮若匹配结果为空且 `ms == me == prev_nonempty_end`，不产生替换、不推进 `copy_pos`，仅把 `search` 设为 `ms + 1` 并清除标记（跳过的字节仍由后续拷贝区间补齐）；空匹配本身与非相邻空匹配都会清除标记。`a`/`aa`/`ba`/`aba`/空行/`b`、`a\?`、`a\+`、`x*`、`/2g`、`/2` 等组合现与 GNU 一致（例如 `ba`→`XbX`、`a`→`X`、`aab` 配 `s/a*/X/2`→`aabX`）。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_549(&mut h)`，新增 `test_shell_posix_549` 30 项，期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照（`/tmp/sel549_run.log`）。
  - `\0` 正向：基本替换、`[\0]`、ERE 捕获、与 `\1\2` 并用、`\U\0`、`\u\0`、`\L\0`、`\01`、`\00`、双 `\0\0`、`\x30` 仍为字面 `0`、自定义分隔符 `s|a|\0|`、纯字面 `0`、`\0=&`、`\U\0\E0`、`\(.\)/\0\0/g`、`\\0` 字面反斜杠零。
  - 空匹配抑制回归：`a*/[\0]/g`、`a*/X/g` 在 `a`/`aa`/`ba`/`aba`/空行/`b` 上的输出、`a\?`、`a\+`、`x*` 删除、`/2g`、`/2` 在 `aab`/`ab` 上的输出。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4811 checks, 0 failures`（上批 4781，`/tmp/sel549_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh549_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan549.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost549.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4811 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem549.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc549.log`）。

## 已知边界

- 空匹配相邻抑制按 GNU 实测覆盖 `g` 与数字序号组合，未覆盖 `M` 多行 + 全局空匹配的跨行边界组合。
- `\0` 只在替换文本中支持；模式中的 `\0` 仍按字面 `0`（GNU 模式不支持组 0 反向引用）。
- 仍缺 `--debug`、`--follow-symlinks`、多字节 collating locale 与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
