# 第 624 批：新增 `basenc`、`b2sum`、`pathchk`、`printenv` 四个内建命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 186`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 186`）。

## 新增内容

1. **`apps/src/shell/basenc.rs`**（965 行，MD5 `df4f201676a8c100c837bbc102a3c2f6`）——GNU `basenc` 8.32 兼容的多编码编解码器
   - **编码类型**：`--base64`、`--base64url`、`--base32`、`--base32hex`、`--base16`、`--base2msbf`、`--base2lsbf`、`--z85`（ZeroMQ 32/Z85）。
   - **编码**：流式逐字节输出，`-w/--wrap=COLS` 默认 76 列换行、`0` 关闭换行；base64/base32 正确补 `=`，base16 大写十六进制，base2 分别按 MSB-first/LSB-first 输出位串；Z85 按大端 32 位每 4 字节输出 5 字符，输入长度非 4 倍数时报 GNU 原文 `basenc: invalid input (length must be multiple of 4 characters)` 且不输出已完成分组（1 KiB 输出缓冲）。
   - **解码**：支持 `-d`、`-i/--ignore-garbage`，换行始终忽略；严格校验 base64/base32 填充与末尾残留、base16 仅接受大写十六进制（对齐 GNU `ff` 非法）、base2 要求 8 位完整、z85 每 5 字符一组；出错前已确定的字节按 GNU 行为先输出；z85 解码残留报 `basenc: invalid input`。
   - **CLI/错误**：缺失编码类型 `basenc: missing encoding type`、歧义长选项带候选列表（如 `--base6`）、未知选项、`--decode` 带参数报错、`-w` 非法/溢出/缺参数、多余操作数、缺失/目录输入（`read error: Is a directory`）与 GNU 对齐；支持 `--help`、`--version`、`--`、独立 `-` 与文件操作数。
   - **无堆**：4 KiB 流式读写缓冲，编码器状态栈上保存。

2. **`apps/src/shell/b2sum.rs`**（1046 行，MD5 `41e70eecb4b2ae72d55fdd41cc3eeb2d`）——RFC 7693 BLAKE2b 摘要与校验
   - **算法**：完整 12 轮 BLAKE2b（G 混合函数、SIGMA 表、128 字节块、128 位字节计数、final 标志），参数块设置输出长度；默认 512 位，`-l BITS` 支持 8–512 位且 8 的倍数（0 表示默认 512，支持 `08` 等前导零）。
   - **输出**：标准 `<hex>  <name>` / `-b` 二进制标记 `*name`、`--tag`（512 位为 `BLAKE2b (name) = hex`，其他位数为 `BLAKE2b-N (name) = hex`）、`-z` NUL 结尾且禁用文件名转义、`\`/`\n` 文件名转义；多文件逐个输出，缺失/目录等错误继续处理并 rc=1。
   - **校验**：`-c` 支持经典行与 BSD tag 行（按行内十六进制长度推断摘要位数）、`--quiet`、`--status`、`--warn`、`--strict`、`--ignore-missing`；复现 GNU 的 `OK`/`FAILED`、`FAILED open or read`、汇总 WARNING 与 `no properly formatted BLAKE2 checksum lines found` 文案；`-c` 与显式 `-b/-t`/`--tag`/`-z` 冲突时按 GNU 报错。
   - **诊断**：非法长度按 GNU 区分非数字、非 8 倍数、超过 512 位三种文案；未知选项/缺参数/缺少文件/目录/权限等与 GNU 文本一致；支持 `--length` attached 与独立参数、`-lBITS`、`--`、`--help`、`--version`。
   - **无堆**：4 KiB 流式读取，Blake2b 状态栈上保存。

3. **`apps/src/shell/pathchk.rs`**（226 行，MD5 `3e6be477bf77013a5519bbdfe8485c8d`）——文件名可移植性检查
   - `-p` 检查 POSIX 最小限制（路径长度 255、分量长度 14）；`-P` 检查空文件名与分量前导 `-`；`--portability` 等价 `-p -P`；支持 `-pP` 短簇、长选项唯一前缀、`--`、`--help`、`--version`。
   - 默认检查宿主限制（路径）与空名 `pathchk: '': No such file or directory`；与 GNU 一致，在遇到第一个非选项操作数后停止选项解析（`pathchk -P a -b c` 把 `-b` 当作操作数并报 leading '-'）。
   - 多操作数逐个诊断并汇总 rc=1；所有诊断文案与 GNU `LC_ALL=C` 输出一致。

4. **`apps/src/shell/printenv.rs`**（166 行，MD5 `fa5ec3e82dddc020d0c0aa7902abb96e`）——环境变量打印
   - 无操作数时按 `name=value` 输出全部 Shell 变量；有操作数时只输出指定变量值，任一变量未设置 rc=1；支持 `-0/--null`（NUL 结尾）；空值仅输出分隔符。
   - 支持 `--`、长短选项唯一前缀、`--help`/`--version`；未知短/长选项按 GNU 返回 rc=2 并输出 `invalid option` / `unrecognized option` 与 `Try 'printenv --help' ...`。

5. **注册**
   - `apps/src/shell/mod.rs`（1998 行，MD5 `7697590454ae0c56af4683666d1265fd`，+4）：声明 `mod basenc; mod pathchk; mod printenv; mod b2sum;`。
   - `apps/src/shell/cmds.rs`（13188 行，MD5 `421c8545270db6447fa48f591d3afa78`，+8）：导入并注册 `basenc`、`pathchk`、`printenv`、`b2sum`。

6. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13686 行，MD5 `720382941c426ba66fbf7e5c86beec1b`，+206 行）：新增 `test_shell_posix_624_basenc_b2sum_pathchk_printenv` 共 100 项：
     - `nbasenc.*` 38 项：七种编码与 z85 编解码、空输入、多组 wrap（4/0/7/5）、base64url/base32/base32hex/base16/base2/z85 解码、忽略垃圾、非法输入（缺填充、小写 hex、残缺位串、z85 长度）、缺失编码类型、歧义选项、坏 wrap、多余操作数、文件/缺失/目录、help/version；
     - `nb2sum.*` 30 项：默认/空输入、`-l 256/8/64/512/0/08`、`--tag`/`--tag -l 256`、`-b`、`-z`、文件/多文件/缺失/目录、非法长度 7/520/abc、坏选项、`-c` 空输入/`-ct` 冲突、help/version、`-c` 通过/静默/失败/tag 行/畸形行/缺失文件；
     - `npathchk.*` 17 项：正常路径、单 `-`、三种空名、`-p`/`-P` 前导 `-`、`--`、14/15 字符分量、`--portability`、多操作数汇总、缺操作数、坏选项、help/version；
     - `nprintenv.*` 15 项：单变量、换行字节、缺失/混合 rc、多变量、`-0`/`--null`、空值、`--`、全量过滤、坏短/长选项、help/version。
     - 所有用例统一带 `rm -rf /tmp/t624; mkdir -p /tmp/t624; cd /tmp/t624; ` 前缀，隔离共享 VFS。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 186`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`apps/src/shell/cmds.rs` 2 处、`parse.rs` 3 处；日志 `/home/user/.novus-tools/nsh-release-624.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7579 → 7679 checks（+100），0 failures**（日志 `/tmp/sel624.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（日志 `/tmp/scan624.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（日志 `/tmp/ref624.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch624.rc=0`，日志 `/home/user/.novus-tools/check-host-624.log`）。
- GNU 8.32 差分（宿主机 coreutils，`LC_ALL=C`，probe 重建后逐命令执行，`2>&1` 合并比较 rc 与输出字节）：
  - `basenc`：197 个编码/解码/wrap/非法输入/CLI/文件用例中，除 `--version` 使用 nsh 品牌文案（预期差异）外，其余 196 项全部一致（编码 8 类、wrap、z85、解码、ignore-garbage、诊断、错误 rc、文件/目录）；
  - `b2sum`：135 个用例（多长度 stdin、`-l`、`--tag`、`-b/-z`、文件/多文件/错误、非法长度、`-c` 通过/静默/失败/tag/缺失/畸形）全部与 GNU 一致（`--version` 按品牌文案跳过比较）；另补 4 项 128/256/1024/1025 字节（含 `truncate` 全零文件与 `-l 8`）跨块边界摘要全部一致；
  - `pathchk` + `printenv`：59 个用例中除 `pathchk --version` 品牌文案外 58 项全部一致（含 `-p`/`-P`/`--portability`、空名、前导 `-`、多操作数、停止选项解析、printenv 指定变量/NUL/缺失/选项错误）。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- 四个命令的诊断与标准输出共用 nsh 单一 Sink（与项目其他内建命令一致），重定向时诊断随 stdout 写入目标文件；与 GNU 比较时需 `2>&1` 合流。
- `basenc` 的 Z85 编码使用 1 KiB 输出缓冲以匹配 GNU 对短输入“长度非法时不输出任何分组”的行为；超过 1 KiB 的非法长度输入可能已刷新前面分组。
- nsh 参数解析单 token 上限为 255 字节，因此 `pathchk` 默认宿主限制下超过 255 字节的单个分量/超过 4095 的路径无法经 CLI 构造，相关检查代码保留但实际主要通过 `-p`（分量 14）与 `-P` 路径触发。
- `printenv` 无参数输出顺序遵循 nsh Shell 变量表插入顺序，与 GNU 的 libc 环境顺序不同；按变量名筛选的结果一致。