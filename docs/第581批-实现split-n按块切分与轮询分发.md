# 第 581 批：实现 split -n/--number 六种按块切分模式

## 背景与问题

`apps/src/shell/split.rs` 此前在长选项 `--number` 和短选项 `-n` 上都直接输出 `not supported` 并返回 1。GNU split 的 `-n/--number=CHUNKS` 支持六种形式：

- `N`：按输入文件大小均分成 N 个文件；
- `K/N`：按相同大小边界把第 K 份写到标准输出；
- `l/N`：按字节目标边界切 N 个文件，但不在记录中间断开；
- `l/K/N`：同 `l/N` 的边界，只输出第 K 份到标准输出；
- `r/N`：按记录轮询分发到 N 个文件（可从管道流式读取）；
- `r/K/N`：按记录轮询，只输出第 K 份到标准输出（可从管道流式读取）。

`-e/--elide-empty-files` 对 `-n` 生成的空文件应省略并压缩后缀编号；目录输入在需要文件大小的模式下 GNU 输出 `cannot determine file size: Is a directory`。

## 实现

`apps/src/shell/split.rs`（1129 行，MD5 `91a2fa63fae4ec49a0d80fdf68929001`）：

1. 新增 `NKind { Bytes, Lines, RoundRobin }`、`NumberSpec { kind, chunks, kth: Option<u64> }`、`Mode::Number(NumberSpec)` 与 `elide` 解析标志；帮助文本补齐 `-e`、`-n` 及六种 CHUNKS 说明。
2. 新增 `parse_count`/`count_overflow`/`parse_number_spec`：支持前导 `+`、空 K（如 `/2`、`l//2` 视为无 K 的文件切分）、`0` 与溢出诊断（`invalid number of chunks` / `invalid chunk number` 加 `Numerical result out of range` / `Value too large for defined data type`），保持 `cannot split in more than one way` 冲突检查。
3. 大小计算遵循 GNU 规则 `chunk = max(1, size / N)`：前 N-1 份取 chunk 字节，最后一份接收剩余字节（输入小于 N 时靠后文件为空）；`l/N` 在记录结束（`sep` 或 EOF 末尾不完整记录）时，按累积记录边界跨过 `chunk` 的整数倍切分并允许连续空块；`K/N`、`l/K/N` 用同一组边界只向 stdout 写第 K 份；`r/N`、`r/K/N` 按 `record_index % N` 轮询记录并支持 `-t SEP`，无需预先知道大小，因此可从管道读取。
4. 输入大小：文件操作数经 `fstat` 获取；stdin 仅在 `Stdin::is_regular_file()` 且 `fstat` 可用时用 `st_size - 当前偏移`，管道对 `N`/`K/N`/`l/N`/`l/K/N` 输出 `split: -: cannot determine file size`（或原文件名）。
5. 输出管理：`OutSet` 拆出 `open_at(index, append, announce)`，保留原诊断文案与 `--verbose` 语义；`-n` 文件模式显式创建每个非空块，`-e` 时跳过空块且延迟生成后缀编号以压缩命名；`r/N` 用 `open_at` 按槽位 `O_TRUNC`/`O_APPEND` 写入（非 `-e` 预先创建全部 N 个文件，`-e` 仅创建实际收到记录的前缀槽位并保留 `--verbose` 创建提示）。
6. 目录操作数在需要大小的 `-n N` / `K/N` / `l/...` 下输出 `split: NAME: cannot determine file size: Is a directory`，`r/...` 仍输出 `split: NAME: Is a directory`；其他既有模式（`-b/-l/-C`）保持原目录诊断不变。

## 验证

- `shell-exec-selftest.sh`：6299 → **6321 checks / 0 failures**（新增 22 条 `split.m581_*`，覆盖字节/行/轮询、stdout 模式、`-e` 压缩与全空、`--verbose`、数字后缀起点、`-t :`、管道 `r/`、大小不足产生空文件、零值/越界/溢出诊断、管道无法确定大小、目录诊断）。`scripts/shell-exec-selftest.rs` 11262 行，MD5 `c8d99499842792c4d884e93493e2e689`。
- 差分测试（GNU coreutils 8.32，`LC_ALL=C`，逐文件存在性/内容与 stdout/rc 比对）：
  - `/tmp/test581_dir.py`：26 种规格 × 7 种数据 × `-e` 共 364 组，**0 差异**；
  - `/tmp/test581_opt.py`：25 组选项组合（verbose、后缀起点、附加后缀、`-t`、`-d/-x`、长选项等）× 5 种数据共 125 组，**0 差异**；
  - `/tmp/fuzz581_splitn.py`：随机 180 组（N/K/N/l/r/`-t :`/`-e`/文件与管道）**0 差异**；
  - `/tmp/test581_err2.py`：45 组非法 CHUNKS/冲突/管道错误与目录、缺文件场景，除 `ls` 列表排版外 0 差异（错误文案与返回码逐字一致）。
- `shell-scan-selftest.sh`：196 checks / 0 failures（日志 `/home/user/.novus-tools/shell-scan-581.log`）。
- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-581.log`）。
- `make check-host`（`HOSTCC=/home/user/.novus-tools/ccwrapbin/cc`）：180 PASS / 0 FAIL（日志 `/home/user/.novus-tools/check-host-581.log`）。
- `check_memcalls.py` 13/13、`check_proccalls.py` 46/46。
- 上游同步：开工 `git fetch upstream main`，`rev-list --left-right --count upstream/main...HEAD` = `0 142`，**上游 main 无新提交**。

## 边界与说明

- `split --filter=COMMAND` 仍未实现；`-n` 下 `-e`、`-t`、后缀/前缀/verbose 已覆盖。
- `r/N` 为按记录路由，每切换记录会打开/关闭目标文件（正确性优先，未做多 fd 缓存）；`l/N` 与字节模式仅在需要大小时要求可确定文件长度。
- 既有 `sed s///e` 外部命令报错文案与 `invalid reference` 前缀差异、`tac -r`、`head/tail -f`、`wc` 文件名转义、stderr 共 sink 等未变。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows 构建脚本/junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
