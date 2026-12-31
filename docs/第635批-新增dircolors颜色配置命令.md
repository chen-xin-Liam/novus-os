# 第 635 批：新增 `dircolors` 颜色配置命令

日期：2026-12-26

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 197`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交为 `1f093525e68c999be57fbd20420225a1e627b1ca`，本批无新提交需要合并（HEAD 前序为第 634 批 `cef5b9e15a38d6239e9bf30061809c4ce0c94390`）。

## 新增内容

1. **`apps/src/shell/dircolors.rs`**（825 行，MD5 `fdfabf819036790b92efcb2ed64134bd`）——GNU coreutils 8.32 `dircolors` 的无堆、纯栈实现
   - **选项**：`-b/--sh/--bourne-shell`、`-c/--csh/--c-shell`、`-p/--print-database`、`--help`、`--version`；支持长选项唯一前缀与歧义候选、短选项簇（`-bc`/`-cb`）、操作数与选项置换（`dircolors - -b`）、`--` 终止选项。
   - **Shell 语法选择**：未显式指定 `-b`/`-c` 时读取 `SHELL`，basename 为 `csh`/`tcsh` 输出 C shell，其余 Bourne；`SHELL` 为空/未设置报 `dircolors: no SHELL environment variable, and no shell type option given`，rc=1。`-p` 与 `-b`/`-c` 互斥报两行诊断并附 `Try 'dircolors --help' for more information.`，rc=1；多余操作数报 `dircolors: extra operand 'x'`（`-p` 时追加 `file operands cannot be combined with --print-database (-p)`）。
   - **输入源**：无 FILE 使用内嵌默认数据库（`-p` 原样输出 4304 字节，`--help` 原样输出 903 字节）；FILE 为 `-` 读 stdin；其余经 `shell.abs_path` + VFS `stat/open/read` 读取，缺失报 `dircolors: <name>: No such file or directory` rc=1、权限错误报 Permission denied，目录按 GNU 观察行为视为空流成功；读写使用固定栈缓冲（`OUT_CAP=8192`、`LINE_CAP=4096`、`READ_CAP=1024`）。
   - **配置解析**：完整复刻 `dircolors.c` 的 `ST_GLOBAL/ST_TERMNO/ST_TERMYES/ST_TERMSURE` 状态机；`TERM pattern` 用自实现 C-locale `fnmatch`（`*`、`?`、`[...]` 范围/否定、`\` 转义）匹配 `TERM` 环境变量（空/未设取 `none`），已命中后后续非匹配 `TERM` 不回退；大小写不敏感忽略 `OPTIONS/COLOR/EIGHTBIT`；37 个别名按源码顺序映射到 `no/fi/rs/di/ln/or/mi/pi/so/bd/cd/do/ex/lc/rc/ec/su/sg/st/ow/tw/ca/mh/cl`；`.ext` 输出 `*.ext=ARG:`，`*...` 原样输出；未识别关键字仅在 active（`ST_TERMSURE`/`ST_TERMYES`）时报 `dircolors: <display>:<line>: unrecognized keyword <kw>`，缺第二 token 报 `invalid line;  missing second token`（分号后两个空格），出错则不输出 `LS_COLORS` 并 rc=1。
   - **引用与输出**：严格复刻 `append_quoted`——单引号输出 `'\'''`，`\`/`^` 翻转 need_backslash，`:`/`=` 在 need_backslash 时前置 `\` 后复位；Bourne 输出 `LS_COLORS='<buf>';\nexport LS_COLORS\n`，C shell 输出 `setenv LS_COLORS '<buf>'\n`；`--version` 为 nsh 品牌 `dircolors (Novus OS nsh) 1.0`。
   - **无堆实现**：选项解析、配置解析、fnmatch、输出拼接全部使用固定栈数组/缓冲区。

2. **注册**
   - `apps/src/shell/mod.rs`（2010 → 2011 行，+1 行，MD5 `3eafdd7954f2af11c162921c604461bc`）：声明 `mod dircolors;`。
   - `apps/src/shell/cmds.rs`（13219 → 13221 行，+2 行，MD5 `743c7a8b123cbbda0a1e7186a42e8423`）：导入 `cmd_dircolors`，在 `BUILTINS` 注册 `dircolors`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（15741 → 15931 行，+190 行，MD5 `7f952a2092a6f4974af9a0ed09af8b43`）：新增 `test_shell_posix_635_dircolors`，共 90 项 `dircolors.*` 用例，覆盖默认数据库（xterm/xterm-256color/dumb/无 TERM、Bourne 与 C shell）、`SHELL` 猜测（tcsh/csh/bash/空/未设）、`-p`/`--help`/`--version` 及前缀、stdin 配置（注释/空行/空白/缺 token/未识别 active/inactive/global/多错误/忽略关键字/别名及大小写/引号与特殊字符/TERM 取消/后置/粘滞/大小写/`#`/CRLF/NUL/`TERM none`/fnmatch 各模式/空文件）、VFS 文件操作（正常/csh/猜测/缺失/缺失且 SHELL 空/目录/多余操作数/`--`/非法行）、选项错误与前缀/簇/置换/help 优先。

## 验证

- 上游同步：`upstream/main=1f093525e68c999be57fbd20420225a1e627b1ca`，`git rev-list --left-right --count upstream/main...HEAD` = `0 197`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`dircolors.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-635.log`）。
- `bash scripts/shell-exec-selftest.sh`：**8720 → 8810 checks（+90），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch635.rc=0`，日志 `/home/user/.novus-tools/check-host-635.log`）。
- GNU coreutils 8.32 `dircolors`（`/usr/bin/dircolors`，`LC_ALL=C`，argv0 固定为 `dircolors`）差分：共 124 项（113 项默认数据库/`SHELL` 猜测/stdin 配置/选项与诊断/`-p`/`--help` + 11 项文件操作），**123 项 stdout+stderr+rc 逐字节一致**，唯一差异为 `--version`（GNU 版本串 vs nsh 品牌，属有意差异）。其中 `-p` 4304 字节、`--help` 903 字节、`xterm` 默认 `-b` 1539 字节 / `-c` 1528 字节输出与参考逐字节一致；目录输入、缺失文件、无 `SHELL` 等诊断亦一致。

## 已知边界

- `--version` 输出 nsh 品牌而非 GNU coreutils 版本串（有意差异）。
- 固定栈缓冲上限：单行输入超过 4096 字节会截断（超出部分丢弃）；累积 `LS_COLORS` 超过 8192 字节时报 nsh 扩展诊断 `dircolors: LS_COLORS value too long` 并 rc=1；GNU 使用动态内存无此上限。
- 目录作为输入时按空流成功（与 Ubuntu GNU dircolors 实测行为一致）；不跟随符号链接的额外逻辑，权限诊断仅区分 Permission denied 与缺失。
- 未实现国际化（仅 C locale 文案）；无 UI 改动，未做 QEMU 截图。