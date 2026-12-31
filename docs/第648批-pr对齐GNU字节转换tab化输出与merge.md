# 第 648 批：`pr` 对齐 GNU coreutils 8.32（帮助、字节转换选项、tab 化输出、返回抑制与 merge）

日期：2026-12-27

## 上游同步

开工时以 SSH 私钥 `/home/user/.ssh/id_ed25519_zcy` 执行 `git fetch upstream main`：`upstream/main` 仍为 `ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。`pr` 是当前最显著的实质功能缺口：源码明确把 `-e/-i/-c/-v` 四个 GNU 选项占位接受但不做任何字节转换，帮助仍是旧简化版，输出空格/tab 逻辑也与 GNU 的延迟空格（pending spaces）及 `-m` 并行布局有差距。本批从 GNU 8.32 `pr.c`（`/tmp/pr.c`，2848 行）与 `/usr/bin/pr --help`（4227 字节）逐项核对并重写核心路径。

主要差异与修复：

- `--help` 旧版缺 GNU 页脚与选项文案，GNU 原文 4227 字节（MD5 `ada1b31584fda9d30b088a8d3836dbb9`）。
- `-e[CHAR[WIDTH]]` / `--expand-tabs` 未展开输入 tab；`-i[CHAR[WIDTH]]` / `--output-tabs` 未把空格压缩为输出 tab 字符；`-c` / `--show-control-chars`、`-v` / `--show-nonprinting` 未做 `^X` / `\ooo` 变换。GNU 参数解析 `getoptarg()` 还允许首字节自定义 tab 字符、`+digits` 和溢出/非法诊断。
- 旧输出模型无法复现 GNU `print_char` / `print_white_space` / `pad_across_to` 的延迟空格与 tab 化行为：多列及 `-i` 时所有空格进入 `spaces_not_printed`，遇到非空格才按 8 列 tab stop 压缩；`-e` 展开后的 tab 与原始 tab 在流式/存储列里的宽度处理不同；尾随空格在换行时被丢弃；编号前导空格、列间 padding 和分隔符空格都受 tabify 影响。
- 存储列抑制语义：当某行首字符超列宽被抑制时，GNU 只在输入行后还有换行（文件未在 `read_rest_of_line` 中关闭）时保留一个空存储槽位；文件末尾无换行的被抑制行会关闭文件且根本不入槽。旧实现多输出 padding/分隔符（如 `pr -t -3 -w24 -n:3` 末行多出空格）。
- 短数字列选项在 GNU `getopt_long` 中按字符跨 token 累积到 `column_count_string`：`-2 -2` 表示 22 列，`-2a`、`-2 -a -3` 等组合同样遵循非数字选项只重置写入下标、不清空已收集字符串；`--columns` 才清空字符串。旧实现把每个纯数字 token 独立立即解析。
- `-m/--merge` 的 GNU 专属布局：并行编号时 `chars_used_by_number = number_width` 会从页宽中扣除后再均分列宽，第二列起始位置额外加上编号宽度；第一列文件提前 EOF 后 GNU 仍为每行输出编号前缀并保留空列 margin；首列为空时 `-o` margin 在 tabify 下先冲刷再对齐后续列。
- `-m - -`（同一 stdin 作为多个并行列）GNU 让各列共享同一个 `stdin` 流并按行轮流读取，旧实现第二次加载 stdin 得到空文件。
- GNU 隐藏旧选项 `-b`（balance，帮助不列出、无对应长选项）被旧实现报 `invalid option -- 'b'`；nsh 向下分列路径本就始终平衡，接受为 no-op 即可对齐；`-b2` 中的数字继续参与列数累积。
- `-J` 与 `-s:` 组合时分隔符应使用 `-s` 指定的字符而不是 tab；GNU `pr -t -2 -J -s:` 输出 `1:2`。

## 修改内容

### `apps/src/shell/pr.rs`（约 2239 行，MD5 `5626380851dcf13979448277a0437f98`）

1. **GNU 帮助**：`PR_HELP` 替换为 GNU 8.32 原文 4227 字节（与 `/usr/bin/pr --help` 逐字节一致），并更新文件顶部能力注释。
2. **新选项状态与解析**：`Opts` 增加 `expand_tabs / input_tab_char / input_tab_width / output_tabs / output_tab_char / output_tab_width / show_control / show_nonprinting` 及默认值；`short_opt` 支持 `-c/-v/-e/-i/-b`，`long_opt` 支持 `--expand-tabs[=...]`、`--output-tabs[=...]`、`--show-control-chars`、`--show-nonprinting`；新增 `invalid_tabarg` / `set_tabarg` 复刻 GNU `getoptarg`（首字节非数字为自定义 tab 字符、支持 `+digits`、拒绝 0/非法后缀、>i32::MAX 或溢出追加 `Value too large for defined data type`，空 `--expand-tabs=` 有意忽略 GNU 越界读环境串的 UB）。
3. **Row / clump 输出模型**：
   - `Row` 记录 `tabify`、`col`、`pending`；`pad_to` 在 tabify 时写入 `pending = target - col`（允许负值保持 GNU 语义）；`put_char` 仅 0x20..0x7e 宽度 +1、`\b` -1、其他不可打印宽度 0 原样写出；空格进入 pending 延迟输出；`flush_spaces` 仅在 `goal-col > 1` 且下一个 tab stop 不超过 goal 时输出输出 tab 字符；`write_sep` 的普通空格并入 pending，非空格先冲刷后写出；`eol` 丢弃尾随 pending 空格。
   - 新增 `is_c_print`、`Clump`、`make_clump`、`advance_pos`、`emit_clump`、`write_number_prefix`、`write_number_and_line` 复刻 GNU `char_to_clump` / `add_line_number`：`-e` 展开输入 tab（自定义字符用 `input_tab_width`，字面 TAB 仍宽 8）、`-v` 优先输出 `\ooo`、`-c` 对 ASCII 控制字符输出 `^X` 对高位仍 `\ooo`、`\b` 特殊宽度、首字符超限抑制整行（含编号顺序与存储列空槽规则）、编号前导空格可 tabify、多列默认 tab 分隔写 `8 - digits%8` 个空格、单列写原始 tab 并更新列位置。
4. **列渲染重写**：`render_single_page_rows` / `render_merge` 每行新建 `Row`，列分隔按绝对槽位 `prev_start + col_width (+ num_extra)` padding 后写分隔符；移除 `sep_all_spaces` 合并优化以保留 GNU 在 sep 末尾 flush 对后续编号空格 tabify 的影响；`-J` 与 `-s` 组合采用 `sep_str`；被抑制列在流式模式或 EOF 无换行时完全跳过，有换行的存储列保留空槽位 padding/分隔符。
5. **短数字列选项累积**：`cmd_pr` 维护 `col_buf / col_len / col_pos / col_overflow`；短选项字符流中数字字符写入累积串，任意非数字短选项重置写入下标并保留旧串，任意长选项重置下标、`--columns` 清空旧串，所有选项结束后统一按 GNU `parse_column_count` 校验 `1..=MAX_COLS`（`-2 -2` = 22，`-2a`/`-a2` = 2，`-2 -a -3` = 3，`-0 -2` = 02 有效）。
6. **merge 对齐**：
   - 增加 `number_field_width()`；并行编号时列宽按 `(width - number_width - (cols-1)*sep_len) / cols` 计算并纳入 page width too narrow 判定，第二列及之后的 padding 目标加入 `num_extra`。
   - 第一列文件 EOF 后仍按行输出编号（包括首文件为空时），并保留空列 margin；首列无编号且为空时先冲刷 `-o` margin 再对齐后列。
   - `State` 新增 `stdin_group_len / stdin_pos`：多个 `-` 并行列共享一次 stdin 加载，按 `r * group_len + pos` 交错取行（`printf '1\n2\n3\n' | pr -t -m - -` 输出两行 `1...2` / `3...`）。
   - `-b` 作为隐藏兼容短选项接受；`track no_nl` 到 `Line.no_nl` 支持 EOF 抑制行规则。

### `scripts/shell-exec-selftest.rs`（18985→19019 行，MD5 `a8131eba1426ff2617de723b3065e7c6`）

- 新增 `test_shell_posix_648_pr_gnu_parity`，main 中紧随 647 注册；共 24 项 h.expect 断言：
  - 帮助字节数、末行、翻译地址（3）；
  - `-e` 默认、自定义 `X4`、字面 TAB 仍 8、`-e0` 诊断、溢出诊断（5）；
  - `-i` 空格压缩、`-o4 -iX4` 自定义输出 tab 字符（2）；
  - `-c` / `-v` 字节渲染（2）；
  - `-J -s:` 分隔符（1）；
  - 存储列抑制：EOF 无换行丢弃 / 有换行保留空槽（2）；
  - 列数累积：`-a -2 -3`、`-2a`、`-a2`（3）；
  - merge：EOF 后编号、编号列宽重算、首列空保留 margin、多 `-` 共享 stdin、隐藏 `-b`、空首文件编号（6）。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 lib warning（`cmds.rs` / `parse.rs`），无新增告警（日志 `/tmp/build648h.log`）。
- **探针差分矩阵**（`/home/user/.novus-tools/novus-probe` 与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - `/tmp/cmp.py` 基线命令 20/20 逐字节一致；
  - `/tmp/fuzz_pr.py` 随机选项/控制字节 fuzz **289/289 一致（0 DIFF）**；
  - `/tmp/more648.py` 文件/merge/分页/长选项矩阵 62 项：57 项一致；5 项为已记录边界（2 项为测试探针内部时钟固定导致的页眉日期差异，3 项为页数超限诊断写入 GNU stderr 而 nsh 单一 sink 在管道中被 stdout 合并的既有架构边界；直接执行命令时两者输出一致）；
  - 另手工覆盖 `-t -m -w20 -n`、`-t -m -w20 -n -s:`、`-t -m -n -n:2` 等组合与 GNU 逐字节一致。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9966 checks，0 failures**（647 批 9942 → 9966，+24；日志 `/tmp/exec648e.log`）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**（日志 `/tmp/scan648b.log`）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（日志 `/tmp/check648b.log`）。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `pr --version` 保持 `pr (Novus OS nsh) 1.0` 品牌串（有意不与 GNU 正文一致），`--help` 已逐字节一致。
- `--expand-tabs=`（空值）有意忽略：GNU 8.32 此处读越界环境串属于未定义行为，不复刻。
- nsh 输出为单一 sink（stderr 合并到 stdout），管道中 GNU 写 stderr 的 `starting page number ... exceeds page count ...` 等诊断会被 nsh 进入管道；直接执行命令时文本与 rc 与 GNU 一致；列宽/页宽超限等原有统一诊断保留。
- 差分页眉默认日期使用 nsh 测试环境固定时钟（2026-12-21），`/tmp/more648.py` 中 2 项 `-l/-f` 默认页眉与 GNU 当前系统日期不同属于探针时钟边界，不影响 pr 逻辑。
- `-m` 多 `-` 共享 stdin 采用一次性加载后按 `r*group_len+pos` 交错索引，有限输入输出与 GNU 一致；不模拟真实流式阻塞读取；无堆分配、arena 上限 `ARENA_CAP=65536` / `MAX_LINES=8192` 保持不变。
- 无 UI 改动；未覆盖 Windows/EFI 构建与真实 QEMU 环境。