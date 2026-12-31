# 第 503 批：nsh 新增 `join` 内建

## 开工检查

- `git status` 干净，HEAD 为第 502 批 `61a5536`；`git fetch upstream main` 后 `upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 63`，**上游 main 无新提交**，无需合并。
- 待办 3) 此前已扫过 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c`、`fs/ext4/*.c`，仅剩一条历史说明注释；本轮继续补 nsh 缺少的文本连接工具 `join`（此前 `join a b`、`join -a1 -o ...` 直接报 `command not found`，rc=127）。

## 实现：`apps/src/shell/join.rs`

- 新增 `apps/src/shell/join.rs`（1176 行、34070 B，MD5 `e5b81bd2a2201a07161da5b79d3ca0ce`）；`cmd_join` 位于行 1036；`mod.rs` 注册 `mod join`，`cmds.rs` 引入并注册 `("join", cmd_join)`。
- 无堆实现：两份输入各使用 96 KiB 静态数据区与 2048 条行记录（`LineRec` 含偏移、长度、行号），超出显式报 `join: input too large (limit 98304 bytes or 2048 lines per file)`（rc=1），不静默截断；支持普通文件、stdin 单边 `-`（两边都 `-` 报 `join: both files cannot be standard input`），支持无尾换行与空文件。
- 字段切分：
  - 默认空白分隔：忽略行首空格/制表符，连续空白视为一个分隔，若行尾有空白则追加一个空字段（与 GNU 8.32 实测一致）；仅空白行/空行为一个空字段；
  - `-t CHAR` 单字符分隔（保持中间/开头/末尾空字段，`-t :`、`-t:`、`-t ':'` 均可，`-t ''` 按 GNU 8.32 映射为 NUL，`-t ::` 报 `join: multi-character tab '::'`）；
  - 输出分隔符：指定 `-t` 时同字符，否则单空格；`-z/--zero-terminated` 使用 NUL 作为读入行终止与输出终止。
- 连接与输出：
  - `-1 FIELD`、`-2 FIELD`、`-j FIELD` 指定连接字段（从 1 计数）；`-j` 与 `-1/-2` 冲突时按 GNU 报 `join: incompatible join fields X, Y`；
  - 默认输出连接键 + 文件 1 除键外字段 + 文件 2 除键外字段；未配对行输出键 + 本行除键外字段；
  - `-a 1/-a 2/-a1/-a2` 输出未配对行；`-v` 追加同文件未配对集合并抑制已配对输出（`-a1 -v2` 等组合与 GNU 一致）；
  - `-e EMPTY` 同时替换缺失字段与空字段；`-o FORMAT` 支持 `0`、`FILENUM.FIELD`、逗号或单个空白分隔、多次 `-o` 追加与 `-o auto`（按两文件首行字段数展开）；空/非法 spec 按 GNU 文案报错（`invalid field specifier`、`invalid file number in field spec`、`invalid field number`）；
  - `-i/--ignore-case` 仅做 ASCII 大小写折叠比较，输出保留原文；重复键按组做笛卡尔积合并输出（两组重复键、多行重复均覆盖）；
  - `--header` 将两文件首行按正常输出格式强制合并输出（不比较键、不因 `-v` 抑制），随后忽略首行与次行的排序关系；一侧为空时输出另一侧首行；
  - 排序检查：`--check-order` 预检并在首条乱序输出 `join: <文件>:<行号>: is not sorted: <行>`（rc=1、不输出数据）；`--nocheck-order` 关闭检查；默认在存在未配对行且检测到乱序时逐文件报乱序并追加 `join: input is not in sorted order`（rc=1）；
  - 选项支持短选项组合、粘参数（`-a1`、`-1 2`/`-12`、`-t:`、`-o...`）、长选项 `--ignore-case/--header/--check-order/--nocheck-order/--zero-terminated`、`--` 与操作数前后混排；未知/缺参/布尔长选项带 `=` 按 GNU 输出 `Try 'join --help' for more information.`（rc=1）。
- 诊断：缺操作数（`missing operand`、`missing operand after '<arg>'`）、多余操作数（`extra operand '<arg>'`）、缺失文件 `join: <name>: No such file or directory`、目录 `join: read error: Is a directory`、非法字段号/文件号等均按 GNU 8.32 文案与退出码处理（rc=1）。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_503`（行 6631；文件 6763 行、394909 B，MD5 `cc38f347f46385d847f1e805d49d6934`）新增 103 项检查（1 项准备 + 102 项 `join` 用例），期望逐项对照宿主 GNU coreutils 8.32（`LC_ALL=C`）实测：
  - 基础：`join`、`-a1`/`-a 1`/`-a2`、`-v1`/`-v2`/`-v 1 -v 2`、`-a1 -a2`、`-a1 -v2`/`-a1 -v1`、双方重复键及交换文件的笛卡尔积输出、`-i` 比较与键输出；
  - 输出格式：`-o 0,1.2,2.2 -a1 -a2`、`-e EMPTY -a1 -a2 -o ...`、`-o 1.1,2.1,0,1.2,2.2`、空格分隔多 spec、多次 `-o`、`-o 0,0`、越界字段空值、`-o auto` 基础/含 `-a`/指定字段 2；
  - 分隔符：`-t:` 与 `-t ':'`、冒号空字段、`-a1 -a2` 空字段行、`-o ...` 组合、`-e X` 同时替换空字段与缺失字段、未配对行显式输出；
  - 空白切分：多空格/制表符/尾随空字段/全空白行的默认输出、`-o` 与 `-e` 对照；
  - `--header`：默认、`-a1 -a2`、`-o 0,1.2,2.2`、全字段 `-o 1.1,1.2,2.1,2.2`、单侧空文件、`-t:`、`-t: -o` 与 `-a1 -a2`、`-v1 --header`、首行乱序但不报错；
  - 排序检查：默认乱序诊断（乱序行 + 总结）、`--nocheck-order`、`--check-order` 文件 1/文件 2 乱序、`--check-order` 有序、双方同序乱序但全配对无告警；
  - NUL 行：`-z` 配对、`-z -o`、`-z -a1 -a2`（含未配对行默认/显式格式）；
  - stdin 与校验：stdin 文件 1/文件 2/未配对行、`--`、`- -`、无参数/单参数/多参数、缺失文件 1/2、目录 1/2；
  - 诊断：多字符分隔、`-a0/-a3/-v3`、`-10`/`-1 x`/`-a /ja503`、`-j 0`、`-j` 冲突、`-o 1.x/1.1.1/3.1/1/x/1.1,/1.1, 1.2/空/auto 混用`、未知短/长选项、缺 `-a/-1/-t/-o` 参数、布尔长选项带 `=`。
- 最终 `bash scripts/shell-exec-selftest.sh`：`3185 checks, 0 failures`（`/tmp/sel503_final.out`；上一批 3082 项加本批 103 项）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`（`/tmp/nsh503_build.log`），仅 5 条既有未读赋值警告 + 汇总，无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan503.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost503.log`）；其中 `shell-exec-selftest.sh` 末行 `3185 checks, 0 failures`，`shell-scan-selftest.sh` 末行 `196 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem503.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc503.log`）。

## 已知边界

- 未实现 `--help`/`--version`（按未知选项报错）；只做 C/ASCII 字节序比较，不支持 locale 排序；`-o auto` 输出字段上限 64，`-e` 替换串上限 256 字节，超出显式报错。
- 每份输入固定容量 96 KiB / 2048 行，超出显式报错，不使用临时文件外排。
- 默认排序检查采用加载后复核并在存在未配对行时输出诊断；对极端乱序输入，告警出现的时机/部分输出可能与 GNU 懒读取时机不同；`--check-order` 与 `--nocheck-order` 分别对应严格预检与关闭。
- `-t ''` 按 GNU 8.32 的 NUL 分隔行为处理；`-z` 下输出以 NUL 结束。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
