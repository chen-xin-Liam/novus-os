# 第 567 批：补齐 SHA-2 摘要命令、basename/dirname 与哈希选项诊断

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`2c954953e1ae16bae78286cddc7aeef0c1b5dd4a`（第 566 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 128`，**上游 main 无新提交**，无需合并。

## 修改文件

- `lib/novuslib-rs/src/crypto/sha256.rs`：217 行，MD5 `fb09046f46b8478a1411425366d0a239`。新增 SHA-224 初始状态 `H224`、`Sha256::with_initial` 与 `Sha224`/`sha224()`。
- `lib/novuslib-rs/src/crypto/sha512.rs`：231 行，MD5 `6738917daf15cabeae77239a6e14e43c`。新增 SHA-384 初始状态 `H384`、`Sha512::with_initial` 与 `Sha384`/`sha384()`。
- `apps/src/shell/sha224sum.rs`：新建 842 行，MD5 `eaa8f4ad83f68a73e286387bad4bb5a7`。完整 `sha224sum` 实现（28 字节摘要、56 位十六进制、BSD 标签 `SHA224 (name) = hash`）。
- `apps/src/shell/sha384sum.rs`：新建 842 行，MD5 `0c515bf5c04ea96be6f47490b1e00b6e`。完整 `sha384sum` 实现（48 字节摘要、96 位十六进制、BSD 标签 `SHA384 (name) = hash`）。
- `apps/src/shell/pathops.rs`：新建 378 行，MD5 `b769e2a4e2aad8d230e590ef7e543bb4`。实现 `basename` 与 `dirname`。
- `apps/src/shell/md5sum.rs`（978 行，MD5 `9a32ba78e39b5f4d574b92776be9d42c`）、`sha256sum.rs`（842 行，MD5 `a4b010c096a3f1c74c75059446c68af6`）、`sha512sum.rs`（842 行，MD5 `e9e4d2dd50a419b35d043e0305a5cb94`）：选项错误诊断改为 GNU 风格 `Try '<cmd> --help' for more information.` 并返回 rc1。
- `apps/src/shell/mod.rs`：1846 行，MD5 `e2218d6355467413463f40a281c0e9ef`；`apps/src/shell/cmds.rs`：9196 行，MD5 `1dc8d7db8a8ef4b41b5c8968aabf996c`（注册 4 个新命令）。
- `scripts/shell-exec-selftest.rs`：10632 行，MD5 `c9e322e023d096280f6b91326be6d70d`（自测从 5658 增至 5734 checks）。

## 功能点与修复

1. **`sha224sum` 与 `sha384sum`**：在共享加密库里按 FIPS 180-4 增加 SHA-224/SHA-384 变体（复用 SHA-256/SHA-512 压缩函数，分别使用对应初始向量并截断到 28/48 字节），实现文件/stdin 摘要、`-b/-t/--tag/-z` 输出、转义文件名、多文件、`-c/--check`、`--quiet/--status/--strict/--warn/--ignore-missing`、多清单与 GNU 退出码语义。
2. **`basename`**：支持 `NAME [SUFFIX]`、`-a/--multiple`、`-s/--suffix`（含紧贴参数 `-s.txt` 与空后缀）、`-z/--zero`、`--`、唯一长选项前缀、`--help/--version`；严格按 GNU 规则处理尾部斜杠、全斜杠得到 `/`、后缀等于整体时不剥离；选项解析在首个操作数处停止（如 `basename a -s .txt` 报 extra operand，和 GNU 一致）。
3. **`dirname`**：支持多操作数、`-z/--zero`、`--`、唯一长选项前缀、`--help/--version`；正确返回 `/`、`.`、父目录并折叠多余斜杠（含 `a//b///c/`、`a/b/..`、空串、`-` 等边界）。
4. **统一哈希命令选项诊断**：`md5sum`、`sha256sum`、`sha512sum` 及新增的 `sha224sum`、`sha384sum` 对未知短/长选项、禁止参数的长选项改为输出 `Try '<cmd> --help' for more information.` 并返回 rc1（同时保留既有 `--help` 文本中的 usage 行）；解决第 566 批 fuzz 中 3 组诊断差异。
5. **自测扩展**：新增 SHA-224/SHA-384 摘要、BSD/tag/zero、stdin/大文件、校验与错误诊断用例及 basename/dirname 边界/选项/错误用例；更新原 md5/sha256/sha512 选项错误断言（rc2→rc1 + Try 提示）。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5734 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-exec-567.log`，上批 5658，+76）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-567.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-567.log`，仅既有 5 条 warning）。
- 宿主全套：`check-host` 返回 0，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-567.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- GNU coreutils 8.32 差分（`LC_ALL=C`）：
  - `fuzz_sha2family567.py`：**192 组 0 差异**（sha224sum/sha384sum 摘要输出、BSD/tag/zero、stdin、校验、选项错误；日志 `/home/user/.novus-tools/fuzz-sha2family567.log`）。
  - `fuzz_pathops567.py`：**864 组 0 差异**（长度 1–5 的全量 `{a,b,/}` 路径组合、后缀组合、多操作数、-z、错误诊断；日志 `/home/user/.novus-tools/fuzz-pathops567.log`）。
  - 重跑 `fuzz_sha512sum566.py`：162 组中 4 组差异（原 7 组，选项诊断 3 组已消除）；剩余 4 组仍是 `-c` 同时出现 OK 行与格式错误/多清单时 stdout 与 stderr 的交错顺序（nsh stdout/stderr 共用一个 Sink，GNU 分别缓冲），无摘要/校验语义差异（日志 `/home/user/.novus-tools/fuzz-sha512sum566.log`）。

## 边界与未完成项

- 所有 hash 命令在 nsh 中 stdout/stderr 共享单一 Sink，`-c` 混合成功行和格式错误行时的输出交错顺序仍与 GNU 的双流缓冲不同；`--help/--version` 文本为本项目自有版本，未逐字复制 GNU。
- `basename`/`dirname` 不支持 GNU 全部长选项歧义诊断文案（仅唯一前缀/未知/缺参/多余参数），不含 locale 引号；`dirname --help` 文本为简明版。
- 本批无 UI 改动，未做 QEMU 截图；当前为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
