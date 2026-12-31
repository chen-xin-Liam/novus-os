# 第 565 批：nsh `nl pBRE` 正则编号与 `tee --output-error` 模式校验

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`3a17c5a5d286559b860bc973e665e246c6e459b5`（第 564 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 126`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/nl.rs`：837 行，MD5 `cffcfa40b3ce5500bd30a95477201b83`（+191/-26 行）。
- `apps/src/shell/sed.rs`：5200 行，MD5 `2a66f82df7c271a03436e5c601277be4`（+8/-3 行，暴露 BRE 引擎给同 crate 的 `nl`）。
- `apps/src/shell/tee.rs`：258 行，MD5 `07c53ea9babcd61141003bfdc66f1f53`（+39/-4 行）。
- `scripts/shell-exec-selftest.rs`：10518 行，MD5 `98ac19598549349449e2ec1504e1373b`（+13/-1 行）。

## 修复项

1. **`nl -b/-h/-f pBRE` 正则编号**：此前 `nl` 把 `pBRE` 风格直接判为非法（仅支持 `a`/`t`/`n`），且原流式实现只保留 6 字节分隔符探针，无法对整行做正则匹配。现在：
   - 复用 `sed.rs` 的无分配器 BRE 引擎：将 `ReProg`、`compile_re` 与新增 `re_is_match()` 以 `pub(super)` 暴露给 `nl`；
   - `set_style` 接受以 `p` 开头的风格（`pBRE`、`p^a`、`p^$`、`p[0-9]`、`p\<word\>`、`p\{m,n\}` 等），把 `p` 之后的模式编译到 body/header/footer 三个槽位；裸 `p` 表示空正则，按 GNU 匹配所有行（包括空行）；编译失败在解析选项时立即输出 GNU 同款 `nl: Invalid regular expression` 并 rc1；模式上限 512 字节；
   - 任一 section 使用 `p` 风格时改用整行缓冲读取（`LINE_MAX = 64 KiB`），完整保留行内容用于正则匹配，超过上限明确报 `nl: line too long (limit 65536 bytes)` 并 rc1，不静默截断匹配；其它风格继续走原有流式路径；
   - 把行分类与输出抽为 `emit_content`，`a/t/n/p` 共用段分隔符、空行、计数与宽度补空逻辑；`p` 风格匹配成功才计数，失败按 GNU 补 `width+separator` 个空格；`-w/-s/-n/-v/-i/-l/-p` 与多段 `-h/-f` 均与 GNU 一致；末行无换行、空输入、多文件分界、段分隔符行为保持。
2. **`tee --output-error[=MODE]` 参数校验**：此前该选项无条件吞掉 `=MODE`，`tee --output-error=bogus` 也会静默成功。现在按 GNU 规则接收 `warn`、`warn-nopipe`、`exit`、`exit-nopipe` 及唯一前缀缩写（`warn-n`、`exit-n`、`w-a` 等），无参数或 `=warn`/`=exit` 正常执行；`--output-error=w`、`=e`、`=ex`、`=` 等歧义缩写报 `tee: ambiguous argument '...' for '--output-error'` 并列出四个有效参数，未知值报 `tee: invalid argument ...`，均 rc1。写错误策略仍保持 nsh 既有的 warn-and-continue 行为（nsh 的 shell 管道无 SIGPIPE 信号投递模型）。
3. **新增/更新自测**：`shell-exec` 更新 `nl.p_style_basic` 等 7 条 `pBRE` 用例（替换原来的 unsupported 期望，覆盖基础匹配、空正则、行尾锚点、BRЕ 重复量词、段风格、无结尾换行、非法正则），新增 6 条 `tee.output_error*` 用例，共 5628 checks / 0 failures（上批 5616，净 +12）。

## 验证

- `shell-exec`：`[SHELL-EXEC-TEST] 5628 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-exec-565.log`）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-565.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-565.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-565.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。
- GNU coreutils 8.32 差分（`LC_ALL=C`，`/home/user/.novus-tools/fuzz_shell565.py`，日志 `/home/user/.novus-tools/fuzz-shell565.log`）：**193 组 0 差异**，其中 180 组 `nl pBRE` 随机组合（25 种 BRE 模式 × 3 组输入 × 10 组选项）和 13 组 `tee --output-error` 合法/缩写/歧义/非法值。

## 边界与未完成项

- `nl pBRE` 模式长度上限 512 字节、整行缓冲上限 64 KiB（GNU 动态分配不限）；`nl` 未实现 `--help/--version` 与 GNU 的 NUL 行内处理特殊差异；`pBRE` 依赖 `sed.rs` 的受限 BRE 引擎，反向引用及多字节 locale 类与 GNU 完整 libc regex 可能有细微差异，已覆盖的常用 subset 0 差异。
- `tee` 未真正实现 `exit`/`exit-nopipe` 对应的 SIGPIPE/立即退出写错误策略，仅做参数校验；`tee` 的 `-p` 仍与 warn 行为等价；其他诊断文案/`--help/--version` 未对齐。
- 本批无 UI 改动，未做 QEMU 截图；当前为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
