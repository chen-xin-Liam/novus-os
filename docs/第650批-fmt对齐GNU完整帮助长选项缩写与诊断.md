# 第 650 批：fmt 对齐 GNU 8.32 完整帮助、长选项缩写与数值/打开诊断

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 649 批提交 `104cd62dda046d2b4a65b24811d80363178c26fd`，工作树干净。

## 本批方向

`fmt` 的折行/代价模型已在第 622 批对齐 GNU，但选项层与文件诊断仍有明显差异：帮助缺少 `Mandatory arguments`、GNU 在线帮助页脚；`getopt_long` 的长选项前缀缩写（`--w`、`--wid`、`--go`、`--sp` 等）与歧义诊断未实现；`--help=x` 被当作未知选项；数值解析不接受前导空白和 `+`，且缺少 `Value too large` / `Numerical result out of range` 区分；`-WIDTH` 旧式写法被错误地允许出现在任意位置；文件打开失败沿用 `fmt: NAME: errno`，而 GNU 为 `fmt: cannot open 'NAME' for reading: errno`，目录操作数在 GNU 中被静默当作空输入而非报错。本批对照 GNU coreutils 8.32 `src/fmt.c`、`lib/xdectoint.c` 及本机 `/usr/bin/fmt` 逐项修正。

## 修改内容

### `apps/src/shell/fmt.rs`（982 → 1107 行，MD5 `5c934249cd900575fbf07893beac14bf`）

- **完整 GNU 帮助**：`FMT_HELP` 替换为 GNU 8.32 原文帮助（1222 字节，MD5 `7968d8ae217051c0f071a008ce27233a`），补齐 `Mandatory arguments to long options are mandatory for short options too.` 及 GNU coreutils 在线帮助/文档页脚；`--version` 维持项目统一约定输出 `fmt (Novus OS nsh) 1.0`。
- **长选项与 `getopt_long` 语义**：
  - 新增按 GNU 声明顺序排列的 `LONG_OPTS` 表（`crown-margin`、`prefix`、`split-only`、`tagged-paragraph`、`uniform-spacing`、`width`、`goal`、`help`、`version`），支持任意无前缀长选项缩写，如 `--c/--t/--u/--s/--p/--g/--w/--he/--ver`。
  - 多候选时输出 GNU 格式歧义诊断与全部候选：`fmt: option '--=x' is ambiguous; possibilities: '--crown-margin' ... '--version'`；未知选项输出原始参数（含 `=值`）的 `unrecognized option` 并附 `Try` 行。
  - 无参数选项带 `=值` 输出规范名 `option '--help' doesn't allow an argument`；带参数选项缺参数输出 `option '--width' requires an argument`，`--wid` 等缩写也使用规范名 `--width`。
  - 支持 `--prefix=` 空前缀；`p/g/w` 参数值统一累积后延后解析，使 GNU 行为一致：`fmt -w abc --help` 先输出帮助并返回 0，`fmt -w abc --bad` 先报未知选项，`fmt -w 2501 --bad` 在 getopt 阶段先报未知选项。
- **旧式 `-WIDTH` 规则**：仅当 `-DIGITS...` 是首个参数时解析为宽度；后续位置的 `-1`、`-5` 等按 GNU getopt 报 `fmt: invalid option -- 1; -WIDTH is recognized only when it is the first\noption; use -w N instead` 并附 `Try` 行（如 `-c -10`、`-w 10 -5`、`-c123`）。首参数 `-1a` 仍按 `invalid width: '1a'` 报错；`-10 --help` 优先输出帮助。
- **数值解析对齐 `xdectoumax`**：
  - 实现 `parse_fmt_num`：允许前导 C 空白与可选 `+`，十进制无后缀；空串、负号、尾随空白、十六进制、后缀字符均报 `fmt: invalid width: '<arg>'`。
  - u64 溢出与超过 GNU `INT_MAX/2=1073741823` 的越界值报 `': Value too large for defined data type'`；不超过该阈值的越界值（如 `-w 2501`、`-w 1000000000`、`-g 51 -w 50`）报 `': Numerical result out of range'`。
  - 错误参数引用使用 GNU `quote()` 风格转义（单引号包裹，反斜杠/单引号/控制字符转义，如 `fmt -w "a'b"` 输出 `'a\'b'`）。
- **文件打开与目录操作数**：
  - 新增 `OpenedInput { Fd, Empty, Failed }`；目录操作数按 GNU `fopen`+`getc` 的实际行为静默视为空输入（返回成功，继续处理其它文件）。
  - 失败诊断改为 GNU `cannot open %s for reading`，文件名使用 `quoteaf` 风格（始终加引号；含单引号时改用双引号；同时含单双引号时以 `'\''` 拼接）；空操作数报 `cannot open '' for reading: No such file or directory`。
  - 多文件失败继续处理并保持 rc=1；保留原有 `fmt -`/stdin 和 `--` 操作数处理。

### `scripts/shell-exec-selftest.rs`（19127 → 19235 行，MD5 `95d9ff50670ce64a487a3baa1771447f`）

- 更新 `fmt618.missing_file` 的新 GNU 打开诊断期望。
- 新增 `test_shell_posix_650_fmt_gnu_parity`（50 条断言），覆盖：帮助 MD5/字节数/尾行/缩写、`--ver` 版本、`--w/--wid=/--go=/--c/--t/--u/--s/--p` 缩写功能与 `--prefix=` 空前缀、缩写缺参规范名诊断、`--help=x`/`--sp=x` 拒绝参数、未知选项原样引用、`--=x` 歧义全候选列表、首参数旧宽度、后续数字选项诊断、`-w 10 -5`、`-w abc --help` 优先级、`-w abc --bad` 选项错误优先、`+`/前导空白/尾随空白/负值/空值宽度、u64 溢出、`INT_MAX/2` 阈值两类错误文案、`-w 2500` 上限、goal 越界、非法宽度引号转义、`--wid=abc`、`--g=50 --w=50`、缺失文件/多缺失/空名/空格/单引号/单双引号混合操作数、目录单独与混合文件处理、`-- -10` 操作数。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分：
  - 84 项选项/帮助/数值诊断矩阵与 `/usr/bin/fmt`（`LC_ALL=C`）逐字节比较：84/84 一致（含帮助 1222 字节 MD5、`--=x` 歧义列表、溢出与范围文案）。
  - 10 项文件/操作数矩阵（缺失、多缺失、空名、空格、单引号、单双引号混合、目录单独/混文件、stdin `-`）：全部一致。
  - 60 组随机段落/缩进/选项组合（`-w/-c/-t/-s/-u/-p` 及 `--wid/--go` 缩写）逐字节差分：60/60 一致。
- `scripts/shell-exec-selftest.sh`：10069 checks，0 failures（基线 10019，新增 50 后并修正 1 条旧期望）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`cmds.rs`/`parse.rs`），日志 `/tmp/build650.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `fmt --version` 仍输出 nsh 品牌串 `fmt (Novus OS nsh) 1.0`（保留项目统一约定）。
- 段落缓冲区仍为 64 KiB、单词表 2048 项静态上限（无堆分配），超长输入沿用既有实现边界。
- nsh VFS 的 `stat` 失败无法区分 `ENOENT` 与 `ENOTDIR`，尾斜杠文件路径等场景统一报 `No such file or directory`；普通缺失文件、空操作数、目录操作数与引号格式已与 GNU 对齐。
- nsh 管线 stdout/stderr 同为单一 sink，管道中错误诊断与标准输出合流的顺序可能与 GNU 分离流不同。