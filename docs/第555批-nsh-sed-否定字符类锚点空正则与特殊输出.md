# 第 555 批：nsh `sed` 否定字符类大小写折叠、缓冲区锚点、`#n`、空正则复用与特殊输出文件

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`350ac8f98fec3e861be0862de163a05c72063357`（第 554 批）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 115`，上游 `main` 无新提交（`upstream/main=96dc81bfd9076fa1250e268b41187e35958d48a0`）。

## 修改文件

- `apps/src/shell/sed.rs`：5120 行、175063 B，MD5 `415c7f2271e91c1bb0808e662418a7da`。
- `scripts/shell-exec-selftest.rs`：9985 行、635757 B，MD5 `fc9f7fd26d10e047b969bab4dbacb824`。

## 修复项

1. **否定字符类与 `/I` 大小写折叠冲突**：`parse_class` 原先在解析时就把否定类位图取反存储，`class_match` 在做 `/I` 大小写折叠时又同时测试原字节与互换大小写字节，导致 `[^a]` 配合 `I` 时把 `a` 和 `A` 都排除，`s/[^a]/X/gI` 行为与 GNU 相反。现改为位图始终保存正向集合，节点 `pad` 保存否定标记；`class_match(prog, cls, b, ic, neg)` 先按原字节与大小写折叠判断是否命中正向集合，再按 `neg` 取反。`[^a]`、`[^A]`、`[^a-c]`、`[^a-z]`、`[^[:alpha:]]` 配合 `I` 及无 `I` 的区分均与 GNU sed 4.8 对齐。
2. **`s`/地址正则中的裸换行报错**：GNU 对脚本里未转义的换行分别报 `unterminated \`s' command` 与 `unterminated address regex`，此前 `read_reg_segment` 与 `read_repl_segment` 会跨行吞掉。现给 `read_reg_segment` 增加诊断文案参数，遇裸换行按上下文报对应错误；`read_repl_segment` 遇裸换行同样报 `unterminated \`s' command`；反斜杠续行 `s/a/b\\<换行>c/` 仍保持合法并输出 `b\nc\n`。
3. **GNU 缓冲区锚点 `\\`` 与 `\\'`**：新增 `K_BBUF_START`、`K_BBUF_END` 节点并在 `is_boundary_kind` 中标记为零宽边界；同时重新编号后续节点常量（修复插入常量时 `K_WORD`/`K_NWORD` 与 10/11 冲突导致 `\\w`/`\\W` 回归的问题）。`s/\\`/X/gM`、`s/\\'/X/gM`、`s/\\`a/X/`、`s/c\\'/X/` 等与 GNU 一致，且不受 `M` 影响，仅匹配 pattern space 的绝对开头/结尾。
4. **脚本首行 `#n` 禁用自动打印**：脚本缓冲组装完成后，若前两个字节严格为 `#n`（仅第一行开头，不受后续 `-e`/`-f` 影响），设置 `no_auto=true`。测试覆盖 `sed '#n<换行>p'`、`'#np'`、`'#nx<换行>p'`、`'# not<换行>p'`、`' #n<换行>p'`、`-n '#n<换行>p'`、`-e '#n' -e p` 以及 `-f` 脚本文件，均与 GNU 一致。
5. **空正则复用与诊断（大修复）**：新增 `EMPTY_RE=255` 与跨行、跨 `-s` 文件、跨 `-i` 持久的 `LastRe { valid, idx, ic, ml, err }`（保存在 `WTable.last_re`）。地址匹配与范围终点判定改为 `&mut LastRe`：非空 A_RE 记录最近的 regex 编号及 `I`/`M` 旗标；空正则若没有先前 regex 则置 `err`；`parse_regex_addr` 对带 `I`/`M` 的空地址正则直接报 `cannot specify modifiers on empty regexp`；`s` 对空模式跳过编译与 RHS 反查，带 `I`/`M` 报同错，否则记录 `EMPTY_RE`；执行 `C_SUB` 时空正则检查 `last_re.valid`，无则输出 `sed: no previous regular expression` 并返回 1，否则复用最近 regex 及继承 `I`/`M`；地址匹配阶段检测到 `last_re.err` 同样输出该错误并返回 1。已验证 `/a/s//X/`、`s/a/X/;s//Y/`、`s//Y/g`、`s//Y/2`/`2g`、继承 `I`/`M`、空输入不报错、分支/块跳过不报错、`1,//p` 部分输出后报错、自定义分隔符 `\\%%p`/`s|a|X|;s||Y|`/`s,a,X,;s,,Y,` 等 30 余组场景。
6. **`w`/`W` 支持 `/dev/stdout` 与 `/dev/stderr`**：`WTable` 增加 `special: [u8; MAX_WFILES]`，`open_all` 识别这两个路径并标记为特殊输出而不在 VFS 创建文件，`close_all` 跳过它们；新增 `wt_write` 对特殊输出写入当前命令 Sink，其余仍走 `fs::write_all`，并替换 `s///w`、`w`、`W` 三处写路径。`sed '1w /dev/stdout'`、`s/a/X/w /dev/stdout`、`-n '1W /dev/stdout'`、`{w /dev/stdout<换行>p}` 等与 GNU 输出一致（nsh 单 Sink 模型下 `/dev/stderr` 也写入同一输出）。
7. **BRE 零宽锚点后的区间量词诊断**：GNU BRE 对 `\\>`、`\\<`、`\\b`、`\\B`、`\\``、`^` 后立即跟 `\\{m,n}` 报 `Invalid preceding regular expression`，而 `*`、`\\+`、`\\?` 回退为字面原子，`$` 后跟区间量词合法；ERE 则拒绝所有零宽锚点后的量词。`parse_quantifier` 的边界分支新增 `tok == 4` 报错，与上述 GNU 行为对齐（同时修复探针随机差分发现的 6 类不一致）。

## 验证

- 新增 `test_shell_posix_555`：72 条用例覆盖上述七项，成功用例 stdout 逐字节对照宿主 GNU sed 4.8（`LC_ALL=C`），失败用例校验 rc 与错误文案；`shell-exec` 结果 `[SHELL-EXEC-TEST] 5220 checks, 0 failures`（上批 5148，新增 72）。
- 最终代码对 1500 组随机脚本（否定类、锚点、`\\w`/`\\W`/`\\b`/`\\B`、空正则、`w /dev/stdout`、`-n` 等）与 GNU sed 4.8 差分，0 处不一致。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`。
- nsh release 交叉构建：`BUILD_RC=0`（`/tmp/nsh_build_555.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（`/tmp/check_host_555.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- `sed` 仍有已知边界：可空重复捕获组选择未完全对齐 GNU；`MAX_REP=128`；`--posix`、`--debug` 未实现；多字节 collating locale、GNU 错误位置前缀、`--help`/`--version` 文本、`nsh awk` 未实现；`/dev/stderr` 在 nsh 单 Sink 模型下与 stdout 合流。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无法运行 Windows `build_sync.cmd`、未产出 EFI/ISO 镜像与 EFI md5、无 GPG 签名。
