# 第 561 批：修复 nsh `head`/`tail` 的 `+N` 计数、多文件段头、`-q/-v` 与长选项

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`bb51367604018c5e8e867ddb446e93cb1cafdf06`（第 560 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 122`，**上游 main 无新提交**，无需合并，直接在本轮修复。

## 修改文件

- `apps/src/shell/cmds.rs`：8712 行、299480 B，MD5 `4A1AEB6B2499EED36CDEB281EF1441A8`。
- `scripts/shell-exec-selftest.rs`：10370 行、677261 B，MD5 `5C9A5E0B2215F124599544FC6CD71D3C`。

## 修复项

1. **`head` 接受 `+N` / `+N` 字节计数**：此前 `head -n +2 file`、`head -c +3 file` 被 `mode_from` 以“符号无意义”拒绝并返回 2，而 GNU 把 `+N` 当作与无符号相同的“前 N 行/前 N 字节”（`head -n +0` 输出为空）。现在 `head` 的 `Sign::Plus` 映射到 `Lines(v)`/`Bytes(v)`；`tail` 的 `+N` 仍是“从第 N 行/字节开始”，无符号与 `-N` 仍是末尾 N 行/字节。
2. **补齐多文件段头**：`head f1 f2`、`tail f1 f2` 过去把文件内容直接拼接，不打印任何段头。现在按 GNU 语义在成功打开每个文件后输出 `==> NAME <==`：
   - 多个操作数默认开启段头；单文件默认无头；`-v/--verbose` 强制单文件与标准输入也带头；
   - `-q/--quiet/--silent` 关闭所有段头；同一次调用里 `-q`/`-v` 后出现者生效（含 `-qv`/`-vq` 与长选项混用）；
   - 首个段头前无空行，之后每个段头前固定输出一个换行：前一文件以换行结尾时呈现空行，前一文件无结尾换行时只补一个换行（`xxx\n==> next <==`），空文件也参与分隔；
   - 操作数 `-` 的段头名为 `standard input`；打开失败或缺文件不打印该文件段头，但后续文件继续处理并按原顺序输出段头，退出码仍为 1。
3. **支持 `-q/-v` 短选项组合与长选项**：新增 `-q`、`-v`、`--quiet`、`--silent`、`--verbose`；短选项可组合并带计数参数（`-qv`、`-vq`、`-vn1`、`-qn1`、`-qn 2`），最后出现的 `q/v` 决定段头开关。
4. **支持长计数选项与选项/操作数混排**：新增 `--lines[=N]`、`--bytes[=N]`，接受等号连写或后跟独立参数（如 `head --lines=2 f`、`head --lines 2 f`、`tail --bytes=+2 f`），非法计数沿用 `invalid number of lines/bytes: '...'` 诊断，缺失参数输出 `option '--lines' requires an argument` 与 usage；未知长选项输出 `<cmd>: unrecognized option '--...'` 与 usage。选项解析改为可跳过操作数继续扫描，支持 `head file -n 1` 这类 GNU getopt 重排形式，同时 `--` 之后仍全部按文件名处理。
5. **顺带修复 `head -c` 打开目录的诊断**：此前 `head -c 1 /dir` 没有像 `head -n`/`tail -c` 那样先 `stat` 目录，会把目录当普通文件打开后落入读错误/空输出；现在统一返回 `head: /dir: is a directory`、rc=1。
6. **清理 `mode_from` 的不可达分支**：去掉 `(true, _, _)` 覆盖前一条 `(true, _, Sign::Plus)` 导致的 Rust `unreachable pattern` 告警，保持各符号语义不变。

## 验证

- 宿主 GNU coreutils 8.32 差分（`LC_ALL=C`）：`/home/user/.novus-tools/fuzz_headtail561.py` 共 242 组（单文件随机数据、双文件、标准输入、`-q/-v`、`head -n +N/-n -N/-c +N`、`tail -n +N/-n -N` 等），**242 组全部 0 差异**。另跑 80 组补充场景（含非换行结尾、空文件、缺失文件夹在中间、`--quiet/--silent/--verbose`、`-qv/-vq/-vn1/-qn1`、`--lines=`/`--lines N`/`--bytes=`、选项位于文件之后、stdin 多操作数），除既有 nsh 诊断文案 `no such file`/`is a directory` 与 GNU `cannot open ... No such file or directory`/`error reading ... Is a directory` 的措辞差异外，输出字节、段头、退出码与 GNU 一致。
- `shell-exec`：`[SHELL-EXEC-TEST] 5546 checks, 0 failures`（上批 5514，+32；日志 `/home/user/.novus-tools/shell-exec-561.log`）。新增用例覆盖 `head.plus.*`、`tail.minus.n`、`head.multi.header`/`tail.multi.header`、非换行/空文件分隔、`-q/--quiet/--silent`、`-v/--verbose`、`-qv/-vq`、stdin 段头、`-vn1/-qn1`、长 `--lines/--bytes`、选项后置、缺失文件多操作数、`headc.dir`、未知长选项与缺失长参数诊断。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（日志 `/home/user/.novus-tools/shell-scan-561.log`）。
- nsh release 交叉构建：`BUILD_RC=0`（日志 `/home/user/.novus-tools/nsh-build-561.log`，仅既有 5 条 warning，`unreachable pattern` 已消除）。
- 宿主机全套：`CHECK_HOST_RC=0`，`180 PASS / 0 FAIL`（日志 `/home/user/.novus-tools/check-host-561.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- 未实现 GNU `head`/`tail` 的计数乘数后缀（如 `-n 2k`、`-c 1b`）、`--help`/`--version` 全文与 `tail -f/-F` 跟随模式；本轮只修选项语义、段头、符号与长选项缺口。
- 保留 nsh 现有打开失败/目录诊断的措辞（`head: /path: no such file`、`... is a directory`），不改成 GNU 的 `cannot open ... No such file or directory`/`error reading ... Is a directory`；多文件时 nsh 诊断与 stdout 合流顺序也与 GNU 分开缓冲不同，不影响退出码和文件内容。
- 仍保留之前未做项：8 MiB 系统卷 staging 余量、浏览器其它 scheme/URL 缺口、kernel/fs 显式 TODO 降级路径、非理想设备宿主机用例、UI 交互截图缺陷、长会话反复开关窗口键盘失效定位。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`/QEMU/EFI/ISO 工具链，未产出 EFI/ISO 镜像与 EFI md5，无 GPG 签名。
