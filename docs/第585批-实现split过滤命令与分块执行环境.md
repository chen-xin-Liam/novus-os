# 第 585 批：实现 `split --filter=COMMAND` 与分块执行环境

## 背景与问题

1. `split --filter=COMMAND` 一直明确报 `split: --filter is not supported`，是 split 帮助文本与 GNU coreutils 行为中缺失最明显的功能。
2. 第 584 批总表边界已记录该项未实现；本批将其补齐，覆盖字节分块、行分块、`-C/--line-bytes` 尾部搬移、`-n` 字节/行分块与 `-n r/N` 轮转分块。
3. filter 命令需要在子 shell 语义下运行并看到 `$FILE`，不能把 `cd`、变量赋值或 `exit` 泄漏回调用者；分块内容通过临时 scratch 交给命令 stdin，命令 stdout 直接写回 split 的输出。

## 修复

### 1. 子 shell 风格的 filter 执行入口

- `apps/src/shell/mod.rs`（1934 行，MD5 `b7eccb12084f8d66ebe78d382abaa257`）：
  - 新增 `Shell::run_filter_command(line, file, out, stdin)`：保存并恢复 `vars/vcount/aliases/acount/cwd/cwd_len/pos/pos_len/pcount/exit_code/opt_e/opt_x/opt_pipefail/opt_u`，设置 `FILE` 变量后在 `sdepth` 限额与 `trace_depth` 保护下调用 `run_line_inherit`，把子命令 `exit_code` 作为返回值；filter 中的 `cd`、`FILE=custom`、`exit N` 不影响父 shell。

### 2. `split --filter=COMMAND` 完整实现

- `apps/src/shell/split.rs`（1402 行，MD5 `a6d13540942db2665d389fbc051b566d`）：
  - 解析 `--filter=CMD` / `--filter CMD` 及其唯一前缀缩写（加入 `filter` 候选并补 `needs_arg`），帮助文本新增 `--filter=COMMAND    write to shell COMMAND; file name is $FILE`。
  - `OutSet` 新增 filter 与 scratch/输出名状态：filter 模式不再打开 `xaa` 输出文件，而是把每个分块写入根目录唯一 scratch（原子序号 `/.spfN`），在 `close()` 时把 scratch 作为 `Stdin::from_fd` 交给 `run_filter_command`，环境变量 `$FILE` 设为该分块应输出的名字，随后 unlink scratch；子命令 stdout 直接进入 split 输出 sink。
  - 过滤命令失败立即停止后续分块，输出 `split: with FILE=<name>, exit <status> from command: <CMD>`，split 返回子命令退出码；已有分块内容已输出，后续分块不再执行。
  - `--verbose` 与 filter 组合时把 `executing with FILE=<name>` 缓存到唯一 scratch（`/.spvN`），全部分块结束后按 GNU stdio 缓冲顺序统一回放并清理，与 GNU 输出顺序一致。
  - `open_at` 对 filter 模式保存最终 `$FILE` 名字、创建/截断 scratch；`move_tail`（`-C/--line-bytes`）在打开新分块前保存旧分块名与 scratch，移动尾部后先对旧分块执行 filter 再切换，保证旧分块内容/文件名正确且不泄漏临时文件。
  - `-n K/N`、`-n l/K/N`、`-n r/K/N` 等抽取到 stdout 的分块与 filter 组合按 GNU 文案拒绝：`split: --filter does not process a chunk extracted to stdout` + `Try 'split --help' for more information.`，在任何输入打开/读取前返回 1。
  - `-n r/N` 文件模式与 filter 组合新增 `number_round_robin_files_filter`：先把流式输入（含 stdin 管道）落到唯一 scratch（`/.sprN`，同时统计记录数），再按槽位 0..N-1 逐次回放 scratch、把 `rec % N == slot` 的记录写入当前分块并执行 filter；`-e` 跳过无记录槽位，结束后清理 scratch；常量内存、支持非 seekable stdin，输出名沿用既有 suffix 规则。
  - 其余分块模式（`-b`、`-l`、`-C`、`-n N`、`-n l/N`）均走同一 `OutSet` 关闭/filter 路径；空输入不执行 filter 直接 rc=0。

### 3. 回归与差分验证

- `scripts/shell-exec-selftest.rs`（11338 行，MD5 `461659ac68e66e3a800770b66ff71863`）：6381 → **6397 checks / 0 failures**（净增 16 条 `split.filter_*`：大写过滤、`$FILE` 输出、filter 写文件、失败退出码 3、失败后停止、verbose 延迟回放、`-C` 尾部搬移、`-n 2`、`-n l/2`、`-n r/N` 及 `-e` 空槽、stdout 抽取拒绝、空输入不执行、子 shell 状态隔离、管道命令、缺失参数）。
- 差分验证（probe 重建后对宿主 GNU coreutils 8.32）：
  - `/tmp/fuzz585_filter.py`：26 组定向（各选项顺序、stdin/文件、`-C`、`-n 2/l/2/r/1/2`、`--filter` 重复、`exit 3/7`、多操作数、cwd/`FILE` 隔离）25 组逐字节一致；唯一差异是过滤命令本身含分号时外部 `sh` 的诊断文案（GNU `sh: 1: ... not found`，nsh 内建 `command not found`），split 自身错误行与退出码一致。
  - `/tmp/fuzz585_filter2.py`：18 种过滤命令 × 15 种选项组合 = 270 组，除 `ls` 列格式差异（13 组，nsh 多列 vs GNU 单列）外过滤输出、文件名、退出码全一致。
  - `-C` 尾部搬移定向：5 组分隔符数据 × 6 种大小 × 2 种过滤器 = 60 组 0 差异。
  - `-n r/N` 轮转定向：11 组数据 × 5 种 N × `-e`/非 `-e` × `-t :`/`-a 3` 共 180 组，170 组实质比较逐字节一致；10 组空输入 `-e` 均 rc=0 且不产文件，仅后续 `cksum out-*` 无匹配时的诊断引号文案既有差异。
- `shell-scan-selftest.sh`：196 checks / 0 failures（日志 `/home/user/.novus-tools/shell-scan-585.log`）。
- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-585.log`）。
- `make check-host`（`HOSTCC=/home/user/.novus-tools/ccwrapbin/cc`）：180 PASS / 0 FAIL（日志 `/home/user/.novus-tools/check-host-585.log`）。
- `check_memcalls.py` 13/13、`check_proccalls.py` 46/46。
- 上游同步：开工 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` = `0 146`，**上游 main 无新提交**（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。

## 边界与说明

- filter 模式下 `$FILE` 仍使用 nsh 既有变量值 64 字节上限（超长前缀/后缀可能被截断）；`--filter` 与 `-n K/N` 抽块到 stdout 的拒绝文案对齐 GNU，与 `-n r/K/N` 抽块同样按 GNU 顺序在输入打开前报错。
- 轮转 `-n r/N --filter` 通过 scratch 两次 I/O 实现，常量内存但输入会落盘一次；filter 子命令 stdout/stderr 继续共用 nsh sink（既有全局限制）。
- 既有未实现项不变：`sed --debug`、`head/tail -f/-F/--retry/--pid`、`xargs -P >1` 等；cut 非法选项诊断优先级与 GNU 仍有既有差异；`tree` 仍为 nsh 简化格式。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows 构建脚本/junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
