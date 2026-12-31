# 第 504 批：nsh 新增 `sed` 内建

## 开工检查

- `git status` 干净，HEAD 为第 503 批 `a41780c`；`GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy ...' git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` 为 `0 64`，`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 此前 nsh 仍缺 `sed`/`awk`/`xargs`，`sed 's/a/b/g' file`、`sed -n '2p'` 直接报 `command not found`；本轮补齐流编辑器 `sed`（`awk`/`xargs` 仍留待后续）。

## 实现：`apps/src/shell/sed.rs`

- 新增 `apps/src/shell/sed.rs`（2305 行、71424 B，MD5 `477be6f85653dc7882413be23cbe9332`，`pub(super) fn cmd_sed` 行 1834）；`mod.rs` 注册 `mod sed`，`cmds.rs` 引入并注册 `("sed", cmd_sed)`。
- 无堆固定静态区（`SedStore`）：输入 96 KiB / 2048 行、脚本 8 KiB、模式/替换输出缓冲各 16 KiB、正则池 12 个（每个 256 节点 / 32 备选 / 8 字符类 / 9 捕获组）、`y` 映射 8 个；超出容量显式报 `sed: input too large ...` / `sed: script too large ...` / `sed: output line too long ...` 等，不静默截断。
- 输入与选项：
  - 支持 `-n/--quiet/--silent`、`-E/-r/--regexp-extended`、`-z/--null-data`、`-e/--expression`、`-f/--file`、`--`，短选项可组合、`-e/-f` 可粘参数（`-e's/a/b/'`、`-f/sfile`），多个 `-e/-f` 按出现顺序拼接，操作数与选项可混排；
  - 无文件或 `-` 读 stdin；支持多文件、空文件、文件末尾无换行（与 GNU 一样保留末尾无换行，跨文件时自动补换行分隔）；缺失输入继续处理其余文件并 rc=2（`sed: can't read <文件>: No such file or directory`），目录输入 rc=4（`sed: read error on <目录>: Is a directory`），`-f` 缺失脚本 rc=4（`sed: couldn't open file <文件>: No such file or directory`）。
- 脚本与地址：
  - 命令分隔 `;` / 换行；命令前空白与 `#` 注释行；地址支持行号、`$`、`/BRE|ERE/`、`addr1,addr2` 范围与 `!` 取反；范围起止规则与 GNU 对齐（起始行不测试第二个正则地址；数字终止地址小于起始行时当行结束；`2,3p`/`3,2p`/`/two/,/two/p`/`2,$p` 等均验证）；
  - 命令：`s`（任意单字符分隔符，支持 `g`、`p`、`i/I`、数字第 N 次、`N`+`g` 从第 N 次起全部替换，支持 `&`、`\1`–`\9`、`\n`/`\t`/`\r`、转义分隔符与转义 `&`）、`p`、`d`、`q`、`Q`、`=`、`a`/`i`/`c`（`a TEXT`、`a\TEXT`、`-e '2a\' -e 'LINE'` 续行文本；范围 `c` 只在范围结束行输出一次，未结束的范围不输出文本，与 GNU 一致）、`y/src/dst/`（转义与长度校验）；
  - `-n` 抑制自动输出，但 `p`/`s///p`/`=`/`i`/`a`/`c` 显式输出保留；`q` 在非 `-n` 下先输出当前行（末尾无换行时按 GNU 补换行），`Q` 不输出；实现输出状态机，精确复现无尾换行输入上 `p;p`、`p`+自动输出、`a`/`i` 的换行拼接行为。
- 正则引擎（自研无堆回溯器）：
  - 支持字面量、`.`、`^`、`$`、`*`、BRE `\+`/`\?`/`\{m,n\}` 与 ERE `+`/`?`/`{m,n}`、BRE `\(...\)` 与 ERE `(...)` 捕获组、BRE `\|` 与 ERE `|` 交替、字符类 `[abc]`/`[^...]`/`[a-z]`、POSIX 类 `digit/alpha/alnum/lower/upper/space/blank/xdigit/punct/print/graph/cntrl/word`、`i/I` 大小写折叠；
  - 最早起点匹配、同起点取最长备选；简单重复用迭代贪心+回退，避免 `.*` 深递归；总步数上限 1,000,000、递归深度 256；带量词的分组最多收集 16 次确定性重复（见边界）。
- 诊断：选项/脚本错误输出统一的 `sed: <原因>` 文案与 rc=1（详见已知边界：不逐字复刻 GNU `-e expression #N, char M:` 前缀）。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_504`（行 6766；文件 6937 行、410574 B，MD5 `5f4d74c758e8ace8b5f0f5bbda1607be`）新增 159 项检查（1 项准备 + 158 项 `sed` 正常/诊断用例；正常输出期望逐项由宿主 GNU sed 4.8 `LC_ALL=C` 生成并对照）：
  - 替换与正则：默认/全局、`p` 标志（含 `-n` 与重复输出）、第 2 次、第 2 次+`g`、`p`+数字、`i`/`I`、`&`、转义 `\&`、`\1`–`\9`、BRE/ERE 分组、E 嵌套组、BRE/ERE 交替、`+ ? * {m,n}`、BRE/ERE 量词、锚点、`.`、`...`、`/` 与 `#`/`,` 分隔符、字符类/反向类/范围/POSIX 类/大小写类、`\t`/`\n` 替换、转义分隔符、反斜杠替换、空匹配 `x*`/`^`/`$`/空交替、`s///gI`；
  - 地址与命令：行号、`$`、数字范围、开放范围、正则范围（含同正则起止、取反）、`!`、`=`、`p` 多地址、`d`、`q`/`Q`、`-n q`、`a`/`i`/`c` 单行与范围、反斜杠文本、跨 `-e` 续行、`2a X;Y`、多 append 顺序、append+q、`y` 普通/逗号分隔；
  - 文件/选项/无尾换行：多 `-e`、`-e` 粘参、`--expression=`、`-f` 单/多脚本与 `-f` 粘参、`--file=`、`--regexp-extended`、`--quiet`/`--silent`、`-n --`、选项写在操作数后、`-z` 替换/`y`/`-nz`/`--null-data`、stdin 管道/`-`/空输入、空文件、无尾换行上 `s`/`p`/`-n p`/`a`/`i`/`q`/`c`、无尾换行后接下一文件、多文件跨文件行号与 `$p`/`1d`；
  - 诊断：无脚本、未知短/长选项、缺 `-e/-f` 参数、未终止 `s`、非法 `s` 标志、不支持命令、`y` 长度不等、非法正则、缺失输入（rc=2，含缺失后继续有效文件）、缺失脚本文件（rc=4）、目录输入（rc=4）。
- 最终 `bash scripts/shell-exec-selftest.sh`：`3344 checks, 0 failures`（上一批 3185 项 + 本批 159 项）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`（`/tmp/nsh504_build_final.log`），仅 5 条既有未读赋值警告 + 汇总，无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan504.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost504.log`），其中 `shell-exec-selftest.sh` 末行 `3344 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem504.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc504.log`）。

## 已知边界

- 未实现 `-i/--in-place`（原地备份编辑）、`-s/--separate`、`-u/--unbuffered`、`-l N`、`--posix/--sandbox/--debug/--help/--version`；不支持 hold space `h/H/g/G/x`、分支/标签 `:/b/t`、`{...}` 块、`n/N/P/D`、`r/R/w/W/e` 命令；`a/i/c` 只支持单行文本或 `\`+换行续一行；不支持模式内反向引用 `\1`（仅替换串支持）、不支持 locale 排序/多字节字符类。
- 带量词的捕获组最多按确定性路径收集 16 次重复，超出不保证全回溯；整个正则搜索步数上限 1,000,000；脚本 8 KiB、正则 12 条、输入 96 KiB / 2048 行、单行输出 16 KiB，超出显式报错。
- 诊断文案采用简化统一格式，不含 GNU 的 `-e expression #N, char M:` 位置前缀；无 `--help` 时用法行与 GNU 完整 usage 不同；正则地址未支持 `/re/I` 忽略大小写后缀。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
