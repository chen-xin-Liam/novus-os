# 第 584 批：实现 tac 正则分隔符并修复 tree 空路径与 test 空目录判定

## 背景与问题

1. `tac -r/--regex` 一直明确报 `tac: regular expression separators (-r) are not supported`，是 tac 帮助文本已列出但功能缺口最大的选项。
2. 第 583 批修复空路径时未覆盖全部内建：`tree ''` 经 `abs_path("")` 折叠到当前目录，返回 0 并列出 cwd 内容；`test -d ''`、`test -e ''`、`test -a ''` 也因同样折叠把空路径当成 cwd 而返回 0。
3. `test -s <目录>` 取 `Stat.size`（nsh 目录大小为 0）返回假，而 GNU/POSIX `test` 对目录返回真（Linux 目录 `st_size > 0`）。

## 修复

### 1. 实现 `tac -r/--regex` 正则分隔符

- `apps/src/shell/sed.rs`（5236 行，MD5 `494115eaa2f8ba0f33bf3944f518b111`）：
  - 新增 `re_match_at(prog, line, s, ic, ml, class_nl)`，在指定偏移做锚定匹配并返回最长匹配结束位置，供 tac 从右向左定位分隔符。
  - `MatchState` 新增 `class_nl` 字段，把“点号/锚点是否多行”和“否定字符类是否匹配换行”解耦；sed 常规搜索仍传入 `class_nl: !ml`（行为不变），tac 传入 `ml=true, class_nl=true` 以对齐 GNU tac 的正则语义。
- `apps/src/shell/tac.rs`（603 行，MD5 `044756881c60322aaca63dc559eac45b`）：
  - 新增静态 `TAC_RE: UnsafeCell<ReProg>` 与 `tac_re_translate`：把 GNU tac 的 Emacs 正则语法翻译为 `sed::compile_re` 的 GNU BRE——非转义 `+`/`?` 作为量词，`\+`/`\?`/`\*`/`\{`/`\}` 转为字符类字面量；`\|`/`\(`/`\)` 保持分组与分支；字符类中的 `[...` 转义为 `\[`，复现 GNU tac 不识别 `[[:digit:]]` 为 POSIX 命名类（按 `[[:digit:]` 加字面 `]` 解析）的行为。
  - 新增 `find_prev_re` 与 `tac_regex_mem`：按 GNU tac 语义寻找“最右匹配起点”的分隔符，支持零长度匹配（`^`、`$`、`x*`）、相邻分隔符、分隔符位于开头/末尾、`-b` 前附模式；默认模式先输出末尾非分隔片段，再逆序输出包含分隔符的各记录，`-b` 模式逆序输出以分隔符开头的各记录。
  - `cmd_tac` 现在在 `-r` 时编译正则：空分隔符输出 `tac: separator cannot be empty` rc=1；非法正则输出大写首字母后的编译错误（如 `tac: Invalid regular expression`）rc=1；正则模式 stdin 继续使用 256 KiB 缓冲，普通文件读入同一缓冲并处理超限诊断 `file too large for regex separators (limit 262144 bytes)`。
  - 非正则路径、`-s` 普通分隔符、多文件、`--before` 等原有行为保持不变。

### 2. `tree` 与 `test` 的空路径/目录判定

- `apps/src/shell/cmds.rs`（9486 行，MD5 `1fced87c40c58865fb00a5da42be4bed`）：
  - `cmd_tree` 对空目标不再调用 `abs_path`，直接走 `tree_walk` 失败路径，输出 `\ntree: : cannot stat\n` 并返回 1，不再列出当前目录。
  - `test_apply_unary` 的 `-e/-a/-f/-d/-s` 对空操作数直接返回假，修复 `test -d ''`、`test -e ''`、`test -a ''` 误判为 cwd 存在。
  - `test -s` 对目录返回真（`st.size > 0 || st.mode == fs::MODE_DIR`），对齐 GNU `test` 行为。

## 验证

- `scripts/shell-exec-selftest.rs`（11322 行，MD5 `cf1b0432c4147b46c7312fe1d076ead7`）：6350 → **6381 checks / 0 failures**（净增 31：`tac.regex_*` 26 条替换原 `tac.regex_unsupported` 1 条，空路径 `emptypath.tree/test_d/test_e/test_s/test_a` 5 条与 `test.dir_nonempty_size` 1 条）。
- 差分验证（probe 重建后与宿主 GNU coreutils 8.32 对比）：
  - `/tmp/fuzz584_tacre.py`：400 组随机数据/模式（字面量、点、字符类、否定类、`+/?/*`、`\|`、`-b`）0 差异。
  - `/tmp/fuzz584_tacre2.py`：350 组补充随机（`^`/`$` 多行锚点、转义 `\+`/`\?`、分组分支、`[[:digit:]]`）0 差异；合计 750 组 0 差异。
  - 手工核对 `--regex --separator=`、`--sep=`、选项位于操作数前后、`-r -s` 管道与文件、多文件、`-c` 非法选项均与 GNU 一致。
  - 附带回归差分 `test` 300 组随机表达式，除本批已修的空路径与目录 `-s` 外仅剩诊断文案既有差异（GNU `integer expression expected` 对 nsh `integer expected`）；修复后 `test -s dir`、`test -d ''`、`test -e ''` 与 GNU 返回码一致。
- `shell-scan-selftest.sh`：196 checks / 0 failures（日志 `/home/user/.novus-tools/shell-scan-584.log`）。
- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-584.log`）。
- `make check-host`（`HOSTCC=/home/user/.novus-tools/ccwrapbin/cc`）：180 PASS / 0 FAIL（日志 `/home/user/.novus-tools/check-host-584.log`）。
- `check_memcalls.py` 13/13、`check_proccalls.py` 46/46。
- 上游同步：开工 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` = `0 145`，**上游 main 无新提交**。

## 边界与说明

- `tac -r` 的正则分隔符输入上限与 stdin 相同为 256 KiB（普通文件超过该上限时报明确错误）；普通非正则文件仍可处理任意大小；编译后的 BRE 缓冲上限 512 字节。
- GNU tac 的正则方言按 Emacs 语法模拟：不支持 `\{m,n\}` 区间量词（GNU tac 自身同样不识别），不识别 POSIX 命名类；极端 `-rb` 搭配 `^`/`$` 的零宽锚点行为按 multiline 语义实现，750 组随机差分无差异。
- 既往未实现项不变：`split --filter=COMMAND`、`sed --debug`、`head/tail -f/-F/--pid`、`xargs -P >1` 等；stderr 与 stdout 共用 sink；本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows 构建脚本/junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
