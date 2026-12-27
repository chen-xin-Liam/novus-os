# 第 663 批：cksum 对齐 GNU 8.32 帮助、长选项、路径解析与诊断引用

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 662 批提交 `45a5401ca5767266fd1eed9393ed5e728e031433`。

## 本批方向

`cksum` 的 CRC-32 与字节计数主流程已可用，但入口层与 GNU coreutils 8.32 仍有多处差异：`--help` 缺少 GNU 在线帮助、完整文档与 info 页脚；`--=`/`--=x` 被判为未知选项而不是两项歧义；`--help=`/`--version=` 的带值诊断与成功路径未按规范名统一；文件打开仍走 `Shell::abs_path` 归一化，缺少 `quotef` 引用及 `f/`、`f/.`、`f/..`、`f/nope` 的 `Not a directory` 诊断；空名和空格、引号、反斜杠、`#`、`:`、`~` 等特殊名未引用；读取失败误报裸 `read error`。核对本机 coreutils 8.32 `src/cksum.c` 后可确认其打开与读取错误均为 `error(0, errno, "%s", quotef(file))`，即 `cksum: 文件名: strerror(errno)`。本批按 GNU 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/cksum.rs`（252 → 272 行，MD5 `d23b080a6fb4589043c43edfa1e1aef0`）

- **完整 GNU 帮助**：
  - `CKSUM_HELP` 改为原样字节常量，补上 `GNU coreutils online help`、`Full documentation <.../cksum>` 与 `or available locally via: info '(coreutils) cksum invocation'` 页脚；`cksum --help` 输出 390 字节、MD5 `c72a7d046ff8fa557cbb22e8e1a9f408`，与本机 GNU 8.32 `LC_ALL=C` 逐字节一致。
  - `--version` 保留 nsh 品牌串 `cksum (Novus OS nsh) 1.0`。
- **长选项与短选项**：
  - 按 GNU 顺序实现 `help`、`version` 两项长选项的唯一前缀匹配；`--=`/`--=x` 报两项歧义并保留原始参数体；`--help=`/`--help=1`/`--he=1`/`--version=`/`--version=1`/`--ve=1` 均报 `option '--规范名' doesn't allow an argument`；未知长选项保留完整原参数（`--bogus=1`、`---help`、`----help`、`--helpx`）。
  - `--help`/`--version` 解析时立即输出退出：`--help --bogus`/`f --help` 先出帮助，`--bogus --help` 报未知，`--bogus --version` 报未知；未知选项在已给出操作数后同样在读取文件前报错。
  - 维持 GNU 不把 `--sysv` 当短选项簇的行为（报 `unrecognized option '--sysv'`）；短选项 `-a`/`-x`/`-s`/`-h`/`-v`/`-c`/`-w` 等仍报 `invalid option`。
- **路径与诊断引用**：
  - 输入路径改用 `csplit::input_operand_path` 做词法组件校验，移除 `Shell::abs_path` 归一化；错误均经 `cut::put_filename`（`quotef`）引用操作数并由 `errno_text` 输出标准文案。
  - 缺失文件、缺失父目录、`missing/`、`missing/.`、`missing/..`、`d/nope`、空名与特殊名报 `No such file or directory`；`f/`、`f/.`、`f//`、`f/..`、`f/nope`、`f/../f` 报 `Not a directory`；目录、`/`、`//`、`.`、`..` 报 `Is a directory`；`d/../f`、`./f` 正常读取。
  - 打开失败统一 `errno_text(SVC_EACCES)`；读取失败改为 `errno_text(SVC_EIO)`（`Input/output error`），不再输出裸 `read error`。
  - 无操作数 stdin 不带名、显式 `-` 输出 `-`、多次 `-` 与 `-` 与文件交错、失败后继续处理后续文件等 GNU 顺序行为保持不变。

### `scripts/shell-exec-selftest.rs`（21205 → 21305 行，MD5 `17600c2b16f51a5190d300d37d8fdf46`）

- 新增 `test_shell_posix_663_cksum_gnu_parity` 93 条 `expect` 断言（含 setup），总计 checks 由 11059 增至 11152：帮助完整 MD5/字节数/首末行/缩写/立即退出与带值拒绝、歧义候选、未知长选项与短选项、版本品牌与立即退出、stdin 与显式 `-` 名称显示、多文件与失败继续、块边界 1023/1024/1025、二进制输入、完整路径/规范化/特殊文件名引用与目录诊断。
- 既有 cksum 用例预期未改动。

## 验证

- GNU 8.32 差分矩阵 105 项：98 项退出码与输出逐字节一致，仅 7 项为 `--version` 类 nsh 品牌串差异（`TOTAL 105 BRAND_ONLY 7 OTHER_DIFFS 0`）；覆盖帮助/版本、全部长选项/前缀/歧义/带值/顺序、短选项、stdin 与 `-`、多文件与失败继续、块边界、二进制输入、路径/目录/特殊名引用与规范化。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on）。
- shell-exec 11152 checks 0 failures；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS；check-memcalls 13/13；check-proccalls 46/46。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version` 保留 nsh 品牌串；帮助固定按 GNU `LC_ALL=C` 输出。
- 路径解析基于 `csplit::input_operand_path` 与 VFS stat 模拟，打开失败按 `EACCES`、读取失败按 `EIO`，不模拟 Linux 全部 errno、权限与符号链接。
- 未新增 `file too long` 的 u64 长度溢出诊断（VFS/宿主机测试无法产生超过 u64 的运行期长度）。
- nsh 单参数 255 字节上限限制超长文件名或参数整体传入。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
