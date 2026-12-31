# 第 545 批：nsh `sed` 支持 GNU 字节转义（`\a`/`\f`/`\v`/`\cX`/`\xHH`/`\oNNN`/`\dNNN`）

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch545.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 105`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 544 批 `e0c2544d5fe2b2df6a5abe600e5ecba8e8049ff1`（`nsh: sed 模式支持 \1-\9 反向引用`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：GNU 字节转义在正则、替换文本与 `y` 命令中生效

- 文件：`apps/src/shell/sed.rs`（4398 行、144491 B，MD5 `9dfb6183108706b6b13f883763b9ceb3`）；`scripts/shell-exec-selftest.rs`（9357 行、581256 B，MD5 `de675ebe9a05d7e5e1c487b45b501c97`）。
- 新增 `gnu_escape(pat, pos)`：`\a`(0x07)、`\f`(0x0c)、`\v`(0x0b)、`\n/\t/\r`；`\x` 后最多 2 位十六进制、`\o` 最多 3 位八进制、`\d` 最多 3 位十进制，至少 1 位有效数字，结果取低 8 位；无有效数字时退化为字面字母 `x`/`o`/`d`；`\cX` 按 `X.to_ascii_uppercase() ^ 0x40` 生成控制字符（`\cA`/`\ca`=0x01、`\cZ`=0x1a、`\c?`=0x7f、`\c1`='q'、`\c_`=0x1f）。
- 正则模式：`compile_re` 先经 `decode_pattern` 做 GNU 预处理（固定 512 字节栈缓冲，无堆分配）。与 GNU 一致，解出的字节直接进入正则语法，因此 `\x2e` 等同 `.`、`\x61*` 等同量词、`\x5b0-9\x5d` 等同 `[0-9]`、`\x5cn` 解码为反斜杠+n 匹配字面 `n`；`\(`、`\+`、`\b`、`\1` 等正则语法转义原样保留。此前 `decode_escape` 只认 `n/t/r`，现在 `\a/\f/\v/\c/\x/\o/\d` 全部生效，并兼容字符类（`[\a]`、`[\x30-\x32]`、`[\o101-\o102]`、`[\d097-\d098]`、`[\cA]`、否定类 `[^\x30-\x39]`）、ERE、`M` 多行（`a\x0ab`）、地址正则、`I/` 忽略大小写、`-i`。
- 替换文本：`append_repl` 除既有 `\U/\L/\u/\l/\E`、`\1`–`\9`、`&` 外，调用 `gnu_escape` 按可变字节数消费 `\x/\o/\d/\c/\a/\f/\v`，输出单字节并继续受大小写转换模式约束（如 `s/./\U\x61/` → `Ab`）。
- `y` 命令：`decode_y` 同步改用 `gnu_escape`，支持 `y/ab/\x41\o102/`、`y/\a\f\v/ABC/`、`y/ab/\cA\cB/`、`y/\d049\d050/AB/`，并保留转义分隔符优先规则。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_545(&mut h)`，新增 `test_shell_posix_545` 53 项（含 setup）。期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照（`/tmp/sel545_run.log`）。
  - 覆盖：模式 `\a/\f/\v` 及 `sed -n l` 回显；`\x` 大小写十六进制、1 位/2 位/混合数字、无 hex 退化为 `x`、不足 2 位时后续字符保留；`\o` 1–3 位、8 不进位截断、超 3 位截断低 8 位、无数字退化为 `o`；`\d` 1–3 位、低 8 位截断（`\d999`=0xe7）、无数字退化为 `d`；`\c` 大写/小写/符号/数字与 `\c?`；字符类转义与范围、否定类；替换文本 `\x/\o/\d/\c/\a\f\v`、反斜杠 `\x5c` 输出、与 `\U` 组合；`y` 的源/目标数字与 `\c` 转义；ERE `\x41+` 与 `I`；`M` 模式 `a\x0ab` 匹配换行；地址 `/\x41/`；转义字面量的大小写敏感与 `I`；`\x2e` 作 `.`、`\x61*` 作量词、`\x5b...\x5d` 作字符类、`\x5cn` 匹配字面 `n`；`-i` 原地替换；非法尾随 `\c` 返回 1 并报 `sed: invalid regular expression`。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4708 checks, 0 failures`（上批 4655，`/tmp/sel545_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh545_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan545.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost545.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4708 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem545.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc545.log`）。

## 已知边界

- 非法尾随 `\c` 在模式中报 nsh 统一的 `sed: invalid regular expression`，未复刻 GNU 的 `Trailing backslash` 及字符偏移；替换文本末尾孤立的 `\c` 暂按字面 `c` 处理。
- 正则预处理使用 512 字节固定缓冲，与脚本正则表达式既有长度上限一致；未支持 POSIX collating locale。
- 仍缺 `--debug`、`--follow-symlinks` 与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。