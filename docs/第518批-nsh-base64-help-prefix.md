# 第 518 批：nsh `base64` 补齐 `--help`/`--version` 与长选项唯一前缀匹配

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch518.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 78`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 517 批 `c030f9b04a1dfe8304c41b412b8b828b62b2b32d`（`nsh: od 实现 --traditional 旧式偏移/标签与过时短格式别名`）；无冲突、无未推送半成品。

## 修复与功能

### `base64`：新增 `--help` 与 `--version`

- 文件：`apps/src/shell/base64.rs`（508 行、16197 B，MD5 `ece6e11ffa4b316c6cb0a8a2a01c238a`）；`scripts/shell-exec-selftest.rs`（7948 行、487185 B，MD5 `08b27566233da98e7c83cc6ef3348a50`）。
- 此前 `base64 --help`/`--version` 均被当作未知长选项，返回 rc=2；现按 GNU coreutils 8.32 `base64` 的选项表与帮助文本补齐：
  - `--help`（及唯一前缀 `--h`）输出规范 `Usage: base64 [OPTION]... [FILE]`，列出 `-d/--decode`、`-i/--ignore-garbage`、`-w/--wrap=COLS`、`--help`、`--version` 说明，并保留 RFC 4648 与非法字符恢复说明段；返回 rc=0。
  - `--version`（及 `--v`）输出 `base64 (Novus OS nsh) 1.0\n`；返回 rc=0。
  - 与 GNU 一致，`--help`/`--version` 跳过输入文件打开与操作数数量校验：`base64 --help /nope518`、`base64 /nope518 --help`、`base64 --help /b518 /b518`、`base64 --version /b518 /b518` 均输出帮助/版本并 rc=0；额外操作数改为延迟到帮助/版本检查后再报错，原有 `extra operand` 的错误文案与 rc=1 保持不变。`base64 --help=1` 等带参数形式仍报 `option '--help' doesn't allow an argument` 并 rc=2。

### `base64`：长选项唯一前缀匹配

- 新增 `LONG_OPTS` 表（`decode`、`ignore-garbage`、`wrap`、`help`、`version`）与 `resolve_long`，接受 GNU getopt_long 风格的唯一前缀：`--dec`/`--d`（解码）、`--i`/`--ign`（忽略垃圾）、`--w`/`--wr`（换行宽度，支持 `=N` 与分写参数）、`--h`（帮助）、`--v`（版本）。
- 匹配后统一使用规范长选项名生成诊断：`--de=1` 报 `option '--decode' doesn't allow an argument`、`--ver=1` 报 `option '--version' ...`、`--w` 缺参数报 `option '--wrap' requires an argument`；未知选项如 `--x` 仍按既有 nsh 文案报 `unrecognized option '--x'` 并 rc=2，`--` 之后的 `--help` 仍作为文件名处理。
- 模块顶部文档同步说明唯一前缀与帮助/版本绕过输入处理。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_518(&mut h)` 调用，新增 26 项 `h.expect`（setup 与 25 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3899 checks, 0 failures`（上批 3873，`/tmp/sel518_run2.log`）。
  - 用例覆盖：`--help` 首行与 decode/ignore/wrap/help 说明行 grep、`--help`/`--version` 在缺失文件/操作数在前/额外操作数时均 rc=0、`--version` 文本、`--dec`/`--dec --i`/`-d --ign` 解码、`--wr=4`/`--w 4` 换行、`--h`/`--v`、编码后 `--d` 往返；`--help=1`/`--ver=1`/`--de=1`/`--w` 规范名诊断、未知 `--x` 与 `-- --help` 文件名边界。所有行为均与宿主 GNU coreutils 8.32 `base64` 实跑对照。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan518.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`NSH_BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh518_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost518.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3899 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem518.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc518.log`）。

## 已知边界

- 为兼容第 496 批已锁定的 nsh 错误契约，非法选项/缺参数/额外操作数仍输出 nsh 原有 `usage: base64 ...` 文案与 rc=2/1，未改为 GNU 的 `Try 'base64 --help'...` 文案；本批只补帮助/版本与长选项前缀，不改变既有错误码。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。
