# 第 659 批：md5sum 对齐 GNU coreutils 8.32 帮助、选项、校验模式与诊断引用

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 658 批提交 `68d89a4a4126cda699af69066d71ce3bcd8f404f`。

## 本批方向

本机 `/usr/bin/md5sum` 属于 GNU coreutils 8.32。既有 `md5sum` 已支持摘要输出、BSD tag、`-z`、转义文件名和基础 `-c` 校验，但相对 GNU 存在一批真实可复现差异：帮助页是旧版摘要且缺少 GNU 选项分组与页脚；长选项只接受完整拼写，不支持唯一前缀、歧义候选和 GNU 声明顺序；`--warn/--quiet/--status/--strict/--ignore-missing` 未在非校验模式下报错，`--status/--warn/--quiet` 的先后覆盖语义不符；`--tag`/`--text`/`--binary` 三态与校验模式冲突校验顺序缺失；缺失文件与目录的 strerror 文案、引号引用、空操作数与 `~`、`file/`/`file/.` 路径语义不符；校验清单的 CRLF 处理、转义序列校验、`-` 目标、跨清单 `bsd_reversed` 状态、目录清单 `read error` 与失败行换行转义也未对齐。本批按 GNU coreutils 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/md5sum.rs`（约 978 → 1117 行，MD5 `996fd5719785114ce15583dc378d7cfe`）

- **完整 GNU 帮助与品牌保留**：
  - 将旧 `MD5SUM_USAGE` 替换为完整 `MD5SUM_HELP`，补齐 `With no FILE`、`--zero` 两行说明、五类校验专用选项分组、RFC 1321 说明、GNU 在线帮助、翻译报告与本地 info 页脚；按 `LC_ALL=C` 规范化 `/usr/bin/md5sum`→`md5sum` 后为 1648 字节、MD5 `b72f938b62ad273e562d3270530902f5`，与本机 GNU 8.32 输出逐字节一致。`--version` 保留 nsh 品牌串 `md5sum (Novus OS nsh) 1.0`。
- **GNU 长选项顺序、缩写与歧义诊断**：
  - 按 GNU 8.32 `long_options` 顺序建立 `LONG_OPTS`：`binary, check, ignore-missing, quiet, status, text, warn, strict, tag, zero, help, version`（12 项）；支持唯一前缀缩写（`--b`、`--c`、`--ta`、`--te`、`--q`、`--sta`、`--str`、`--war`、`--z`、`--hel`、`--ver` 等）。
  - `--t`/`--s`/`--st`/`--=`/`--=x`/`--t=1` 输出 GNU 顺序的完整歧义候选；`--che=1`/`--h=x` 等无参选项带值报规范名 `option '--check' doesn't allow an argument`；未知长选项保留原始参数体（含 `=值`）。
  - `--help`/`--version` 改为解析期立即输出并退出：`md5sum --help --bogus`、`md5sum -w --help` 先输出版本/帮助，`--bogus --help` 仍报未知选项，`--help=1`/`--version=1` 先拒绝参数。
- **三态 binary 与后置校验顺序**：
  - `Opts.binary` 改为 GNU 的 `-1/0/1` 三态：`--tag` 置 `binary=1`，`-b` 置 1，`-t` 置 0；`md5sum --tag --text f` 报 `--tag does not support --text mode`，`md5sum --text --tag f` 与 `-t --tag f` 成功输出 tag，`--tag -t f` 报错；`-c` 下显式 `-b`/`-t` 均报 `the --binary and --text options are meaningless when verifying checksums`。
  - 校验顺序按 GNU `main()` 固定为：`--tag`+文本 → `--zero`+校验 → `--tag`+校验 → binary/text+校验 → `--ignore-missing` → `--status` → `--warn` → `--quiet` → `--strict`；`--zero`/`--tag` 错误保留 `Try 'md5sum --help'`。
- **校验专用选项 last-one-wins 语义**：
  - `--status` 置 `status_only=true, warn=false, quiet=false`；`-w/--warn` 置 `status_only=false, warn=true, quiet=false`；`--quiet` 置 `status_only=false, warn=false, quiet=true`，复现 GNU 先后覆盖：`--status --quiet wrong.list` 会输出 `FAILED` 与警告、`--quiet --status` 静默；`--warn --quiet bad.list` 不逐行警告、`--quiet --warn` 逐行警告；组合触发顺序与总表语义均按源码对齐。
- **路径 errno、原样路径与 `quotef` 诊断**：
  - 复用 `csplit` 的 `abs_raw_path`/`lexical_path_error`/`errno_text`（`csplit.rs` 仅将 4 个辅助项改为 `pub(super)`，无行为改动），移除 `Shell::abs_path` 归一化与 `~` 展开：空操作数、字面 `~`、缺失文件报 `No such file or directory`，目录报 `Is a directory`，`f/`/`f/.`/`f//` 报 `Not a directory`；错误名统一用 `cut::put_filename`（GNU `quotef`），覆盖空格、单引号、反斜杠、换行、控制字节与 `#`。
  - 摘要输出转义保持 `\\`/`\n` 与 `-z` 禁用转义，`--tag`/`-b`/`-t`/`-z` 组合及既有特殊文件名输出逐字节保持。
- **`-c` 清单解析与诊断**：
  - 不再剥除行尾 `\r`，`hash  f\r\n` 按 GNU 将 `f\r` 作为文件名并正常报缺失；`filename_unescape` 严格只接受 `\\` 与 `\n`，未知转义或悬空反斜杠按 improperly formatted 处理。
  - `-c` 清单打开失败用 `quotef` 输出 strerror；目录清单与读取失败报裸 `md5sum: <name>: read error`（不带 strerror）；`--status --warn` 等组合的逐行警告与汇总一致；`no properly formatted` 仍在 `--status/--quiet` 下输出。
  - 结果为 `FAILED open or read`/`FAILED`/`OK` 时，清单中文件名仅在含换行时按 GNU 加前导反斜杠并转义 `\n`/`\\`；`quotef` 诊断与结果行引用规则区分。
  - 实现跨清单持久化 `bsd_reversed` 状态；stdin 清单中目标名 `-` 判为 improperly formatted；文件清单中目标名 `-` 允许读取 stdin 内容校验（`printf 'abc' | md5sum -c list`），并服从 `--status`/`--warn`。
  - 支持冲突标签与经典格式的 `MD5 (name) = hex`、带 `)` 名称（取最后 `)`）、前导空白/转义标记、非法转义拒绝等。
- **校验逻辑**：
  - `CheckStats` 保留 matched/mismatch/unreadable/malformed/properly_formatted 语义；`WARNING` 单复数与顺序、`--strict` 退出码、`--ignore-missing` 无文件验证提示、`--status/--quiet` 对 OK/FAILED 的抑制均按 GNU 8.32。

### `apps/src/shell/csplit.rs`（1504 行，MD5 `d9d107aa88fea50a21a99daa89cdb25d`）

- 仅将 `PATH_TARGET_NO_CREATE`、`errno_text`、`abs_raw_path`、`lexical_path_error` 的可见性由私有改为 `pub(super)`，供 `md5sum` 复用；其余源码未改，`csplit` 行为与第 658 批一致。

### `scripts/shell-exec-selftest.rs`（20726 → 20897 行，MD5 `c80c354ccea53a62efb2ead89af264c3`）

- 更新 `test_shell_posix_497`/`test_shell_posix_506` 中 11 条旧 md5sum 预期：strerror 首字母大写、引号引用、CRLF 按 GNU 失败、目录清单 `read error`、完整帮助首行 `Usage: md5sum [OPTION]... [FILE]...`。
- 新增 `test_shell_posix_659_md5sum_gnu_parity`（调用处已注册），共 156 条 `expect` 断言（含 setup，净增 156 checks，由 10616→10772）：帮助 1648 字节/首尾行/缩写/翻译页脚、帮助参数拒绝与提前退出；长选项缩写、歧义候选与顺序、未知选项、短选项非法；上下文校验顺序、三态 binary/tag/text、校验专用选项 last-one-wins 组合；路径 errno、空/`~`/空格/单引号/换行/控制名引用、`f/`/`f/.`/`f//`；原有特殊文件名输出与校验；校验 OK/FAILED/警告单复数、strict/quiet/status/warn 排列；转义非法、CRLF、标签边界、多清单 `bsd_reversed`、stdin 与文件清单的 `-` 目标、缺失目标引用等。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/md5sum` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，比较 stdout+stderr 与退出码）：
  - 主矩阵 193 项：`TOTAL 193 DIFFS 4`，4 项均为 `--version`/`--v`/`--ver`/`--vers` 版本品牌串差异（nsh 品牌 vs GNU 版权横幅）。
  - 补充矩阵 184 项：`TOTAL 184 DIFFS 1`，1 项为 `--vers` 品牌串差异。
  - 两组合计 377 项，372 项逐字节一致，其余 5 项全部为版本品牌串（含重复探测项），`md5sum` 自身无未解释行为差异。
- 帮助文本：按 `LC_ALL=C` 规范化程序名后 1648 字节、MD5 `b72f938b62ad273e562d3270530902f5`，与 GNU 8.32 逐字节一致。
- `scripts/shell-exec-selftest.sh`：10772 checks，0 failures（基线 10616，新增 156）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/build659.out`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `md5sum --version`（及唯一前缀 `--v`/`--ver`/`--vers`）保留 nsh 品牌串 `md5sum (Novus OS nsh) 1.0`，不复制 GNU coreutils 长版权横幅。
- 帮助按 GNU 8.32 `LC_ALL=C` 输出固定（包含 `Report any translation bugs` 行）；nsh 不随 locale 动态删去该行（与已对齐的 coreutils 内建模块一致）。
- 校验清单单行仍受 2048 字节静态缓冲上限约束，超长行按 overflow 判为 improperly formatted；GNU `getline` 为动态长度；超大文件流式校验不受 4KiB 缓冲影响。
- VFS errno 分类复用 `csplit` 的有限集合（缺失/目录/非目录/权限/超长等），打开失败按 EACCES、读失败按 EIO 处理；不模拟 Linux 全部 errno 与权限模型。
- 实参仍受 shell 层 255 字节单参数上限约束；无 Windows 构建脚本、EFI/ISO 镜像、EFI md5 与 GPG 签名验证条件，未做对应验证。
