# 第 578 批：修复 xargs 遇 NUL 丢弃后续参数，并修复 truncate 尺寸解析诊断

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`18c1e5007157c6a8dde8fa3fa57c5c2113d25b91`（第 577 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 139`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/xargs.rs`：1562 行，MD5 `c36a290fb1fb195072a356960ecfc782`。重写 `parse_default` 的 NUL 处理：NUL 不再置 `stopped` 结束整个输入解析，而是仅截断当前 token（新增 `trunc` 标记，丢弃同一 token 内 NUL 之后的内容），并继续解析后续分隔符、引号与 token；警告只输出一次。引号内 NUL、反斜杠后 NUL、NUL 起始空 token、多 NUL、`-L` 行编号等路径全部对齐 GNU。
- `apps/src/shell/truncate.rs`：428 行，MD5 `1e32fa7bda96452d388e2f7bd2df5fba`。重写尺寸解析 `suffix_mult`/`parse_size`：区分无效后缀与乘数溢出（Z/Y 的 2^70/2^80 溢出），溢出统一输出 `: Value too large for defined data type`；`0Z`/`0Y` 仍接受为 0；支持无数字的裸缩放后缀（`K`/`KiB` 等，`+K` 仍无效）；跳过 `< > / %` 运算符后的空白并按 GNU 规则引用诊断里的数字（运算符与空白被剥离，`+/-` 符号保留）。
- `scripts/shell-exec-selftest.rs`：11206 行，MD5 `25d2c1f9e7aa2839ab62d9b073781676`；总数由 6243 增至 **6270 checks（+27）**。

## 修复内容

### 1. xargs 默认模式遇到 NUL 后丢弃剩余全部参数（真实 bug）

- GNU `xargs` 在默认分词模式遇到输入中的 NUL 时只警告一次，并把**当前 token** 在该字节处截断；同一 token 中 NUL 之后的字节丢弃，但分隔符、引号以及后续 token 仍继续解析并执行。旧 nsh `parse_default` 在第一个 NUL 处设置 `stopped = true` 并退出整个解析循环，导致 `printf 'a\0b c\n' | xargs printf '<%s>\n'` 只输出 `<a>`，GNU 输出 `<a>` 和 `<c>`；`\0a b\n` 旧实现直接丢弃全部输入（GNU 输出 `<>` 与 `<b>`）；`a b \0 c d\n` 丢失空 token 及 `<c>`/`<d>`。
- 修复后为 token 增加 `trunc` 状态：遇到 NUL（普通字符、引号内字符、反斜杠转义的下一个字符）时只警告一次、保留此前已累积的 token 内容、置 `trunc = true` 并继续扫描直到真正的空白/换行分隔符；分隔符仍会提交当前 token（即使为空），后续 token 正常产生。`-L` 的行 id 计数与引号未闭合诊断不受影响：`a\0'b c` 仍按 GNU 报 `unmatched single quote`。
- 新增 9 条自测：`a\0b c` 继续执行、`\0a b` 产出空 token、`a b \0 c d` 空 token、引号内 NUL、NUL 后未闭合引号、反斜杠 NUL、反斜杠后 NUL 起始空 token、`-L1` 多行继续、多 NUL 只警告一次。
- 差分：`fuzz_578_xargs.py` 140 组由修复前 7 差异降至 **1 差异**；剩余差异为 `-s 20` 与 NUL token 的极端组合——GNU 按 NUL 截断前的原始字节数计入 `-s` 限额，nsh 按截断后参数长度计入，属已记录的边缘限制。

### 2. truncate 尺寸解析诊断、溢出与裸后缀对齐 GNU（真实 bug）

- **乘数溢出漏报**：`truncate -s 5Z` / `1Y` / `18446744073709551615K` / `999999999999999999999999` 旧实现只输出 `Invalid number: '...'`，丢失 GNU 的 `: Value too large for defined data type`；且 `0Z`/`0Y` 被误报无效（GNU 接受为 0）。现 `suffix_mult` 返回 `Valid/Overflow/Invalid` 三态，后缀无效仍只报 `Invalid number`（`5Q`、`5%x`、`999...Q` 均正确），乘数为零时忽略溢出，非零乘数/系数溢出输出 `Value too large`。
- **诊断引用位置错误**：GNU 的尺寸诊断引用去除前导空白和 `< > / %` 运算符后的数字串，但保留 `+/-` 符号（` 5Z`/`<5Z`/`<5%` → `'5Z'`/`'5%'`，`+5Z` → `'+5Z'`，空串 → `''`）。旧实现始终引用原始 `argv` 字符串（如 `'<5%'`）。现按该规则维护 `diag` 指针，`< 5%`、` 5%`、`<  ` 等诊断与 GNU 一致。
- **运算符后空白**：GNU 允许 `< > / %` 后带空白（`truncate -s '> 5'`、`> K`、`<K` 均成功），旧实现报 `Invalid number: ' 5'`。现跳过运算符后的空格/制表符；`+ 5`、`- 5` 仍按 GNU 拒绝；`> +5` 仍报 `multiple relative modifiers specified`。
- **裸缩放后缀**：GNU 接受 `K`、`kB`、`KiB`、`M`、`G`、`T` 等无数字后缀（值为 1×乘数），旧实现一律无效；现支持（含运算符后 `<K`、`> K`），`+K`/`-K` 保持无效。
- 新增 18 条 truncate 自测，覆盖上述全部场景；`fuzz_578_misc.py` 140 组（truncate 100 + cksum 40）由 10 差异降至 **0 差异**；`trprobe` 34 项专项尺寸诊断 **0 差异**。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（本批新代码引入的未读赋值 warning 已消除；日志 `/home/user/.novus-tools/nsh-release-578.log`）。
- `shell-exec-selftest.sh`：**6270 checks, 0 failures**（上批 6243，+27；日志 `/home/user/.novus-tools/shell-exec-578.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-578.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-578.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-578.log`、`proc-578.log`）。
- `fuzz_578_xargs.py`：**140 组 1 差异**（修复前 7 差异；剩余为 `-s` 对 NUL token 原始长度的极端组合；日志 `/home/user/.novus-tools/fuzz-578-xargs.log`）。
- `fuzz_578_misc.py`：**140 组 0 差异**（修复前 10 差异；日志 `/home/user/.novus-tools/fuzz-578-misc.log`）；`fuzz-578-trprobe.log` 34 项 0 差异。

## 边界与未完成项

- `xargs -s` 对含 NUL token 的限额仍按截断后长度计算（GNU 按截断前原始字节数）；`-t` 的 GNU 引号拼写与长诊断文案仍为既有简化。
- `truncate -o` 的块乘数溢出诊断仍与 GNU 的逐文件 `overflow in N bytes ... for file ...` 文案不同（普通有效 `-o` 行为一致）；`truncate` 帮助为精简正文、版本为自有 `(Novus OS nsh) 1.0`。
- nsh stderr 与 stdout 共用 sink（管道中错误行参与下游处理）属既有架构限制。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
