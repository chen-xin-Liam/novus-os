# 第 573 批：增强 paste/seq/tr/join 选项解析并修复 seq -w 前导零宽度

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`5209d4d55724a0f5053fceb22450731b5f830f26`（第 572 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 134`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/paste.rs`：695 行，MD5 `989f0f0ef545041c835e88a0e598970a`。补齐长选项唯一前缀、帮助/版本与统一 rc1+Try 诊断。
- `apps/src/shell/seq.rs`：867 行，MD5 `b392758bc222cb68a7cefadc5e7402c7`。补齐长选项前缀/帮助/版本与诊断顺序；新增按 GNU `scan_arg` 规则计算操作数打印宽度，修复 `-w` 丢失输入前导零与指数宽度的真实 bug。
- `apps/src/shell/tr.rs`：880 行，MD5 `8a8fc7510299ed6ba363f98157a94d9a`。补齐长选项前缀/帮助/版本与 `-C`；删除错误的 `-d`+`-t` 互斥检查，修正缺失/额外操作数文案。
- `apps/src/shell/join.rs`：1433 行，MD5 `502767fc0312b798c591394e3092a032`。补齐长选项唯一前缀、歧义诊断、帮助/版本，新增提前退出路径。
- `scripts/shell-exec-selftest.rs`：11032 行，MD5 `d211b96a6a5c302dced54b3710400e01`；总数由 6058 增至 6104 checks（+46）。

## 功能点与修复

1. **`paste` 长选项与诊断对齐 GNU**：新增 `LONG_OPTS = [delimiters, serial, zero-terminated, help, version]` 及唯一前缀解析（如 `--ser`、`--del`），支持 `--help/--version` 立即返回 0；`--serial=x`、`--help=1`、标志带值、缺参、非法短/长选项统一 rc1 与 `Try 'paste --help' for more information.`。保留分隔符尾部反斜杠错误和 256 项分隔符上限。
2. **`seq` 选项解析对齐 GNU**：新增长选项表（`equal-width/separator/format/help/version`）与唯一前缀解析（`--equ`、`--sep`、`--fmt`、`--h` 等）；`--help/--version` 可用；非法选项、缺参、缺操作数、额外操作数、非法浮点参数、`--` 空选项名均使用 GNU 风格文案与 rc1+Try；三个操作数场景下先校验步长为零、再解析末值，命中 GNU 的报错优先级（`seq 1 0 bad` 报 `invalid Zero increment value: '0'`）。
3. **修复 `seq -w` 前导零/输入宽度丢失（真实 bug，差分发现）**：旧实现只按格式化后的数值长度取等宽宽度，`seq -w 0001`、`seq -w --sep=, 0001 0.5 2`、`seq -w 0 1.5 0001`、`seq -w 0001 10 2`、`seq -w 0001e1` 等丢前导零（GNU 输出 `0001` / `0001.0,0001.5,0002.0` / `0000.0` / `00001`，旧实现输出 `1` / `1.0,1.5,2.0` / `0.0` / `10`）。现为 `Dec` 增加 `width`，按 GNU `scan_arg` 保留忽略前导空白与 `+` 后的原始长度，并做小数点和正/负指数的宽度、精度修正；`get_default_format` 等价规则按 `prec=max(first.precision,step.precision)` 扩展首末宽度并处理有无小数点的 +/-1 修正。7 个失败用例全部转为与 GNU 一致，随机 250 组前缀零/小数/指数 `-w` 差分 0 差异。
4. **`tr` 行为与选项修正**：新增长选项表（`complement/delete/squeeze-repeats/truncate-set1/help/version`）及唯一前缀解析，支持 `--option=value` 拒绝并报 canonical 名；新增 `-C` 等同 `-c`；删除错误的 `delete && truncate` 互斥报错（GNU `tr -dt a` 正常删除 a、`tr -dst a bc` 正常挤压）；按 GNU 修正操作数诊断：无操作数 missing+Try，同时删除与挤压缺参报两串提示，翻译缺参报两串提示，仅删除给多操作数报 extra+Only one string，给第三个操作数报 extra+Try；非法选项改 rc1+Try。
5. **`join` 长选项与歧义诊断**：新增 `JOIN_LONG_OPTS = [ignore-case, header, check-order, nocheck-order, zero-terminated, help, version]`；支持唯一前缀（`--i`、`--hea`、`--check`、`--nocheck`、`--z`、`--hel`、`--v`）；对歧义前缀输出 GNU 文案（如 `join: option '--h' is ambiguous; possibilities: '--header' '--help'`，带 `=` 时原样保留参数 `--he=1`）并 rc1+Try；`--help/--version` 通过 `Plan.early_exit` 立即返回 0；长选项带 `=` 报 `doesn't allow an argument`+Try。
6. **自测与差分**：`shell-exec-selftest.rs` 更新旧 rc2/usage 断言，新增 paste/seq/tr/join 长选项前缀、帮助/版本、歧义、参数拒绝、`tr -dt/-dst` 行为，以及 `seq -w` 前导零/指数宽度/零步长优先级断言；总数 6104 checks。新增/复测差分：`fuzz_573_probe.py` 360 组 0 差异（paste/expand/unexpand/cut/seq）；`fuzz_seq_w573.py` 250 组 0 差异（`seq -w` 随机前缀零/小数/指数）；`fuzz_573_cmds.py` 409 组中 404 组一致，剩余 5 组仅 `--version` 完整 GNU banner 与 nsh 自有版本文本差异；`fuzz_573_more.py` 410 组中 404 组一致，剩余 6 组为测试误用 `nl -p a f` 后文件不存在文案大小写差异（GNU `No such file or directory` vs nsh `no such file`），非语义差异。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-573.log`）。
- `shell-exec-selftest.sh`：**6104 checks, 0 failures**（上批 6058，+46；日志 `/home/user/.novus-tools/shell-exec-573.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-573.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-573.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-573.log`、`proc-573.log`）。
- `fuzz_573_probe.py`：**360 组 0 差异**；`fuzz_seq_w573.py`：**250 组 0 差异**；`fuzz_573_cmds.py`：409 组 5 差异均为版本 banner 文本；`fuzz_573_more.py`：410 组 6 差异均为误用 `nl -p` 的文件不存在文案差异（日志 `/home/user/.novus-tools/fuzz-573-probe.log`、`fuzz-seq-w573.log`、`fuzz-573-cmds.log`、`fuzz-573-more.log`）。

## 边界与未完成项

- `paste` 分隔符表仍为 256 项上限；各命令 `--help` 为 nsh 的精简主体，`--version` 使用自有 `(Novus OS nsh) 1.0`，不复制 GNU 版权全文；文件不存在等运行时文案沿用 nsh 小写风格。
- `seq` 数值解析仍仅支持十进制与十进制指数，不支持十六进制浮点；等宽宽度算法已覆盖十进制/指数场景。`tr` 仍为字节级集合实现，未扩到多字节字符类。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
