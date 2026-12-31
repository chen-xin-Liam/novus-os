# 第 592 批：为 grep 实现模式文件 `-f` 与 `--include/--exclude/--exclude-dir`

日期：2026-12-24

## 动机

1. 第 589–591 批已为 grep 补齐正则/固定串、递归和上下文，但 `grep -f patfile`
   （从文件逐行读模式，常配合 `-v`、多模式、脚本生成模式）仍报未知选项。
2. 递归/显式文件搜索缺少 GNU 常用的按文件名过滤选项 `--include=GLOB`、
   `--exclude=GLOB`、`--exclude-dir=GLOB`，与 GNU 差分时是明显的功能缺口。
3. `-f EMPTY`（模式集合为空）时 GNU `-c` 不输出 0 计数行，需要在计数抑制逻辑中
   把「空模式集合且未 `-v`」与既有「`-v` 且存在空模式」并列处理。

## 修改

`apps/src/shell/search.rs`（1688 行，MD5 `1309db759b0a454aff59e35018004b47`）：

- 新增静态 4096 字节模式区 `GREP_PAT` 与 `grep_load_pat_source`：`-f FILE`/`-fFILE`、
  `--file=FILE`/`--file FILE` 按行读入模式（最后换行不额外产生空模式，空文件贡献
  0 个模式，文件内空行产生空模式）；支持 `-f -`/`--file=-` 从 stdin 读取；模式文件
  缺失或读取失败报 `grep: <name>: cannot open file` rc2；超过 4096 字节报
  `grep: pattern file too large` rc2（恰好 4096 字节可用，带额外的单字节探针读），
  模式数量上限沿用 8 个，超过报 `grep: too many patterns` rc2。
- 引入 `has_pattern_source` 区分「未提供模式源，取第一个操作数为模式」与「`-f`
  提供模式源但为空文件」；空模式集合配合 `-c` 且非 `-v` 时抑制计数行（`-v -c`
  仍输出总行数），与 GNU 一致。
- 解析 `--include`、`--exclude`、`--exclude-dir`（`=` 或下一参数形式，各最多存 8 条），
  新增 `grep_glob_any`/`grep_file_included`/`grep_basename`，复用 shell 的 glob
  匹配器（支持 `*`、`?`、`[…]`）：
  - 显式文件操作数按 basename 应用 include/exclude；
  - 递归遍历对目录名应用 exclude-dir（含显式目录操作数本身，命中则整棵跳过），
    对普通文件名应用 include（多包含为并集）再应用 exclude；
  - 是否选中与原有 `-r/-R/-l/-L/-c/-n/-m/-q/-i/-w/-x/-o/-A/-B/-C` 全部正交。
- 修正容量边界：缓冲恰满时不再直接报 too large，而是用 1 字节 probe read 确认
  是否确实还有数据，避免恰好 4096 字节被误拒。

`scripts/shell-exec-selftest.rs`（11526 行，MD5 `9f4c2a90b15d1031603bb4b11ad156d4`）：
6501 → 6526 checks（+25）：`-f`/`--file=…`/附着 `-f…`、多行模式、与 `-e` 组合、
`-f -` 管道、空模式文件配合普通/`-v`/`-c`、缺失模式文件诊断与 rc、4096 字节恰好
容量与 4097 字节超限；显式文件 include/exclude、递归 include 并集、include+exclude
组合、exclude-dir 跳过子目录及根目录、exclude-dir 根目录 rc=1。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-592.log`）。
- 新增差分 `/tmp/check592_grep_f.py`：60 组中 57 组与 GNU 8.32 逐字节一致（含退出码），
  余 3 组仅为缺失文件诊断文案差异（GNU `No such file or directory`，nsh 既有的
  `cannot open file`，均 rc=2）；覆盖 `-f` 附着/长选项/多行/组合、`-f -` 从 stdin
  读模式、空模式文件计数抑制、递归 include/exclude/exclude-dir、显式文件过滤。
- 回归差分：`fuzz589_grep` 280 组 0 差异；`check589_grep2` 57 组 56 一致（余 1 为
  非法 ERE 文案）；`check591_grepctx` 53 组 51 一致（余 2 为递归遍历顺序）；
  `fuzz591_ctx` 210/0、`fuzz591_ctx2` 500/0、`fuzz585_cut` 400/0、`fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6526 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-592.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-592.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 模式文件最大 4096 字节、模式数量最多 8 个（沿用既有 GrepFlags 限制）；超限诊断见上。
- 同时给出相互矛盾的选项顺序时（例如 `--exclude='*.txt' --include='*.txt'`）本实现
  按「必须匹配任一 include 且不匹配任一 exclude」处理，GNU 在这种冲突组合下按选项
  顺序有 last-match 语义；常规的 include 并集、include+exclude 组合已对齐。
- grep 缺失文件诊断仍用 nsh 既有 `cannot open file` 文案；`--include-dir`/`--exclude-from`、
  `--color`、`-P`、前文 64 行/64 KiB 缓冲上限、递归遍历按 nsh 目录顺序等既有边界不变。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
