# 第 673 批：shred 对齐 GNU coreutils 8.32 与 sha3sum 摘要内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **15 个独立缺陷**（`shred` 12 项、`tr` 3 项），并按手册新增 **`sha3sum` SHA-3（FIPS 202）摘要内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- `shred` 仍位于 `apps/src/shell/shred.rs`，本轮以本机 GNU coreutils 8.32（`LC_ALL=C`）为参照逐项对齐长选项表、参数匹配、数值解析、随机源诊断与引用规则。
- `tr` 顺带修复 3 项 GNU 8.32 边界差异。
- 按开发手册新增 `apps/src/shell/sha3sum.rs`（1041 行，无堆静态实现），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("sha3sum", cmd_sha3sum)`，`apps/src/shell/mod.rs` 加 `mod sha3sum;`，`apps/src/shell/help.rs` 增加 `sha3sum` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 15 个真实缺陷

### shred（GNU coreutils 8.32 对齐，12 项）

1. **长选项唯一前缀缩写缺失**：支持 `--he`/`--hel`/`--h`、`--vers`/`--ve`、`--f`/`--fo`/`--forc`、`--ex`/`--e`、`--z`、`--re`/`--rem`/`--remo`、`--rand`、`--i`/`--it`、`--s`/`--si` 等唯一前缀，且精确匹配优先。
2. **长选项歧义诊断缺失**：`--v`/`--ver` 报 `option '--v' is ambiguous; possibilities: '--verbose' '--version'`；`--r` 报 `'--random-source' '--remove'`；`--=`/`--=x` 按 GNU 表顺序列出全部 10 项候选，并保留完整原参数体含 `=值`。
3. **无参长选项未拒绝 `=值`**：`--help=1`、`--version=1`、`--force=1`、`--exact=1`、`--zero=1`、`--verbose=1` 按规范名报 `shred: option '--<canon>' doesn't allow an argument` 并附 Try 页脚。
4. **缺参长选项诊断**：`--iterations`/`--size`/`--random-source` 经前缀解析后缺参统一报规范名 `requires an argument` 并附 Try；`--help --bogus` 帮助 rc0，`--bogus --help` 先报未知，`--version --bogus` 版本 rc0，未知长选项保留完整原 token。
5. **`--remove` 参数不支持唯一前缀**：按 GNU `argmatch` 接受 `--remove=u`/`un`/`wipes`/`wipesyn` 及精确值 `unlink`/`wipe`/`wipesync`，并实现精确匹配优先（`wipe` 不再被 `wipesync` 前缀干扰）。
6. **`--remove` 歧义与空串诊断错误**：`w`/`wi`/`wip` 等多候选和 `--remove=` 空串报 `shred: ambiguous argument '<val>' for '--remove'`，零匹配报 `invalid argument`，均打印候选列表与 Try。
7. **`parse_num` 拒绝前导空白与 `+`**：`--iterations=+2`、`--iterations= 2`、`-n +2` 接受；尾随空白、负号与非数字仍拒绝。
8. **`parse_num` 上限与溢出诊断缺失**：最大接受 `4611686018427387903`（2^62-1），`4611686018427387904` 起输出 `shred: invalid number of passes: '<arg>': Value too large for defined data type`，不再接受至 u64 满。
9. **`parse_size` 拒绝前导空白与 `+`**：`--size=+1K`、`--size= 1K`、`-s +1K` 接受。
10. **`parse_size` 上限与乘法溢出诊断缺失**：最大接受 `9223372036854775807`（i64::MAX），`9223372036854775808` 起及后缀乘法溢出输出 `shred: invalid file size: '<arg>': Value too large for defined data type`。
11. **`--random-source=` 空路径未报 ENOENT**：空路径在读取输入前报 `shred: '': No such file or directory` rc1，不再被当作 cwd 目录继续执行。
12. **随机源路径引用分层错误**：初始缺失/打开失败改用 `cut::put_filename`（GNU `quotef`）——`a b` → `'a b'`、`a'b` → `"a'b"`、空 → `''`、普通 `src` 保持裸名兼容既有用例；随机源读/目录错误改用 `cut::quote_to`（GNU `quote`）C 风格转义引用，`d` 保留 `'d'`，`d b` 输出 `'d b': read error: Is a directory`；长选项解析重构为 `LONG_OPTS` 表驱动。

### tr（GNU 8.32 边界，3 项）

13. **`--=`/`--=x` 歧义诊断缺失**：由 `unrecognized option` 改为 `tr: option '--=x' is ambiguous; possibilities: '--complement' '--delete' '--squeeze-repeats' '--truncate-set1' '--help' '--version'` 并附 Try。
14. **空 SET1 搭配大小写字符类误判对齐**：`tr '' '[:lower:]'`、`tr -t '' '[:upper:]'` 原在 `case_classes_aligned` 循环 0 次返回 true 而成功；现遍历 SET2 并检查越界，报 `tr: misaligned [:upper:] and/or [:lower:] construct` rc1。
15. **`tr -d` 多操作数诊断顺序错误**：`-d a b` 报 `extra operand 'b'` 加 `Only one string may be given when deleting without squeezing repeats.`；`-d a b c`/`-d a b c d` 报 `extra operand 'b'` 仅附 Try 页脚，与 GNU 8.32 一致。

## 按开发手册新增功能：`sha3sum` SHA-3 摘要内建

`apps/src/shell/sha3sum.rs` 为无堆静态实现（状态 25×u64、144 字节块缓冲、64 字节摘要缓冲、校验列表行缓冲 2048 字节），按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `sha3sum [OPTION]... [FILE]...`；无 FILE 或 FILE 为 `-` 时读 stdin；流式按 `fs::IO_MAX` 分块吸收，支持任意长度文件。
- 算法：`-a/--algorithm=NAME`（或紧贴 `-a512`、`--algorithm=sha3-384`）选择 SHA3-224/SHA3-256/SHA3-384/SHA3-512，默认 SHA3-256；实现 Keccak-f[1600] 24 轮 θ/ρ/π/χ/ι 与 FIPS 202 `0x06`/`0x80` 填充，rate 分别为 144/136/104/72 字节。
- 输出：默认 GNU 经典 `hex␠␠name`（`-b` 为 `hex␠*name`）；`--tag` 输出 `SHA3-<bits> (name) = hex`；`-z/--zero` 用 NUL 结尾且禁用文件名转义；含 `\` 或换行的名字按 GNU 规则加前导 `\` 并转义 `\\`/`\n`。
- 校验：`-c/--check` 从 FILE 或 stdin 读取列表，支持经典行（`hex␠␠name`/`hex␠*name`，带 `\` 前缀转义解码）与 BSD tag 行；输出 `name: OK`/`name: FAILED`，汇总 `WARNING: N computed checksum(s) did NOT match`；支持 `--quiet`、`--status`、`--strict`、`-w/--warn`、`--ignore-missing`，并诊断缺失/目录/空列表/畸形行。
- 选项：长选项支持唯一前缀、精确优先、歧义候选列表、无参 `=值` 拒绝、缺参规范名诊断与 Try 页脚；`--help`、`--version` 命中立即退出 rc0；`--` 结束选项；短选项可组合，错误算法输出 `Valid arguments are: 'sha3-224' 'sha3-256' 'sha3-384' 'sha3-512'`。
- 诊断：缺失/目录/权限错误按 `sha3sum: <quotef name>: <strerror>`，返回码与 GNU 摘要工具习惯一致（全部成功 0，否则 1）。

明确边界：未提供 GNU coreutils 9.x `cksum --algorithm` 风格整合或 `--untagged` 等扩展选项；校验列表单行超过 2048 字节不支持；不实现并发校验。

## 测试与差分

- `scripts/shell-exec-selftest.rs`（23487 → **23553 行**）在 `npatch.unified_basic` 前新增 31 条断言：`shred` 15 条（前缀/歧义/无参拒绝/remove 缩写与歧义/数值前后空白与 `+`/数值与大小溢出/空随机源/路径 quotef 引用/读错误 quote 引用）、`tr` 4 条（空候选歧义、空 SET1 大小写类、`-d` 2/3 操作数）、`sha3sum` 12 条（默认、-a 512/-a 224/-a384、空 stdin、--tag、-c OK、tag 校验 OK、FAILED、--quiet、-z 字节数、help 首行、非法算法）。checks 13090 → **13121**，0 failures。
- GNU coreutils 8.32 差分：
  - `shred` 101 项选项/诊断矩阵仅余 2 项 `--version` 品牌串差异（`--version`/`--vers` 输出 `shred (Novus OS nsh) 1.0`），其余全部逐字节一致。
  - `tr` 边界 `--=`/`--=x`、`'' '[:lower:]'`、`-t '' '[:upper:]'`、`-d a b`、`-d a b c`、`-d a b c d` 与 GNU 8.32 rc 与输出逐字节一致。
- SHA-3 正确性：与 Python `hashlib` SHA3-224/256/384/512 对拍 `abc`、空串、1000 字节长输入（跨 rate 边界），全部摘要一致；`--tag`/`-c`/tag 校验/FAILED/quiet/zero 行为经探针与自测验证。
- `tr --help` 与 GNU argv0=tr 归一化后逐字节一致（2565 字节）。

## 工程验证

- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：13090 → 13121 checks，0 failures（新增 31 条断言）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/shred.rs` | 1097 | `39527039259e55244f6a2a2940e068f1` |
| `apps/src/shell/tr.rs` | 1122 | `01c613984902bc38b974e324d8fc307d` |
| `apps/src/shell/sha3sum.rs`（新增） | 1041 | `4b745a3c4327a21eaa9d7059cffd55b1` |
| `apps/src/shell/cmds.rs` | 14624 | `eae9322c0932660994997b1d7222bab3` |
| `apps/src/shell/help.rs` | 77 | `44c63fd07291bb24eb72ca5252ae1d3e` |
| `apps/src/shell/mod.rs` | 2016 | `48c07729b0b0508d030f82a4fb2ebbac` |
| `scripts/shell-exec-selftest.rs` | 23553 | `1efb1e748eceb0ee6357ffee973d5830` |
| `ROADMAP.md` | 433 | `805b405f19e82ef3e07588f11452ee41` |
| `docs/系统能力完成度总表.md` | 1143 | `1fa5c7f33c14eec155b0eeb6efb7de76`（第 673 批行 hash `8956F9B40A512FE0DD3467A5036C7DBD`） |
