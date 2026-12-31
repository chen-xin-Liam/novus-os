# 第 653 批：tac 对齐 GNU 8.32 完整帮助、打开/读错误诊断与 Emacs 正则字面转义

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 652 批提交 `4fc0dce1ff20d4eff37591c7e8ff958f4f308c12`，工作树干净。

## 本批方向

`tac` 的记录反转逻辑已存在，但选项层、诊断和 GNU/Emacs 正则语义仍有差异：帮助缺少 `Mandatory arguments` 与 GNU 在线帮助/翻译报告/文档页脚；长选项空前缀（`--=x`/`--=`）被误报为 `unrecognized option '--'`，歧义诊断缺少候选列表；打开失败诊断使用未转义的单引号，空操作数被误判为目录 `Is a directory`；目录操作数报 `Is a directory`，而 Linux GNU tac 对目录 `lseek/read` 失败报 `Invalid argument` 并使用 `quotef()` 引用；正则分隔符中 `\n`、`\t` 等被 nsh sed 当作 C 转义（newline/tab）处理，而 GNU tac 使用 GNU/Emacs 正则语法，把反斜杠加普通字母视为该字面字符。本批对照 GNU coreutils 8.32 `src/tac.c` 与 `/usr/bin/tac` 修正。

## 修改内容

### `apps/src/shell/cut.rs`（1202 → 1212 行，MD5 `71d418f28c39275b8062e7191d6328aa`）

- 将既有 GNU `quotef()` 实现拆为 `put_filename_impl(out, name, always)`：`put_filename`（`always=false`）保持原有行为不变，新增 `pub(super) put_filename_always` 实现 GNU `quoteaf()`（始终加引号，沿用 shell-escape 分段、单引号转双引号、`$'...'` 控制字符及 `'\''` 拼接规则）。

### `apps/src/shell/tac.rs`（603 → 663 行，MD5 `0a640115a4caa36bb0ad1a4ecd4d36ad`）

- **完整 GNU 帮助**：`TAC_HELP` 替换为 GNU 8.32 原文帮助（797 字节，MD5 `fb7358bed4fa118ef05b97fe1bab1c4c`，逐字节一致），补齐 `Mandatory arguments to long options are mandatory for short options too.`、GNU 在线帮助、翻译报告与 `info '(coreutils) tac invocation'` 页脚；`--version` 维持项目统一约定 `tac (Novus OS nsh) 1.0`。
- **长选项歧义与诊断**：按 GNU `longopts` 声明顺序 `before, regex, separator, help, version` 收集匹配项；空前缀 `--=x`/`--=` 输出 `tac: option '--=x' is ambiguous; possibilities: '--before' '--regex' '--separator' '--help' '--version'`；未知选项保留原始参数（含 `=值`，如 `--regexp=x`）；`--separator` 缺参、无参选项带 `=值`、非法短选项的行为与既有测试保持一致。
- **GNU 打开/读错误诊断**：
  - 新增 `open_diag` 使用 `cut::put_filename_always`（GNU `quoteaf`）输出 `tac: failed to open <quoteaf> for reading: <reason>`；空操作数直接报 `No such file or directory`（不再误判目录），缺失父目录报 `No such file or directory`，父路径为普通文件报 `Not a directory`，已存在文件打开失败报 `Permission denied`。
  - 新增 `read_diag` 使用 `cut::put_filename`（GNU `quotef`）输出 `tac: <quotef>: read error: <reason>`；目录操作数按 Linux GNU tac 实测报 `Invalid argument`，不再预判 `Is a directory`。
  - 多文件时继续处理后续操作数并保持 rc=1；`-` 仍按标准输入处理。
- **GNU/Emacs 正则字面转义**：`tac_re_translate` 将反斜杠加普通字母（非 GNU 正则特殊类 `b/B/s/S/w/W`、非 `\1`..`\9` 反向引用）转换为单字符方括号字面 `[c]`，使 `\n` 匹配字面 `n`、`\t` 匹配 `t`、`\a`/`\c`/`\f`/`\r`/`\v` 匹配对应字面字母、`\0` 匹配字面 `0`，不再被 sed 的 C 转义误解析；保留 `\+`/`\?`/`\*`/`\{`/`\}` 字面与 `\|`/`\(`/`\)` 分组/分支及 GNU 语法类行为。

### `scripts/shell-exec-selftest.rs`（19393 → 19476 行，MD5 `d00ed4d730428da35a3af6cf88365a00`）

- 更新 `tac.directory` 期望为 `tac: /: read error: Invalid argument\n`。
- 新增 `test_shell_posix_653_tac_gnu_parity`（43 条断言），覆盖帮助 MD5/字节数/尾行/`Mandatory arguments`/`--h` 缩写、`--=x`/`--=` 歧义候选、未知选项含 `=值`、`--help=x`/`--before=x` 拒绝参数、`--separator`/`-s` 缺参、非法短选项、目录与缺失操作数的 `quoteaf`/`quotef` 特殊字符引用（相对/绝对/空格/单引号/双引号/混合/制表符/反斜杠）、空操作数、父路径非目录、多文件继续与错误返回码、`\n`/`\t`/`\a`/`\c`/`\f`/`\r`/`\v`/`\0` 字面转义及 `\w`/`\s` 语法类、操作数后选项。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/tac`，`LC_ALL=C`、清空 `LANGUAGE`）：
  - 40 项选项/文件诊断/分隔符/正则矩阵中 38 项逐字节一致；余 2 项为 `--version` 品牌串，以及多文件时 stderr 诊断与 buffered stdout 的显示顺序（nsh 单一 sink 边界）。
  - 52 个 ASCII 字母与 `\0` 的正则反斜杠转义语义 53 项输出一致；`\1`..`\9` 均以 rc=1 报错（错误文案未逐字比对）。
  - 100 组随机数据/字面或正则分隔符/`-b` 组合 fuzz：100/100 一致（含 `\n`/`\t`/`\a` 等字面转义）。
- `scripts/shell-exec-selftest.sh`：10184 checks，0 failures（基线 10141，新增 43）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on` 未读取），日志 `/tmp/build653.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `tac --version` 保持 nsh 品牌串 `tac (Novus OS nsh) 1.0`（项目统一约定）。
- 多文件顺序写出时 nsh 单 sink 立即输出文件数据，随后诊断，顺序与 GNU buffered stdout 在管道/合并流下的显示顺序不同；各文件内容、诊断文案与 rc 一致。
- 正则分隔符仅对齐 GNU Emacs 正则中反斜杠普通字母/`0` 字面语义；正则输入仍受 256 KiB 静态缓冲与 512 字节转译缓冲上限约束，sed 引擎本身的既有边界不变。
- 普通文件运行期读取失败固定报 `tac: <quotef>: read error: Input/output error`，未复刻任意 errno 文案。
- stdin 超过 262144 字节仍输出 nsh 明确限制诊断 `tac: stdin: input too large (limit 262144 bytes)`。
- nsh VFS 打开失败按父路径分类 errno（`No such file or directory`/`Not a directory`/`Permission denied`），其它 errno 未区分。
- nsh 管线 stdout/stderr 同为单一 sink，管道中诊断与标准输出合流顺序可能与 GNU 分离流不同。