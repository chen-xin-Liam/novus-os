# 第 523 批：nsh `sed` 新增 `r` 文件追加命令

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch523.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 83`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 522 批 `0f1e7da2903131435d85bedeaf3d205e7a87ea58`（`nsh: sed 新增 {...} 命令组`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`r` 文件追加命令

- 文件：`apps/src/shell/sed.rs`（2923 行、93932 B，MD5 `2c42ed62cb68814e521968ad7e970883`）；`scripts/shell-exec-selftest.rs`（8168 行、501579 B，MD5 `f4406f28c3b1b4fc5a762a0f6664d054`）。
- 此前脚本遇到 `r` 报 `sed: unsupported command`，`sed '1r file'` 这类“在匹配行后插入文件内容”的典型用法无法运行。现按 GNU sed 语义补齐：
  - 新增命令 `C_READ`；解析 `r` 后跳过前导空格/制表符，读取到行尾并去除尾部空白（含 `\r`）作为文件名，文件名内部空格保留；缺少文件名报 `sed: missing filename in r/R/w/W commands` rc=1；文件名后的分号按 GNU 行为视为文件名的一部分，不拆成下一条命令。
  - `r` 与 `a` 共用周期末 pending 队列，按命令执行顺序排列；自动输出（`-n` 时跳过）之后先处理 `a` 文本再按序处理 `r`；`r` 在 `d`/`q`/`Q` 结束当前周期的命令之后不会被排队。
  - 运行 `r` 时通过 `shell.abs_path` 解析相对/绝对路径（含空格文件名），使用 `fs::stat` 判断不存在则静默忽略（与 GNU 一致）；目标是目录时输出 `sed: read error on NAME: Is a directory` 并记录最终 rc=4；其他文件按 1024 字节分块循环读完整文件后写入输出，支持大文件、空文件与无结尾换行的文件。
  - 输出衔接对齐 GNU：当上一段输出尚未以分隔符结束时，非空 `r` 内容前先补一个分隔符（如 `printf 'a' | sed '1r f'` 输出 `a\nX\nY\n`）；`r` 文件内容无结尾换行时其后紧接着的输入行直接拼接（如 `a\nXb\nc\n`），与 GNU sed 逐字节一致；空文件不改动输出状态；`r` 写入同样经过 `FdSink`，在 `-i` 原地编辑时写入临时文件，随后随重命名落盘。
  - `r` 支持普通行/`$`/范围/`!` 地址、与分组 `{}`、`s///`、`p`、`a`、`-n`、`-i` 组合；`run_script` 增加 `shell` 参数以解析命令内路径，普通与原地模式共用。
- 模块顶部文档同步把 `r` 列入已支持命令，未支持列表更新为 `w`/`e` 与 POSIX collating locales。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_523(&mut h)` 调用，新增 24 项（setup 与 23 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4014 checks, 0 failures`（上批 3990，`/tmp/sel523_run2.log`）。
  - 用例覆盖：`1r`、`$r`、`-n` 下仍输出追加内容、范围 `1,2r` 配合 `p`、否定地址 `2!r`、管道输入；无结尾换行的输入行补分隔符、无结尾换行文件直接拼接、空文件、缺失文件静默忽略、带空格路径、前导/尾部空白裁剪、分号作为文件名一部分；同一行多个 `r` 顺序、`a` 与 `r` 两种先后顺序、`p` 后接 `r`、`d` 删除行不触发 `r`；在 `{}` 分组内配合 `s///`、`-i` 原地编辑追加文件内容；缺失文件名 rc=1 文案、目标为目录 rc=4 文案；关键输出期望与宿主 GNU sed 8.32 实跑逐字节一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan523.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh523_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost523.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4014 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem523.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc523.log`）。

## 已知边界

- `sed` 仍不支持 `w`/`W` 写文件、`e` 执行命令、`R` 逐行读文件、`n`/`N`/`P`/`D` 多行命令与 POSIX collating locale；`r` 不处理 `/dev/stdin` 特殊文件名，非目录的打开/读失败按静默跳过或通用 `read error on NAME` 处理。
- `r` 读取失败时错误提示写入与 stdout 同一 Sink（顺序固定在自动输出之后），与 GNU stderr 无缓冲的终端交错顺序可能不同，但返回码与文案一致。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。