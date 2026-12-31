# 第 579 批：补齐 xargs 尺寸统计/诊断边界，并实现 sort -m 真正的归并

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`e3cd9db162d90e38e79a59d2269d040406ed417d`（第 578 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 140`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/xargs.rs`：1625 行，MD5 `90f6dd47fba37e258ca52322d9b472f0`。
- `apps/src/shell/sort.rs`：2520 行，MD5 `9dd0d92ad8674bb8471d9d0b0cfdfacf`。
- `scripts/shell-exec-selftest.rs`：11231 行，MD5 `8788da015a3224b6cd386d2320aa0bb3`；总数由 6270 增至 **6290 checks（+20）**。

## 修复内容

### 1. xargs `-s` 逻辑长度统计（真实 bug，关闭上一批唯一剩余差分）

- 上一批遗留：`printf 'b2\0a2ab\0a21b\0' | xargs -s 20 ...` 时 GNU 报 `argument line too long`，NSH 只输出 `<b2>`。根因是 `Item` 只保存 NUL 截断后的可见长度，GNU `-s` 却按**截断前的逻辑 token 长度**计费。现为 `Item` 增加 `raw_len`：
  - 默认模式：普通字符、引号内字符、引号外 NUL、反斜杠转义的下一个字符都计 1；引号与反斜杠自身不计（`"a b"` 按 3 计、`a\ b` 按 3 计），NUL 之后同 token 的字符继续计费（`a\0bbb` 按 5 计）。
  - 字面分隔符模式 `-0`/`-d`：按原始记录字节数计费（`a\0bbb:x` 的第一项按 5 计）。
  - `-I` 替换模式：按替换展开后的逻辑长度计费，占位符每出现一次都按 `raw_len` 计，其余参数文本按 1 字节计；生成的命令行文本仍只含 NUL 前可见内容。
- 诊断对齐：初始化命令行（命令名及其固定参数）就超过 `-s` 时输出 `xargs: cannot fit single argument within argument list size limit`（对应 GNU `-s 4 echo`、`-s 13 printf '<%s>\n'`）；`-I` 模式下替换后超过 `-s` 输出 `xargs: argument list too long`（GNU 在 `-I` 下的专用文案）。
- `-I` 生成参数遇到含 NUL 项时按 GNU 的 C 字符串拼接语义在 NUL 处截断：`xargs -I{} printf '<%s>\n' 'x{}y'` 处理 `a\0bbb` 输出 `<xa>`（GNU 行为；之前输出 `<xay>`），`{}y`→`<a>`、`{}{}`→`<a>`，而 `-s` 计费仍按完整的 `x{}y` 逻辑长度。
- 默认模式 EOF 尾项：输入以纯引用空 token 结束时（无尾随空白），GNU 在已经输出过至少一个参数后丢弃该空尾项：`printf "c ''" | xargs printf '<%s>\n'` 输出 `<c>`（之前多出 `<>`）；单独 `''` 仍输出一个 `<>`，`c '' `（带空白）输出 `<c>` 与 `<>`，含 NUL/转义的 `x \0` 仍输出 `<>`。
- 新增 13 条 xargs 自测（579 段 9 条 + 后续 4 条：初始化超限文案、EOF 空引用尾项三种形态）。

### 2. `sort -m/--merge` 之前只是被解析却未实现（真实功能缺陷）

- 问题：`plan.merge` 标志仅设置、从未被读取，`sort -m` 实际走下普通的全量 `sort_indices`；对单文件 `sort -m f`，GNU 假定输入有序并原样透传，NSH 却重新排序；对多文件未有序输入，GNU 按各文件待处理首行做归并，NSH 输出全局排序结果（例如 f1=`c\na`、f2=`b`，GNU 输出 `b c a`，旧 NSH 输出 `a b c`）。
- 修复：`Store` 新增静态 `mheads: [u16; MAX_LINES]` 保存每个来源的当前待处理行；`merge_indices(n, nsources, plan)` 利用各来源记录在 `STORE.lines` 中连续存放的特点，每轮在全部来源头行中用既有比较器 `cmp_sort_lines` 选最小者写入 `order`，前移该来源游标（`idx + 1` 且 `src` 相同），无头行则置 `u16::MAX`。主流程 `plan.merge` 时调用 `merge_indices`，否则保持 `sort_indices`。
- 完整兼容既有选项：`-r`、`-u`、`-s`、`-n`、`-f`、`-V`、`-k`、`-t`、`-b`、`-o FILE`（归并顺序写入输出文件）、stdin `-`、`--files0-from`。单文件保持原顺序，多文件按 GNU 首行归并模型（包括未排序输入中间 peek 行为）。
- 更新既有 `sort.merge_two` 测试期望：`/s501` 为未排序的 `b a c`，`sort -m /s501 /s501` 的 GNU 实际输出是 `b a b a c c`（旧测试按旧错误实现期望 `a a b b c c`）；新增 7 条 `sort.m579_*` 自测覆盖单文件透传、未排序双文件、peek、reverse、unique、`-o`、`-s -k1,1` 稳定 tie。
- `fuzz_579_sortm.py`：90 组（1–3 文件、随机有序/未排序、全部上述选项及 stdin）**0 差异**。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-579.log`）。
- `shell-exec-selftest.sh`：**6290 checks, 0 failures**（上批 6270，+20；日志 `/home/user/.novus-tools/shell-exec-579.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-579.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-579.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-579.log`、`proc-579.log`）。
- GNU 差分：
  - `fuzz_578_xargs.py` 140 组：**0 差异**（第 578 批为 1 差异，本轮关闭；日志 `/home/user/.novus-tools/fuzz-579-xargs-578reg.log`）。
  - `fuzz_579_xargs.py` 120 组（随机 NUL/引号/转义 + `-s` 8..34 + `-I`/`-d`/`-n2`）：**10 差异**，全部集中在 `-I` 模式下输入后续行语法错误（未闭合引号）或与前序项超限的先后顺序——GNU 逐行解析执行，NSH 先完整解析再执行；默认/`-d`/`-n2` 与 `-I` 正常路径无差异（日志 `/home/user/.novus-tools/fuzz-579-xargs.log`）。
  - `fuzz_579_sortm.py` 90 组：**0 差异**（日志 `/home/user/.novus-tools/fuzz-579-sortm.log`）。
  - `fuzz_579_scan.py` 370 组（comm/join/nl/od/fold/rev/uniq/sort/tee 含 sort -m）：**0 差异**（日志 `/home/user/.novus-tools/fuzz-579-scan.log`）。

## 边界与未完成项

- `xargs -I` 仍是“先扫描整个输入生成 Items、再逐项执行”：若后续行存在未闭合引号/反斜杠语法错误，GNU 会先执行此前合法项并报错退出，NSH 当前在解析阶段即报错、不执行任何项；此外子命令输出与 xargs 诊断在合并流中的先后顺序可能不同（异步进程 stderr 交错），属既有架构限制。
- 第 578 批记录的 `truncate -o` 块乘数溢出逐文件文案、`tac -r`、`wc` 特殊文件名 shell-escape、`head/tail -f`、stderr 共 sink 等边界保持未变。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
