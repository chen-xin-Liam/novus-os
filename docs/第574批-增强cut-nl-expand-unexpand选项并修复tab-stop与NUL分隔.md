# 第 574 批：增强 cut/nl/expand/unexpand 选项并修复 tab-stop 与 NUL 分隔

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`0dbe4fb50c6d2d5e62c060f0878cf28ae9720cb1`（第 573 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 135`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/cut.rs`：785 行，MD5 `f4e4c154dc7990da8f91bcafe5322856`。修复 `-d ''`/`--output-delimiter=''` 的 NUL 语义，补全长选项唯一前缀、歧义诊断、帮助/版本与 GNU 列表诊断文案。
- `apps/src/shell/expand.rs`：584 行，MD5 `61ad599d4a4de1d15afa3a8afac70d19`。重写 `TabStops` 解析：多次 `-t` 全局累加显式停靠点，按 GNU `parse_tab_stops`/`validate_tab_stops` 延迟校验与 `/`/`+` 尾随规则，补齐长选项/帮助/版本。
- `apps/src/shell/unexpand.rs`：438 行，MD5 `e5f65c7d9a3299d91c71038e5e8b55b9`。接入共享 `TabStops` 解析与 `validate`，补齐长选项/帮助/版本及 rc1+Try 诊断。
- `apps/src/shell/nl.rs`：901 行，MD5 `796f5286dfe621d4ab1ba0294c3d7124`。修复 section 分隔符长度规则（`-d ''`/单字节禁用、多字节完整匹配），数值诊断改 GNU 文案，补全长选项唯一前缀/歧义/帮助/版本。
- `scripts/shell-exec-selftest.rs`：11100 行，MD5 `16dd01bbb9ec5b31fb9b53cee7ca3d31`；总数由 6104 增至 **6171 checks（+67）**。

## 功能点与修复

1. **修复 `cut` 空分隔符/空输出分隔符的 NUL 真实 bug**：GNU 把 `-d ''` 和 `--delimiter=` 当作 NUL 分隔符、把 `--output-delimiter=''` 当作单字节 NUL；旧 nsh 对前者报错、对后者输出零长度分隔符导致少一个字节（`printf 'abcdef\n' | cut -b1,3 --output-delimiter=` 应为 4 字节 `a\0c\n`）。现已与 GNU 一致；`cut --c` 歧义诊断列为 `'--characters' '--complement'`；补齐 `--bytes/--characters/--fields/--delimiter/--only-delimited/--output-delimiter/--complement/--zero-terminated/--help/--version` 唯一前缀解析、带值标志拒绝、帮助/版本与 rc1+Try；列表诊断区分 `invalid field range` / `invalid byte or character range`、`invalid field value 'abc'` / `invalid byte/character position 'abc'`、`invalid range with no endpoint`、`invalid decreasing range`、`too many ranges` 与编号起始/数量文案。
2. **修复 `expand`/`unexpand` 多次 `-t` 与 `/`/`+` 解析（真实 bug）**：旧实现每次 `-t` 覆盖前一个列表，`expand -t 1 -t 4` 应等同 `-t 1,4`，之前只按最后一个 4 展开；且 GNU 的 `/`、`+` 只在所属列表最后一个值允许一次、零值与升序检查延迟到所有选项解析完成后；旧实现提前报升序或接受非法尾随（如 `expand -t /4,2`、`expand -t 10,+8,3`、`expand -t 8,16,5 -t /2,16`）。现按 GNU 每列表保留 repeat 标志、提交时检查重复、最终 `validate` 检查零值/严格升序/互斥；`-t /0`、`-t +0` 按 GNU 接受并退回默认宽度 8；补齐长选项唯一前缀/歧义/帮助/版本（含 `unexpand --all/--first-only/--tabs/--help/--version`）。
3. **修复 `nl` section 分隔符与数值诊断**：GNU `check_section` 要求行长度至少 2 且前两字节匹配分隔符前缀；`-d ''`/`-d ':'`（长度 <2）实际禁用 section 分隔，`-d 'abc'` 用完整三字节串重复 3/2/1 次而不是只取前两字节；旧 nsh 空值重置默认 `\:`、单字节补 `:`，导致 `-d ''`、`-d ':'`、`-d abc` 输出错误。现有 `delim[64]/dlen`、`probe[3*MAX_SECTION_DELIM]` 与流式 `limit=1` 路径；数值诊断对齐 GNU（`invalid starting line number: 'abc'` 等，`0` 报 `: Numerical result out of range`），取消宽度 4096 人为上限；补全长选项表、`--h`/`--n` 歧义列表顺序、`--help=1` 拒绝、canonical 缺参名、帮助/版本与 rc1+Try。
4. **自测与差分**：`shell-exec-selftest.rs` 更新 cut/nl/expand/unexpand 旧 rc2+usage 断言为 rc1+`Try`，新增本批 NUL/长前缀/歧义/帮助/版本、`nl` 禁用与三字节 delimiter、数值文案、多次 `-t` 累积、重复 `/`/`+` 尾随与校验优先级、`cut` 列表诊断等断言；总数 6171 checks。补齐 `fuzz_574_cmds.py`（673 组）与 `fuzz_574_probe.py`（650 组）验证：最终 `fuzz_574_cmds.py` 仅剩 **2 组差异**（`cut --h` 帮助正文精简排版与 `cut --v` 自有版本 banner），语义/诊断 0 差异；`fuzz_574_probe.py` 650 组仅 9 组差异，全部为测试误用 `nl -p a f` 时文件不存在文案大小写（GNU `No such file or directory` vs nsh `no such file`），非语义差异。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-574.log`）。
- `shell-exec-selftest.sh`：**6171 checks, 0 failures**（上批 6104，+67；日志 `/home/user/.novus-tools/shell-exec-574.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-574.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-574.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-574.log`、`proc-574.log`）。
- `fuzz_574_cmds.py`：**673 组 2 差异**（均为 `cut` 帮助正文/版本 banner 文本）；`fuzz_574_probe.py`：**650 组 9 差异**（均为 `nl -p` 文件不存在文案大小写）；修复前 cmds 为 185 差异（日志 `/home/user/.novus-tools/fuzz-574-cmds-2.log`、`fuzz-574-probe-3.log`，修复前 `/home/user/.novus-tools/fuzz-574-cmds.log`）。

## 边界与未完成项

- `cut --help` 为 nsh 精简主体（首行与 GNU 一致，正文排版不同），`--version` 使用自有 `(Novus OS nsh) 1.0`，不复制 GNU 版权全文；文件不存在等运行时文案沿用 nsh 小写风格。
- `expand`/`unexpand` tab-stop 上限仍为 64 项、最大 65536；数值诊断/帮助正文为精简版。`nl` 分隔符缓冲上限 64 字节。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
