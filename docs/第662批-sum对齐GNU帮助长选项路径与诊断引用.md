# 第 662 批：sum 对齐 GNU 8.32 帮助、长选项、路径解析与诊断引用

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 661 批提交 `9cd8eea9c014d24b0cb482fa0e318ab6a7d5a8a0`。

## 本批方向

`sum` 的 BSD/System V 校验和、块计数与输入输出主流程已在第 623 批具备，但入口层仍保留旧实现：`--help` 缺少 GNU 8.32 的在线帮助、完整文档与 info 页脚；长选项解析不支持空前缀歧义，也不拒绝带 `=` 值（如 `--sysv=1`、`--s=x`、`--help=`），报错未使用规范选项名；文件打开仍走 `Shell::abs_path` 归一化，缺少 `quotef` 引用与 `f/`、`f/.`、`f/..`、`f/nope` 的 `Not a directory` 诊断，空名和空格、引号、反斜杠、`#`、`:`、`~` 等特殊文件名显示未引用；目录、缺失与读取失败提示也需按 GNU 统一。本批按 GNU coreutils 8.32 对齐 `sum`。

## 修改内容

### `apps/src/shell/sum.rs`（317 → 358 行，MD5 `b859c4dbb83ce40bf3b63450a5cffa5e`）

- **完整 GNU 帮助**：
  - `SUM_HELP` 改为原样字节常量，补上 `GNU coreutils online help`、`Full documentation <.../sum>` 与 `or available locally via: info '(coreutils) sum invocation'` 页脚；`sum --help` 输出 549 字节、MD5 `7a695ee30ce936ff06523a99dcf94b81`，与本机 GNU 8.32 `LC_ALL=C` 逐字节一致（GNU 8.32 的 `sum --help` 本身不含翻译报告行）。
  - `--version` 保留 nsh 品牌串 `sum (Novus OS nsh) 1.0`。
- **GNU 长选项表语义**：
  - 按 GNU `long_options` 顺序建立 `sysv`、`help`、`version` 三项，支持唯一前缀（`--s`/`--sy`/`--h`/`--he`/`--v`/`--ve` 等）；`--=`/`--=x` 输出完整三项歧义候选（顺序 sysv、help、version），并保留原始参数体。
  - 所有长选项均不接受参数：`--sysv=`、`--sysv=1`、`--s=1`、`--help=1`、`--help=`、`--h=1`、`--version=1`、`--v=1` 均报 `option '--规范名' doesn't allow an argument`。
  - 未知长选项保留完整原参数（如 `--bogus=1`、`---help`、`----help`）；`--help`/`--version` 解析时立即输出退出，`--help --bogus` 先出帮助，`--bogus --help` 报未知，`sum f --help` 在操作数之后仍输出帮助。
- **路径与诊断引用**：
  - 输入路径改用 `csplit::input_operand_path` 做词法组件校验，不再使用 `Shell::abs_path` 归一化；错误均以 `cut::put_filename`（`quotef`）引用操作数，经 `errno_text` 输出标准文案。
  - 缺失文件、缺失父目录、`missing/`、`missing/.`、`missing/..`、`d/nope`、空名与特殊名报 `No such file or directory`；`f/`、`f/.`、`f//`、`f/..`、`f/nope` 与 `f/../f` 报 `Not a directory`；目录、`/`、`//`、`.`、`..` 报 `Is a directory`；`d/../f`、`./f` 正常读取。
  - 打开失败统一 `errno_text(SVC_EACCES)`，读取失败统一 `errno_text(SVC_EIO)`；BSD/System V 输出格式、多文件名称显示、stdin `-` 规则与错误后继续处理后续文件的行为保持不变。

### `scripts/shell-exec-selftest.rs`（21097 → 21205 行，MD5 `3a28997c0606276a0a42af027c18259f`）

- 新增 `test_shell_posix_662_sum_gnu_parity` 101 条 `expect` 断言（含 setup），总计 checks 由 10958 增至 11059：帮助完整 MD5/字节数/首末行/无翻译行/前缀与立即退出、版本及带参数拒绝、长选项歧义与规范名、短选项 last-one-wins、stdin 与显式 `-` 名称显示、多文件与错误后继续、块边界 1023/1024/1025、完整路径/规范化/特殊文件名引用与目录诊断。
- 既有 sum 批次用例预期未改动。

## 验证

- GNU 8.32 差分矩阵 169 项：163 项退出码与输出逐字节一致，仅 6 项为 `--version` 类 nsh 品牌串差异（`TOTAL 169 BRAND_ONLY 6 OTHER_DIFFS 0`）；覆盖帮助/版本、全部长选项/前缀/歧义/带值/顺序、短选项组合、stdin 与 `-`、多文件与失败继续、块边界、路径/目录/特殊名引用与规范化。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on）。
- shell-exec 11059 checks 0 failures；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS；check-memcalls 13/13；check-proccalls 46/46。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version` 保留 nsh 品牌串；帮助固定按 GNU `LC_ALL=C` 输出。
- 路径解析基于 `csplit::input_operand_path` 与 VFS stat 模拟，打开失败按 `EACCES`、读取失败按 `EIO`，不模拟 Linux 全部 errno、权限与符号链接。
- nsh 单参数 255 字节上限限制超长文件名/参数的整体传入；块大小用例通过 `printf` 生成文件覆盖。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
