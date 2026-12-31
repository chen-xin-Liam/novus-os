# 第 559 批：修复 nsh `join` 特殊分隔符、`tr` 重复构造/补集校验与 `base64` 残缺解码

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`e24b3858a462a4c509e2b89ca50c522ff8bf1b76`（第 558 批，已推送）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 120`（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`），**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/join.rs`：1343 行、40997 B，MD5 `451526708f8ca105942b11ec95e8f2b4`。
- `apps/src/shell/tr.rs`：796 行、26379 B，MD5 `8aafa5332db69c5e26f4b9d2ffbb5e82`。
- `apps/src/shell/base64.rs`：532 行、17002 B，MD5 `15b2cc6b2ee6555d0d631b8722976057`。
- `scripts/shell-exec-selftest.rs`：10294 行、667736 B，MD5 `1d2529a2a13539ff6add18b96209f78b`。

## 修复项

1. **`join` 对齐 GNU `-t` 特殊分隔符与诊断**：`-t ''` 在 GNU 中表示按换行切分（整行作为唯一字段，且输出分隔符也用换行），原实现误当成 NUL，导致 `join -t '' -o '1.1 2.1'` 字段间输出 NUL；`-t '\0'` 在 GNU 中是 NUL 分隔符特例，原实现按多字符报错。现在 `-t ''` → `\n`、`-t '\0'` → `0`、其余多字符按 GNU `quote()` 风格转义后报 `join: multi-character tab '...'`，并补上重复 `-t` 不一致时的 `join: incompatible tabs` 检查。同时核实 GNU 本身并不把 `-t '\t'` 解码为制表符（会报 multi-character tab），第 558 批边界说明中“待补反斜杠转义”的判断已按实测更正。`fuzz_join558.py` 350 组 0 差异；新增 `fuzz_join559.py` 220 组 rc 与 stdout 0 差异（nsh 单 Sink 诊断行与输出交叉的顺序差异按过滤诊断行核对）。
2. **`tr` 补齐重复构造与补集校验语义**：允许 SET1 中出现有界重复 `[c*n]`（无界 `[c*]`/`[c*0]` 仍拒绝，但延迟到 SET2 语法解析后报错，以对齐 GNU 的诊断优先级）；重复计数按 GNU 规则解析前导 `0` 为八进制、`0`/`000` 视为无界，非法计数报 `invalid repeat count`；SET2 中超过输入域容量的有界/无界重复（如 `[x*1000]`）不再报 `too many characters in set` 而是按 256/1024 容量截断接受；重写 SET2 无界重复展开：先省略重复元素，解析完整个 SET2 后按 `len(SET1) - 其他元素个数` 计算重复次数并插回原位置，修复 `tr 'abcd' 'a[b*]c'`、`tr -t 'A-Z' 'a[b*0]c'`、`tr -s '[a*2]' 'a[b*0]c'`、`tr -s '' '[a*]'` 等带后缀的展开错误。另修复空 SET2 的 GNU 特例（SET1 为空或 `-t` 时恒等输出，仅非截断且 SET1 更长时要求非空）、补集大小写类对齐检查无条件执行（补集首元素为大小写类时按 GNU 特例放行）、string2 末尾为字符类且需扩展时报错、补集字符类要求 SET2 同长且全同字符的校验。`fuzz_tr558.py` 600 组 0 差异；新增 `fuzz_tr559.py` 900 组功能（rc/输出）0 差异，余 64 组均为缺操作数诊断文案差异（GNU 输出 `missing operand after 'X'` 与 `Two strings must be given ...`，nsh 仍为通用 `missing operand`）。
3. **`base64` 修复残缺/错误填充解码丢字节**：GNU `base64 -d` 在遇到 EOF 残余四元组、错误填充或非法字符前会先输出前导六位组已确定的完整字节再报 `base64: invalid input`；原实现只在凑满 4 个六位组时输出，导致 `aGVsbG8` 只输出 `hel`、`aG` 完全不输出、`aG=a` 丢掉已可解的 `h`。新增 `flush_partial()`，在 EOF 残余 `n=2/3`、非法字符中断、`c<0 && d>=0` 的错误填充分支先冲刷可用字节；同步修正两条旧 `b64.decode_short`/`b64.decode_badpad` 自测期望（现与 GNU 一致输出 `a` 后报错）。`fuzz_base64_559.py` 147 组与 GNU 8.32 对照（rc、stdout+stderr 合并顺序）0 差异。

## 验证

- 新增 `test_shell_posix_559` 共 42 条用例（`join` 特殊分隔符与诊断、`tr` 重复构造/补集校验/空 SET2、`base64` 残缺解码）；修正 `b64.decode_short`、`b64.decode_badpad` 期望为 GNU 行为。
- `shell-exec`：`[SHELL-EXEC-TEST] 5476 checks, 0 failures`（上批 5434，+42；日志 `/home/user/.novus-tools/shell-exec-559.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-559.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-559.log`，仅既有 5 条 `parse.rs` warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-559.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- 差分回归：`fuzz_join558.py` 350/0、`fuzz_join559.py` 220/0（功能）、`fuzz_tr558.py` 600/0、`fuzz_tr559.py` 900/0（功能，仅 64 组缺操作数文案差异）、`fuzz_base64_559.py` 147/0；`fuzz_seq558.py` 等未改工具不重复列。

## 边界与未完成项

- `tr` 的缺操作数诊断仍为 nsh 通用文案（GNU 带 `after 'SET1'` 与用途说明），未改以避免牵动既有 4 条自测与选项错误统一风格；不影响成功执行的输出与退出码。
- `join` 默认惰性乱序警告与输出共用去 stdout 时，诊断行与在途未配对行的相对顺序与 GNU 的“stdout/stderr 双流”不同（GNU 退出时 stdout 缓冲与 stderr 分开），本轮按过滤诊断行后核对功能输出 0 差异，未改 Sink 合流模型。
- 仍保留之前未做项：8 MiB 系统卷 staging 余量、浏览器其它 scheme/URL 缺口、kernel/fs 显式 TODO 降级路径、非理想设备宿主机用例、UI 交互截图缺陷、长会话反复开关窗口键盘失效定位。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。
