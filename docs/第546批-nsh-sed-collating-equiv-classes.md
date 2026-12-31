# 第 546 批：nsh `sed` 方括号表达式支持 `[.c.]` 与 `[=c=]`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch546.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 106`；`upstream/main` 仍为 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 545 批 `5fe1a09dba56ea01fb64808c1c60092e5110468c`（`nsh: sed 支持 GNU 字节转义`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：方括号表达式中的 POSIX 排序符号与等价类（C locale）

- 文件：`apps/src/shell/sed.rs`（4453 行、146645 B，MD5 `b0977b191bb1fbc12f4ae41920b3e513`）；`scripts/shell-exec-selftest.rs`（9394 行、584064 B，MD5 `83bf487f32e52e10f8c65f0e0117d0ba`）。
- 修复前 `[[:alpha:]]` 等 `[:class:]` 已支持，但 `[[=a=]]`、`[[.a.]]` 会被当作普通字符 `=./a` 逐个加入集合，导致 `s/[[=a=]]/X/g` 误匹配 `=` 等而非按等价类/排序符号匹配 `a`。
- `ReParser` 新增 `parse_coll_elem(mark)`：在方括号表达式中识别 `[=`…`=]`（等价类）与 `[.`…`.]`（排序符号），要求名称在 C locale 下恰好 1 字节，返回该字节及是否等价类；名称长度为 0 或多于 1 字节时报错拒绝（如 `[=ab=]`、`[==]`、`[.ch.]`、`[.hyphen.]`）。
- `parse_class` 的元素与范围端点均支持上述两种构造：`[[=a=]]`、`[[.a.]]`、`[[.a.]-[.c.]]`、`[[.a.]-c]`、`[a-[.c.]]`、`[[.^.]-[.a.]]`；`[[.].]]` 可匹配 `]`、`[[.-.]]` 匹配 `-`、`[[.*.]]` 匹配 `*`。按 POSIX/GNU 规则，等价类不能作为范围端点，`[[=a=]-c]`、`[a-[=c=]]` 报错；排序符号可作端点。组合 `[=a=][.b.][:digit:]`、否定 `[^[=b=]]`、量词 `[[=a=]]+`/`[[=a=]]\+`、`I` 忽略大小写、地址正则 `/[[=a=]]/` 与 ERE 均生效。
- 模块头注释更新为支持 C locale 下单字节 `[.c.]`/`[=c=]`，明确不支持多字节 collating locale。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_546(&mut h)`，新增 `test_shell_posix_546` 26 项，期望逐项与宿主 GNU sed 4.8（`LC_ALL=C`）实测对照（`/tmp/sel546_run.log`）。
  - 正向 19 项：等价类、排序符号、多元素组合、混合字符类、三类范围端点组合、控制字符范围 `[.^.]-[.a.]`、特殊字符 `]`/`-`/`*`、否定类、数字等价类/排序符号、ERE `+`、BRE `\+`、地址正则、`I`。
  - 负向 7 项：多字节/空名称等价类与排序符号、符号名 `hyphen`、等价类作范围起点/终点、字面量到等价类的范围，全部返回 1 并报 `sed: invalid regular expression`。
- `bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 4734 checks, 0 failures`（上批 4708，`/tmp/sel546_run.log`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh546_build.log`）。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan546.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost546.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `4734 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem546.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc546.log`）。

## 已知边界

- 仅支持 C locale 单字节排序元素与等价类（等价类映射为同一字节）；多字节 locale、多字符 collating element（如 `[.ch.]`）不支持，按 GNU C locale 同样拒绝。
- 非法 collating/范围端点错误统一报 `sed: invalid regular expression`，未复刻 GNU 的 `Invalid collation character`/`Invalid range end` 及字符偏移；未闭合的 `[[=a]` 类模式报同一通用错误。
- 仍缺 `--debug`、`--follow-symlinks` 与 `nsh awk`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。