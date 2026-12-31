# 第 575 批：修复 wc 统计与宽度并增强 wc/head/tail 选项

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`d347a1454d3b7c98f1fc9939de35fda817800b21`（第 574 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 136`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/cmds.rs`：9338 行，MD5 `571a5985de0120297ff5698d34df5a30`。修复 `wc` 隐式/显式 `-` 输入宽度、目录零行、缺失文件 total 计数；重写 `wc` 与 `head`/`tail` 选项解析（GNU 长选项唯一前缀/歧义/帮助/版本、rc1+Try 诊断、溢出 `Value too large`）。
- `apps/src/shell/mod.rs`：1872 行，MD5 `aca9b55627da576081513b26a84d5fa7`。`Stdin` 增加 `regular_file` 标记，区分真实 `< file` 重定向与管道 spill 临时文件（`from_pipe_fd`/`is_regular_file`）。
- `scripts/shell-exec-selftest.rs`：11139 行，MD5 `0a5a8e70aa4968ae6e52cdb0438963b5`；总数由 6171 增至 **6209 checks（+38）**。

## 功能点与修复

1. **修复 `wc` 重定向宽度与管道宽度混淆（真实 bug）**：GNU `wc` 的列宽由所有常规文件输入的大小之和决定；对 `wc < f` 这类真实文件重定向应使用 fstat 文件大小（如 `wc < /c.txt` 输出 ` 4  4 24`，旧 nsh 固定按 7 列宽输出 `      4       4      24`）。但 nsh 内部用普通临时 spill 文件承载管道，不能把管道输入误当普通文件——否则 `printf 'ab\n' | wc -l -c` 从 GNU 的 7 列宽退化为 `1 3`。新增 `Stdin::regular_file` 标记，仅 `< file` 走 `fs::fstat` 宽度，管道 spill 保持非普通流宽；`wd`兼容显式 `-` 的重定向宽度。
2. **修复 `wc` 目录行与 total 判定（真实 bug）**：GNU 对目录先报 `Is a directory`，仍输出一行零计数并计入文件数与 total；旧 nsh 直接 continue 不输出零行。另修正 total 触发条件：GNU 按操作数个数决定是否打印 total（`wc missing f` 打印 f 行与 total，`wc missing missing2` 打印 `0 0 0 total`，`wc missing` 不打印 total），旧 nsh 按成功打开数量计数漏掉 total；现每个操作数先递增 files。诊断文案对齐 GNU 大写 `Is a directory`/`No such file or directory`。
3. **`wc` 长选项与诊断对齐 GNU**：新增 `WC_LONG_OPTS`（bytes/chars/lines/words/max-line-length/files0-from/help/version），支持唯一前缀（`--l`、`--ch`、`--ma`、`--f`、`--h`、`--v` 等），歧义列表、标志带值拒绝、缺参 canonical 名、未知长选项保留 `=value` 全串、rc1+`Try 'wc --help'`；`--files0-from` 支持前缀与分离/等号参数并正确跳过被消费的下一参数；新增帮助与自有版本 `wc (Novus OS nsh) 1.0`。
4. **`head`/`tail` 选项与诊断对齐 GNU**：重写 `head_tail_opts`：支持长选项唯一前缀（`--l=2`、`--li 2`、`--b=3`、`--q`、`--verb` 等）、歧义诊断（`head --v` 列 `'--verbose' '--version'`、`tail --s` 列 `'--silent' '--sleep-interval'`）、`--help`/`--version`、布尔长选项拒绝参数、缺参报 `option '--lines' requires an argument` + `Try`、短选项非法 `invalid option -- 'Y'` + `Try`、`-n`/`-c` 缺参 + `Try` 均为 rc1；保留旧式 `-NUM`。计数解析区分格式错误与溢出：格式错误只输出 `invalid number of lines/bytes: '<raw>'`，溢出输出剔除符号后的数值并追加 `: Value too large for defined data type`（如 `head -n -99999999999999999999` 报 `'99999999999999999999': Value too large...`），均 rc1 不再附 usage；`tail --sleep-interval` 在无 `-f` 时按 GNU 语义接受并忽略。
5. **自测与差分**：`shell-exec-selftest.rs` 更新旧 head/tail/wc rc2+usage 断言为 GNU 文案与 rc1，新增 wc 长前缀/帮助/版本/重定向宽度/目录零行/total 计数、head/tail 长前缀/歧义/帮助/版本/溢出剥离符号/短选项错误等断言；总数 6209 checks。新增 `fuzz_575_wc.py`（67 组）与 `fuzz_575_ht.py`（63 组）：wc 由修复前 24 差异降至 7（2 组自有版本 banner + 5 组 GNU 特殊文件名字符串引用）；ht 由修复前 29 差异降至 1（`head --v | head -n 1` 因 nsh stderr 与 stdout 共用管道，首行截断错误提示，属既有 stderr 架构限制）。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-575.log`）。
- `shell-exec-selftest.sh`：**6209 checks, 0 failures**（上批 6171，+38；日志 `/home/user/.novus-tools/shell-exec-575.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-575.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-575.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-575.log`、`proc-575.log`）。
- `fuzz_575_wc.py`：**67 组 7 差异**（2 组版本 banner + 5 组特殊文件名 GNU 引用差异；修复前 24 差异）；`fuzz_575_ht.py`：**63 组 1 差异**（stderr 共管道截断；修复前 29 差异）（日志 `/home/user/.novus-tools/fuzz-575-wc.log`、`fuzz-575-ht.log`）。

## 边界与未完成项

- `wc` 诊断/输出对含空白或控制字符的文件名未做 GNU `shell-escape` 引用（简单名不受影响）；`wc --version` 自有 banner。
- `head`/`tail` 尚未实现 `-z/--zero-terminated` 与 `tail -f/-F/--retry/--pid` 等 follow 选项；`--help` 为精简正文，版本为自有 `(Novus OS nsh) 1.0`；nsh stderr 与 stdout 共用 sink，管道中错误行会参与后续阶段输出（既有架构限制）。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
