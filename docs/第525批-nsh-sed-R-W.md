# 第 525 批：nsh `sed` 新增 `R` 逐行读与 `W` 首行写，并修复 `-z` hold space 分隔符

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch525.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 85`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 524 批 `9f9f38218d53de03e0c0e43e04e773be3c21e217`（`nsh: sed 新增 w 写文件命令`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`W` 写 pattern 首行

- 文件：`apps/src/shell/sed.rs`（3257 行、104907 B，MD5 `2de4316c7fce7b99f1bc66c88c1f0af3`）；`scripts/shell-exec-selftest.rs`（8268 行、508457 B，MD5 `77c61c0622d0abf9da6c04c95bd0ab47`）。
- 新增 `C_WRITE_FIRST`，与 `r`/`R`/`w` 共用文件名解析（缺文件名报 `sed: missing filename in r/R/w/W commands` rc=1）；`WTable::open_all` 扫描 `w` 与 `W` 命令，统一启动时按字面文件名去重、`O_WRONLY|O_CREAT|O_TRUNC` 打开/截断，未命中地址同样创建或清空目标文件，`w` 与 `W` 指向同一文件名时共用 fd 并按执行顺序写入。
- 执行 `W` 时从 pattern space 中查找第一个记录终止符（普通模式 `\n`，`-z` 为 `\0`），写入从头到该终止符（含终止符）的内容；没有内部终止符时写入整个 pattern，并在当前输入记录带终止符（`r.nl`）时补写 `r.term`；最后一行无换行输入与空 pattern 行为与 GNU 一致（分别写内容不补换行、写单个终止符）；写失败记录最终 rc=4。

### `sed`：`R` 逐行读取文件

- 新增 `C_READ_LINE` 与 `RTable`：首次执行某个 `R` 命令时才解析并打开目标文件（`shell.abs_path` 解析相对/绝对路径），同一字面文件名的多条 `R` 共用同一个 fd 和文件游标；文件不存在或打不开时静默忽略，目标为目录时输出 `sed: read error on NAME: Is a directory` 并使最终 rc=4；未命中地址的 `R` 不打开文件、不报目录错误（与 GNU 一致）；`RTable` 实现 `Drop` 关闭所有已打开 fd。
- 每次 `R` 命中的周期把“读取一行”的动作排入周期末 pending 队列，与 `a`/`r` 保持执行顺序；执行时按字节从 fd 读到当前记录分隔符（普通 `\n`、`-z` 为 `\0`）或 EOF，只输出一条记录；文件最后一行无分隔符时只输出剩余字节，后续输出直接拼接（如 `a\nX\nb\nYc\n`）；空文件/已到 EOF 不产生输出；上一条输出未以分隔符结束时在首字节前补分隔符（如 `printf 'a' | sed 'R f'` 输出 `a\nX\n`）；`-z` 下 `R` 以 NUL 为界读取，无 NUL 文件会整段一次输出，与 GNU 实测一致。
- `-i` 原地模式下每次处理新输入文件前调用 `RTable::rewind()` 把共享 `R` fd 游标重置到 0，使每个输入文件都从目标文件首行开始读（与 GNU `sed -i '1R r' f1 f2` 实测一致）；普通多文件输入不重置。

### 真实 bug 修复：`-z` 下 hold space 追加分隔符

- 复核 `W -z` 时发现原有 `H`/`G` 追加 hold space 时硬编码写入 `\n`，而 GNU sed 在 `-z` 下使用 NUL 作为记录分隔符（实跑 `printf 'a\0b\0' | sed -z -n '1h;$G;p'` 输出 `61 00 62 00 61 00`）。已将 `C_HOLD_APPEND` 与 `C_GET_HOLD_APPEND` 的分隔符改为 `r.term`，普通模式保持 `\n` 不变，`-z` 行为与 GNU 一致。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_525(&mut h)` 调用，新增 26 项（setup 与 25 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4063 checks, 0 failures`（上批 4037，`/tmp/sel525_run.log`）。
  - 用例覆盖：`W` 基本首行写、未命中地址清空旧目标、无结尾换行输入、空行写终止符、`1h;2{G;W}` 多行 pattern 只写首行、`-z` 写 `\0`、`W` 与 `w` 同文件共享顺序、目标为目录 rc=4；`R` 单次/每行/范围读取、`-n` 下仍有输出、缺失文件静默、空文件、无结尾换行文件拼接、同文件两条命令共享游标、`R` 与 `r` 输出顺序、无结尾换行输入补分隔符、`-z` 整段读取、`-i` 两文件各自从首行读、目录错误 rc=4、未命中目录不报错、缺文件名 rc=1；`-z` hold `G`/`H` 字节级校验（`od -An -tx1`）；期望与宿主 GNU sed 8.32 实跑逐字节一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan525.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh525_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost525.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4063 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem525.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc525.log`）。

## 已知边界

- `sed` 仍不支持 `e` 执行命令、`n`/`N`/`P`/`D` 多行命令与 POSIX collating locale；`W`/`R` 未对 `/dev/stdout`、`/dev/stderr` 等特殊设备名做特殊处理。
- `R` 以单字节 `read` 循环读取直到分隔符或 EOF，未做缓冲优化；目录错误在首次命中执行时发现并记录，后续同一坏路径命令不再重复报错；缺失文件后续若被创建也不会在同一 sed 进程内重试打开。
- `WTable` 的同目标去重与 `RTable` 的共享游标均按字面文件名匹配，同一文件的相对/绝对不同写法不会合并。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。