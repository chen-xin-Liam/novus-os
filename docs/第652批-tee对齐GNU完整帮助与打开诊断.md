# 第 652 批：tee 对齐 GNU 8.32 完整帮助、长选项歧义与文件打开诊断

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 651 批提交 `abd8f6a2d911acf79fcd499ea22a6b0a95a184d9`，工作树干净。

## 本批方向

`tee` 的文件复制、追加和 `--output-error` 模式已有实现，但选项层与文件诊断尚未对齐 GNU coreutils 8.32：帮助缺少 GNU 在线帮助/翻译报告/文档页脚；长选项解析不允许空前缀产生 GNU 歧义列表，`resolve_long` 也无法区分未知选项与歧义；文件打开错误沿用自定义小写 `cannot open`/`is a directory`，且写错误诊断记录的是绝对路径而非原始操作数；`--output-error` 参数诊断未按 GNU `quote()` 转义特殊字符；`-p` 在 `--output-error=exit` 之后出现时没有把模式重置回 `warn-nopipe`。本批对照 GNU coreutils 8.32 `src/tee.c` 与 `/usr/bin/tee` 逐项修正。

## 修改内容

### `apps/src/shell/tee.rs`（336 → 383 行，MD5 `b248bb6a0c3d8fdc98c8a306dd689e98`）

- **完整 GNU 帮助**：新增 `TEE_HELP` 为 GNU 8.32 原文帮助（1234 字节，MD5 `40355a7f8f73b759c543864e76cb91fc`，逐字节一致），补齐 `MODE` 说明后的默认行为段落、GNU 在线帮助、翻译报告与 `info '(coreutils) tee invocation'` 页脚；`--version` 维持项目统一约定 `tee (Novus OS nsh) 1.0`。
- **长选项声明顺序与歧义诊断**：保持 GNU `long_options` 声明顺序 `append, ignore-interrupts, output-error, help, version`，改为收集全部匹配项：空前缀 `--=x`/`--=` 输出 GNU `ambiguous` 并列出全部候选；唯一匹配仍支持任意前缀缩写（如 `--app`、`--ig`、`--out=warn`）；无匹配输出原始参数（含 `=值`）的 `unrecognized option` 诊断。
- **`--output-error` 参数引用与模式顺序**：
  - `check_output_mode` 的无效/歧义参数改用 `cut::quote_to`（GNU `quote()` C 语言环境风格），正确转义单引号、制表符等特殊字符。
  - `-p` 单独或短选项簇中出现时把输出错误模式重置为 `warn-nopipe`（清除此前的 `exit`/`exit-nopipe`），与 GNU getopt 从左到右覆盖的顺序一致；`--output-error` 不带 `=MODE` 仍保持 `warn-nopipe`。
- **GNU 文件打开诊断**：
  - 新增 `diagnostic` 复用 `cut::put_filename` 的 GNU `quotef()` 规则：安全文件名裸写，空格/反斜杠用单引号，仅含单引号改双引号，控制字符用 ANSI-C 引号，空名输出 `''`；诊断统一为 `tee: <quotef>: <strerror>`。
  - 空操作数与路径解析失败报 `No such file or directory`；已存在目录报 `Is a directory`；`openat` 失败按父路径分类：父目录存在报 `Permission denied`，父路径为普通文件报 `Not a directory`，父目录缺失报 `No such file or directory`。
  - 每个输出槽保存原始操作数（而非绝对路径）用于写错误诊断；保持 GNU 的顺序打开语义：普通模式/警告模式对每个操作数只报一次并继续打开其余文件，`exit` 模式打开失败立即返回（此前已打开的文件可能已被截断，与其后操作数未打开）。
  - 保持 `-` 与 `--` 后操作数按普通文件名处理的 POSIX/GNU 语义。

### `scripts/shell-exec-selftest.rs`（19308 → 19393 行，MD5 `d0294fd3d178af294d08c80f887a72e0`）

- 更新 9 条既有 tee 断言（`missing_dir`、`directory`、`multi_error`、`exit_missing`、`exit_data`、`exit_preopen_trunc`、`exit_nopipe`、`warn_continues`、`output_error_noeq_missing`）为 GNU 打开诊断文案。
- 新增 `test_shell_posix_652_tee_gnu_parity`（40 条断言），覆盖帮助 MD5/字节数/尾行/翻译报告行/`--h` 缩写、`--=x`/`--=` 歧义候选、未知选项含 `=值`、无参选项拒绝参数、`--output-error` 无效/歧义参数及单引号/制表符引用、`--out=warn` 与无参 `--output-error`、缺失父目录/目录/空名/空格/单引号/反斜杠/制表符文件名、父路径非目录、多错误继续、`warn` 继续、`exit` 立即返回与先截断、`-p` 重置 `exit` 模式、`-p` 在 `exit` 前仍生效、`--app` 追加缩写、`-` 与 `-- -q` 文件名、操作数后的 `-a`。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/tee`，`LC_ALL=C`、清空 `LANGUAGE`）：
  - 51 项选项/操作数/文件诊断矩阵中 49 项逐字节一致；其余 2 项为 `--version` 与 `--ver`，差异仅为 GNU 版本横幅与 nsh 品牌串。
  - 22 项 `--output-error=MODE` 前缀矩阵：22/22 一致（含空值、无效值与各歧义前缀）。
  - 80 组随机选项顺序/操作数/文件状态组合 fuzz（比较 stdout 与 stderr 合并输出）：80/80 一致（含追加、截断、退出模式及文件后选项）。
- `scripts/shell-exec-selftest.sh`：10141 checks，0 failures（基线 10101，新增 40）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on` 未读取），日志 `/tmp/build652.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `tee --version` 保持 nsh 品牌串 `tee (Novus OS nsh) 1.0`（项目统一约定）。
- nsh 无信号投递策略：`-i` 接受并保持兼容；`warn-nopipe`/`exit-nopipe` 在管道 EPIPE 上与基础模式等价，非管道错误仍按 `warn`/`exit` 生效；SIGINT 屏蔽不适用。
- nsh 写文件失败时仍输出 `tee: <quotef>: write error`，未带系统 errno 文案（VFS 无 `/dev/full` 等写错误注入路径）。
- nsh VFS 打开失败无法区分全部 errno，按父路径分类 `No such file or directory`/`Not a directory`/`Permission denied`；普通缺失、目录、空名与特殊文件名引用已与 GNU 对齐。
- nsh 管线 stdout/stderr 同为单一 sink，管道中诊断与标准输出合流顺序可能与 GNU 分离流不同。