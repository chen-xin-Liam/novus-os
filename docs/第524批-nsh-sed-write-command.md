# 第 524 批：nsh `sed` 新增 `w` 写文件命令

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch524.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 84`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 523 批 `10a1f346edcf48fdf649133a1ec64108a51f027d`（`nsh: sed 新增 r 文件追加命令`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`w` 写文件命令与脚本启动时打开/截断目标

- 文件：`apps/src/shell/sed.rs`（3067 行、98862 B，MD5 `66c00cab621bb679b2b2b26396a2d1f9`）；`scripts/shell-exec-selftest.rs`（8218 行、504943 B，MD5 `5944125371892f1c38650eebbe408681`）。
- 此前脚本遇到 `w` 报 `sed: unsupported command`，`sed -n '1w out'`、按模式将命中行写入独立文件等用法无法运行。现按 GNU sed 语义补齐：
  - 新增命令 `C_WRITE`，与 `r` 共用文件名解析（跳过前导空白、读取到行尾并去除尾部空白、保留内部空格与分号、缺文件名报 `sed: missing filename in r/R/w/W commands` rc=1）；`SedCmd` 新增 `w_idx` 指向运行时写表项。
  - 新增 `WTable` 与 `open_all`：脚本解析/标签解析完成后、读取任何输入前扫描全部 `w` 命令，经 `shell.abs_path` 解析相对/绝对路径，按 `O_WRONLY | O_CREAT | O_TRUNC` 打开或创建并以 O_TRUNC 截断文件，指向同一字面文件名的多条 `w` 共用同一个 fd 与文件偏移（不重复截断，后续写入依次追加）；未命中任何地址的 `w` 文件同样被创建/清空，与 GNU 一致。
  - 打开失败立即返回 rc=4 并输出 `sed: couldn't open file NAME: ...`：父目录缺失为 `No such file or directory`，目标为目录为 `Is a directory`，其他为 `Permission denied`；`WTable` 实现 `Drop` 在任意返回路径关闭所有已打开 fd。
  - 执行 `C_WRITE` 时把当前 pattern space 写入对应 fd，若当前输入记录带记录终止符（普通模式为 `\n`，`-z` 为 `\0`）再写该终止符；最后一行无换行符时只写内容不补换行，空 pattern 且带终止符时写入单个终止符；写入失败记录最终 rc=4。
  - `WTable` 在 `cmd_sed` 中创建并贯穿普通模式与 `-i` 原地模式的多文件循环，因此 `sed -i 'w log' f1 f2` 的 `log` 会按文件顺序累计全部 pattern，并在全部结束后统一关闭；`w` 支持行/`$`/范围/`!` 地址、`{}`、`s///`、`d` 与 `r` 组合，不影响原输入文件。
- 模块顶部文档同步把 `w` 列入已支持命令，未支持列表更新为 `e` 与 POSIX collating locales。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_524(&mut h)` 调用，新增 23 项（setup 与 22 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4037 checks, 0 failures`（上批 4014，`/tmp/sel524_run3.log`）。
  - 用例覆盖：基本 `1w`、`$w`、否定地址 `2!w`、两个不同目标文件、未命中地址仍清空已有文件/新建空文件、命中时截断旧内容、同文件多条 `w` 顺序追加、`s` 后写入修改结果、组内 `w` + `d`、管道 stdin、无结尾换行输入只写内容、空行写单个终止符；相对路径 `cd` 解析、含空格文件名、分号文件名；`w` 与 `r` 同周期及重复 `w` 顺序；`-i` 两文件累计写同一目标且输入文件不变；`-z` 写入 `\0` 终止（2 字节）；缺文件名 rc=1、父目录缺失与目标是目录 rc=4 文案。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan524.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh524_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost524.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4037 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem524.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc524.log`）。

## 已知边界

- `sed` 仍不支持 `W`（写首行）、`R`（逐行读文件）、`e` 执行命令、`n`/`N`/`P`/`D` 多行命令与 POSIX collating locale；`w /dev/stdout`、`/dev/stderr` 等特殊设备名未做特殊处理。
- 同目标去重按字面文件名字节匹配，同一文件的相对/绝对不同写法会分别打开并各自截断；`w` 写失败只记录 rc=4 不输出详细诊断。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。