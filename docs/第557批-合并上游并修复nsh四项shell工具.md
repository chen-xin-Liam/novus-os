# 第 557 批：合并上游 main（组件版本控制与双语条款）并修复 nsh `fold`/`nl`/`uniq`/`comm` 四项工具差异

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`1d72e087207ae8d9bb26f868d24a294d3423a8c5`（第 556 批）
上游同步：`git fetch upstream main` 发现上游新增 2 个提交：`81aca30 feat(components): per-component version control and bilingual Terms of Use` 与 `92986cc Merge pull request #72 from chen-xin-Liam/feat/component-versions-terms`；`git rev-list --left-right --count upstream/main...HEAD` = `2 117`（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。已执行 `git merge --no-ff upstream/main` 生成无冲突合并提交 `4aff6cb274e33cddce0cce329a7ea136e3b4309a`。合并后先重跑全套基线：`shell-exec` 5350 checks / 0 failures、`shell-scan` 196/0、nsh release `BUILD_RC=0`（仅既有 5 条 warning）、`check-host` 180 PASS / 0 FAIL；随后在本轮修复并汇总。合并后 `git rev-list --left-right --count upstream/main...HEAD` = `0 118`。

## 修改文件

- `apps/src/shell/fold.rs`：398 行、12059 B，MD5 `e01a3fd14e14e1b2cbd856835dbccae3`。
- `apps/src/shell/nl.rs`：672 行、19161 B，MD5 `33ff87d2b06791a487fc69dd387e13a0`。
- `apps/src/shell/uniq.rs`：783 行、23364 B，MD5 `afe416c94f5ba3d6efcc4fc4bb6a49f4`。
- `apps/src/shell/comm.rs`：644 行、18665 B，MD5 `64845e36fcd4486949e003802c88e217`。
- `scripts/shell-exec-selftest.rs`：10181 行、656370 B，MD5 `d2c023d24f12fc869360387baa4a4a57`。

## 修复项

1. **`fold` 宽字节提前断行**：`Folder::feed_byte` 原先在 `len == 0` 时对“单字节显示宽度超过整行宽度”的情况（如 `-w1` 下的 tab）立即 `emit_line(true)`，导致行首就多出空行并在后续字节上错误断行（`\t\n` 输出 `\t\n\n`、`\t\t` 错误分行、`x\t\r` 等）。删除该提前输出分支后，宽字节先完整存入当前行，由下一个字节触发正常的超宽刷新：`\t\n`→`\t\n`、`\t\t`→`\t\n\t`、`x\t\r\n`（`-w2`）→`x\n\t\r\n`、`\t\b`（`-w1`）→`\t\n\b`；`-s` 空白折行与 `\r` 宽 0 处理保持正常。700 组随机差分（`fuzz_fold557.py`，对照 GNU fold）由 51 处差异降为 0。
2. **`nl` 行号增量与非编号行缩进**：`set_num` 原先允许 `-i 0` 和负增量，现对 `n <= 0` 报 `nl: invalid line number increment: '<v>': Numerical result out of range` 并 rc=1（`+2` 仍合法）；无编号行的前缀缩进原先固定 `width + 1`，现改为 `width + sep_len` 个空格（`-s ''` 时为 `width`，`-s ':::'` 时为 `width + 3`）。500 组随机差分（`fuzz_nl557.py`）由 101 处（过滤 stdout/stderr 合并造成的误报后 68 处）降为 0。
3. **`uniq` 补齐 `-D`/`--all-repeated[=METHOD]`**：新增 `UniqOpts.dup_all`（0 关闭、1 `none`、2 `prepend`、3 `separate`）、长选项参数解析（支持 `none`/`prepend`/`separate` 及其唯一前缀；非法与歧义参数的报错文案对齐 GNU）、短选项 `-D`；新增 `emit_group_all` 按组重扫并输出所有重复行，`prepend` 每组前输出空行、`separate` 仅组间输出空行，兼容 `-z` 的 NUL 记录分隔、`-u` 时按 GNU 输出 `count-1` 行、`-d` 不裁剪；`-D` 与 `-c` 组合报 `uniq: printing all duplicated lines and repeat counts is meaningless` 并附带 `Try 'uniq --help' for more information.`，rc=1。500 组随机差分（`fuzz_uniq557.py`）由 148 处差异（含原缺 `-D` 直接 rc=2）降为 0。
4. **`comm` 的 `--output-delimiter` 字面语义**：`set_delim` 原先错误地将分隔符按反斜杠转义解码（`\t` 变成 tab）并把空串当作 0 字节；现改为原文复制字节（`'\t'` 保持反斜杠+t 两个字符），空串在行缩进处输出单个 NUL 字节，但在 `--total` 汇总行按原始空串不输出分隔符。新增 `total_delim`/`total_dlen` 与 `emit_total_delim`，`emit_total` 改用原始 delimiter；同步修正既有测试 `comm.delim_empty` 与 `comm.delim_tab_escape` 的期望（含公共列两个分隔符的正确 NUL 计数）。400 组随机差分（`fuzz_comm557.py`）由 60 处差异降为 0。

## 验证

- 新增 `test_shell_posix_557` 共 52 条用例（`gen_tests557.py` 生成并用宿主 GNU coreutils 9.x、`LC_ALL=C` 逐项对照，0 不一致），覆盖上述四项修复及 `comm` 多分隔符/空分隔符/`--total`/`-z`/`-u`/`-c` 冲突等边界；测试内使用 `/tmp` 路径并显式 `mkdir -p /tmp`。
- `shell-exec`：`[SHELL-EXEC-TEST] 5402 checks, 0 failures`（上批 5350，+52；日志 `/home/user/.novus-tools/shell-exec-557.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-557.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-557.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-557-final.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- `comm` 的 delimiter 缓冲区仍限 64 字节，超出部分截断；`uniq -D -u` 的 GNU 特例按现有行为实现；`sed --debug`/`--help` 全文、collating locale、`nsh awk` 等既有未实现项不在本批范围。
- 上游合并带来 `components` 每组件版本控制与双语 Terms of Use，本批仅完成合并与回归验证，未进一步修改该功能。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。