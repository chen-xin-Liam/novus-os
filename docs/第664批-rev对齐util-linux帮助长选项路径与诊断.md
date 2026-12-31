# 第 664 批：rev 对齐 util-linux 2.37.2 帮助、长选项、路径解析与诊断

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 663 批提交 `aea4fd10ead61f8531358a89a83b10445b5261af`。

## 本批方向

`rev` 的逐行反转、CR 保留、跨文件未换行边界与 `-` 作字面文件名的主流程已与 util-linux 2.37.2 一致，但入口层仍有差异：长选项不支持 `--=`/`--=x` 歧义候选，且 util-linux 的歧义列表顺序是 `'--version' '--help'`（与 coreutils 相反）；`--help=`/`--he=1` 等带值诊断需按规范名输出；文件打开仍走 `Shell::abs_path` 归一化，`f/`、`f/.`、`f//`、`f/..`、`f/nope` 会被归一化后误当普通文件读取，而不是报 `cannot open ...: Not a directory`；空名、缺失父目录等诊断路径未走统一词法校验与 `errno_text`。同时 util-linux 的错误输出对文件名不做 shell 引用（原样输出），需与此保持一致。本批按本机 util-linux 2.37.2 逐项对齐。

## 修改内容

### `apps/src/shell/rev.rs`（256 → 268 行，MD5 `cd99f6d92bdc375eab8ca6ada58b91c9`）

- **帮助与版本**：
  - 保持 `REV_HELP` 原样内容，`rev --help` 168 字节、MD5 `a4b814e4198063c94d68f5b71dc8601c`，与本机 util-linux 2.37.2 逐字节一致。
  - `--version`/`-V` 保留 nsh 品牌串 `rev (Novus OS nsh) 1.0`。
- **长选项与短选项**：
  - 按 util-linux `getopt_long` 语义实现 `help`、`version` 唯一前缀匹配；`--=`/`--=x` 输出歧义候选 `'--version' '--help'` 并保留原始参数体；`--help=1`/`--help=`/`--he=1`/`--version=1`/`--version=`/`--ve=1` 报 `option '--规范名' doesn't allow an argument`；未知长选项保留完整原参数（`--bogus=1`、`---help`、`----help`、`--helpx`、`--zero`、`--sysv`）。
  - `--help`/`--version` 解析时立即输出退出：`-hx`、`-hV`、`-h=1` 直接显示帮助，`-Vh`、`-Vx`、`-V=1` 直接显示版本，`--help --bogus`/`f --help` 先出帮助，`--bogus --help`/`f --bogus` 报未知，操作数之后仍按 getopt 规则处理选项直到 `--`。
- **路径与诊断**：
  - 新增 `cannot_open()` 统一输出 `rev: cannot open NAME: 原因`；输入路径改用 `csplit::input_operand_path` 做词法组件校验，移除 `Shell::abs_path` 归一化与手工 stat 预检中的缺失分支。
  - 缺失文件、缺失父目录、`missing/`、`missing/.`、`missing/..`、`d/nope` 与空名报 `No such file or directory`；`f/`、`f/.`、`f//`、`f/..`、`f/nope`、`f/../f` 报 `Not a directory`；`d/../f`、`./f` 正常。
  - 保留 util-linux 对文件名的原样输出（不加引号，空格/单引号/反斜杠/`#`/`:`/`~`/空名均原样），目录仍输出 `rev: 目录名: 0: Is a directory`，打开失败按 `errno_text(SVC_EACCES)`。
  - 保持 `-` 为字面文件名而非 stdin、无操作数读 stdin、多文件连续流与未换行尾行逐文件结算、CRLF 保留等行为。

### `scripts/shell-exec-selftest.rs`（21305 → 21409 行，MD5 `b7aec6e8f9150d4f7c88170827df5e1e`）

- 新增 `test_shell_posix_664_rev_util_linux_parity` 97 条 `expect` 断言（含 setup），总计 checks 由 11152 增至 11249：帮助 MD5/字节数/首末行/前缀/立即退出与参数拒绝、歧义候选顺序、未知与短选项簇、版本品牌与立即退出、stdin 无换行/空行/CRLF、字面 `-`、多文件与未换行边界、失败后继续、选项置于操作数之后、完整路径/规范化/原始文件名诊断与目录 `0: Is a directory`。
- 既有 rev 用例预期未改动。

## 验证

- util-linux 2.37.2 差分矩阵 119 项：107 项退出码与输出逐字节一致，仅 12 项为版本类 nsh 品牌串差异（`TOTAL 119 BRAND_ONLY 12 OTHER_DIFFS 0`）；矩阵 GNU 侧使用 `stdbuf -o0 bash -c` 消除 stdio 管道全缓冲与 nsh 单一 Sink 的错误/标准输出交错顺序差异。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on）。
- shell-exec 11249 checks 0 failures；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS；check-memcalls 13/13；check-proccalls 46/46。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version`/`-V` 保留 nsh 品牌串；帮助固定按 util-linux 2.37.2 输出。
- 路径解析基于 `csplit::input_operand_path` 与 VFS stat 模拟，打开失败按 `EACCES`，不模拟 Linux 全部 errno、权限与符号链接；读取失败分支无法在 VFS 中注入 EIO，未改动原有 `read error` 文案。
- 单行仍受 64 KiB 静态缓冲限制，超出报 `rev: input line too long (limit 65536 bytes)`（本轮未改）。
- nsh 单参数 255 字节上限限制超长文件名或参数整体传入。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
