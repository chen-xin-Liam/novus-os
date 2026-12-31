# 第 519 批：nsh `sed` 新增 `-i[SUFFIX]` / `--in-place[=SUFFIX]` 原地编辑与备份

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch519.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 79`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 518 批 `497a464a388c059d9da7707ea1de08aabc494822`（`nsh: base64 补齐 --help/--version 与长选项唯一前缀`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`-i[SUFFIX]` / `--in-place[=SUFFIX]` 原地编辑

- 文件：`apps/src/shell/sed.rs`（2556 行、79198 B，MD5 `468eb8138ccc0016ee6e5314f482a339`）；`scripts/shell-exec-selftest.rs`（7992 行、490279 B，MD5 `3a9c1084a4e17d33c9dd7e0d7e8e0b4f`）。
- 之前 `sed -i` 报 `invalid option -- 'i'`，脚本只能用临时文件手工搬运。现按 GNU sed 选项语义实现：
  - 短选项 `-i` 与 `--in-place` 不带后缀时直接替换原文件；`-iSUFFIX`（如 `-i.bak`、组合短选项 `-ni.bak`）与 `--in-place=SUFFIX` 先把原文件改名为 `文件名+SUFFIX` 作为备份再写入新内容；`--in-place=` 空后缀按无备份处理；`-i` 的可选后缀只接受紧随其后的字符，不吞下一个操作数（`sed -i '' ...` 中空串按脚本文本处理）。
  - 原地模式逐文件独立处理后写回：每个文件单独调用 `load_input`（不把多个文件拼成一份输出，也没有跨文件插入换行），支持普通文件、`-n`、`-e`、`-z`、`q`/`Q`、`p`/`d`/`s///` 等全部既有命令；`-i` 模式下 `-` 不再代表 stdin，而按 GNU 行为当文件名处理（不存在时报 `sed: can't read -: No such file or directory`，rc=2）；无文件操作数时报 `sed: no input files`（rc=4）。
  - 写回流程：在原文件同目录按 `原路径.nshsedtmp`（冲突时依次 `.nshsedtmp.1`…）用 `O_WRONLY|O_CREAT|O_EXCL|O_TRUNC` 创建临时文件，`FdSink` 将脚本数据写入该 fd、将诊断经 `write_err` 转发回真实输出（避免把“输出行过长”等错误写进目标文件）；写入并关闭后，先 `rename(原文件, 备份)`（有后缀时），再 `rename(临时文件, 原文件)`，失败时尝试恢复备份并清理临时文件；无后缀时直接 `rename(临时文件, 原文件)` 覆盖原文件。临时文件已存在时绝不覆盖，最多尝试 1000 个序号。
  - 保持既有非原地路径行为不变：把原运行循环抽成 `run_script(script, loaded, no_auto, term, out)`，普通模式与原地模式共用同一套执行逻辑；缺失文件、目录、多条 `-e` 文件、空文件与无结尾换行文件均按原有语义处理，多文件中某文件缺失时继续处理其余文件并保留非零退出码。
- 模块顶部文档同步标注 `-i[SUFFIX]`/`--in-place[=SUFFIX]` 已支持。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_519(&mut h)` 调用，新增 23 项 `h.expect`（setup 与 22 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3922 checks, 0 failures`（上批 3899，`/tmp/sel519_run2.log`）。
  - 用例覆盖：`sed -i` 无 stdout 输出并改写文件；`-i.bak` 备份保留原文且无结尾换行保持；`--in-place=.orig` 备份与编辑；`--in-place` 无备份；`--in-place=` 空后缀不生成备份；`-n` 原地只保留第 2 行；`-ni.bak` 组合短选项与备份；空文件编辑保持 0 字节；`-e` 多文件原地处理与 `-n` 后文件内容；已有备份文件被新备份覆盖；预置 `f1.nshsedtmp` 冲突文件不被覆盖、自动改用序号临时文件且无残留；无输入文件 rc=4；缺失文件与 `-` 文件名 rc=2；目录操作数 rc=4；未知长选项保持原诊断。行为与宿主 GNU sed 对 `-i`、`-i.bak`、`--in-place=.orig`、`--in-place`、空文件、多文件、`-` 文件名的实测一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan519.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh519_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost519.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3922 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem519.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc519.log`）。

## 已知边界

- 原地写回目前不复制原文件的权限位/属主/时间戳（nsh VFS 打开临时文件使用默认属性，未提供 chmod/utimes 接口）；备份与写回依赖同目录 `rename`，路径拼接后超过 `PATH_MAX` 会报错并清理临时文件。
- `sed` 仍不支持 hold-space、分支/读/写/`e` 命令与 POSIX collating locale；本批只补 `-i`/`--in-place`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
