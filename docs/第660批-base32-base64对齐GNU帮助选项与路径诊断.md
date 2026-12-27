# 第 660 批：base32/base64 对齐 GNU 8.32 帮助、长选项、路径解析与诊断引用

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 659 批提交 `423691683ec51eb89d1926252cf83f7416c8e766`。

## 本批方向

本机 `/usr/bin/base32` 与 `/usr/bin/base64` 属于 GNU coreutils 8.32，二者由同一份 `src/basenc.c` 按 `BASE_TYPE=32/64` 编译。既有 nsh 内建虽然编解码主流程与 GNU 接近（第 559/577/586 批已修复部分解码细节），但入口层存在一批可复现差异：`--help` 缺少 GNU 页脚且不是完整字节一致；`--help`/`--version` 只是延迟标志而非解析期立即退出，遇到其后选项会误报；`--=x`/`--=` 未报歧义候选，`base64 --bogus=1` 丢了 `--`；额外操作数没有使用 GNU `quote()` 转义；文件打开沿用 `Shell::abs_path` 与旧诊断（`no such file`/`is a directory`/`bad path`），缺少 fopen 式组件/尾斜杠/`f/.`/`f/..` 校验，也没有使用 `quotef` 引用特殊文件名；目录被提前判为 `is a directory` 而不是 GNU 的 `read error: Is a directory`；读取失败缺少 `: Input/output error`。本批按 GNU 8.32 逐项对齐 base32/base64。

## 修改内容

### `apps/src/shell/base32.rs`（560 → 591 行，MD5 `74cc9c19f308aea4b45669124d0d1cfa`）

- **完整 GNU 帮助与品牌保留**：
  - 新增 `HELP` 常量，补齐 GNU 页脚（`GNU coreutils online help`、`Report any translation bugs`、`Full documentation <.../base32>`、`or available locally via: info '(coreutils) base32 invocation'`），`--help` 与 `--h`/`--he` 输出 1115 字节、MD5 `c0b2684cc039e08d4e1cc0ec0b7885a1`，与本机 GNU 8.32 `LC_ALL=C` 输出逐字节一致。
  - `--version` 保留 nsh 品牌串 `base32 (Novus OS nsh) 1.0`。
- **GNU 长选项表顺序、歧义与未知选项**：
  - `LONG_OPTS` 按 GNU `long_options` 顺序改为 `decode, wrap, ignore-garbage, help, version`；支持唯一前缀（`--d`/`--w`/`--i`/`--h`/`--v` 等）。
  - 新增 `parse_long`：空前缀 `--=x`/`--=` 报 `option '--=x' is ambiguous; possibilities: '--decode' '--wrap' '--ignore-garbage' '--help' '--version'`；未知长选项保留完整参数体（含 `=值`）；无参选项带值报规范名 `option '--decode' doesn't allow an argument`。
- **解析期立即输出帮助/版本**：
  - 长选项遇到 `--help`/`--version` 立即输出并返回 0：`base32 --help --bogus`、`base32 --help -w` 先输帮助；`base32 --bogus --help` 仍报未知选项；`base32 -w --help` 把 `--help` 当作 wrap 参数并报非法 wrap；`--help=1 --bogus` 仍先拒绝参数。
- **额外操作数与路径错误引用**：
  - 额外操作数使用 `cut::quote_to`（GNU `quote()`）：普通名 `extra operand 'b'`、单引号 `'a\'b'`、换行 `'a\nb'`、空操作数 `''` 均一致。
  - 文件打开改用 `csplit::input_operand_path` 与 `cut::put_filename`（GNU `quotef`）：缺失/空名/带 `~`/空格/单引号/反斜杠/`#`/冒号/换行/控制字节按 shell-escape 规则引用并输出 `No such file or directory`；目录统一输出 `base32: read error: Is a directory`；`f/`/`f/.`/`f//`/`f/..` 报 `Not a directory`；`missing/`/`missing/.`/`missing/..` 报 `No such file or directory`；规范化路径 `d/../f`、`./f` 正常编解码。
  - 编码/解码实际读取失败同步改为 GNU 风格 `base32: read error: Input/output error`。

### `apps/src/shell/base64.rs`（557 → 585 行，MD5 `61d79f769570cb7aa4d16e0006ba4c24`）

- 与 `base32` 做同构对齐：`HELP` 补齐 GNU 页脚，`--help`/`--h` 输出 1115 字节、MD5 `22a32b969f2cb5ec619c2087c38d8b83`，与 GNU 8.32 逐字节一致；`--version` 保留 nsh 品牌串。
- 修复原先 `base64 --bogus=1` 诊断丢失 `--` 前缀的问题，现输出 `base64: unrecognized option '--bogus=1'`；补齐 `--=x`/`--=` 歧义候选、长选项表 GNU 顺序、`--help`/`--version` 解析期立即退出。
- 额外操作数改用 `quote_to`，路径与文件错误复用 `input_operand_path`/`put_filename`/`errno_text`：缺失、空名、引号引用、`f/`/`f/.`/`f//`/`f/..`、目录 `read error: Is a directory`、读取失败 `read error: Input/output error` 均与 GNU 对齐；`-dx` 等短选项簇错误保持首个非法字符诊断。

### `apps/src/shell/csplit.rs`（1504 → 1567 行，MD5 `432aa3be8c380be49624d3b8338c2119`）

- 新增 `pub(super) fn input_operand_path`：按 Linux `fopen` 路径查找语义规范化输入操作数（折叠重复 `/`、处理 `.`/`..`、验证所有非末尾组件为目录、验证尾斜杠及末尾 `.`/`..` 的目标存在且为目录），返回规范化绝对路径或对应 errno（`ENOENT`/`ENOTDIR`/`ENAMETOOLONG`）；复用已有 `abs_raw_path` 与 `errno_text`，不修改任何既有函数与 `csplit` 行为。

### `scripts/shell-exec-selftest.rs`（20897 → 21003 行，MD5 `56fc5423338b2f25ab616ada4ea833d4`）

- 更新 5 条旧预期：`b64.missing`、`b32.missing` 的 `No such file or directory`，`b64.directory`/`b32.directory` 的 `read error: Is a directory`，`b64.dashdash_help_file` 的 `No such file or directory`。
- 新增 `test_shell_posix_660_base32_base64_gnu_parity`（调用处已注册），共 99 条 `expect` 断言（含 setup，净增 99 checks，由 10772→10871）：
  - 完整帮助 MD5/字节数/页脚/缩写、`--help`/`--version` 在错误选项前立即退出及参数拒绝顺序；
  - `--=x`/`--=` 歧义候选、未知长选项带 `=`、`base64 -dx`、多操作数时帮助仍优先；
  - extra operand 的单引号/换行/空格/空名 GNU 引用；
  - `--wrap=4 `、`--wrap=-0`、前导空格的正数、`u64::MAX` 等 wrap 解析边界；
  - 两个命令的缺失、尾斜杠、`missing/.`/`missing/..`、目录/根目录/`.`/`..`、`f/`/`f/.`/`f//`/`f/..`、`f/nope`、空名、空格/单引号/反斜杠/`#`/冒号/`~` 引用、`-- --help`、`d/../f` 与 `./f` 规范化、`-` 标准输入，以及额外操作数先于打开文件报错。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/base32`、`/usr/bin/base64` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，比较 stdout+stderr 与退出码）：
  - 主矩阵 280 项（覆盖帮助/版本、长短选项/前缀/歧义/顺序、wrap 解析、编码/解码、stdin 异常输入、路径语义、特殊文件名与错误引用、额外操作数引用）：`TOTAL 280 BRAND_ONLY 8 OTHER_DIFFS 0`。8 项品牌差异均为 `--version`/`--v`/`--ver`/`--version --bogus`（两命令各 4 项）的 nsh 品牌串 vs GNU 版权横幅，其余 272 项逐字节一致。
  - 另有专项特殊文件名/引号矩阵 64 项：`TOTAL 64 DIFFS 0`。
- 帮助文本：`base32 --help` 1115 字节、MD5 `c0b2684cc039e08d4e1cc0ec0b7885a1`；`base64 --help` 1115 字节、MD5 `22a32b969f2cb5ec619c2087c38d8b83`；均与 GNU 8.32 输出逐字节一致。
- `scripts/shell-exec-selftest.sh`：10871 checks，0 failures（基线 10772，新增 99）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/build660.out`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `base32 --version` / `base64 --version`（及 `--v`/`--ver`）保留 nsh 品牌串，不复制 GNU coreutils 长版权横幅；帮助固定按 GNU 8.32 `LC_ALL=C` 输出（含翻译报告页脚）。
- 路径解析基于 nsh VFS 的 `fs::stat` 与词法组件检查，模拟 Linux 缺失/非目录/尾斜杠/`.`/`..` 语义；打开失败统一按 `EACCES` 输出 `Permission denied`、读取失败按 `EIO` 输出 `Input/output error`，不模拟 Linux 全部 errno、权限和符号链接细节。
- `~` 展开与未加引号的命令替换分词属于 nsh shell 层既有行为，本批仅对齐命令自身对已收到操作数字节的处理；带引号的字面 `'~/f'` 诊断与 GNU `quotef` 一致。
- 编码/解码算法保持第 559/577/586 批已对齐实现与 4 KiB 流式无堆路径；未新增 GNU `fadvise`/O_BINARY（Linux 下无行为差异），未模拟 stdin 关闭错误诊断。
- 实参仍受 shell 层 255 字节单参数上限约束；无 Windows 构建脚本、EFI/ISO 镜像、EFI md5 与 GPG 签名验证条件，未做对应验证。