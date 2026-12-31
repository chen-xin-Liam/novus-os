# 第 558 批：修复 nsh `seq -f`、`unexpand` 状态机、`join` 排序校验与字段解析、`tr` 校验与 `sort` 键提取

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`5c4a3116305aa14ec4a6b7e2a44e940b90983634`（第 557 批，已推送）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 119`（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`），**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/seq.rs`：722 行、20873 B，MD5 `2bbc6a87f881065ad5acc433b6dc0dbf`。
- `apps/src/shell/cmds.rs`：8486 行、291904 B，MD5 `3011bda5ae3211135daca2f05d0f5c86`。
- `apps/src/shell/unexpand.rs`：399 行、13245 B，MD5 `3d9e70a3ea805c6e7abdd13fc229b1e1`。
- `apps/src/shell/expand.rs`：503 行、15314 B，MD5 `b64a78896e6ba1029211a1b48699138b`。
- `apps/src/shell/join.rs`：1301 行、39285 B，MD5 `8e17af815cb5345d7f945ec9967d6647`。
- `apps/src/shell/tr.rs`：674 行、21106 B，MD5 `a083ef840828170530a440d53ab492b9`。
- `apps/src/shell/sort.rs`：2446 行、70405 B，MD5 `c3b85e38da447c19cec9b2b208c129f7`。
- `scripts/shell-exec-selftest.rs`：10235 行、661679 B，MD5 `a9f9db0d05a1639f8628e4b9b1bc6464`。

## 修复项

1. **`seq` 实现 `-f/--format` 与 GNU long-double `%a/%A`**：新增 `SeqFmt`、`parse_seq_fmt`、`emit_seq_literals`、`SeqCap`、`seq_render`、`seq_emit_captured`、`dec_trim_eq`，支持 `-f`、`--format`、唯一前缀与 `=` 参数；格式必须且只能含一个转换、仅接受 `eEfFgGaA`；支持字面文本与 `%%`；复用 `cmds.rs` 的 printf 浮点格式化（新增 `seq_emit_float`），并在 `pf_hexfloat` 增加 `long_double` 参数，使 `seq` 的 `%a/%A` 输出符合 x86 glibc long double 风格（`1` → `0x8p-3`）；补上 GNU extra-number rounding（如 `seq -f '%.0f' 0.25 3` 输出 `0..3`）。`fuzz_seqfmt558.py` 721 组 0 差异；原有 `fuzz_seq558.py` 500 组仍 0 差异。
2. **`unexpand` 移植 GNU 待定空白状态机**：删除原来的 `run_start/run_end` 贪心模型，按 GNU `unexpand.c` 实现 `convert`/`column`/`one_blank_before_tab_stop`/`first_blank_len`/`prev_blank`/`pending` 与 `pending_first_tab`，支持单空格不强制转 tab、空白串跨 tab stop 变 tab、`\b` 回退列、有限 stop 列表到末尾后原样输出、`+N`/`/N` 续接，以及 EOF 前刷新待定空白；`expand.rs` 新增 `TabStops::next_with_last()` 供判断 `last_tab`。`fuzz_exp557b.py` 700 组 `expand`/`unexpand` 差分由 23 处降为 0。
3. **`join` 对齐 GNU 排序校验与字段解析**：`each_field` 改为镜像 `xfields()`（空行/纯空白行 0 个字段、默认模式行尾空白产生一个尾空字段、`-t` 末尾分隔符产生尾空字段、`-t '\n'` 特例）；`is_blank` 在 `-z` 下将 `\n` 视为空白；重写 `cmd_join` 为惰性流式顺序校验：新增 `OrderState` 与 `read_next`，默认模式仅在 `seen_unpairable` 后检查，`--check-order` 立即报错退出，每文件只警告一次，`--header` 打印后重置 `prevline`，EOF 尾部按 GNU 条件检查；修复 `-a`/`-v`/`-e`/`--header` 等输出与 GNU 的空字段处理。`fuzz_join558.py` 350 组由 46 组不一致（43 rc + 3 out）降为 0。
4. **`tr` 补齐 string2 校验与大小写类转换语义**：`Set` 增加 `tags`、`has_equiv`、`has_char_class`、`has_restricted_class`、`n_indefinite`；翻译时拒绝 `[=c=]`、除 `upper`/`lower` 外的字符类、未对齐的 `[:upper:]`/`[:lower:]` 构造（新增 `case_classes_aligned`）；非翻译时拒绝 `[c*]` 无界重复，并拒绝多个 `[c*]`；转换表构建按 GNU 特例处理对齐的 `lower→upper`/`upper→lower` 构造（整个域转换并覆盖此前字面映射，如 `tr 'a[:lower:]' 'x[:upper:]'` 将 `a` 映射为 `A`），同大小写类按构造跳过。`fuzz_tr558.py` 600 组由 34 处降为 0。
5. **`sort` 修复字符偏移键提取与 `-u -c` 检查**：用 GNU `begfield()`/`limfield()` 的精确实现替换原 `key_range` 中“字符偏移截断到字段末尾”的做法：`-k F.C` 的起始/结束偏移可跨分隔符到下一字段/行尾（`-V -k 1,1.2 -t ':'`、`-k 1.2 -t '.'` 与 GNU 一致）；`run_check` 在 `-u` 下不再做整行 last-resort 比较，等键直接视为 disorder（`sort -u -k 2,1r -t ':' -c` 报 `sort: <file>:2: disorder: aca`）。`fuzz_sort558.py` 500 组仅余 4 组 `-R` 随机顺序不可比（真实差异由 2 处降为 0）；`fuzz_versort558.py` 600 组由 2 处降为 0。

## 验证

- 新增 `test_shell_posix_558` 共 32 条用例（覆盖上述五项修复的典型与边界行为，期望均由宿主 GNU coreutils 9.x 在 `LC_ALL=C` 下对照生成）。
- `shell-exec`：`[SHELL-EXEC-TEST] 5434 checks, 0 failures`（上批 5402，+32；日志 `/home/user/.novus-tools/shell-exec-558.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-558.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-558.log`，仅既有 5 条 `parse.rs` warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-558.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- `sort -R` 使用固定随机种子，4 组差异为随机排序本身不可与 GNU 输出直接比较，不是可复现排序错误。
- `join -t '\t'` 这类反斜杠转义分隔符 nsh 未按 GNU 解码（本轮测试改用等价冒号分隔用例），以及 `sort` 的更多本地化/复杂 `-k` 组合、`tr` 的 `[c*0]` 边界与补集字符类组合校验，可留待后续批次继续差分。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。
