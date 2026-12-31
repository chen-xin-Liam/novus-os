# 第 627 批：新增 `patch` 补丁应用命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 189`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 仍无新提交，HEAD 前序为 `9badee95c449d0230510414b2ba0f181e3979440`）。

## 新增内容

1. **`apps/src/shell/patch.rs`**（1345 行，MD5 `71919970ca5626df254ece231cb20b6c`）——GNU patch 2.7.6 常用子集的无堆实现
   - **补丁格式**：自动识别统一 diff（`---`/`+++` + `@@`）、上下文 diff（`***`/`---` + `***************`）、普通 diff（`NcN`/`NaN`/`NdN`，配合原文件名操作数），支持同一补丁内多个文件头与多 hunk；上下文 diff 按 GNU 语义从另一侧公共行重建纯插入/纯删除 hunk 省略的上下文行；处理 `\ No newline at end of file`（区分旧/新侧分别标记）。
   - **选项**：`-p/--strip=N`（默认取 basename，即相当于 `-p` 取最后一段）、`-i/--input=FILE`（缺省从 stdin 读补丁）、`-o/--output=FILE`、`-r/--reject-file=FILE`、`-R/--reverse`、`-N/--forward`、`-b/--backup`、`-z/--suffix=SUFFIX`（默认 `.orig`）、`-E/--remove-empty-files`、`-l/--ignore-whitespace`、`-F/--fuzz`（接受，精确匹配定位）、`-t/--batch`（检测到反向时自动 `Assuming -R` 应用）、`-f/--force`、`-s/--quiet`、`--dry-run`、`-u/-c/-n/-e`（格式自动识别，接受）、`--posix`/`--verbose`、`--help`/`--version`、`--`。
   - **定位与应用语义**：按 hunk header 期望位置精确匹配；不匹配时全文件扫描最近精确匹配位置并输出 GNU 风格 `Hunk #N succeeded at L (offset K lines).`（含正负号与单复数）；空范围和纯插入偏移按 GNU `old_start` 位置语义处理。保留原始文件中未改动行的真实空白（`-l` 忽略空白匹配时不会用补丁文本覆盖原行）。上下文/普通/统一三格式的新增、删除、修改、混合 hunk 均按 GNU 对齐。
   - **反向与已应用检测**：`-R` 按交换新旧侧执行；`-N` 检测到首 hunk 新侧匹配时输出 `Reversed (or previously applied) patch detected!  Skipping patch.`、保留原文件、写 `.rej` 并 rc=1（`--dry-run` 不写 reject）；`-t` 检测到反向时输出 `Assuming -R.` 并自动反向应用 rc=0；默认非交互（无 `-t/-f/-N/-R`）按 GNU 提问 `Assume -R? [n] ` / `Apply anyway? [n] ` 后跳过并保存 rejects；`-f` 强制按原文应用、不匹配正常报 FAILED。
   - **备份/输出/reject**：`-b` 或任何 hunk 失败或 `-t` 自动反向（mismatch）时写入 `<suffix>` 备份；`-o` 写输出文件不改原文件，提示 `patching file OUT (read from FILE)`；失败时写 `FILE.rej`（或 `-r` 指定文件），含原始 unified/context 头与失败 hunk 原文，输出 `K out of N hunk(s) FAILED -- saving rejects to file ...`；`--dry-run` 打印 `checking file ...` 且不写目标/备份/reject。`+++ /dev/null` 删除结果为空或 `-E` 空结果时自动 unlink（dry-run 不删）；`-s` 抑制进度与逐 hunk 失败行，但仍输出最终失败汇总并写 reject。
   - **新建与诊断**：`--- /dev/null` 时创建新文件；`-p` 剥离后无文件名输出 GNU 风格 `can't find file to patch at input line N`、`Perhaps you used the wrong -p or --strip option?`（未显式 `-p` 时为 `Perhaps you should have used...`）、`The text leading up to this was:` 头预览与 `Skipping patch.` / `N out of N hunk(s) ignored` rc=1。空补丁 rc=0；纯垃圾或无效首 hunk 头输出 `Only garbage was found in the patch input.` rc=2；未知选项/缺参数/缺补丁文件/非法数值诊断与 GNU 文案一致 rc=2；malformed patch 输出 `patching file NAME` 与 `patch: **** malformed patch at line N` rc=2 且不改目标。
   - **无堆**：静态存储池 `PBUF_MAX=64 KiB`、`FBUF_MAX=96 KiB`、`OBUF_MAX=128 KiB`，`MAX_PLINES/MAX_LINES/MAX_HLINES=4096`、`MAX_HUNKS=256`；超过上限输出 `output file too large for nsh buffer` 等明确诊断，不静默截断。

2. **注册**
   - `apps/src/shell/mod.rs`（2003 行，MD5 `bd3122c7b180a82ced5dddacebafaddb`，+1）：声明 `mod patch;`。
   - `apps/src/shell/cmds.rs`（13198 行，MD5 `c5f6d3c84fe22b5753bb0c91975aea57`，+2）：导入 `cmd_patch` 并在 `BUILTINS` 注册 `patch`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（14013 行，MD5 `7d6f40976d2f55fb3c753278999b6381`，+54 行）：新增 54 项 `npatch.*`（`/tmp/t627` 隔离目录），覆盖统一/上下文/普通三格式应用、stdin 管道、`-R`、`--dry-run`、`-s`、`-o`、失败 reject 与 `.orig` 备份、正负 offset、增删行、`-p0`/`-p1`/默认 basename、`/dev/null` 新建与删除、`-b`/`-z`、多 hunk、上下文纯插入/中段删除/全删/反向、普通 diff 操作数、`-N` 跳过及 dry-run、`-t` 自动反向、默认反向跳过、`-l` 空白忽略保留原空白、部分失败 reject、多文件 unified/context、自定义 `-r`、空文件删除 `-E`、`-f` 失败备份、`-s` 失败、无末尾换行双向、TAB 时间戳头、长选项组合、`--`、坏选项/缺参数/缺补丁文件/缺目标/wrong -p/剥离为空/空补丁/垃圾/坏 hunk 头、help 首行、version。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 189`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on；`patch.rs` 新增 warning 已清零，日志 `/home/user/.novus-tools/nsh-release-627.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7811 → 7865 checks（+54），0 failures**（`/tmp/sel627.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（`/tmp/scan627.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**（`/tmp/mem627.log`）；`python3 scripts/check_proccalls.py`：**46/46**（`/tmp/proc627.log`）。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**（`/tmp/ref627.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch627.rc=0`，日志 `/home/user/.novus-tools/check-host-627.log`）。
- GNU 差分（宿主机 GNU patch 2.7.6，`LC_ALL=C`，probe 重建后逐命令比较 rc、stdout 与文件字节/存在性）：
  - 定向 34 例（`/tmp/patch_test.py`）：32 例字节级一致；2 例差异为 nsh 既有的 `ls` 多列空格格式（与 patch 无关）与 `--version` 品牌文案（GNU 长版权 vs `patch (Novus OS nsh) 1.0`）。
  - 扩展 42 例（`/tmp/patch_test2.py`）：除 `ls` 格式（5 例）与 malformed 诊断尾部文本（1 例）外全部一致；覆盖 `diff -u/-c/--normal` 生成补丁回灌、纯增/纯删/混合/无末尾换行、多文件 context、`-E`、`-r`、`-b`/`-f` 失败备份、`-t` 自动反向、`--strip`、`-p0` 缺目标提示、空补丁、非法头等。
  - 边界 26 例（`/tmp/patch_test3.py`）：除 `cat` 缺文件报错大小写（3 例，nsh cat 既有文案）与无操作数 normal diff 一致性外全部一致；覆盖部分失败 reject、双失败、负偏移、上下文无末尾换行、`-p1` 新建、TAB 头、长选项、`-s` 失败、`--dev/null` 删除、`-E`、context/normal reject、`-t` 上下文反向、空补丁、垃圾输入。
  - 合计 102 例中 patch 相关行为全部对齐 GNU（仅 `ls`/`cat` 展示格式、version 品牌、malformed 行尾说明这些非 patch 核心差异）；此外 selftest 54 项期望由 GNU 逐例核对一致后写入。

## 已知边界

- `patch.rs` 静态池上限 64 KiB 补丁 / 96 KiB 目标 / 128 KiB 结果 / 4096 行 / 256 hunk；超限报错，不支持超大文件。
- 接受 `-F/--fuzz`、`-u/-c/-n/-e` 但不执行模糊 context 匹配或 ed 脚本解析；`-u/-c/-n` 仅依赖自动识别，ed 格式补丁会报 garbage/malformed。
- 不支持 `--merge`、`-D/--ifdef`、`-Y/-B/-V/-g` 前缀/版本控制备份、`-d/--directory`、`--reject-format`、`--binary` 特殊处理、`--follow-symlinks`、`--read-only`、quoted filenames 转义、补丁前邮件头等 leading garbage 跳过、补丁里的 `Prereq:`/`Index:` 元数据。
- `-F` 无模糊匹配，`-l` 仅将空白折叠为单空格比较且保留原文；CRLF 行尾按 LF 处理（不保留 `\r`）；多文件补丁共享同一 `-r` reject 文件时后写覆盖前写（未实现 GNU 多文件 reject 合并策略）。
- malformed patch 只保证 rc=2、不修改目标及输出行号与 `patching file NAME`，行尾附加内容不逐字复刻 GNU；普通 diff 无原文件名操作数时与 GNU 一样报 garbage。
- 与项目其他命令一致，诊断与 stdout 共用单一 Sink，重定向时诊断随 stdout 写入目标。
