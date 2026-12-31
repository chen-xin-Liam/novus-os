# 第 544 批：nsh `sed` 模式支持 `\1`–`\9` 反向引用

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch544.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 104`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 543 批 `4261a9c0576f7c09060ab07db2871611eebed2f3`（`nsh: sed 正则支持 GNU 词边界与字符类转义`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：模式内 `\1`–`\9` 反向引用（BRE 与 ERE）

- 文件：`apps/src/shell/sed.rs`（4242 行、139810 B，MD5 `6a29d97129fe9f1e2644bd81a780ce32`）；`scripts/shell-exec-selftest.rs`（9285 行、575757 B，MD5 `bf03ff2c1f15424f19d3269a98c69538`）。
- 修复前 `\1`–`\9` 在匹配模式中被当作字面数字字符，`sed 's/\(a\)\1/X/'` 匹配不到 `aa`；本批新增正则节点 `K_BACKREF`（`group` 字段保存组号）。
- `ReParser` 新增 `closed_mask` 位掩码：组关闭时置位对应组号；按分支重置并在 `parse_alts` 结束时取并集，因此只允许引用**当前分支及其外层作用域中已经闭合**的组。即允许 `\(a\)\1`、`\(a\)\(b\1\)`、`\(a\|\(b\)\)\2`，而拒绝无组 `\1`、组内自引用 `\(a\1\)`、前向引用 `\1\(a\)`、越界 `\(a\)\2` 以及跨分支引用 `\(a\)\|\1`、`\(a\)\|b\1`（行为与宿主 GNU sed 4.8 实测一致，错误统一报 `sed: invalid regular expression`，非 GNU 精确文本 `Invalid back reference`）。
- `simple_match` 新增 `caps` 参数：`K_BACKREF` 要求对应组已捕获，按捕获片段逐字节比较，遵循 `I` 忽略大小写；未捕获组（如可选组未参与）匹配失败。
- `match_chain` 为 `K_BACKREF` 单独处理重复与回溯：重复按捕获字节长度推进位置（`\1*`、`\1\+`、`\1\?`、ERE `\1{2,3}` 等），从贪婪计数逐级回退到 `min`，空捕获按零宽处理；支持与 `^`/`$`、`\b`/`\<`/`\>`、`M` 多行（捕获可含换行）、`-z` NUL 记录、地址正则、`-i` 原地编辑组合。
- 模块头注释更新为模式与 `s///` 替换均支持反向引用。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_544(&mut h)` 调用，新增 `test_shell_posix_544` 44 项（含 setup），期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
  - 覆盖：单/多字节捕获 `\(a\)\1`、`\(ab\)\1`、交替捕获 `\(ab\|cd\)\1`、多组正序/逆序 `\(a\)\(b\)\2\1`、嵌套组 `\(a\(b\)\)\2\1`、后续组内引用 `\(a\)\(b\1\)`；ERE `-E`/`-r` 反向引用；量词 `\1*`/`\1\+`/`\1\?` 与 ERE `\1*/{2,3}` 的贪婪与回退；与 `\b`/`\</\>`、`^`/`$`、前后字面量组合；`I` 忽略大小写与大小写敏感对照；地址匹配/ERE 地址/否定地址；`M` 多行捕获换行；`-z` NUL 记录输出；替换文本中 `\1`/`&`/`\u` 与模式引用并存；`-i` 原地替换；6 项非法引用（无组、自引用、前向、越界、ERE 前向、跨分支）均返回 1 并报错。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4655 checks, 0 failures`（上批 4611，`/tmp/sel544_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh544_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan544.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost544.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4655 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem544.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc544.log`）。

## 已知边界

- 非法反向引用的报错文本为 nsh 统一的 `sed: invalid regular expression`，未复刻 GNU 的 `Invalid back reference` 及字符偏移；`\1`–`\9` 仅支持单数字组号（`MAX_GROUPS=9`）。
- 量词重复组仍受 `MAX_REP=16` 上限与 `MAX_NODES=256` 节点上限约束；回溯步数受 `MatchState.steps=1,000,000` 限制。
- 仍缺 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。