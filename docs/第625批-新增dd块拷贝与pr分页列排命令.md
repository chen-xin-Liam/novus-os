# 第 625 批：新增 `dd` 块设备/文件拷贝转换与 `pr` 分页列排两个内建命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 187`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 187`）。

## 新增内容

1. **`apps/src/shell/dd.rs`**（1098 行，MD5 `c40d2d722b00c6e331d9da6b8416d6cd`）——GNU coreutils 8.32 `dd` 无堆实现
   - **操作数**：`if=`、`of=`、`bs=`、`ibs=`、`obs=`、`cbs=`、`skip=`、`seek=`、`count=`、`conv=`、`iflag=`、`oflag=`、`status=`，以及 `--help`/`--version`。
   - **大小后缀**：支持 GNU dd 的 `c/w/b`、`k/K/kB/KiB`、`M/MB/MiB`、`G/GB/GiB`、`T/TB/TiB`、`P/PB/PiB`、`E/EB/EiB`、`Z/ZB/ZiB`、`Y/YB/YiB`、`R/RB/RiB`、`Q/QB/QiB` 十进制/二进制后缀和 `NxM` 乘积；溢出、非法值、0 块大小、前后缀残缺等诊断与 GNU 对齐。
   - **数据转换**：`conv=lcase`、`ucase`、`swab`（奇数字节补 NUL 交换）、`sync`（短块补 NUL 至 ibs）、`notrunc`、`nocreat`、`excl`、`noerror`、`fdatasync`、`fsync`、`sparse`；`iflag=fullblock`、`count_bytes`、`skip_bytes` 等标志，`oflag=append`、`seek_bytes`。
   - **块与偏移**：支持独立 `ibs/obs` 按逻辑块读写、`skip/seek` 块/字节定位，输出文件不预先截断而按写入结果 `ftruncate`，`conv=notrunc` 保留被覆盖块之前及之后的内容；`oflag=append` 缺 `conv=notrunc` 时输出 GNU 警告。
   - **错误与诊断**：缺文件、目录、空操作数、冲突选项、`bs=0`、非法后缀、未知操作数、`/dev/full`/`EINVAL`、`fsync` 到标准输出等均按 GNU 文案与 rc；`ascii/ebcdic/ibm/block/unblock` 明确报 `dd: conversion 'X' is not supported by nsh` 且 rc=1，不静默产出错误字节。
   - **无堆**：4 KiB 固定栈缓冲流式拷贝，逻辑块以计数与分块方式支持大块（上限 64 MiB，超出报类似 GNU 的 memory exhausted 诊断）。

2. **`apps/src/shell/pr.rs`**（1661 行，MD5 `000d62f3d605b75549dee5a04c501e99`）——GNU coreutils 8.32 `pr` 分页与多列排版
   - **页面几何**：默认每页 `-l/--length`（66）行：5 行页眉、`PAGE_LENGTH-10` 正文行、正文不足补空行、5 行页脚；`-t/--omit-header`/`-T` 省略页眉页脚并把整页 `PAGE_LENGTH` 行留给正文；`page_len <= 10` 隐含 `-t`；`-F/-f/--form-feed` 页尾改输出 `\x0c` 且不补齐正文；空输入不输出任何内容。
   - **页眉**：默认/`-D/--date-format` 日期（实现 strftime 常用子集 `%Y %y %m %d %e %H %M %S %F %T %R %b %B %a %j %I %p %% %Z %z`）、`-h/--header` 标题、右侧 `Page N`；标题在日期与页码之间居中并按 GNU 最小空格与碰撞顺延规则布局；`-o/--indent` 对页眉首行/正文/页脚缩进；`-w/--width` 与 `-W/--page-width`。
   - **列模式**：`-COLUMN/--columns`、`-a/--across`；向下按 GNU 均衡列长（前 `N%cols` 列多一行）计算每列起点与索引，跨行按行优先；列宽 `(width - (cols-1)*sep_len) / cols`，默认分隔空格，`-S/--sep-string` 自定义字符串并补齐列宽，`-s/--separator`（含多字符，GNU 8.32 实测按整个参数作为分隔串）关闭默认补齐，仅在显式 `-w/-W` 时截断并补齐；`-J/--join-lines` 合并整行不补齐不截断；`-W` 单列也截断；列间空白与编号前导空白按 8 列 Tab 停止压缩（与 GNU 输出字节一致）；列宽算得 0 报 `pr: page width too narrow` rc=1。
   - **行号**：`-n[SEP[DIGITS]]` 支持 `-n`/`-n3`/`-n:3`/`-n:`，右对齐、默认 5 位与 TAB 分隔；`-N/--first-line-number`；编号超过 `DIGITS` 位时按 GNU 截取末尾 `DIGITS` 位（`N=100000` 显示 `00000` 并递增），单列与普通多列编号的字段宽度、TAB 本地展开和列间空白均与 GNU 对齐。
   - **其他选项**：`-d/--double-space`（单列/合并每行后均加空行，普通多列仅在行间加空行，复现 GNU 尾部差异）；`+FIRST[:LAST]`/`--pages=FIRST[:LAST]` 起止页与 `starting page number ... exceeds page count ...` 行为；`-r/--no-file-warnings` 静默缺文件告警但保留 rc；多文件逐个处理，缺失/目录继续后续文件并汇总 rc；`-m/--merge` 并行多文件按列合并，与显式列数冲突报 GNU 文案；`--`、`-`、长短选项 attached/独立参数、`--help`/`--version`。
   - **无堆**：静态 64 KiB 行数据 arena（最多 8192 行）和 4 KiB 读缓冲；超限明确报 `pr: input too large for nsh buffer`，不静默截断。

3. **注册**
   - `apps/src/shell/mod.rs`（2000 行，MD5 `c4d3ceba2157c4547307ee1ce2589c50`，+2）：声明 `mod dd; mod pr;`。
   - `apps/src/shell/cmds.rs`（13192 行，MD5 `6e3b1e7576a4a3e48ad439ae6f57b427`，+4）：导入并注册 `dd`、`pr`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13865 行，MD5 `1caad9a617a55bd46d3932206f861de9`，+179 行）：在 `test_shell_posix_624_basenc_b2sum_pathchk_printenv` 之后新增本批 89 项（`/tmp/t625` 隔离目录）：
     - `ndd.*` 30 项：help/version、基础读写、`bs`、`ibs/obs`、`conv=sync`、`swab+sync`、`lcase/ucase`、`count`、`iflag=count_bytes/skip_bytes`、文件 `if/of`、`notrunc`、`seek`、`oflag=seek_bytes`、`oflag=append`、`excl`、`nocreat`、缺文件/目录、非法操作数与块大小、后缀 `1K`、`2x3`、`status=noxfer`、坏选项；
     - `npr.*` 59 项：help/version、带页眉 12 行页、空输入、`-t`、2/4 列均衡、`-a`、列宽、`-s:`、`-s: -w`、多字符 `-s:3`、`-S'|'`、`-J`、单列/多列/位数/起始行号/回绕/截断编号、双倍行距单列与多列、缩进、自定义页眉、默认日期与 `%Y-%m-%d %H:%M`/`%F %T`/`%a %b %e %Y %j %I %p`/`%%` 日期格式（宿主机 RTC 固定 2026-12-21 21:30:05 Monday）、`+2`、`+1:1`、越界页、`-F` 字节输出、多文件、显式 `-`、`-m` 2/3 文件、`-m -s`、`-m -J`、`-m` 列数冲突、`-m` 页眉、`-r`/缺文件/目录、列宽过窄、`-l 0`、坏短/长选项、`--bogus=1`、`--help=1`、`-0`、坏 `-n`、坏 `+` 参数、`+2:1` 缺文件、长选项组合及 help 首行。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 187`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（日志 `/home/user/.novus-tools/nsh-release-625.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7679 → 7768 checks（+89），0 failures**（日志 `/tmp/sel625.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（日志 `/tmp/scan625.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**（`/tmp/mem625.log`）；`python3 scripts/check_proccalls.py`：**46/46**（`/tmp/proc625.log`）。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（`/tmp/ref625.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch625.rc=0`，日志 `/home/user/.novus-tools/check-host-625.log`）。
- GNU 8.32 差分（宿主机 coreutils，`LC_ALL=C`，probe 重建后逐命令执行，比较 rc 与输出字节）：
  - `dd`（`/tmp/dd_diff.py`，86 项）：**86/86 全部一致**，覆盖块大小/后缀/乘积、`ibs/obs`、`sync/swab/lcase/ucase`、`count/skip` 块与字节、`seek`/`notrunc`/`append`/`excl`/`nocreat`、`if/of` 文件/缺失/目录、`status=noxfer`、非法参数与 `--help` 首行（`--version` 按 nsh 品牌文案单独断言）。
  - `pr`（`/tmp/pr_diff.py` 121 项 + `/tmp/pr_diff2.py` 96 项）：**215/217 项字节级一致**；差异仅 2 项，均为 GNU 8.32 在 `-J -n`（整行合并同时编号）和 `-m -n`（并行合并同时编号）下把行号前缀与列间空白混合后的怪异错位，nsh 在这两种非常规组合下输出整齐的编号前缀与分栏，已在“已知边界”列明；单列与普通多列编号、页面几何、Tab 压缩、均衡列长、`-s` 多字符、`-F`、`+PAGES`、`-m`/`-J`（不编号）等均逐字节匹配。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `pr` 的 `-J -n` 与 `-m -n` 组合与 GNU 8.32 的错位输出不同（见上）；nsh 选择保持列/前缀对齐，其余编号路径与 GNU 一致；`-s` 多字符参数按 GNU 8.32 实测作为整段分隔串处理。
- `pr` 输入需完整缓存在 64 KiB 静态 arena（最多 8192 行）以支持分页回退与多列重排，超出会报 `pr: input too large for nsh buffer`；GNU 无此限制。
- `pr` 的 `-e/-i/-c/-v` 被接受但不改写字节（不展开/压缩 Tab、不转义控制字符），文档头注释已注明；日期 `strftime` 仅实现常用子集，未知 `%X` 原样输出。
- `dd` 的编码表/记录格式转换（`ascii`/`ebcdic`/`ibm`/`block`/`unblock`）明确拒绝并报 rc=1，不静默错误转换；`cbs` 仅解析校验用于拒绝路径，未支持块记录转换。
- `dd`/`pr` 的诊断与 stdout 共用 nsh 单一 Sink（与项目其他内建命令一致），重定向时诊断随 stdout 写入目标；与 GNU 比较时采用 `2>&1` 合流。
- `pr` 页眉文件名按 GNU 规则对含特殊字符的操作数用 shell 引号形式显示；普通安全文件名原样显示。