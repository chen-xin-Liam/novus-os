# 第 666 批：sha1sum 对齐 GNU coreutils 8.32 帮助、长选项、路径诊断与校验清单

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 665 批提交 `3b63de302991ba6d0d3e624d77abceb844e965a9`。

## 本批方向

`sha1sum` 的 SHA-1 核心算法与基本输出格式可用，但入口层仍停留在早期简化实现：帮助是手写的缩写 usage/选项列表，缺少 FIPS-180-1 说明、GNU 在线帮助、翻译报告、Full documentation 与 info 页脚；长选项只接受精确全称，不支持 GNU `getopt_long` 的唯一前缀匹配与歧义候选顺序；`--help`/`--version` 延迟处理；缺少 `--status`/`--warn`/`--quiet` 相互覆盖语义以及非校验模式下的 `--ignore-missing`/`--status`/`--warn`/`--quiet`/`--strict` 诊断；`--tag --text` 未按 GNU 报错；文件路径仍走 `Shell::abs_path` 归一化且诊断未引用，缺失只报 `no such file`、目录只报 `is a directory`，与 GNU coreutils 8.32 的 `No such file or directory`/`Is a directory`/`Not a directory`/`Permission denied` 不一致；校验清单会裁剪行尾 `\r`、未知转义原样保留而非判格式错误、stdin 清单中的 `-` 文件名未判格式错误、BSD 标签之外的路径/打开诊断与引用不符合 GNU；对换行文件名没有在 OK/FAILED 结果行中转义；清单文件为目录时输出 `is a directory` 而非 GNU 的 `read error`。本批以同仓库第 659 批 md5sum 的 GNU 8.32 对齐结构为基线，对 sha1sum 入口层、路径层与校验清单做完整对齐，并新增 245 条宿主机断言与 378 项 GNU 差分矩阵。

## 修改内容

### `apps/src/shell/sha1sum.rs`（947 → 1100 行，MD5 `a9054a98c9e13ca548523a26f44c837b`）

- **帮助与版本**：
  - 帮助改为原样字节常量 `SHA1SUM_HELP`：补齐 FIPS-180-1 说明、binary/text 说明、GNU 在线帮助、翻译报告、Full documentation 与 `info '(coreutils) sha1sum invocation'` 页脚；`sha1sum --help` 1655 字节、MD5 `22c8089706834d7e223a911b03296267`，与 GNU 8.32 在 `LC_ALL=C` 下逐字节一致；`--version` 保留 nsh 品牌单行串 `sha1sum (Novus OS nsh) 1.0`。
  - `--help`/`--version` 解析到即立即输出退出：`--help --bogus`、`--help -x`、`f --help` 先输出帮助，`--version --bogus` 直接成功；`--help=1`/`--help=`/`--version=1`/`--version=` 按规范名报 `doesn't allow an argument`。
- **长选项与短选项**：
  - 按 GNU `long_options` 顺序建立 `binary/check/ignore-missing/quiet/status/text/warn/strict/tag/zero/help/version` 12 项，支持唯一前缀匹配（`--h/--he/--hel`、`--b`、`--c`、`--ta`、`--z`、`--q`、`--i`、`--v/--ve/--ver/--vers` 等）。
  - `--=`/`--=x` 输出完整 12 项歧义候选并保留原参数体；`--t` 报 `'--text' '--tag'`，`--s`/`--st` 报 `'--status' '--strict'`；带值拒绝按规范名（`--z=1`→`option '--zero' doesn't allow an argument`，`--tag=1`/`--check=1`/`--binary=1`/`--quiet=1`/`--status=1`/`--warn=1`/`--strict=1`/`--ignore-missing=1`/`--help=1`/`--version=1` 同理）；未知长选项保留完整原参数（`--bogus=1`、`---help`、`----help`）。
  - 选项状态改为 GNU 三态 `binary: -1/0/1`（`--tag` 置 1，`-t/--text` 置 0，`-b/--binary` 置 1）；`--status`/`--warn`/`--quiet` 改为 last-one-wins 相互覆盖；按 GNU 校验顺序依次报告：`--tag does not support --text mode` → `--zero` 与 `--check` 冲突 → `--tag` 与 `--check` 冲突 → `--binary/--text` 与 `--check` 冲突 → `--ignore-missing`/`--status`/`--warn`/`--quiet`/`--strict` 仅校验模式诊断。
  - 保留短选项簇 last-one-wins、`--` 终止选项、操作数后继续解析选项与 `too many operands` 限制；修正短选项 `-w` 同步清空 `status_only`/`quiet`。
- **路径与诊断**：
  - 哈希文件与清单文件路径改用 `csplit::abs_raw_path` + `lexical_path_error(PATH_TARGET_NO_CREATE)` 做词法组件校验，移除 `Shell::abs_path` 归一化；诊断统一使用 `cut::put_filename`（GNU quotef）与 `csplit::errno_text`。
  - 缺失文件、`missing/`、`missing/.`、`missing/..`、`d/nope`、空名与含空格/单引号/反斜杠/`#`/`:`/`~`/`;`/括号/方括号等特殊名均按 `No such file or directory` 并正确引用；`f/`、`f/.`、`f//`、`f/..`、`f/nope`、`f/../f` 报 `Not a directory`；目录、`/`、`//`、`.`、`..` 报 `Is a directory`；`d/../f`、`./f`、`d/../d` 正常；打开失败按 EACCES，普通哈希读取失败按 EIO。
  - 清单文件为目录时按 GNU 输出 `<name>: read error`（文件名经 quotef 引用）；清单文件路径缺失/非目录/目录诊断同样走 errno_text；清单名在无格式行、行号警告、`no file was verified` 与读取失败等位置均经 quotef。
- **校验清单解析与输出**：
  - 移除对行尾 `\r` 的裁剪：GNU 只删除 `\n`，CRLF 清单中 `f\r` 按真实文件名处理（缺失则 `FAILED open or read`）。
  - 转义名解码仅接受 `\n` 与 `\\`，其他反斜杠转义（如 `\t`、`\q`）及尾随反斜杠判为格式错误；修复经典行边界检查（40 位十六进制后分隔/指示符位置）并保留 `bsd_reversed` 跨行混用规则。
  - BSD 标签形式支持 `SHA1 (name) = <hex>` 与 `SHA1(name) = <hex>`，修正标签前缀切片长度为 4 字节，兼容文件名内含 `)`、空文件名、标签前后空白与大小写严格匹配；经典形式兼容 `*`/空格指示符、单空格反向布局、前导空白、大小写十六进制与末行无换行。
  - stdin 作为校验清单时，清单中文件名为 `-` 的行判为格式错误；清单来自普通文件时 `-` 可校验 stdin；`--ignore-missing` 仅忽略 ENOENT，目录、`f/`、`missing/..` 等非 ENOENT 错误仍计入 FAILED；`--status` 仍报告打开/读取失败原因但抑制 OK/FAILED 与警告摘要。
  - 校验结果行（OK/FAILED/FAILED open or read）在文件名含 `\n` 且非 `--status` 时前置 `\` 并转义 `\n`/`\\`，普通反斜杠在结果行保持字面；警告计数区分单复数，逐清单重置计数器并支持多清单继续校验。
- **保留行为**：SHA-1 算法、摘要向量、大文件分块流式哈希、`-b`/`--tag`/`-z`/转义名输出、stdin 无操作数/显式 `-`/多次 `-` 顺序校验均保持不变。

### `scripts/shell-exec-selftest.rs`（21605 → 21855 行，MD5 `ba6a9741a16e53f09a3eb2696fc42a7b`）

- 新增 `test_shell_posix_666_sha1sum_gnu_parity` 245 条 `expect` 断言（含 setup），调用注册在 665 之后；总计 checks 由 11440 增至 **11685**。
- 覆盖：帮助全文 MD5/字节数/首末行/翻译报告/前缀/立即退出与带值拒绝、版本前缀与立即退出、12 项长选项歧义顺序与唯一前缀、未知与短选项、选项 after operand、冲突优先级与语义选项覆盖、stdin/多文件/二进制/文本/zero/BSD 输出、转义反斜杠与换行文件名输出、完整路径规范化/原始文件名引用与目录诊断、校验经典/BSD 行、空白与 CRLF 边界、非法转义、换行结果转义、stdin 清单/- 文件名、忽略缺失仅 ENOENT、malformed/warn/strict/status/quiet 组合、多清单与多类警告、带空格/引号/`#` 清单名与目录清单 `read error`。
- 既有旧 `sha1sum` 用例仅更新 2 条预期：`sha1.missing` 改为 GNU 文案，`sha1.help_usage` 首行改为 `Usage: sha1sum [OPTION]... [FILE]...`；其余摘要与格式用例保持原预期并通过。

## 验证

- GNU coreutils 8.32 差分矩阵（GNU 侧 `LC_ALL=C` + `stdbuf -o0 bash -c`）：主矩阵 313 项中 299 项退出码与输出逐字节一致、10 项仅 `--version` 品牌串差异、4 项为差分脚本使用了 nsh 不支持的重定向/chmod 语法而与 sha1sum 无关；扩展边界矩阵 65 项全部逐字节一致；有效对比合计 374 项中 364 项完全一致、10 项品牌差异，真实 OTHER_DIFFS 为 0；245 条宿主机断言与 GNU 对照同样仅剩版本品牌行差异。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on），`grep -c '^warning:'` 为 6（含 `generated 5 warnings` 汇总）。
- shell-exec **11685 checks, 0 failures**；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS（results 全部 `status=pass`）；check-memcalls 13/13；check-proccalls 46/46。
- 收尾前再次 SSH fetch `upstream/main` 无新提交，`rev-list --count HEAD..upstream/main` 为 0。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version`（含前缀 `--v/--ve/--ver/--vers`）保留 nsh 品牌串与单行版本输出；帮助文本按 GNU 8.32 `LC_ALL=C` 固定字节输出。
- 路径解析基于 `csplit::abs_raw_path`/`lexical_path_error` 与 VFS stat 模拟，打开失败按 EACCES、读取失败按 EIO，不模拟 Linux 全部 errno、权限与符号链接；清单目录分支按 GNU 文案显式输出 `read error`。
- 清单行缓冲与转义文件名解码缓冲仍为 2048 字节，超长按格式错误处理；nsh 单参数 255 字节上限限制超长文件名或参数整体传入。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
