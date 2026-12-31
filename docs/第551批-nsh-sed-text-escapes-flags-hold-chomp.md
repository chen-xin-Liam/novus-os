# 第 551 批：nsh `sed` 文本转义、数字旗标、hold 换行与分组重复语义

## 开工检查

- 开工执行 `git fetch upstream main`（SSH key `id_ed25519_zcy`，日志 `/tmp/fetch551.log`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 111`，`upstream/main` 为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**。
- 开工前 HEAD 为第 550 批 `862698ad84dc9f9021bf8ac5adf91c0d87617562`，工作树干净；无冲突、无未推送半成品。

## 修复与功能

文件：`apps/src/shell/sed.rs`（4744 行、159227 B，MD5 `52d8aff93cecb67c26be512689f98f10`）；`scripts/shell-exec-selftest.rs`（9668 行、605265 B，MD5 `55815bf592566d3522897d989883565f`）。

1. **`a`/`i`/`c` 文本按 GNU 规则解码转义**：`emit_text` 改为逐字节调用现有 `gnu_escape`，补全此前只处理反斜杠换行的缺口。`\ `、`\\`、`\t`、`\n`、`\xHH`、`\oNNN`、`\dNNN`、`\cX` 与未知转义 `\q`（输出 `q`）均与 GNU sed 4.8 对齐；尾随未转义反斜杠按 GNU 丢弃，`1a hello\` 输出 `hello`，`1a hello\\` 输出 `hello\`。
2. **`a`/`i`/`c` 无文本语义与脚本源拼接**：`parse_text_arg` 返回 `(start, len, no_text)`，无文本时置 `flags |= 128`，使 `1a\`、`1i\` 不追加/不插入空行，`1c\` 不输出替换文本；`1a\\`、`1i\\`、`1c\\` 仍输出一个空行。脚本源拼接不再无条件给每个 `-e` 追加 `\n` 或给 `-f` 末尾补 `\n`：仅在相邻源之间插入一个 `\n`，修复单个 `-e '1a\'` 的 EOF 语义，并让 `-e '1a\' -e 'X'` 正确拼成续行文本 `X`。
3. **`s///` 数字旗标校验**：解析数字位时记录 `seen_nth`，拒绝 `s/a/X/0`、`s/a/X/00`（`number option to \`s' command may not be zero`）与 `s/a/X/1g2`（`multiple number options to \`s' command`）；`s/a/X/01` 仍为第 1 次匹配；超过 65535 的数字（如 `65535`/`65536`）饱和为 65535，与 GNU 对长行输入的无匹配行为等价（nsh 行上限 2048）。
4. **输出状态机与 hold space 换行（chomp）语义**：`emit_piece` 即使输出空片段且 `with_term=false` 也更新 `st.started`/`st.ended_term`，修复 `printf abc | sed -n 'z;p'` 与 `z;p;p` 少输出分隔符；`run_script` 增加持久 `hnl` 跟踪 hold space 是否带记录分隔符：`h`/`H` 赋 `hnl = r.nl`，`g`/`G` 赋 `r.nl = hnl`，`x` 交换两者，`z` 保持 `r.nl`。由此对齐 `G;p`、`H;g;p`、`H;x;G;p`、`x;p`、`g;p` 以及 `-z` 无末尾 NUL 输入与有 NUL 输入的输出字节（含 `\0` 终止符数量）。
5. **分组重复量词的空匹配回溯**：`match_group_quant_rec` 遇零宽匹配（`end == pos`）时，仅在当前计数小于量词下限 `min`（还欠最小重复）时继续递归，否则直接 `break` 交由外层 `match_chain(next, caps)`，避免可选空重复覆盖捕获组或在非匹配字符处错误拒绝。`\(a*\)\{2\}` 在 `abc` 上得 `<a>bc`、`AbC` 上得 `<>AbC`、`g` 后缀下分别为 `<a>b<>c<>` 与 `<>A<>b<>C<>`，与 GNU 一致；`\(a*\)\{2,3\}`、`\(a*\)\{0,1\}`、`\(a\)\{2\}`、ERE `(a*){2}` 及替代分支 `\(a\|b\)\{2\}` 均对齐。
6. **多文件流与 `-i` 备份回归覆盖**：新增多输入默认流式、`-s` 分文件、`-i*.bk` 备份后缀末 3 项用例，与既有 batch 534/541 的 `*` 替换测试共同覆盖。

## 验证

- 新增 `test_shell_posix_551` 共 65 项（19 项 `a/i/c` 转义与尾随反斜杠、4 项多 `-e`、8 项数字旗标、19 项 chomp/hold/`-z` 输出状态、12 项分组重复量词、3 项多文件与 `-i`）；在临时探针 `/tmp/novus-probe` 与宿主 GNU sed 4.8（`LC_ALL=C`）逐项比对 rc 与 stdout，62 项常规用例 62/62 一致，3 项文件用例按 GNU 语义核对一致。
- 大规模差分（临时探针 vs 宿主 GNU sed 4.8）：`/tmp/seddiff5b.py` 1030 组 hold/multiline/branch/地址/`-z` 等 0 不一致；`/tmp/seddiff8.py` 1232 组普通/`-z`/`-n` × 有无末尾换行 × 38 命令 0 不一致；`/tmp/seddiff9b.py` 43 组多文件/`-s`/`F`/`-i`/`r/R/w/W` 0 不一致；`/tmp/seddiff10.py` 1480 组重复分组正则中 269 处差异已归入已知边界（可空重复捕获选择、叠加量词语法诊断）。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4935 checks, 0 failures`（上批 4870，`/tmp/sel551_run.log`）。
- nsh release 构建：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh551_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`196 checks, 0 failures`（`/tmp/sel551_scan.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost551.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`；`python3 scripts/check_proccalls.py` `46/46 checks passed`（证据 `out/ci/memcalls-abi.json`、`out/ci/proccalls-abi.json`）。

## 已知边界

- `a/i/c` 末尾 3 个及以上连续反斜杠的 GNU 细节仍未完全复刻（常规 0/1/2 个反斜杠已对齐）。
- 可空重复捕获组在所有分支下仍只保留首个捕获；叠加量词（如 `a*\{2\}`）GNU 报 `Invalid preceding regular expression`，nsh 仍接受；`s///e` 与 `w` 文件的差分差异来自临时探针 VFS/Out 合并 stderr，非 sed 逻辑问题。
- GNU `--help`/`--version` 文本长度与内容仍为 nsh 简短版；`--posix`、`--debug`、`--follow-symlinks` 未实现；错误文本不带 GNU `-e expression #N, char M:` 前缀。
- 正则引擎仍有 9 捕获组、256 节点、16 次重复、1,000,000 步预算上限；多字节 collating locale 与 `nsh awk` 不在本批范围。
- 本批无 UI 改动、未做 QEMU 截图；云主机环境无 `x86_64-w64-mingw32-g++`/Windows 工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
