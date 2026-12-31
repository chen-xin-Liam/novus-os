# 第 521 批：nsh `sed` 新增分支标签 `:`/`b`/`t`/`T`

## 开工检查

- 开工执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch521.log`，`FETCH_RC=0`），`git rev-list --left-right --count upstream/main...HEAD` 为 `0 81`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 520 批 `777367df7714a704ca4eb18fcd08684d06cb6060`（`nsh: sed 新增 hold space 命令 h/H/g/G/x`）；无冲突、无未推送半成品。

## 修复与功能

### `sed`：分支标签 `:` 与跳转命令 `b`/`t`/`T`

- 文件：`apps/src/shell/sed.rs`（2766 行、87810 B，MD5 `b62c1ab54f08fd1d796781a092c81ac2`）；`scripts/shell-exec-selftest.rs`（8074 行、495397 B，MD5 `9dc0f7053f4eb378d3d63a8f6fb279cd`）。
- 此前脚本遇到 `:`/`b`/`t`/`T` 报 `sed: unsupported command`，需要条件跳转、循环或跳过后续命令的脚本（如 `s/a/A/;t yes;s/.*/no/;:yes;p`、`:loop;s/a/A/;t loop`）无法运行。现按 GNU sed 语义补齐：
  - 命令常量新增 `C_LABEL`（`:`）、`C_BRANCH`（`b`）、`C_BRANCH_T`（`t`）、`C_BRANCH_T_NOT`（`T`）；`SedCmd` 新增 `label_off`/`label_len`/`target`（默认 `NONE16`）。解析器读取标签名时跳过前导空格/制表符、截到 `;` 或换行并去掉尾部空白，空标签的 `:` 直接报 `sed: missing label` rc=1；`b`/`t`/`T` 省略标签时目标为脚本末尾。
  - 脚本解析完成后由 `resolve_labels` 做一遍标签解析：同名 `:` 取首次出现位置（与 GNU 一致），找不到目标时输出 ``sed: can't find label for jump to `NAME'`` 并返回 rc=4；标签解析发生在输入加载与 `-i` 原地编辑之前，因此坏标签不会改动文件。
  - `run_script` 每行新增 `subst_flag`：`s///` 成功时置位；`t` 在标志为真时跳到目标并清除标志；`T` 在标志为假时跳到目标并清除标志，即使标志为真而未跳转也会清除标志（与 GNU `sed 's/a/A/;T end;t end;s/.*/fall/;:end'` 实测一致）。无条件 `b` 直接跳转且不改写替换标志；分支可以向前/向后跳转，跳至脚本末尾时跳过后续命令但保留自动输出规则（`sed 'b;p'` 仍输出当前行，`sed -n 'b;p'` 不输出）。
  - 标签与分支命令支持普通行地址/范围地址/`!` 否定、空标签（跳至末尾）、带空白标签、`-n` 自动输出抑制、多文件共享脚本以及 `-i` 原地编辑；`b/t/T` 与 `:label` 共用标签比较逻辑。
- 模块顶部文档同步支持列表，把 `:`/`b`/`t`/`T` 从“不支持”移到已支持命令，并保留未支持的 `r`/`w`/`e`、`{...}` 命令组与 collating locale 说明。

## 验证

- `scripts/shell-exec-selftest.rs`：main 增加 `test_shell_posix_521(&mut h)` 调用，新增 23 项 `h.expect`（setup 与 22 项断言）；`bash scripts/shell-exec-selftest.sh`：`SEL_RC=0`、`[SHELL-EXEC-TEST] 3963 checks, 0 failures`（上批 3940，`/tmp/sel521_run2.log`）。
  - 用例覆盖：`s/a/A/;t yes;s/.*/no/;:yes;p` 条件分支、`:loop;s/a/A/;t loop` 循环替换、`t` 跳转后清除标志、`t` 落空进入后续标签、无标签 `t` 跳末尾、`T` 未替换时分支、`T` 执行后清除 `t` 标志、无标签 `T`、`b;p` 自动输出与 `-n 'b;p'` 抑制、`:a;p`、按行地址 `2b` 跳过、否定 `2!b`、标签前后空白、文件输入条件分支、`-i` 原地编辑使用分支、缺失标签（`b`/`t`/`T`）rc=4 文案、`-i` 下缺失标签不修改原文件、`:` 缺标签 rc=1；关键分支/循环期望与宿主 GNU sed 8.32 实跑逐字节一致。
- `bash scripts/shell-scan-selftest.sh`：`SCAN_RC=0`、`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`/tmp/scan521.out`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：`BUILD_RC=0`，仅既有 5 条未读赋值警告（`/tmp/nsh521_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`CHECKHOST_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost521.log`）；其中 `out/ci/host/shell-exec-selftest.sh.log` 为 `3963 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem521.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc522.log`）。

## 已知边界

- `sed` 仍不支持 `r`/`w`/`e` 命令、`{...}` 命令组与 POSIX collating locale；标签查找为线性扫描且同名标签取首次出现（GNU 对重复标签会警告并取后者，本批未实现诊断）。
- 无标签跳转目标固定为脚本末尾，行为与 GNU 一致；标签名限制在 u16 偏移范围内（脚本整体上限 8192 字节）。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。`nsh awk` 仍缺。