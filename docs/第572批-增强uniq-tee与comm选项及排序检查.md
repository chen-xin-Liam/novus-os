# 第 572 批：增强 uniq/tee/comm 选项解析并修复 comm 排序检查与 NUL 分隔

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`88ff943df7d91b1ced65d1e2c8822d484d4e43f5`（第 571 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 133`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/uniq.rs`：952 行，MD5 `22fabff899e00cd73d7e049c9a967a7d`。重写长选项解析、数字参数与 GNU 诊断，补齐帮助/版本。
- `apps/src/shell/tee.rs`：336 行，MD5 `1754b1f91f42965c0a43569b2974c5c5`。补齐长选项唯一前缀、帮助/版本、`--output-error=exit/exit-nopipe` 遇错即停与资源收尾。
- `apps/src/shell/comm.rs`：796 行，MD5 `5a65b99ef065dbd766cc84ba1cf9a2f5`。新增 `-z/--zero-terminated`，修复默认排序检查语义，补齐选项解析与帮助/版本。
- `scripts/shell-exec-selftest.rs`：10986 行，MD5 `a45a09ea267a41ae1a3a659d3cbbf220`；总数由 5989 增至 6058 checks（+69）。

## 功能点与修复

1. **`uniq` 选项解析与诊断对齐 GNU**：新增 12 项长选项表（`count/repeated/unique/ignore-case/skip-fields/skip-chars/check-chars/zero-terminated/all-repeated/group/help/version`），支持任意唯一前缀并输出歧义诊断（如 `uniq --c` 列出 `--count` 与 `--check-chars`，`--s` 列出 `--skip-fields` 与 `--skip-chars`）；`--help/--version` 在遇到时立即返回 0，保留 GNU 对额外操作数先报错的顺序；数字解析允许前导空白与 `+`、拒绝负号、超大值按 GNU 接受，并按字段输出 `invalid number of fields to skip` / `bytes to skip` / `bytes to compare`；短/长非法选项、缺参、标志带参数、第三个操作数统一 rc1 与 `Try 'uniq --help' for more information.`；`--all-repeated` 与 `--group` 的值前缀匹配及与 `-c` 的互斥错误保持 GNU 文案。
2. **`tee` 选项解析与 `--output-error` 行为补齐**：新增 5 项长选项表（`append/ignore-interrupts/output-error/help/version`），支持唯一前缀（`--out=warn`、`--app`、`--ig`、`--h` 等）；`--output-error=exit` / `exit-nopipe` 在打开文件失败或写入失败时立即关闭已打开的文件槽并返回 1，不继续读取标准输入；`warn` / `warn-nopipe` 保持继续处理并返回 1；空值 `--output-error=` 仍匹配全部四个模式并报 `ambiguous argument ''`；非法选项、缺参、标志带参数、歧义参数统一 rc1 与 Try 诊断；`--help/--version` 可用。
3. **修复 `comm` 默认排序检查语义（真实 bug）**：原实现遇到第一条逆序行就立刻中止并漏掉后续输出与总诊断，与 GNU 不符。现在按 GNU 模型实现：默认模式仅在出现过不可配对行后启用检查（`seen_unpairable`），每文件最多警告一次，警告后继续完成输出，EOF 时回查前两行以捕获启用前发生的逆序，收尾再输出 `comm: input is not in sorted order` 并 rc1；`--check-order` 在发现逆序时立即以 rc1 终止且不再输出剩余行/总计/收尾诊断；`--nocheck-order` 完全关闭检查；两个文件都逆序但全部可配对时默认不报错。随机差分 220 组与 GNU 逐字节一致。
4. **`comm` 新增 NUL 行分隔与选项对齐**：实现 `-z` / `--zero-terminated`，输入按 NUL 切行、输出每行（含 `--total` 汇总行）以 NUL 结束，无末尾 NUL 的尾行与换行模式一样参与比较并正常输出 NUL 结尾；新增长选项唯一前缀（`--c/--ch/--n/--no/--o/--out/--t/--z` 等）、`--help/--version`，非法短/长选项、缺参、标志带参数、缺操作数、额外操作数由旧 rc2 + usage 改为 rc1 + `Try 'comm --help' for more information.`；重复指定不同 `--output-delimiter` 报 `comm: multiple output delimiters specified` rc1，相同值重复允许。
5. **自测与差分**：`shell-exec-selftest.rs` 更新 `uniq`/`tee`/`comm` 旧 rc2/usage 断言并新增前缀、帮助/版本、歧义、数字解析、NUL 分隔、排序检查、`--output-error` 退出行为等断言，总数 6058 checks。`fuzz_572.py` 356 组 0 差异（`uniq` 随机 stdin 180 组 + 固定选项 29 组 + 文件输入输出 60 组；`tee` 随机文件/追加/模式 70 组 + 固定 17 组）；`fuzz_comm572.py` 243 组中 241 组逐字节一致，随机 220 组 0 差异，剩余 2 组仅 GNU 完整帮助附注与版本版权文本差异。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-build-572.log`）。
- `shell-exec-selftest.sh`：**6058 checks, 0 failures**（上批 5989，+69；日志 `/home/user/.novus-tools/shell-exec-572.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-572.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-572.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46。
- `fuzz_572.py`：**356 组 0 差异**（日志 `/home/user/.novus-tools/fuzz-572.log`）；`fuzz_comm572.py`：随机 **220 组 0 差异**（日志 `/home/user/.novus-tools/fuzz-comm-572.log`）。

## 边界与未完成项

- `comm` 的 `--output-delimiter` 存储上限仍为 64 字节，超过会截断；GNU 支持任意长度。`comm --help` 保留 GNU 风格主体与选项说明，但不含 GNU 发行版附注链接；`--version` 使用 nsh 自有 `comm (Novus OS nsh) 1.0`。文件打开错误文案沿用 nsh 小写风格。
- `tee` 在 nsh 中无 SIGPIPE 信号语义，`*-nopipe` 行为等同对应基础模式；`uniq` 诊断与帮助为 nsh 实现，版本行使用自有文本。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。