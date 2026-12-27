# 第 654 批：cmp 对齐 GNU diffutils 完整帮助、选项/数值解析、跳读与输出行为

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 653 批提交 `05dad2786f063ee01fc3e64c62931ecff9351e7a`，工作树干净。

## 本批方向

本机 `/usr/bin/cmp` 属于 GNU diffutils 3.8（非 coreutils）。既有实现只覆盖基础比较，选项层、数值解析、跳读/同文件语义、错误诊断和输出格式均与 GNU 存在差异：帮助缺少 `Mandatory arguments`、`-v` 与 GNU 帮助页脚；不支持 GNU 长选项唯一前缀缩写、`--bytes`/`--ignore-initial` 分离参数、`-v` 版本、`-c` 与 `--print-chars` 别名、`-l/-s` 互斥；数值只接受有限后缀且不支持 base-0（八进制/十六进制）、前导空白、`+`/`-0` 与 i64 上界；`-i`/位置 SKIP 组合与 GNU 不一致，跳读后行号未重置；同名文件短路在跳过值不等时仍错误返回 0；`-s` 未抑制缺失文件诊断、目录/缺失检查顺序错误；空文件名误报目录；`-l` 字节编号未按 GNU 宽度右对齐，`-l -b` 首字节描述缺少 4 列填充；普通差异文案应为 `char`（`-b` 才为 `byte`）。本批逐项对齐。

## 修改内容

### `apps/src/shell/cmp.rs`（609 → 923 行，MD5 `38e1e01584de7ee47f06d6ea7c1d696f`）

- **完整 GNU 帮助与版本**：`CMP_HELP` 替换为 GNU diffutils 3.8 原文帮助（1315 字节，MD5 `efe53f2f08f955f4ae2e9c1bcdaa4dba`，逐字节一致），补齐 `Mandatory arguments`、GNU `T/P/E/Z/Y` 后缀说明、退出状态与 diffutils 帮助页脚；新增 `-v`、`--version`（含唯一前缀 `--vers`）输出项目统一品牌串 `cmp (Novus OS nsh) 1.0`。
- **GNU getopt_long 选项层**：
  - 按 GNU 声明顺序维护 `CMP_LONG`：`print-bytes, print-chars, ignore-initial, verbose, bytes, silent, quiet, version, help`；支持任意唯一前缀缩写（`--h`、`--by`、`--ig`、`--print-b`、`--print-c`、`--vers` 等），空前缀 `--=x`/`--=` 与 `--v`/`--ver`/`--p`/`--pr`/`--print-` 输出 GNU `ambiguous; possibilities:` 全候选列表，未知选项保留原始参数（含 `=值`）。
  - 无参选项带 `=值` 报 `option '--<规范名>' doesn't allow an argument`；带参选项支持 `=值` 与分离参数，缺参报 `option '--<规范名>' requires an argument`（短选项保持 `option requires an argument -- 'x'`）；新增 `-c` 短别名与 `--print-chars` 长别名（等价 `-b`）。
  - 一旦同时出现 `-l` 与 `-s` 立即报 `options -l and -s are incompatible`（先于后续 `--help`、缺参、非法选项与多操作数诊断）；诊断文案统一使用 GNU diffutils 的 `cmp: Try 'cmp --help' for more information.`。
  - 缺失操作数按 GNU 使用最后一个原始 argv 参数：`missing operand after '<argv[argc-1]>'`（如 `-b`、`--quiet`、`--`、被选项消费的参数值）；额外操作数校验移到位置 SKIP1/SKIP2 解析之后，使 `cmp f g bad 2 3`/`cmp f g 1 bad 3` 优先报非法 `--ignore-initial` 值，再报 `extra operand '3'`。
- **数值解析对齐 strtoumax(base=0) 与 GNU 后缀**：
  - 支持前导 C 空白（空格/TAB/换行/CR/VT/FF）、可选 `+`/`-`（`-0` 为 0，其余负值为非法）、`0x`/`0X` 十六进制、前导 `0` 八进制、十进制；拒绝尾随空白/多余字符与 `08`、`0x` 等无效形式。
  - 支持 `k/K/M/G/T/P/E/Z/Y` 二进制（1024^n，`k` 小写亦接受）、`<S>B` 十进制（1000^n，如 `kB/KB/MB`）、`<S>iB` 二进制（如 `KiB/kiB/MiB`）；`0Z`/`0Y` 合法为 0，非零值超过 `INTMAX_MAX`（9223372036854775807）或溢出判非法。
  - `-i SKIP1:SKIP2` 保持 GNU 错误子串：冒号前非法报整个参数，冒号后非法只报冒号后的剩余串（`1:`→`''`、`1:2:3`→`'2:3'`、`1:x`→`'x'`）。
- **组合选项与跳读语义**：
  - 多次 `-n`/`--bytes` 取较小值（最小值语义）；多次 `-i` 与位置 SKIP1/SKIP2 对 FILE1/FILE2 各分量取较大值（最大值语义）；位置 SKIP1 仅作用于 FILE1，缺省 SKIP2 保持 0/原值。
  - 跳读后比较偏移、行号与 EOF 计数重置为 1/0（跳过前缀不再计入 line）。
- **文件处理、诊断与同文件短路**：
  - 先解析/stat 两个操作数并报告缺失（`-s` 时抑制缺失/打开诊断），再统一做目录检查（目录 `Is a directory` 即使在 `-s` 下仍输出），与 GNU 的 `d1 /nowhere` → `/nowhere: No such file or directory`、`-s d /nowhere` 静默返回 2 一致。
  - 空操作数直接报 `No such file or directory`；前导 `~` 按字面相对路径处理（不再走 shell `~`/HOME 展开）；`- -`（含单操作数 `-` 使 FILE2 默认为 stdin）直接返回 0，且 `- -` 带 SKIP 亦不读 stdin。
  - 同文件短路基于 `abs_path` 归一化后的路径相等且 `skip1 == skip2`（覆盖 `f`/`./f`、目录 `d`/`./d`、等跳过值；`d d 1` 仍报目录、`d d 1 1` 返回 0、`/nowhere /nowhere` 仍报缺失）；同名但 SKIP 不等时正常比较（`f f 1`→`char 1`、`f f 10`→EOF 空）。
- **输出格式对齐**：
  - 普通差异文案：未指定 `-b/-c` 时输出 `differ: char N, line L`，指定 `-b/-c/--print-bytes/--print-chars` 时输出 `differ: byte N, line L is <oct3> <desc> ...`。
  - `-l` 字节编号按 GNU 预测最大输出编号宽度右对齐：宽度为 `min(Input1 剩余大小, Input2 剩余大小, -n 限制)` 的十进制位数（stdin 视为未知/无限大），如 10 字节文件宽度 2（` 1`…`10`）、`-n2` /跳读 1 后宽度 1、stdin 对 2 字节文件宽度 1。
  - `-l -b/--print-bytes` 首字节描述按 `%-4s` 以空格补足 4 列（如 `3 143 c    144 d`、高字节 `M-^@` 不额外补），匹配 GNU。

### `scripts/shell-exec-selftest.rs`（19393 → 19696 行，MD5 `77ee9d0738c491698284502c73353c29`）

- 更新 `cmp617` 既有 5 条期望：普通差异 `byte`→`char`（`diff`/`stdin_diff`/`skip_pair`/`skip_operand`），`list_bytes` 增加 4 列内边距（`3 143 c    144 d`）。
- 新增 `test_shell_posix_654_cmp_gnu_parity`（102 条断言）：覆盖完整帮助 MD5/字节数/尾行/`Mandatory arguments`/`--h`/操作数后 `--help`、`-v`/`--vers` 品牌串、长选项歧义候选与顺序、未知选项含 `=`、无参选项拒绝 `=值`、带参缺参、短选项缺参/非法/`-c`/聚簇、`-l -s` 即时互斥（含 `--help`/非法选项先后）、缺失操作数最后参数、额外操作数与非法 SKIP 优先级、`--bytes`/`--ignore-initial` 分离与缩写/空前缀、`strtoumax` 空白/`+`/`-0`/八进制/十六进制/`08`/`0x`/`kB/K/KiB/0Z/1Z`/i64 边界/尾随空白、冒号错误子串、`-n` 最小值、`-i` 最大值与位置 SKIP、跳读行号重置、同名/`./`/目录/缺失与 quiet 诊断、空名、stdin 单 `-`/`- -`/管道 `-l` 宽度、字面 `~`、`--` 与操作数后选项、`-l` 宽度/`-l -b` 高字节内边距与普通 `char`/`byte` 文案。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/cmp` GNU diffutils 3.8，`LC_ALL=C`、清空 `LANGUAGE`，stderr 合并 stdout）：
  - 159 项选项/数值/文件/输出矩阵：157 项逐字节一致；余 2 项仅为 `-v`/`--vers` 的版本品牌串差异。
  - 183 项补充矩阵（包含长选项分离参数、`-l` 宽度、`-i` 组合、同名/目录/quiet、特殊字符文件名、stdin、`--`）：180 项逐字节一致；余 3 项为 1 项版本品牌串与 2 项 `-l` 多行 stdout 与 EOF stderr 的合并流缓冲顺序边界。
  - 228 组随机数据/选项/SKIP/限制 fuzz：223 组完全一致；余 5 组全部为 GNU 管道下 stderr EOF 先于缓冲 stdout 行的顺序差异，行内容、诊断文案与 rc 一致。
- `scripts/shell-exec-selftest.sh`：10286 checks，0 failures（基线 10184，新增 102）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on` 未读取），日志 `/tmp/build654.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `cmp -v/--version` 保持 nsh 品牌串 `cmp (Novus OS nsh) 1.0`（项目统一约定），未复制 GNU diffutils 版权长横幅。
- nsh 管线 stdout/stderr 共用单一 sink：`-l` 多行差异后在 EOF 诊断的显示顺序为“stdout 行在前、EOF 诊断在后”；GNU 在管道/合并捕获下因 stdout 块缓冲而 stderr 诊断先出现，内容与 rc 一致。
- nsh VFS 的 `fs::Stat` 不暴露 st_dev/st_ino：同文件免读短路基于归一化路径相等，覆盖同一路径的不同写法与目录；不同路径指向同一硬链接的普通文件仍通过逐字节比较得到相同结果（不会触发免读短路）。VFS 的打开错误仅区分缺失/目录/权限，不区分其它 errno。
- `cmp` 仍按 4096 字节分块流式比较，无固定文件大小上限；不新增堆分配。
