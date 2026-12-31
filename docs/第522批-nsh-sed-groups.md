# 第 522 批：nsh `sed` 新增 `{...}` 命令组

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch522.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 82`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 521 批 `1635d0549bb47cfc74f1092535deb43de5118d3f`（`nsh: sed 新增分支标签 :/b/t/T 与条件跳转`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：`{...}` 命令组

- 文件：`apps/src/shell/sed.rs`（2837 行、90230 B，MD5 `036101af29d7fb920e67daff19623ae4`）；`scripts/shell-exec-selftest.rs`（8122 行、498588 B，MD5 `9de3b34dfd857833e808b1b3cb7f299c`）。
- 此前脚本遇到 `{`/`}` 报 `sed: unsupported command`，地址作用于多条命令时无法使用 `1,2{...}`、嵌套条件或分组删除/替换。现按 GNU sed 语义补齐：
  - 命令常量新增 `C_BLOCK_OPEN`（`{`）、`C_BLOCK_CLOSE`（`}`）；`SedCmd` 新增 `depth` 字段，`ParseCtx` 维护 `group_depth`。解析 `{` 时记录当前外层深度后递增；解析 `}` 时要求当前在组内且不接受任何地址/否定（报 `` `}' doesn't want any addresses``），空栈报 `unexpected `}'`，脚本结束仍有未闭合 `{` 报 `unmatched `{'`；两种错误均 rc=1。
  - 标签解析（`:`/`b`/`t`/`T`）终止条件补齐 `{`/`}`，使 `b done}` 与 `:foo{p}` 这类紧邻花括号的写法正确拆分为标签与命令，与 GNU 实测一致。
  - `run_script` 每行维护 `grp_active` 栈与 `gdepth`：`{` 在外层组处于激活状态时计算自身地址/范围/`!`，否则直接压入 false 且不推进内层范围状态；组内命令仅在父组激活时才求值自身地址，因此外层范围未选中时内层地址与 `in_range` 不被触发；`}` 无条件弹栈；支持任意嵌套与同一行多条命令。
  - 分支跨组跳转通过 `jump_group_stack` 按目标命令的 `depth` 截断或补齐组栈：跳出/跳入命令组、组内循环、`t` 成功后跳出组均能正确处理，后续行从空组栈正常开始；`-n`、`-i` 原地编辑、hold space 与已有命令全部可组合使用。
- 模块顶部文档同步把 `{...}` 从“不支持”列表移入已支持命令。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_522(&mut h)` 调用，新增 27 项（setup 与 26 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3990 checks, 0 failures`（上批 3963，`/tmp/sel522_run2.log`）。
  - 用例覆盖：行/范围/否定/正则地址组（`1,2{p}`、`1,2!{p}`、`2{p}`、`1!{p}`、`/b/{p}`、`/a/,/b/{p}`、`/a/!{p}`）、组内 `s`、`1,2{d}` 删除、组后仍有命令、嵌套组与否定、外层范围+内层行地址/内层范围、同行多命令 `1{p;d}`、`b` 从组外跳入组内标签、组内 `t loop` 循环、`b`/`t` 跳出组后后续行正常、`-i` 原地删除前两行、`-i` 嵌套组内替换并打印、未闭合 `{`/多余 `}`/单独 `}`/给 `}` 加地址四类诊断；关键脚本输出与宿主 GNU sed 8.32 实跑逐字节一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan522.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh522_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost522.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3990 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem522.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc522.log`）。

## 已知边界

- `sed` 仍不支持 `r`/`w`/`e` 命令、`n`/`N`/`P`/`D` 多行命令与 POSIX collating locale；组内 `a/i/c` 文本跨行与 `}` 的极端歧义未逐一覆盖。
- 分支跳入未执行过的组时按“外层组均为激活”补齐组栈（覆盖 GNU 可用的 `b in; { :in; p; }` 场景），但不支持复杂多分支逆向重建范围状态。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。