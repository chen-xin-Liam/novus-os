# 第 505 批：nsh 新增 `xargs` 内建

## 开工检查

- 开工先执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`，再比对 `git rev-list --left-right --count upstream/main...HEAD` 得到 `0 65`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 504 批 `e9a069561c29dc4b4dbaeeae5044f40567d56e59`（`nsh: 新增 sed 内建`）。此前 nsh 仍缺 `xargs`（`awk` 也仍缺），`printf 'a b\n' | xargs echo` 等直接报 `xargs: command not found`；本轮补齐 `xargs`。

## 实现：`apps/src/shell/xargs.rs`

- 新增 `apps/src/shell/xargs.rs`（1477 行、47054 B，MD5 `f2f543e3def104c00fd540aa8bac7399`，`pub(super) fn cmd_xargs` 行 852）；`mod.rs` 注册 `mod xargs;`，`cmds.rs` 引入 `use super::xargs::cmd_xargs;` 并注册 `("xargs", cmd_xargs)`。
- 无堆固定静态区（`XStore`：输入 96 KiB、最多 4096 项、命令行缓冲约 1.2 KiB）；命令通过 `Shell::run_line` 交给当前 shell 执行，因此 nsh 内建（`echo`/`printf`/`true`/`false` 等）可作为 `xargs` 命令。容量超出显式报错不截断：输入 96 KiB/4096 项、单参数 255 B（`PATH_MAX-1`）、每条命令最多 40 个 argv、默认/`-s` 原始参数总量（`len+1` 求和）上限默认 1024 B、引号展开后的命令文本不超过 1200 B。
- 输入模式：
  - 默认空白（空格/Tab/换行）切分，支持单引号、双引号（引号内不转义，跨行引号报 unmatched 错误，与 GNU 一致）、反斜杠转义（含 `\`+换行把换行保留在参数内）、空引号产生空参数、前导/尾随空白忽略、`\r` 不作空白；输入中 NUL 打印 GNU 警告并停止在该点之后继续读取；
  - `-0/--null` 与 `-d DELIM/--delimiter=DELIM`：按单字节分隔符切分，连续分隔符产生空项、末尾分隔符不额外产生尾项、不做引号/反斜杠处理；`-d` 支持 `\n`、`\t`、`\r`、`\a`、`\b`、`\f`、`\v`、`\\`、`\0`/`\xHH`/三位八进制，以及 GNU 风格非法/越界/尾随字符诊断。
  - `-I REPLACE`/`-i[REPLACE]`/`--replace[=REPLACE]`：默认按行读取，跳过空行/纯空白行，去掉行首空白、保留行尾空白，行内引号/反斜杠处理，`\`+换行续行并把换行保留在项中；与 `-0`/`-d` 同用时按对应分隔符切分并保留空项；把初始参数中所有 `REPLACE` 替换为该项并逐项执行一次（无占位符时仍逐项执行命令）。
  - `-a FILE/--arg-file=FILE`：从文件读入，`-a -` 读 stdin，缺失文件报 `xargs: Cannot open input file '<file>': No such file or directory`（rc=1），`-a` 模式下 stdin 不再作为输入。
  - `-E EOF`/`-e[EOF]`/`--eof=EOF`：参数等于逻辑 EOF 字符串时停止（引号处理后的 token/行也参与比较），其后的输入丢弃；`-e` 单独出现关闭 EOF 识别；在 `-I` 模式同样生效。
- 选项与执行：
  - `-n N/--max-args=N`（每命令最多 N 项）、`-L N/--max-lines[=N]`（每命令最多 N 条非空逻辑行，行尾空白/制表符触发与下一行逻辑续行，空行跳过；`-l[N]` 为 `-L` 别名）；`-n` 与 `-L` 互斥，后者生效并输出 GNU 风格 warning；
  - `-r/--no-run-if-empty`：无输入项不执行（默认无项时执行一次初始命令；`-I` 模式无项不执行）；`-t/--verbose`（`-v` 兼容）在执行前向错误流打印构造的 shell 引用命令行；`-x/--exit` 接受；`-s N/--max-chars=N` 限制原始参数总量并按增量拆分/对单参数放不下报 `xargs: argument line too long`；`-P 0/1` 顺序执行，`-P >1` 显式报不支持（nsh 单线程），非法数值报 GNU 风格错误；
  - `--` 停止选项解析；第一个非选项词及其后所有词作为命令与初始参数（选项不再重排，命令后的 `-` 开头参数原样传递）；无命令默认 `echo`；命令及参数按 shell 单引号规则安全引用（空串 `''`、单引号 `'\''`、空格/元字符/`#`/`$`/`;`/`|`/`*` 等自动加引号，普通安全词保持裸写以便 `-t` 可读）；
  - 退出码：全部成功 0；子命令返回 255 时打印 `xargs: <cmd>: exited with status 255; aborting` 并返回 124（外层 nsh 因 `exit 255` 同时记录全局退出码时可见 255）；子命令返回 127 时中止并返回 127（诊断由 shell `command not found` 给出）；其余非零继续执行并最终返回 123。
  - `--help` 输出用法行 rc=0，`--version` 输出 `xargs (Novus OS nsh) 1.0` rc=0；未知短/长选项、缺参数、`-n/-L/-s/-P` 非法数值、`-d` 非法分隔符/转义、`-p/-o/--interactive/--open-tty` 不支持均输出明确诊断 rc=1。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_505`（行 6940；文件 7095 行、426703 B，MD5 `ec3c0633883f8e28c03c83bd647168e3`）新增 125 项检查（1 项文件准备 + 124 项 `xargs` 正常/诊断用例；核心切分/引号/`-0`/`-d`/`-n`/`-L`/`-I`/`-E`/`-s`/`-t` 行为先用宿主 GNU xargs 4.8 `LC_ALL=C` 对照）：
  - 默认切分与引用：空格/Tab/换行、前导尾随空白、无尾换行、CR 字面量、反斜杠+换行、空引号、单/双引号、元字符（`;`、`$HOME`、`c'd`、`*`、`|`）、`#` 开头与 `-n` 开头参数、NUL 警告、未匹配单/双引号诊断；
  - `-0`/`--null`：文件/管道输入、连续空项、无尾分隔符、空输入、`-r`、`-n2`；
  - `-d`/`--delimiter`：冒号（含粘参/长选项/连续空项/尾分隔符）、`\n`、`\t`、`\0`、`\x3a`、`\072`、空输入与 `-r`；
  - `-n`/`-L`：`-n2`、`-n 2`、`-n1`、`--max-args=2`、默认 echo、`-L1` 行尾空白续行与 `-t`、`--max-lines=1`、`-L2`、空行跳过、`-n/-L` 互斥 warning；
  - `-I`/`-i`/`--replace`：多行/空行/行首尾空白/引号、多次占位替换、多个占位符、默认 `{}` 与附件替换串、无占位符逐行执行、`-d`/`-0` 分隔符模式空项、反斜杠续行、无尾换行、未匹配引号、元字符、`-t`；
  - `-a`（普通/长选项/`-a -`/忽略 stdin/缺失文件）、`-E`/`-e`/`--eof`（词中/行尾/引号/前缀不误判/`-I` 组合/无项）；
  - `-t`/`--verbose`、`-s`/`--max-chars` 分批与过小报错、`-s0` 双行诊断、`-x`、`-P0/1/2`、`--`、选项在命令后不重排、`--help`/`--version`；
  - 诊断：未知短/长选项、缺 `-I/-n/-d` 参数、`-n0/-n -1/-n x/--L0/-P x`、`-d` 空/双字符/非法转义/尾随字符/八进制越界、`-p/-o/--interactive`；
  - 退出码：`true`/`false`（123）/`-n1 false`（123）/未找到命令（127）/子命令 255（输出 abort 消息）。
- 最终 `bash scripts/shell-exec-selftest.sh`：`3469 checks, 0 failures`（上一批 3344 项 + 本批 125 项；`/tmp/sel505_script.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`（`/tmp/nsh505_build_final.log`），仅 5 条既有未读赋值警告 + 汇总，无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan505.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost505.log`），其中 `shell-exec-selftest.sh` 末行 `3469 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem505.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc505.log`）。

## 已知边界

- 不支持并行执行：`-P 0/1` 顺序执行，`-P >1` 直接报 `xargs: parallel execution (-P N) is not supported`（rc=1）；不支持 `-p`/`--interactive`、`-o`/`--open-tty`、`--show-limits` 等交互/终端选项。
- 解析先于执行：先读完全部输入并解析/切分，再逐批执行；遇未匹配引号、`-d` 非法转义等语法错误时整次调用不执行任何命令（GNU 可能已执行出错前的批次）。`-I` 遇到输入项大于 255 B、引号展开后的单个参数/命令行超限会显式报错（`argument too long (limit 255 bytes)` / `argument line too long`），不静默截断。
- 内部容量与 GNU 的 128 KiB 默认命令行上限不同：输入 96 KiB/4096 项、参数总量默认 1024 B（`-s` 设置更大值时仍受约 1200 B 命令文本上限约束而可能更早拆分）；`-s` 计费按 `len+1` 对齐 GNU，但不含环境变量开销。
- `-t` 的引用形式为本 shell 可复用单引号风格，与 GNU 对单引号参数使用双引号的展示不逐字节一致；`-d` 的 `\x`/`\x4` 等不完整十六进制转义按补零解释（GNU 部分版本行为较特殊）；诊断文案仅对常见 GNU 场景逐字对齐，`-s 0` 等少数文案按本实现固定。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #504 已交付、等待验收；`awk` 仍缺。
