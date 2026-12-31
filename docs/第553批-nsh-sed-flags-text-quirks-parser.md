# 第 553 批：nsh `sed` 旗标顺序与重复诊断、文本尾随反斜杠、命令尾随校验及标签/版本解析

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`477922fe0dacbafbaee3a0a027ce6dd7ff159366`（第 552 批）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 113`，上游 `main` 无新提交（`upstream/main=96dc81bfd9076fa1250e268b41187e35958d48a0`）。

## 修改文件

- `apps/src/shell/sed.rs`：4942 行、167469 B，MD5 `8eb32a19ddbc66b18260324bee9e999b`。
- `scripts/shell-exec-selftest.rs`：9851 行、622893 B，MD5 `90a0e25b02a2d5f533e664f11eae2fcc`。

## 修复项

1. **`s` 重复旗标诊断**：`g`、`p` 各自只能出现一次；`s/a/X/gg`、`s/a/X/pp`、`gpg`、`pgp` 等现在与 GNU sed 一样报 `multiple \`g' options to \`s' command` 或 `multiple \`p' options to \`s' command`（rc=1），不再静默接受。GNU 允许重复的 `i`/`I`、`m`/`M` 仍接受；重复数字选项的既有报错保持不变。
2. **`s` 的 `p` 与 `e` 顺序**：GNU 按旗标出现顺序执行。新增 `SUB_P_AFTER_E`（`cmd.flags` bit6）：`s/a/echo hi/pe` 先打印替换后的 `echo hi` 再执行 shell（自动输出时结果为 `echo hi\nhi\n`），`ep` 先执行 shell 再打印结果（`hi\nhi\n`）；`eep`、`pee`、带/不带 `-n` 均对齐。原先 `e` 无条件先执行导致 `pe` 输出 `hi\nhi\n`。
3. **`s` 旗标中的 `#` 注释**：旗标解析遇到 `#` 后剩余到换行内容按注释忽略，之前已解析的旗标保留；`s/a/X/#c`、`p#c`、`g #c`、` X/;#c`、跨行 `s/a/X/p#c\np` 均与 GNU 一致。原先 `#` 被当未知选项报错。
4. **`a`/`i`/`c` 文本 EOF 奇数尾随反斜杠**：GNU sed 4.8 在文本参数于 EOF 以奇数个连续反斜杠结尾时跳过整段转义解码并只丢弃最后一个反斜杠。`emit_text` 现在统计 `raw` 末尾连续反斜杠，奇数时直接输出 `raw[..len-1]`，偶数时走原解码循环。覆盖 `1a X\`、`X\\\`、`X\\\\\`、前接 `\ `、`\x41`、`\\`、以及反斜杠续行后再带奇数尾随反斜杠的多行文本；偶数尾随反斜杠仍正常解码。
5. **命令尾随字符校验**：普通命令解析完后跳过空格/制表符，只允许 `;`、换行、`\r`、`#`、`}` 或 EOF，否则报 `extra characters after command`（rc=1）。`p p`、`d p`、`=p`、`l p`、`{p p}`、`p{`、`{p}p` 均拒绝；分号/注释/紧贴右花括号形式 `p ;p`、`p; p`、`p #x`、`{p}`、`{p;}`、`{p }`、`{p}#x` 保持通过。`{` 开启块本身不做尾随校验。
6. **标签与分支解析**：标签/分支名在空格、制表符、`\r`、`;`、换行或 `}` 处结束，不再吞掉后续命令；`:x p`、`:x  p;p`、`:x;p`、`{ :x p }` 均按 GNU 将后续 `p` 作为独立命令执行。`{` 不再作为标签分隔符，`:x{b}` 现在与 GNU 一样报 `unexpected \`}'`。标签/分支及 `v` 命令的尾随校验豁免（GNU 允许它们后直接跟命令），其余命令仍严格校验。
7. **`v` 版本比较与词法**：重写 `version_too_new`，按 GNU sed 使用的 `strverscmp` 对当前 `4.8` 基线近似实现：数字段按数值比较，候选数字段前导零按小数顺序（`4.09`、`4.008` 视为旧版），基线结束后的任意后缀视为更新（`4.8.0`、`4.8p` 拒绝），数字段比较后可识别 `4.10` 高于 `4.8`；`4:2`、`4_2` 等非版本分隔符按字节序判新。`v4.2p`、`v4.2foo`、`v4.2;p` 可通过，`v 4.10`、`v99.99p` 报 `expected newer version of sed`；`v` 参数同时在 `#` 处停止，`v 4.8#` 通过，`v 4.2 p` 仍把 `p` 作为下一条命令执行。
8. **CLI `-b`/`--binary`**：接受 GNU 兼容的 `-b`、`--binary` 及唯一前缀 `--bin` 为无操作（Novus-OS 无文本/二进制流区分）；`--binary=x` 报 `option '--binary' doesn't allow an argument`。

## 验证

- 新增 `test_shell_posix_553`：76 条用例与宿主 GNU sed 4.8（`LC_ALL=C`）逐项对照——成功用例 stdout 逐字节一致，失败用例双方均非 0 退出并校验 nsh 错误文案。
- 额外探针扫描：针对 `s` 旗标、空白/注释/块/标签/版本/文本转义/CLI 选项的多组命令 0 处行为不一致（除 `e` 命令 stderr 合并差异与已知未实现 `--posix`/`--debug`/`--follow-symlinks`/help/version 文本）。
- `shell-exec`：`[SHELL-EXEC-TEST] 5101 checks, 0 failures`（上批 5025，新增 76）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`。
- nsh release 交叉构建：`BUILD_RC=0`（`/tmp/nsh553_build.log`，仅既有 5 条未读赋值等 warning）。
- 宿主机全套：`CHECKHOST_RC=0`，`180 PASS / 0 FAIL`（`/tmp/checkhost553.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- 分组重复上限 `MAX_REP=16`、可空重复捕获组选择、`--posix`/`--debug`/`--follow-symlinks`、多字节 collating locale、GNU 错误位置前缀、`--help`/`--version` 文本与 `nsh awk` 仍未实现或未完全对齐。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无法运行 Windows `build_sync.cmd`、未产出 EFI/ISO 镜像与 EFI md5、无 GPG 签名。
