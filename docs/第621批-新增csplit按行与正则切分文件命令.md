# 第 621 批：新增 `csplit` 按行号/正则切分文件命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 183`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 183`）。

## 新增功能

1. **`apps/src/shell/csplit.rs`**（1128 行，MD5 `2fa0064c4693af46c14178c390c37f6f`）——GNU coreutils `csplit` 的无堆实现
   - **模式**：整数行号 `N`（在指定行之前切分，1-based）、`/REGEXP/[OFFSET]` 在匹配行前切分、`%REGEXP%[OFFSET]` 丢弃到匹配行前且不产生文件、`{N}` 重复前一模式 N 次、`{*}` 尽可能重复；偏移必须为 `+N`/`-N`（允许 `+0`）；空正则 `//` 匹配当前搜索行；BRE 直接复用 `sed.rs` 的 `compile_re`/`re_is_match`（支持 `^`/`$`/字符类等），匹配前去掉行尾换行。
   - **GNU 切分语义细节（均经宿主机 GNU csplit 8.32 差分锁定）**：
     - 行号重复按原行号递增（`3 {2}` → 3/6/9）；行号相同发出 `warning: line number 'N' is the same as preceding line number` 并生成空片段；行号变小报错并**无视 `-k` 清理已建文件**。
     - 正则模式维护搜索下限 `regex_floor`：一次匹配后下一正则从 `max(cur, floor)+1` 起搜（`/c/ /c/`、`/c/+1 /c/`、`/c/-1 /c/`、`/c/ 4 /c/` 等与 GNU 一致）；`%c% {*}` 到无匹配时丢弃末尾剩余片段（GNU 行为，rc=0 且不产生文件）；`{N}` 无匹配报 `match not found on repetition K`，`{*}` 对正则静默结束、对行号越界报错。
     - `--suppress-matched` 抑制的是切点行（匹配行 + 偏移）；后面还有模式/重复时跳过该切点行（`cur=target+1`），最后一个正则模式不抑制；整数模式始终抑制；偏移 `+1`/`-1` 组合与 GNU 输出逐字节一致（`/c/+1 /e/` 生成 `a b c`、空文件、`e f`）。
     - 行号模式指向当前切点之前时生成空片段且不移动 `cur`（`/d/ 2` 后保留从 `d` 起的剩余数据）；`--suppress-matched` 下则额外前移一行（`2 2` → `a`、空、`d e`）。
     - 空输入配合整数模式按 GNU 创建空 `xx00` 后报 `csplit: input disappeared`（不因错误清理）；`-k` 在越界/无匹配时保留“剩余输入”片段并打印字节数；无 `-k` 时清理已建片段。
   - **选项**：`-b/--suffix-format=FORMAT`（完整替换后缀，支持 `%%` 字面百分号、`-`/`0` 标志、宽度与 `.精度`，如 `%03d`、`x%dy`、`%-5.3d`、`%5.3d`、`%025.3d`；按 GNU 校验缺失 `%`、过多转换、非法转换字符（如 `%s`/`%ld`/`%+d`）、非法 flags（`%#d`））、`-f/--prefix`、`-n/--digits`（默认 2，允许 `0`）、`-s/--quiet`/`--silent`/`-q`、`-z/--elide-empty-files`（不创建空文件也不打印其计数；空输入错误特例仍建空 `xx00`）、`-k/--keep-files`、`--suppress-matched`、`--`、`--help`、`--version`；短选项簇与 attached/separate 传值；选项可出现在文件/模式之后；`-` 读标准输入。
   - **错误与清理**：缺失操作数/文件后缺模式、未知长/短选项、缺参数、非法数字、`0` 行号、非法模式、非法偏移、缺失文件/目录/权限、非法正则、越界、无匹配等均 rc=1，诊断统一 `csplit:` 前缀；输出文件相对 shell cwd 解析（`abs_path` + `openat`），出错默认 `unlink` 清理已创建片段。
   - **无堆边界**：64 KiB 静态输入 arena、4096 行表、1024 个输出文件跟踪、8 KiB 前缀/格式来自命令行切片；输入超限报 `csplit: input too large (limit 65536 bytes)`，行数超限报 `csplit: too many lines (limit 4096)`。

2. **注册与接线**
   - `apps/src/shell/mod.rs`（MD5 `0f726ef0860e6b8633c49a48cbdfc247`，+1）：声明 `mod csplit;`。
   - `apps/src/shell/cmds.rs`（MD5 `06dced5dfe1aec51330480bb86106d71`，+2）：引入 `cmd_csplit`，在 `BUILTINS` 注册 `("csplit", cmd_csplit)`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（MD5 `75f684b856e87a6a005c61409e75149a`，+111 行）：新增 `csplit621.*` 54 项，覆盖基本/静默字节计数、`-f/-n/-b`（含 `%`/字面 `%%`/精度/错误格式）、正则边界与偏移、`%` 跳过与重复、行号/正则重复、`{*}` 停止、`/c/ /c/` 与偏移搜索下限、行号回退空片段、`--suppress-matched` 整数/正则/多模式/偏移、空输入、越界清理与 `-k` 保留、各错误诊断、重复行警告、stdin `-`、无尾换行、`-z` 省略空片段、选项后置、长选项、`--`、version/help。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 183`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`apps/src/shell/cmds.rs` 2 处、`apps/src/shell/parse.rs` 3 处；日志 `/home/user/.novus-tools/nsh-release-621.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7442 → 7496 checks（+54），0 failures**（日志 `/tmp/sel621.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（日志 `/tmp/scan621.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（日志 `/tmp/ref621.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch621.rc=0`，日志 `/home/user/.novus-tools/check-host-621.log`）。
- GNU 差分（宿主机 `/usr/bin/csplit` coreutils 8.32，`LC_ALL=C`，probe 重建后逐命令执行；比较 rc、stdout 字节计数、输出文件名与 MD5）：
  - 基础集 **59/59** 语义一致（仅 nsh 诊断与 stdout 合流于同一 Sink，GNU 分流 stderr）；
  - 追加边界集 **57/57** 语义一致，覆盖 `%` 跳过 + `{*}`、正则搜索下限、`--suppress-matched` 偏移组合、行号回退、`-k` 保留剩余片段、`-z`、空输入、格式 flags/精度/错误、重复与越界错误等；
  - `--help`/`--version` 输出 nsh 自有品牌文案（首行 `Usage: csplit [OPTION]... FILE PATTERN...` / `csplit (Novus OS nsh) 1.0`）。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- 输入上限 64 KiB、4096 行、1024 个输出片段；超出明确报错，不进行动态分配。
- 正则使用 `sed.rs` 的 BRE 引擎（共享 2048 节点/组数等静态上限），不支持 GNU 的 `\<`/`\w` 外的全部 GNU 扩展；空正则按 GNU `//` 语义匹配当前搜索行；错误诊断不附加 GNU `regcomp` 的英文原因后缀。
- `%REGEXP%` 与 `--suppress-matched` 同时使用的少见组合、多个连续 `{N}` 重复规格的错误提示序号未逐一纳入 GNU 差分；常规单重复规格已覆盖。
- 仅实现 FILE 操作数（`-` 或单个路径），不接收多个输入文件；无 `--verbose` 等 GNU 额外选项。
- 诊断与标准输出共用 nsh 单一 Sink（与项目其他内建命令一致）。