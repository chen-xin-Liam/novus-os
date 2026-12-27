# 第 651 批：uniq 对齐 GNU 8.32 完整帮助、长选项歧义顺序与打开/输出诊断

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 650 批提交 `1a4bc45f1d54c99f934467eb16294493e36579fc`。

## 本批方向

`uniq` 的核心比较逻辑已存在，但选项层与文件/输出诊断仍与 GNU coreutils 8.32 有明显差异：帮助只到 `--version` 行，缺少 GNU 附注与在线帮助页脚；长选项声明顺序与 GNU 不同，空选项名前缀（`--=x`、`--=`）被直接当作未知选项而非 GNU 歧义列表；输入缺失、目录输入、输出打开失败使用自定义小写文案，空操作数还会误报 `is a directory`；输出操作数 `-` 被当成普通文件创建而非写往标准输出。本批对照 GNU coreutils 8.32 `src/uniq.c` 与 `/usr/bin/uniq` 逐项修正。

## 修改内容

### `apps/src/shell/uniq.rs`（993 → 1121 行，MD5 `e440787c24077692271abd31bff2bf56`）

- **完整 GNU 帮助**：新增 `UNIQ_HELP` 为 GNU 8.32 原文帮助（1809 字节，MD5 `c4e35695daa27e8f4ee2b1e7ec58d93b`，逐字节一致），补齐 `Note: 'uniq' does not detect repeated lines unless they are adjacent.` 附注、GNU coreutils 在线帮助、翻译报告与 `info '(coreutils) uniq invocation'` 页脚；`--version` 维持项目统一约定 `uniq (Novus OS nsh) 1.0`。
- **长选项声明顺序与歧义诊断**：`LONG_OPTS` 重排为 GNU 声明顺序 `count, repeated, all-repeated, group, ignore-case, unique, skip-fields, skip-chars, check-chars, zero-terminated, help, version`；移除空前缀门控，使 `--=x`/`--=` 按 GNU `getopt_long` 规则输出 `ambiguous` 并列出全部候选，`--c` 列出 `--count`/`--check-chars` 等候选顺序也与 GNU 一致。
- **GNU 引用风格 `quote_shell`**：实现 `quotef`（默认裸写安全文件名，空格/反斜杠等用单引号，含单引号且无危险字符改双引号，同时含单双引号用 `'\''` 拼接且普通字符分段，制表符等控制字符用 `$'\t'` 分段，空名输出 `''`）与 `quoteaf`（始终加引号）。
- **输入打开诊断**：空操作数、缺失文件、路径解析失败统一为 `uniq: <quotef>: No such file or directory`；目录输入改为 `uniq: error reading <quoteaf>`；`fs::open` 失败报 `uniq: <quotef>: Permission denied`。
- **输出文件创建/诊断与 `-` 输出**：
  - 输出操作数为 `-` 时直接写往 stdout，支持 `uniq - -`（同时以 stdin 为输入、stdout 为输出）。
  - 输出路径不存在时调用 `open_flags(CREATE | TRUNC)` 新建，已有普通文件截断覆盖；`stat` 为目录时报 `Is a directory`。
  - 创建失败时按父路径诊断：父路径为目录但创建失败报 `Permission denied`，父路径存在但非目录报 `Not a directory`，父路径不存在报 `No such file or directory`；空输出名报 `''`，diagnostic 统一复用 `path_open_fail` 引号规则。
  - 保持输入错误时输出文件不被提前破坏（输出打开发生在输入打开成功之后），写入失败仍报 `uniq: write error` 且 rc=1。

### `scripts/shell-exec-selftest.rs`（19235 → 19308 行，MD5 `2f9523e700fa224cd56d73a99c70211c`）

- 更新 `uniq.missing_file` 与 `uniq.dir` 的旧断言为 GNU 文案，新增并注册 `test_shell_posix_651_uniq_gnu_parity`（32 条断言，净增 32 checks）。
- 覆盖帮助 MD5/字节数/尾行/附注/`--h` 缩写、`--=x`/`--=`/`--c` 歧义顺序、缺失文件安全名/相对路径/空格/单引号/反斜杠/单双引号混合/制表符/空操作数引用、目录输入绝对/相对/空格引用、输出新建/截断/空格文件名/目录/缺父目录/空名/父路径非目录、`uniq in -` 不落盘、`uniq - -`、输入失败不破坏已有输出文件。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/uniq`，`LC_ALL=C PATH=/usr/bin:/bin`）：
  - `uniq --help`：rc=0，1809 字节，MD5 `c4e35695daa27e8f4ee2b1e7ec58d93b`，逐字节一致。
  - 60 项综合选项/操作数矩阵全部一致（首轮唯一假差异由宿主机 `/tmp/u660/a b` 历史残留目录导致，清理残留后一致）。
  - 6 项特殊文件名引用（空格/单引号/反斜杠/混合单双引号/制表符）逐字节一致。
  - 80 组随机 uniq 选项/输入 fuzz：80/80 一致。
  - 新文件输出、空格文件名输出、缺父目录、非目录父路径、空名、`-` 输出均已用探针与 GNU 核对。
- `scripts/shell-exec-selftest.sh`：10101 checks，0 failures（基线 10069，净增 32）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on` 未读取），日志 `/tmp/build651.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `uniq --version` 保持 nsh 品牌串 `uniq (Novus OS nsh) 1.0`（项目统一约定）。
- 非目录运行时读取错误路径仍输出 `uniq: read error`，未统一为 GNU `error reading <quoteaf>`；普通打开/目录输入/输出诊断已对齐。
- 行输入沿用 `super::SPILL_RAM` 静态内存实现上限，无堆扩容。
- nsh 管线 stdout/stderr 同为单一 sink，管道中诊断与标准输出合流顺序可能与 GNU 分离流不同。