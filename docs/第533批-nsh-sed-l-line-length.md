# 第 533 批：nsh `sed` 新增 `l` 转义列举命令与 `-l`/`--line-length` 行宽选项

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch533b.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 93`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 532 批 `92433f3aca2880afba25ad32c1812a196bf2eb55`（`nsh: sed 新增 --sandbox 与 -u/--unbuffered`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：新增 GNU `l` 列举命令

- 文件：`apps/src/shell/sed.rs`（3867 行、125489 B，MD5 `04795f075d2e973ff793dc59c3a2c6d5`）；`scripts/shell-exec-selftest.rs`（8683 行、539612 B，MD5 `8c10d4ec119bcb04086a98a1c9d9c9af`）。
- 新增命令类型 `C_LIST=34` 与解析分支：`l` 支持地址、范围、`$`、否定、命令组、`-n`、`-z`、`-e`、`-f`、`-s`、`-i` 与 `--sandbox`，并支持命令内可选行宽 `l N`、`lN` 与多余空格（`l  20`）。
- 新增 `emit_list` 按字节转义输出：反斜杠输出 `\\`，0x07/0x08/0x09/0x0a/0x0b/0x0c/0x0d 分别输出 `\a`/`\b`/`\t`/`\n`/`\v`/`\f`/`\r`，可打印 ASCII 0x20..0x7e 原样，其余字节输出三位八进制 `\ooo`；内容末尾输出 `$` 加当前记录终止符（普通模式换行、`-z` 为 NUL）。
- 行宽换行按输出 token 长度（字面 1、双字符转义 2、八进制 4）计算：宽度为 0 或负数时不换行，默认全局宽度 70；当 `width != 0 && col + tlen >= width` 时先输出反斜杠加当前终止符并重置列计数，再输出该 token；末尾 `$` 不参与换行判断。`SedCmd.line_len` 以 `u32::MAX` 为继承全局宽度哨兵，`l 0` 可覆盖为不换行。
- 与既有输出状态 `OutState` 协同：前一条 `p` 在无结尾换行记录上未输出终止符时，`l` 先补当前终止符再输出列举行；`l` 结束后自动输出仍按原规则继续，保持与 GNU `printf 'abc' | sed -n 'p;l'`、`l;p`、`sed l` 一致。

### `sed`：新增 `-l` / `--line-length` 全局行宽选项

- 短选项支持 `-l 20`、`-l20`、组合短选项 `-nl 20` / `-nl20`；长选项支持 `--line-length 20` 与 `--line-length=20`；新增 `parse_line_len` 按 atoi 风格解析符号和数字，`0`、负数或非数字前缀按不换行处理；缺少参数时返回 rc=1 并输出与既有选项一致的 `sed: option requires an argument -- 'l'` / `sed: option requires an argument`。
- 命令内 `l N` 优先于全局 `-l N`，全局 `-l` 优先于默认宽度 70。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_533(&mut h)` 调用，新增 `test_shell_posix_533` 62 项（含 setup）。
  - 覆盖：基本 `l` 与自动输出、空 pattern、空输入、`\t`/`\\`/`\a`/`\b`/`\f`/`\r`/`\t`/`\v`/`\n`/八进制、NUL 字节 pattern、可打印 ASCII 边界、宽 1/2/3/4/5 精确换行、默认 70 列长行、转义 token 计长、`-l` 短/长/附着/组合/负数/0/非数字、`l N` 覆盖、`l` 与 `p` 顺序及无结尾换行补终止符、地址/范围/`$`/正则/否定、`N` 嵌入换行、`-z` NUL 终止与换行、`-e` 多表达式、`--sandbox`、`-s` 多文件、`-f` 脚本、`-i` 原地写回、缺少选项参数报错；期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4336 checks, 0 failures`（上批 4274，`/tmp/sel533_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh533_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan533.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost533.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4336 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem533.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc533.log`）。

## 已知边界

- `l` 按字节并采用 C locale 口径转义，未实现 locale 下多字节可打印字符判定；未复刻 GNU `l` 尾随非法字符的精确报错（如 `l x` 的 extra characters）。
- 继续缺少 `sed` 的 `--debug`、`--follow-symlinks` 与 POSIX collating locale；`nsh awk` 仍缺。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
