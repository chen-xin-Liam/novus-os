# 第 537 批：nsh `sed` 地址正则支持自定义分隔符 `\%re%`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch537.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 97`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 536 批 `e50c935b95b8f340f5b83fd9f602701b2877df77`（`nsh: sed 地址正则支持 I 大小写不敏感修饰符`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：地址正则自定义分隔符 `\%regex%`

- 文件：`apps/src/shell/sed.rs`（3945 行、128528 B，MD5 `76a458f56ea51b1b91a238203da86801`）；`scripts/shell-exec-selftest.rs`（8860 行、548562 B，MD5 `714834047e73f87bf68689d25d189304`）。
- 将原 `/` 地址解析抽为 `parse_regex_addr(delim)`，统一完成 `read_reg_segment` 解码、`alloc_re` 编译、可选 `I` 修饰符及 `/regex/ I` 空白兼容处理；`parse_addr` 在遇到反斜杠后取下一字节作为自定义分隔符并调用该函数，实现 GNU `\%regex%` 形式（`%` 可换为 `#`、`,`、`!`、`:`、`;`、`/`、数字甚至 `I` 等单字节字符）。
- 自定义分隔符内被反斜杠转义的定界符会按 GNU 语义解码为字面定界符（如 `\%a\%b%` 匹配 `a%b`），其他转义保留给正则引擎（如 `\%a\.b%`）；与第 536 批 `I` 修饰符、范围两端独立修饰符、`0,\%re%` 起始范围、`!` 否定、删除、`-i` 原地编辑均兼容。
- 按 GNU 语义拒绝反斜杠、换行、回车作为定界符并返回解析错误；空 pattern 等非法正则仍走 `invalid regular expression` 诊断。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_537(&mut h)` 调用，新增 `test_shell_posix_537` 22 项（含 setup）。
  - 覆盖：`\%abc%`/`\#abc#`/`\,abc,`/`\!abc!`/`\:abc:`/`\;abc;`/`\/abc/` 及数字分隔符 `\0abc0`、`I` 分隔符 `\IabcI`，转义定界符 `\%a\%b%` 匹配含 `%` 的行、转义点 `\%a\.b%`、`\#a/b#` 匹配含 `/` 的行，自定义分隔符配 `I` 标志与空白写法、否定、范围、两端 `I`、`0,/re/`、不命中零起点、删除及 `-i` 原地删除；期望逐项与宿主 GNU sed 4.8 实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4411 checks, 0 failures`（上批 4389，`/tmp/sel537_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh537_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan537.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost537.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4411 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem537.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc537.log`）。

## 已知边界

- 空正则 `\%\%` 等非法输入使用 nsh 简化错误文本 `invalid regular expression`，未复刻 GNU 的 `unterminated address regex` 措辞；未实现多行修饰符 `M`。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
