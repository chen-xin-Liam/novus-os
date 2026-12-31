# 第 543 批：nsh `sed` 正则支持 GNU 词边界与字符类转义

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch543.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 103`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 542 批 `d65826e8611c1430a06e1d92770a510689505711`（`nsh: sed 支持续行多行 a/i/c 文本并修正 -z 终止符`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU 正则转义 `\b`/`\B`/`\<`/`\>`/`\w`/`\W`/`\s`/`\S`

- 文件：`apps/src/shell/sed.rs`（4169 行、137202 B，MD5 `4b4d786fc60be9d9dec0d66638c1b692`）；`scripts/shell-exec-selftest.rs`（9216 行、570263 B，MD5 `9cc4cee65efd7dfffc3b5493e62c1a6b`）。
- 新增正则节点种类 `K_WBOUND`、`K_NWBOUND`、`K_WSTART`、`K_WEND`、`K_WORD`、`K_NWORD`、`K_SPACE`、`K_NSPACE`；`parse_atom` 在 BRE 与 ERE 模式均识别上述转义序列并生成零宽边界或单字节字符节点（不支持项仍走原有字面量/转义逻辑，`s///` 替换中的 `\b` 仍保持字面 `b`）。
- `simple_match` 实现语义：`\b` 前后单词状态不同（`is_word` 为 ASCII 字母数字与 `_`），`\B` 相同，`\<` 前一字节非单词且下一字节为单词，`\>` 前一字节为单词且下一字节非单词，`\w`/`\W` 单词/非单词，`\s`/`\S` POSIX 空白/非空白；边界节点纳入 `is_boundary_kind`，既参与零宽锚点匹配又不会被量词当作消费节点；支持量词（`\w\+`、`\-E` 下 `\w+`）、`I` 忽略大小写、`M` 多行模式（`\W` 可匹配换行、`\S`/`\w` 不匹配换行，与 GNU 一致）、反斜杠转义组合（`\<\w\+`）、否定地址与 `-i`。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_543(&mut h)` 调用，新增 `test_shell_posix_543` 31 项（含 setup）。
  - 覆盖：`\bfoo\b`、`\<foo\>`、`\<bar`、`bar\>`、`\Bfoo`、全行 `\b`/`\B` 插入、`\<\>` 括号化、`\b` 地址过滤、`\<\w\+`、`^\w\>` 锚点组合；`\w\+`/`\W\+`/`\s\+`/`\S\+`/`\w`/`\W`/`\s`/`\S`；ERE 下 `\b`/`\w`/`\s`；`M` 下 `^b\b`、`a\Wb`、`a\sb`、`a\Sb`、`a\wb`；`-i` 原地替换及替换串 `\b` 保持字面量；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4611 checks, 0 failures`（上批 4580，`/tmp/sel543_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh543_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan543.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost543.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4611 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem543.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc543.log`）。

## 已知边界

- 单词字符与空白判断按 ASCII 字节 C locale，未实现多字节 locale 字符分类；零宽边界节点不接受量词语义，按锚点处理。
- 继续缺少 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。