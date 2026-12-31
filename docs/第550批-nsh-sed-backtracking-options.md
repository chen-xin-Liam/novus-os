# 第 550 批：nsh `sed` 正则分组回溯、语法校验与 GNU 长选项补全

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch549.log` 已验证上游，随后本轮继续工作树干净），`upstream/main...HEAD` 为 `0 110`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**。
- 开工前 HEAD 为第 549 批 `e5b46eff20c4fb7e2e5a5492ab0dde95848956cb`（`nsh: sed 支持替换 \0 整段引用并修复全局空匹配相邻替换`），工作树干净；无冲突、无未推送半成品。

## 修复与功能

文件：`apps/src/shell/sed.rs`（4688 行、156411 B，MD5 `897614c52ac6549023088a079337493f`）；`scripts/shell-exec-selftest.rs`（9595 行、599184 B，MD5 `f0b1136f1a40041069fc25b4ab557d2b`）。

1. **`s///` 右侧无效反向引用校验**：解析替换文本后扫描原始字节（跳过 `\\` 等转义对），遇到 `\1`–`\9` 且超过正则实际捕获组数 `ngroups` 时报 "sed: invalid reference \N on `s' command's RHS"（rc=1），不再静默输出空串；`\0` 始终有效，`\01` 仍按 `\0`+字面 `1`，`\\1` 与 `\x31` 不受影响。
2. **`a`/`i`/`c` 文本参数语法**：无转义文本前的空格/制表符全部跳过（此前只跳 1 个，`1a  hi` 多出前导空格）；允许空白后接 `\`（`1a \ hi` 保留转义空格、反斜杠换行续行 `1a \` + 换行 + `  hi` 保留两个空格）；缺文本（如 `1a`/`1a  `）报 "sed: expected \ after `a', `c' or `i'"（rc=1）。
3. **`y` 命令语法校验**：源/目标中出现未转义原始换行或定界符为换行/反斜杠时报 "unterminated `y' command"；结束定界符后跳过空格/制表符，仅接受 `;`/换行/`#`/`}`/EOF，否则报 `extra characters after command`（`y/ab/xy/p` 不再被拆成 `y`+`p`）。
4. **GNU 长选项唯一前缀与补全**：支持 `--express`/`--qu`/`--sil`/`--reg`/`--nul`/`--sep`/`--unb`/`--line-l=`/`--exp=`/`--in-p` 等无歧义缩写；新增 `--zero-terminated` 别名、`--help`、`--version`；歧义前缀报 `option '--s' is ambiguous`，无参数选项带 `=值` 报 `doesn't allow an argument`；`--bogus` 保持原诊断。
5. **`s///` 旗标遇 `}` 终止**：`1{s/a/X/}`、`/a/{s/a/X/};/b/{s/b/Y/}`、`1{s/a/X/2}` 等不再把 `}` 当成 "unknown option to `s'"，写法与 GNU 一致。
6. **正则分组回溯（核心修复）**：`MatchState` 增加 `limit` 约束（消费/重复/反向引用遵守上限，锚点与词边界仍按真实行尾判断）；`match_chain` 对单次分组从最长捕获起逐级降低上限尝试后续匹配，修复 `s/\(a*\)\1/.../` 在 `a`/`aa`/`aba`/`abcabc` 上只捕获空串的问题；`match_group_quant` 重写为递归回溯 `match_group_quant_rec`，枚举分组不同结束位置与重复次数并保留 16 次上限与零宽防死循环，修复 `\(a\|aa\)*a` 在 `aa`/`aaba`/`aaaa` 上取短匹配的问题。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_550(&mut h)`，新增 `test_shell_posix_550` 59 项（9 项 RHS 引用、11 项 a/i/c、8 项 y 语法、14 项长选项、5 项块内 `s///`、12 项分组回溯），逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- 额外差分验证（本地临时探针 `/tmp/novus-probe` 对照宿主 GNU sed 4.8）：生成 2795 个正则/替换/多行/地址组合与 340 个反向引用/歧义量词组合，行为（rc 与 stdout）0 处不一致。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4870 checks, 0 failures`（上批 4811，`/tmp/sel550_run.log`）。
- nsh release 构建：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh550_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`196 checks, 0 failures`（`/tmp/scan550.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost550.log`；`/tmp/ccwrapbin/cc` 为加的 `-Wno-format-truncation` 宿主 gcc wrapper）；其中 `shell-exec` 日志为 `4870 checks, 0 failures`。
- 上游独立门禁：`check_memcalls.py` `13/13 checks passed`（`/tmp/mem550.log`）；`check_proccalls.py` `46/46 checks passed`（`/tmp/proc550.log`）。

## 已知边界

- 正则仍为固定存储有界引擎：最多 9 组、256 节点、16 次分组重复；回溯共享 1,000,000 步预算，极端歧义模式可能提前失败。
- 分组回溯按不同结束位置枚举；同一结束位置存在多个替代分支捕获差异时仍只保留先选中的捕获组（未构造单独用例验证）。
- 错误信息统一为 `sed: <msg>`，不带 GNU 的 `-e expression #N, char M:` 偏移前缀。
- 仍缺 `--debug`、`--follow-symlinks`、多字节 collating locale、POSIX `--posix` 模式与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
