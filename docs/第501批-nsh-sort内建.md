# 第 501 批：nsh 新增 `sort` 内建

## 开工检查

- `git status` 干净，HEAD 为第 500 批 `1774d54`；`git fetch upstream main` 后 `upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 61`，**上游 main 无新提交**，无需合并。
- 待办 3) 此前已扫过 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c`、`fs/ext4/*.c`，仅剩一条历史说明注释；本轮继续补 nsh 最核心的文本处理缺口 `sort`（此前 `sort file`、`sort -n`、`sort -k2 file` 均报 `sort: command not found`，rc=127）。

## 实现：`apps/src/shell/sort.rs`

- 新增 `apps/src/shell/sort.rs`（1304 行、35398 B，MD5 `5723958d50f4ffd2130d237b53bf4387`）；`cmd_sort` 位于行 1247；`mod.rs` 注册 `mod sort`，`cmds.rs` 引入并注册 `("sort", cmd_sort)`。
- 无堆实现：输入行拷入固定静态区（256 KiB 数据、8192 行、每行记录来源文件与源内行号），索引数组用 u16，原地堆排序 O(n log n)；超过容量时输出 `sort: input too large (limit 262144 bytes or 8192 lines)` 并返回 1，不静默截断。
- 输入与输出：
  - 支持 stdin（无操作数或 `-`）、多文件顺序拼接、无尾换行文件（按一行处理并在输出补分隔符）、空行与连续空行、`-z/--zero-terminated`（NUL 分隔与结尾）。
  - `-o FILE` / `--output=FILE` / `-oFILE` 先完整读入再截断输出，支持 `sort -o f f` 原地排序；写失败返回 2。
  - 读文件缺失报 `cannot read: ...: No such file or directory`，目录报 `read failed: ...: Is a directory`，任一输入错误则中止且不输出半份排序结果（rc=2）。
- 比较功能：
  - `-r/--reverse`、`-u/--unique`、`-s/--stable`、`-f/--ignore-case`（ASCII）、`-b/--ignore-leading-blanks`、`-d/--dictionary-order`（只比较字母数字与空白）、`-i/--ignore-nonprinting`（C locale 仅 0x20..0x7E 可见）、`-m/--merge`（接受并完整排序）。
  - `-n/--numeric-sort`：任意长度十进制精确比较（整数/小数、负号、前导空白、`.5`、前导/尾随零归一化），不经过浮点，不丢大数精度；`+` 号与 GNU 一致不当作数字符号；数值相等时按整行字节序（未给 `-s`/`-u`）。
  - 键 `-k/--key=KEYDEF`，最多 8 个键：`F[.C][opts][,F[.C][opts]]`，键选项 `b f d i n r`；无键选项的键继承全局选项，有键选项的键仅使用自身选项（与 GNU 实测一致，如 `-r -k2,2n` 不再反向）；全局 `-r` 仍作用于最后的整行比较。
  - 默认空白字段按 GNU 规则：字段包含前导空白 run 加非空白 run；`-t SEP` / `--field-separator=SEP` 单字节分隔并保留空字段；`F.C` 字符位置 1-based，结束字符包含；缺失字段得到空键。
  - `-c/--check`、`-C`、`--check=quiet`/`--check=silent`：按输入顺序检查键序（不比较最后整行），`-u` 时相等键也算 disorder；格式 `sort: <label>:<行号>: disorder: <行>`，stdin 标签为 `-`，`-C` 静默，返回 1。
  - 选项支持短选项组合、短选项粘参数（`-k2,2n`、`-t:`、`-ofile`）、`--`、操作数前后混排、对应长选项；未知选项/缺参/布尔长选项带 `=` 返回 2 并提示 `Try 'sort --help' for more information.`；`-k` 零字段/零字符/杂字符、空/多字符 `-t` 按 GNU 文字报错返回 2。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_501`（行 6389；文件 6529 行、374754 B，MD5 `0c77a15cceb676aba57f15d7668ecf08`）新增 113 项检查（含 4 项准备/目录复位与 109 项直接调用 `sort` 的用例）：
  - 基础：stdin、文件、多文件、`-`、操作数后选项、`-r`/`--reverse`、`-rn`、无尾换行、空输入、仅换行、连续空行、`-m`、`--stable`、`--` 保护 `-r` 文件。
  - unique：`-u`/`--unique`、连续重复、`-fu`、`-nu`（GNU 语义：`1` 数值 1 与 `a1`/`a01` 数值 0 分组）、`-ru`、`-us -k2,2`。
  - 数值：`-n`/`--numeric-sort`、负数、小数与 `.5`/`-.5`/`0.01`、尾随非数字、`+` 号按 GNU 当 0、`-0`/`0` 相等、24 位超大正负数、数值相等时整行序/`-s`/`-r`、前导空白、制表符字段。
  - 文本选项：`-f`/`-fr`/`--ignore-case`、`-b`/`--ignore-leading-blanks`、`-d`、`-i`/`--ignore-nonprinting`。
  - 键：`-k2,2n`、`-k2` 到行尾、`-k1,1`、默认空白字段、`-k1.2,1.2`、`-k2.2,2.2n`、`-k2b`、`-k2,2nr`、键选项覆盖全局 `-r`/`-f`、全局 `-r` 作用于最后整行、多键 `-k2,2n -k1,1` 与长选项 `--key=`、缺失字段、`-t:` 字段 2/3/数值/空字段/`--field-separator=`。
  - 零结尾：`-z`/`--zero-terminated`、无末尾 NUL、`-zu`、`-zn`（NUL 后接数字用重定向文件构造）。
  - 检查模式：`-c`/`--check` 有序/单行/空/乱序/文件带行号、`-C`/`--check=quiet`、`-uc` 重复与有序、`-fc`、`-rc` 正反向、`-k2,2n -c` 正反向。
  - 输出文件：`-o`/`--output=`、`-o` 原文件、`-r -o` 粘写、输出目录不存在报错。
  - 诊断：缺文件、缺文件与有效文件混合时中止、目录、非法短/长选项、布尔长选项带 `=`、缺 `-k`/`--key` 参数、零字段/零字符/杂字符键、空键、多字符/空 `-t`。
  - 大流与容量：`seq 1 3000 | sort -n | tail -2`、`seq 1 15 | sort | head -3`、`seq 1 20 | sort -nr | head -2`、`seq 1 9000 | sort` 触发容量诊断。
  - 输出/错误文字用宿主 GNU coreutils 8.32（`LC_ALL=C`）逐项核对；键字符位置、数字相等时的整行序、`+2` 数值 0、`-i` 全行比较、`-r` 作用于最后整行等特例均先实测再写断言。
- 反向对照（保留新测试，临时去掉 `cmds.rs` 的 `use super::sort::cmd_sort` 与 `("sort", cmd_sort)`）：`3023 checks, 109 failures`（`sort.setup`、`key_setup`、`sep_setup`、`cd_root` 不依赖命令仍通过，其余 109 项 `command not found`），日志 `/tmp/sel501_old.out`；恢复注册后 `3023 checks, 0 failures`（`/tmp/sel501_final.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`（`/tmp/nsh501_build.log`），仅有 5 条既有未读赋值警告 + 汇总，无新增警告（中途新增的未使用变量 `cs` 已改为 `_cs` 消除）。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan501.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost501.log`）；其中 `shell-exec-selftest.sh.log` 末行 `3023 checks, 0 failures`，`shell-scan-selftest.sh.log` 末行 `196 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem501.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc501.log`）。

## 已知边界

- 未实现 GNU 的 `-g`（通用数值）、`-h`（人类可读大小）、`-V`（版本序）、`-R`（随机）、`--debug`、`--files0-from`、`-T` 等选项及 `--help`/`--version`；它们按未知选项报错返回 2。
- 排序固定容量 256 KiB / 8192 行、最多 8 个键、单字段号/字符号上限 1000000，超出会显式报错；不使用临时文件做大输入外排。
- 只做 C/字节序比较（不支持 locale 排序），`-n` 只解析十进制小数（不解析指数/千分位，与 GNU `-n` 实测一致）。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
