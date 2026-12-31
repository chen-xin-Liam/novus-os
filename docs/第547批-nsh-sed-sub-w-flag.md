# 第 547 批：nsh `sed` 支持 `s///w filename` 写文件标志

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch547.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 107`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 546 批 `2cd63204508c0d17e8f8584bcfbe0ba65b2d3b4c`（`nsh: sed 方括号表达式支持 [.c.] 与 [=c=]`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`s///` 旗标 `w` 后接文件名

- 文件：`apps/src/shell/sed.rs`（4494 行、149014 B，MD5 `5cce97f9665077644ac5fd7c0806cb85`）；`scripts/shell-exec-selftest.rs`（9440 行、587415 B，MD5 `23e1d885378272fa861de229956d57a5`）。
- 修复前 `s///` 旗标只接受 `g/p/i/I/m/M/e/数字`，遇到 `w` 报 `unknown option to \`s'`，GNU 的 `s/a/X/w outfile` 不可用。
- `SedCmd.flags` 新增 bit5（`w` 标志），`text_off`/`text_len` 在 `C_SUB` 中保存输出文件名。解析到 `w` 时：`--sandbox` 下报 `e/r/w commands disabled in sandbox mode`；跳过 `w` 后的空格/制表符；文件名读到行尾（与 GNU 一致，`;` 与尾部空格属于文件名，如 `w out;p` 写入文件 `out;p`）；文件名为空报 `missing filename in r/R/w/W commands`。
- `WTable::open_all` 现在同时为 `C_WRITE`、`C_WRITE_FIRST` 以及带 bit5 的 `C_SUB` 打开文件，沿用同一文件名去重表：多个 `s///w` 与 `w` 命令指向同一文件时只 `O_TRUNC` 打开一次，写入按命令执行顺序交错追加。
- `C_SUB` 替换成功（非 `Some(false)`）后，若带 `w` 标志且文件已打开，把当前 pattern space 写入文件，`r.nl` 为真时补记录终止符（`-z` 下为 `\0`）；无匹配行不写；即使无任何行匹配也会在启动时截断目标文件；写入失败置 `runtime_rc=4`。`p`、`e`、`-n`、`-i`、`-z` 与 `w` 标志独立生效。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_547(&mut h)`，新增 `test_shell_posix_547` 21 项（含 setup），期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照（`/tmp/sel547_run.log`）。
  - 覆盖：`-n` 仅写文件不输出、自动打印同时写文件、`p` 标志双写、`g` 写最终结果一次、无匹配行不写、无匹配时预置文件被截断为空、无尾换行输入不补换行、`-E 's/(a)(b)/\2\1/w'`、`I` 忽略大小写、数字标志 `s/a/X/2w`、两条 `s///w` 共享同一文件、`s///w` 与 `1w` 共享同一文件、尾部空格文件名、分号文件名 `semi;p`、`-z` NUL 记录写 `X\0`、`-i` 原地修改同时写文件；3 项诊断（缺文件名 rc=1、`--sandbox` rc=1、目录不存在/目标为目录 rc=4 及 GNU 同文本错误）。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4755 checks, 0 failures`（上批 4734，`/tmp/sel547_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh547_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan547.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost547.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4755 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem547.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc547.log`）。

## 已知边界

- 受既有脚本上限约束：最多 `MAX_CMDS=64` 条命令、`MAX_WFILES=64` 个写文件；单次替换输出仍受 16384 字节 pattern space 上限限制。
- 替换旗标 `e` 与 `w` 同时出现时按本实现先执行 `e` 再写文件；未逐项对照 GNU 在该组合下的未文档化顺序。
- 仍缺 `--debug`、`--follow-symlinks` 与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。