# 第 560 批：修复 nsh `md5sum`/`sha256sum` 校验语义、补 `wc` 长选项

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`ffe0c9002fb4b628575fb0d2749dc2f27d4db150`（第 559 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 121`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/md5sum.rs`：978 行、29066 B，MD5 `83456cc6d642274788b77da4bdcd85ac`。
- `apps/src/shell/sha256sum.rs`：842 行、24196 B，MD5 `73b762a8488e30298ae830a46f79d83a`。
- `apps/src/shell/cmds.rs`：8520 行、293296 B，MD5 `7cb0e57063c2ac6ad39afaacafe98a5d`。
- `scripts/shell-exec-selftest.rs`：10332 行、674171 B，MD5 `51e59e761d94f980697814550a6a78f9`。

## 修复项

1. **`md5sum -c` / `sha256sum -c` 逐清单统计与退出码对齐 GNU 8.32**：原先把所有清单的计数合并到一个全局 `Stats`，任何清单只要缺少可解析行仍会进入通用 `WARNING: N line(s) improperly formatted`，退出码为 0（除非 `--strict`），且 `--ignore-missing` 下所有文件都缺失时也返回 0。现在改为每个清单独立统计，逐清单输出 GNU 结果：
   - 清单内没有任何格式正确的行（空文件、纯注释、全是坏行）→ 输出 `<list>: no properly formatted MD5/SHA256 checksum lines found` 并返回 1，即使带 `--status`/`--quiet` 也会报告；
   - 有至少一行正确且无失败时，格式坏行只在 `--strict` 下导致退出码 1，仍按 GNU 顺序输出 `WARNING`（先格式错误、再打不开文件、最后校验不匹配）；
   - `--ignore-missing` 且没有任何文件被实际校验时 → 输出 `<list>: no file was verified` 并返回 1（`--status` 下不输出但仍返回 1）；
   - `--status` 仍保留“列出的文件打不开”时的打开错误诊断，仅抑制 `OK`/`FAILED` 与汇总 `WARNING`；
   - 标准输入清单的显示名改为 GNU 的 `'standard input'`（含每行 `--warn` 提示）。
2. **校验行解析补齐 GNU 规则**：两种摘要工具都支持行首空白（`   <hex>  name`）、摘要后单个空格/制表符分隔（`<hex> name`、`<hex><TAB>name`）、单个空格后紧跟 `*` 的二进制指示、转义摘要行首反斜杠（`\<hex>  name`）、以 `#` 开头的整行注释；BSD 标签行接受 `MD5(name) = <hex>`/`SHA256(name) = <hex>`（空格可省）及 `=` 两侧的制表符/多空白，并仍取最后一个 `)` 作为文件名结尾。补上 GNU `split_3` 的 `bsd_reversed` 状态：同一清单混用单空格经典格式与双空格/`*` 经典格式时，按 GNU 规则把后续行判为文件名带前导空格的另一布局，不再误判或静默吃字符。
3. **`wc` 支持 GNU 长选项**：此前 `wc --lines/--words/--bytes/--chars/--max-line-length` 都被单字母循环当成 `invalid option -- '-'` 拒绝，只有短选项可用。现在五个长选项都支持，并沿用“首次显式选项清空默认三项”的语义；未知长选项输出 `wc: unrecognized option '--bogus'` 与 usage 并返回 2。短选项组合、`-` 标准输入、多文件合计等既有行为不变。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5514 checks, 0 failures`（上批 5476，+38；日志 `/home/user/.novus-tools/shell-exec-560.log`）。新增/修正覆盖：`md5.check_*` 的空清单、纯注释、注释跳过、行首空白、单空格、制表符、`*` 指示、转义摘要、BSD 制表符/无空格、混用布局拒绝、多清单分别报错、`--status` 打开错误、`--ignore-missing` 未校验报错、标准输入 `--warn`；`sha.check_*` 对应的 14 条用例及 `sha.check_gone_ignore` 新语义；`wc.long_*` 8 条。
- 差分回归（宿主 GNU coreutils 8.32，`LC_ALL=C`）：新增 `fuzz_md5sum560.py` 292 组 → 60 组差异全部限于既有 nsh 风格差异：未找到文件的诊断文案（nsh `no such file` vs GNU `No such file or directory`）及顺序（nsh 先诊断后 `FAILED open or read`，GNU 因 stdout 缓冲先 `FAILED` 后 stderr），以及 nsh 保留的 CRLF 容忍（GNU 把 `\r` 当文件名一部分）；所有格式解析、注释、退出码、`--warn/--strict/--quiet/--status/--ignore-missing`、多清单与标准输入语义 0 差异。`fuzz_sha256sum560.py` 292 组同样仅余上述 60 组诊断风格差异，校验语义 0 差异。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-560.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-560.log`，仅既有 5 条 `parse.rs` warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-560.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- 保留 nsh 现有打不开文件诊断的文案与先后顺序，不改成 GNU 的 `No such file or directory`/stdout 先出 `FAILED`，以免改动既有 10 余条自测与统一诊断风格；不影响校验结果与退出码。
- 保留 `md5sum -c`/`sha256sum -c` 对 CRLF 清单剥离行尾 `\r` 的便利行为（GNU 不剥离）。
- `wc` 仍未实现 `--files0-from`、`--help`/`--version` 与 GNU 按文件大小对齐列宽的等宽输出（本轮只修长选项不可用导致的拒绝）。
- 仍保留之前未做项：8 MiB 系统卷 staging 余量、浏览器其它 scheme/URL 缺口、kernel/fs 显式 TODO 降级路径、非理想设备宿主机用例、UI 交互截图缺陷、长会话反复开关窗口键盘失效定位。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。