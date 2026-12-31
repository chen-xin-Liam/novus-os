# 第 552 批：nsh `sed` 区间量词语法诊断、叠加量词与 ERE 锚点语义

## 开工检查

- 开工执行 `git fetch upstream main`（SSH key `id_ed25519_zcy`，日志 `/tmp/fetch552.log`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 112`，`upstream/main` 为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**。
- 开工前 HEAD 为第 551 批 `6c991e370d3d49890b8d0cb5a54463bf78609a0e`，工作树干净；无冲突、无未推送半成品。

## 修复与功能

文件：`apps/src/shell/sed.rs`（4856 行、163150 B，MD5 `2d0995c3a42847db9df4a7d421ff6f92`）；`scripts/shell-exec-selftest.rs`（9767 行、615455 B，MD5 `1b229cd27152fd8b5c4336d27f220364`）。

1. **区间量词语法诊断与上限**：`parse_bounds` 重写为先定位闭合定界符再校验内容，区分 `Unmatched \{`（缺失闭合，如 `a\{`、`a\{2,`）、`Invalid content of \{\}`（空内容、字母/空格、多余逗号、反向区间 `2,1` 等）与 `Regular expression too big`（数字或上下界超过 GNU `RE_DUP_MAX` 32767，含溢出饱和到 `u32::MAX` 的 `999999999999`）；反向区间先于上限检查，与 GNU 对 `a\{40000,30000\}`、`a\{32768,1\}` 的诊断一致；支持 `{,}` 作为 `{0,}`（`a\{,\}` 匹配任意个 `a`）。
2. **叠加量词语义与诊断**：`parse_quantifier` 改为循环消费连续量词；BRE 允许 `\{2\}\?`、`\{2\}\+`、`a?+`、`a??` 等叠加形式，按“对已限定表达式整体重复”的 GNU 语义通过新增 `wrap_repeat` 生成非捕获 `K_GROUP` 包装节点（不占用捕获组号，`match_group_once` 对 group=0 跳过写捕获槽），修复 `a\{2\}+` 在 `aaa` 只能匹配空/不匹配、`a?+` 等结果偏差；BRE 在已有量词后再遇 `*` 或 `\{...\}`（`a**`、`a\{2\}*`、`a*\{2\}`、`a\+\{2\}`、`a\?\{2\}`、`a\{2\}\{3\}`）报 `Invalid preceding regular expression`。ERE 允许所有连续量词叠加并同样按包装节点重复，`a{2}{3}`、`a{2}*`、`a*{2}`、`(a{2})+{2}` 等与 GNU 一致。
3. **前导量词诊断**：ERE 在序列起始处遇到 `*`、`+`、`?`、`{`（包括 `|`/`(` 后的新分支、`a|*b`、`(*a)`、`{2}a`）报 `Invalid preceding regular expression`；BRE 仍保持 GNU 的 `*`、`\+`、`\?` 字面量语义（`*a`、`\+a`、`\?a`、`^*`），但前导 `\{`（`\{2\}a`）报 `Invalid preceding regular expression`。
4. **ERE 锚点与边界量词**：ERE 模式下 `$` 一律按行尾锚点解析，修复 `sed -E 's/a$b/X/'` 错误匹配字面 `a$b`（GNU 不匹配）；转义 `\$` 仍为字面量。ERE 对锚点/词边界加量词（`^*`、`$*`、`a$*`、`\b*`、`\<*`）报 `Invalid preceding regular expression`；BRE 保留 `^*`、`$*` 的 GNU 字面量/零宽匹配行为。

## 验证

- 新增 `test_shell_posix_552` 90 项，覆盖 BRE/ERE 叠加量词语义、前导量词错误、区间量词三类诊断与 32767 边界、`{,}`、ERE 锚点；所有成功用例 stdout 与宿主 GNU sed 4.8（`LC_ALL=C`）逐字节一致，失败用例 rc=1 且错误消息（去掉 GNU `-e expression #1, char N:` 前缀后）与 GNU 完全一致。另在验证时发现 GNU 对 `a{0,32767}` 会因内存耗尽被内核杀死，未纳入回归。
- 差分对比（临时探针 vs 宿主 GNU sed 4.8）：`/tmp/seddiff7.py` 1381 组由 35 处不一致降至 17 处（剩余为 9 项 `F` 路径探针差异、4 项 `--help`/`--version` 文本、4 项未实现的 `--posix`/`--debug`）；`/tmp/seddiff10.py` 1480 组由 269 处降至 109 处；`/tmp/seddiff10_whole.py` 1120 组由 60 处降至 32 处；`/tmp/seddiff5b.py` 1030 组 0 不一致、`/tmp/seddiff8.py` 1232 组 0 不一致、`/tmp/seddiff9b.py` 43 组 0 不一致。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 5025 checks, 0 failures`（上批 4935，`/tmp/sel552_run.log`）。
- nsh release 构建：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh552_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`196 checks, 0 failures`（`/tmp/sel552_scan.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost552.log`）。
- 上游独立门禁：`python3 scripts/check_memcalls.py` 13/13；`python3 scripts/check_proccalls.py` 46/46。

## 已知边界

- 可空重复捕获组在 `\(a*\)\{0,2\}`、`\(a*\)\{2,3\}`、`\(a*\)\{2\}\1` 等模式上的捕获组选择仍未对齐 GNU（整段匹配主体已一致），diff10 剩余 109 项集中于此。
- 分组重复次数仍有 `MAX_REP=16` 上限，`\(a\)\{17\}` 等大次数分组重复尚不支持；简单字符量词已支持到 32767。
- 仍缺 `--posix`、`--debug`、`--follow-symlinks`、多字节 collating locale 与 `nsh awk`；错误文本不带 GNU 字符偏移前缀。
- 本批无 UI 改动、未做 QEMU 截图；云主机环境无 Windows 工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
