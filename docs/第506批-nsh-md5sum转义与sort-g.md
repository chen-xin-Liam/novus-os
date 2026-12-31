# 第 506 批：nsh 补齐 md5sum 转义/`-z`、校验和与 sort 的 `--help`/`--version`，新增 `sort -g`，修复 `sort -c` 漏整行比较

## 开工检查

- 开工先执行 `GIT_SSH_COMMAND='ssh -i /home/user/.ssh/id_ed25519_zcy -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o BatchMode=yes -o ConnectTimeout=20' git fetch upstream main`（`/tmp/fetch506.log`，`FETCH_RC=0`），再比对 `git rev-list --left-right --count upstream/main...HEAD` 得到 `0 66`；`upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，**上游 main 无新提交**，无需合并。
- 开工前 `git status --short` 为空，HEAD 为第 505 批 `31176e13f41fa15885811de47d3055644e44e0b7`（`nsh: 新增 xargs 内建`）。最近提交：`31176e1 xargs`、`e9a0695 sed`、`a41780c join`。

## 修复与功能

### 1. `md5sum`：补 `-z/--zero` 与 GNU 文件名转义/转义解码，补 `--help/--version`

- 文件：`apps/src/shell/md5sum.rs`（872 行、25594 B，MD5 `61de6a5429cb2ba6b223b8abbbe3b5ab`）。
- 真实缺陷：之前只有 `sha256sum` 实现了 `-z` 和文件名转义；`md5sum` 对含反斜杠/换行的文件名直接原样输出，既不符合 GNU 输出格式，也会产生有歧义的清单行，且 `md5sum -c` 无法解码带前导反斜杠的转义清单（含反斜杠的文件之前无法通过自身清单校验）。现在与 GNU 和本 shell 的 `sha256sum` 对齐：
  - `-z/--zero`：每个摘要行以 NUL 结尾；`--tag`/`-b` 组合同样改为 NUL 结尾；`-z` 下禁用文件名转义；
  - 普通输出和 `--tag` 输出中，文件名含 `\` 或换行时在整行前加 `\`，名字内 `\` 输出为 `\\`、换行输出为 `\n`；
  - `md5sum -c` 支持解码前导 `\` 清单行的 `\\`/`\n` 转义（未知转义保留反斜杠，与 GNU 一致），经典行与 BSD tag 行都支持；
  - `-c` 与 `--tag` 冲突报 `md5sum: the --tag option is meaningless when verifying checksums`（rc=1），`-c` 与 `--zero` 冲突报 `md5sum: the --zero option is not supported when verifying checksums`（rc=1），与 GNU/`sha256sum` 一致；
  - 新增 `--help`（含用法行与选项说明，rc=0）和 `--version`（`md5sum (Novus OS nsh) 1.0`，rc=0）；未知选项仍保持既有 rc=2 + usage 行为。

### 2. `sha256sum`：补 `--help/--version`

- 文件：`apps/src/shell/sha256sum.rs`（780 行、22721 B，MD5 `6005ff42a5a87bffb894c7e4029d6016`）。
- 支持 `--help`（用法行 + 选项说明）和 `--version`（`sha256sum (Novus OS nsh) 1.0`），返回 0；已有 `-z`/转义/校验逻辑保持不变。

### 3. `sort`：新增 `-g/--general-numeric-sort`、`--help/--version`，修复 `sort -c` 漏整行比较

- 文件：`apps/src/shell/sort.rs`（1620 行、45185 B，MD5 `40af3e82a62f8cd6c164559556fdd2cd`）。
- 新增 `-g/--general-numeric-sort`（全局及 `-k` 键内 `g` 修饰符）：
  - 解析可选前导空白/正负号、十进制小数、`e/E` 指数（不完整指数按 GNU 仅解析已出现数字部分）、`0x`/`0X` 十六进制浮点与 `p/P` 指数、`inf`/`infinity`、`nan`（大小写不敏感）；
  - 排序等级与 GNU 8.32 对照：无法解析的串 < `nan` < `-inf` < 有限值 < `+inf`；数值相等时默认走整行字典序，`-s` 保持输入顺序，`-u` 按数值相等去重；
  - 与 `-n` 互斥，后出现的选项生效；`-k2,2g` 局部键同样生效。
- 修复真实缺陷：`sort -c/-C` 之前只比较键，不比较整行（last-resort comparison），导致 `printf 'a\nA\n' | sort -fc` 错误返回 0，而 GNU 返回 1 并报 `disorder: A`。现在非 `--stable` 时按键相等后再做整行字节比较（`-r` 时同步反转），`--stable` 才跳过；旧用例已按 GNU 修正，并补 `sort -fs -c` 的稳定模式用例。
- 新增 `--help`（用法行 + 选项说明）和 `--version`（`sort (Novus OS nsh) 1.0`），返回 0；`--help=1`/`--general-numeric-sort=1` 按既有风格报不允许参数（rc=2）。

## 验证

- `scripts/shell-exec-selftest.rs`（7172 行、432967 B，MD5 `a1beca9481e0673d78032c37ce9d7284`）：新增 `test_shell_posix_506`（行 7102，44 项 `h.expect`），并在既有 sort 检查用例中把旧的错误期望拆为 2 项，总计新增 45 项；最终 `3514 checks, 0 failures`（上一批 3469 项；`/tmp/sel506_run2.log`）。
  - md5sum：`-z`/`--zero`/`--tag -z`/`-bz`/stdin/选项顺序、反斜杠文件名普通/tag/binary/`-z` 输出、含反斜杠文件清单自身校验通过、错误摘要校验、`--tag -c` 与 `-c -z` 冲突、`--zero=1`、`--help`/`--version`/选项后 `--version`；
  - sha256sum：`--help`/`--version`/选项后 `--version`；
  - sort：`-g` 基础/长选项/反序/非法串/`1abc`/`.5`/`+5`/`5.`/`1e`/`1e+2`/负十六进制/数值相等字典序/`-s` 稳定/`-u` 去重/`-k2,2g`/`-c` 与 `-C`/`-n -g` 与 `-g -n` 互斥/`--help`/`--version`/参数错误。
- 子集核心输出先用宿主 GNU coreutils 8.32 `LC_ALL=C` 对照（包括 `md5sum -z`/反斜杠转义与 `sort -g` 的特殊值顺序、`sort -g -c`、`sort -fc`）。
- nsh release 构建（`cargo build --release --target x86_64-unknown-none --bin nsh`）：最终 `BUILD_RC=0`（`/tmp/nsh506_build_final2.log`），仅 5 条既有未读赋值警告 + 汇总，无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan506.out`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=/home/user/.cargo/bin/rustc make HOSTCC=/tmp/ccwrapbin/cc check-host`：`MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost506.log`），其中 `shell-exec-selftest.sh` 通过且为 `3514 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem506.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc506.log`）。

## 已知边界

- `sort -g` 使用 `f64` 近似计算，长尾小数/超范围指数与 GNU `long double` 极值边界可能有 1 ulp 级差异；未实现 `-h/--human-numeric-sort` 和 `-V/--version-sort`。
- `sort --help` 为本实现支持的选项摘要，不逐字节复制 GNU 文案；`md5sum` 未知选项诊断仍沿用既有 rc=2 + usage（GNU 为 rc=1 + `Try ... --help`）。
- `md5sum -c -z` 按 GNU 语义直接拒绝（校验清单本身仍按换行分帧）；`md5sum`/`sha256sum` 对超长清单行的 2048 B 上限、常见诊断文案保持既有边界。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。上一批 #505 已交付、等待验收；nsh `awk` 仍缺。
