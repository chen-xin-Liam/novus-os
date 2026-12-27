# 第 665 批：b2sum 对齐 GNU coreutils 8.32 帮助、长选项、长度解析、路径诊断与校验清单边界

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 664 批提交 `d7c476028ae310bbb0f8de005cb379cabaecda03`。

## 本批方向

`b2sum` 的 BLAKE2b 核心算法及校验清单主流程已可用，但入口层明显落后于 GNU coreutils 8.32：帮助文本缺少 RFC 7693、binary/text 说明、翻译报告与在线帮助/Full documentation/info 页脚并有续行丢空格；长选项只接受精确全称，不支持 GNU `getopt_long` 的唯一前缀匹配与歧义候选顺序；`--help`/`--version` 延迟执行，遇到后续非法选项会先报错；`-l` 不接受 `+8`/前导空白，溢出与最大值检查时机错误；缺少 `--ignore-missing`/`--status`/`--warn`/`--quiet`/`--strict` 的非校验模式诊断及 `--status/--warn/--quiet` 相互覆盖状态；`--tag --text` 未报错；文件路径仍走 `Shell::abs_path` 归一化且诊断未引用，导致 `f/`、`f/.`、`f//`、`f/..`、`f/nope`、`f/../f` 被误当普通文件或报错原因错误；校验清单模式不保留文件名尾部 `\r`、不识别 GNU BLAKE2 短摘要行（最小 2 位十六进制）、非法转义未判错、stdin 清单中的 `-` 文件名未判格式错误、清单文件为目录时文案不符、清单文件名/行号诊断缺少 shell 引用、新行文件名校验状态输出未转义。本批按 GNU coreutils 8.32 逐项对齐，并补充 330 项 GNU 差分矩阵与 191 条宿主机断言。

## 修改内容

### `apps/src/shell/b2sum.rs`（1046 → 1214 行，MD5 `327994e118e74863f3ad807831fbb871`）

- **帮助与版本**：
  - `HELP` 改为原样字节常量，补齐 RFC 7693 说明、binary/text 模式说明、GNU 在线帮助、翻译报告、Full documentation 与 `info '(coreutils) b2sum invocation'` 页脚；`b2sum --help` 1801 字节、MD5 `efe56ebe4993ad621bdd7be857f796cb`，与 GNU 8.32 `LC_ALL=C` 逐字节一致；`--version` 保留 nsh 品牌串 `b2sum (Novus OS nsh) 1.0`。
- **长选项与短选项**：
  - 按 GNU `long_options` 顺序建立 `length/binary/check/ignore-missing/quiet/status/text/warn/strict/tag/zero/help/version` 13 项，支持唯一前缀匹配（`--h/--he/--hel`、`--b`、`--c`、`--ta`、`--z`、`--l`/`--len=16`、`--q`、`--v/--ve/--ver/--vers` 等）。
  - `--=`/`--=x` 输出完整 13 项歧义候选（顺序 `'--length' '--binary' '--check' '--ignore-missing' '--quiet' '--status' '--text' '--warn' '--strict' '--tag' '--zero' '--help' '--version'`）并保留原始参数体；`--t` 报 `'--text' '--tag'`，`--s`/`--st` 报 `'--status' '--strict'`；带值拒绝按规范名输出（`--z=1`→`option '--zero' doesn't allow an argument`）；未知长选项保留完整原参数（`--bogus=1`、`---help`、`----help`）。
  - `--help`/`--version` 解析到即立即输出退出：`--help --bogus`、`--help -x`、`--help -l abc`、`f --help` 先出帮助，`--version --bogus` 直接成功；`--help=1`/`--version=1` 报 doesn't allow an argument；`--help` 优先于后置 `-l 520`，`-l 520 --help` 因长度合法先解析而先出帮助，`-l abc --help` 先报长度错。
  - 短选项 `-l` 支持粘连/独立参数、`-bl8`、`-l +8`、前导空白（`  +16`）与 `+0`；解析函数按 `strtoumax` 十进制规则处理前导空白、单个 `+`、禁止尾随字符/负号/十六进制与八进制，溢出报 `invalid length: '...': Value too large for defined data type`，非 8 倍数立即报两行长度错误；最大值检查延后到全部选项解析结束，按最后一次 `-l` 的原始字符串报告 `maximum digest length for 'blake2b' is 512 bits`；`-l 0` 仍按 512 位输出。
  - `--status`、`--warn`、`--quiet` 按 GNU 语义相互覆盖（`--status --warn` 后为 warn，`--warn --status` 后为 status，`--quiet` 清 warn/status 等）；按 GNU 顺序新增非校验模式诊断：`--ignore-missing`、`--status`、`--warn`、`--quiet`、`--strict` 均报 `the --X option is meaningful only when verifying checksums`；`--tag --text` 报 `--tag does not support --text mode`，冲突优先级依次为 tag-text、zero-check、tag-check、binary/text-check、ignore-missing/status/warn/quiet/strict；`--text --tag` 由 `--tag` 设 binary=1 而允许，`--tag --zero -c` 先报 zero 冲突。
- **路径与诊断**：
  - 哈希文件与清单文件路径改用 `csplit::input_operand_path` 做词法组件校验，移除 `Shell::abs_path` 归一化；诊断统一用 `cut::put_filename`（GNU quotef）引用经 `errno_text` 输出标准文案。
  - 缺失文件、`missing/`、`missing/.`、`missing/..`、`d/nope`、空名与含空格/单引号/反斜杠/`#`/`:`/`~`/`;`/括号/方括号等特殊名均按 `No such file or directory` 并正确引用；`f/`、`f/.`、`f//`、`f/..`、`f/nope`、`f/../f` 报 `Not a directory`；目录、`/`、`//`、`.`、`..` 报 `Is a directory`；`d/../f`、`./f`、`d/../d` 行为保持；打开失败按 EACCES、普通哈希读取失败按 EIO。
  - 校验清单文件为目录时按 GNU `digest_check` 的 `read error` 文案输出 `b2sum: NAME: read error`（经 quotef 引用）；清单文件打开失败按 errno_text（EACCES/ENOENT/ENOTDIR）诊断；清单文件名在无格式行、警告行号、`no file was verified`、读取失败等位置同样使用 quotef。
- **校验清单解析与输出**：
  - 移除对行尾 `\r` 的裁剪：GNU 只移除 `\n`，CRLF 清单中的 `f\r` 应按真实文件名处理（缺失即 FAILED open or read），与 GNU 一致。
  - 经典格式按行首十六进制串自动确定摘要长度（2..128 位、偶数），支持 `-l 16 -c` 下读取 512 位清单行与 2 位摘要短行（如 `6b  f`、`6b f`、`6b *f`、`6b x`）；修复行尾单空格（空文件名）等边界，避免越界；BSD 标签长度按 `xstrtoumax` base 0 解析（`BLAKE2b-8` 接受、`BLAKE2b-08` 与 `BLAKE2b-0x8` 按 GNU 规则判定），标签行摘要长度精确匹配。
  - 解码转义名时仅接受 `\\n` 与 `\\\\`，其他反斜杠转义及尾随反斜杠判为格式错误；保留 `BLAKE2b () = ...` 空文件名、`#` 注释行、`bsd_reversed` 跨行混用检测、末行无换行与大小写摘要兼容。
  - stdin 作为校验清单时，清单中文件名为 `-` 的行按 GNU 判为格式错误；清单来自普通文件时 `-` 文件名仍可校验 stdin（读取同一 stdin 输入）。
  - 校验状态输出（OK/FAILED/FAILED open or read）在文件名含 `\n` 且非 `--status` 时按 GNU 前置 `\` 并转义 `\n`/`\\`；`--status` 时完全不输出。
  - 清单内缺失文件仅在 `--ignore-missing` 下静默忽略（按 ENOENT），目录、非目录路径错误、读写失败仍计 FAILED；无有效匹配时 `no file was verified` 文案经 quotef 输出。

### `scripts/shell-exec-selftest.rs`（21409 → 21605 行，MD5 `352c12e8bec451f86aead83eb7b4f116`）

- 新增 `test_shell_posix_665_b2sum_gnu_parity` 191 条 `expect` 断言（含 setup），调用注册在 664 之后；总计 checks 由 11249 增至 **11440**。
- 覆盖：帮助全文 MD5/字节数/前缀/立即退出与带值拒绝、版本前缀与立即退出、13 项长选项歧义顺序与唯一前缀、长度前导空白/`+8`/尾随空白/溢出/最大值检查时机/重复 `-l`、语义选项相互覆盖与冲突顺序、完整路径规范化/原始文件名引用与目录诊断、校验清单短摘要/标签长度/非法转义/CRLF/空文件名/`-` 清单文件/stdin 清单/目录清单 read error/带空格和 `#` 清单名/换行文件名输出转义/`--status/--warn/--strict` 组合/多清单失败继续。
- 既有 b2sum 及前 664 批用例预期未改动。

## 验证

- GNU coreutils 8.32 差分矩阵 330 项（`/tmp/b2_665c.py`，GNU 侧 `LC_ALL=C` + `stdbuf -o0 bash -c` 消除 stdio 缓冲交错差异）：320 项退出码与输出逐字节一致，余 10 项全部为 `--version` 类 nsh 品牌串差异（`TOTAL 330 BRAND_ONLY 10 OTHER_DIFFS 0`）；191 条宿主机断言单独与 GNU 对照仅剩版本品牌行差异，其余逐字节一致。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on），`grep -c '^warning:'` 为 6（含 `generated 5 warnings` 汇总）。
- shell-exec **11440 checks, 0 failures**；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS（results 全部 `status=pass`）；check-memcalls 13/13；check-proccalls 46/46。
- 收尾前再次 SSH fetch `upstream/main` 无新提交，`rev-list --count HEAD..upstream/main` 为 0。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version`（含前缀 `--v/--ve/--ver/--vers`）保留 nsh 品牌串与单行版本输出；帮助文本按 GNU 8.32 `LC_ALL=C` 固定字节输出。
- 路径解析基于 `csplit::input_operand_path` 与 VFS stat 模拟，打开失败按 EACCES，不模拟 Linux 全部 errno、权限与符号链接；校验清单目录分支按 GNU 文案显式输出 `read error`，读取中 EIO 分支无法在 VFS 注入；清单行缓冲仍为 2048 字节，超长行判为格式错误。
- 转义文件名解码缓冲区 2048 字节，超长按格式错误处理；`BLAKE2b-<len>` 长度按 GNU base 0 规则解析。
- nsh 单参数 255 字节上限限制超长文件名或参数整体传入；多行清单测试用逐行 `printf` 追加规避。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
