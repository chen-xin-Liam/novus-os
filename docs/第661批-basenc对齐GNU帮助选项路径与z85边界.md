# 第 661 批：basenc 对齐 GNU 8.32 帮助、长选项、路径诊断与 z85 边界

## 上游同步

- 开工执行 `git fetch upstream main`（SSH 密钥 `~/.ssh/id_ed25519_zcy`），`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并；收尾前再次 fetch 仍为 `0`。
- 起点 HEAD 为第 660 批提交 `65aa07285f3e09753db1cab037706a2a447bf8b9`。

## 本批方向

本机 `/usr/bin/basenc` 属于 GNU coreutils 8.32（`src/basenc.c`，`BASE_TYPE=42`），覆盖 base64/base64url/base32/base32hex/base16/base2msbf/base2lsbf/z85 八种编码。第 660 批只对齐了独立编译的 base32/base64，`basenc` 自身仍有多处可复现差异：`--help` 缺 GNU 页脚且多处行首空格丢失；长选项表顺序与 GNU 不一致，`--=x` 不报歧义，`--base6=x` 只给选项名不保留原参数体，`--help`/`--version` 延迟退出会误报后续选项；额外操作数未按 GNU `quote()` 引用；路径用 `Shell::abs_path` 归一化，缺 `quotef` 和 `f/`、`f/.`、`f/..` 校验；base16/base2 在 `-i` 下错误忽略 `=`；z85 解码未检测超过 32 位溢出；z85 宽行换行边界偶发多出空行。本批按 GNU 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/basenc.rs`（965 → 997 行，MD5 `f930bb54444734928a3437e9e9d9db73`）

- **完整 GNU 帮助与选项表**：
  - `HELP` 改为原样字节常量，补齐 GNU 在线帮助、翻译报告、完整文档与 info 页脚，修正行首空格；`basenc --help` 输出 1743 字节、MD5 `bc1c5a73df90933c7061e8ea08a5fbf9`，与本机 GNU 8.32 `LC_ALL=C` 输出逐字节一致；`--version` 保留 nsh 品牌串。
  - `NAMES` 按 GNU `long_options` 顺序排列为 decode、wrap、ignore-garbage、base64、base64url、base32、base32hex、base16、base2msbf、base2lsbf、z85、help、version（13 项）。
  - `parse_long`：空前缀 `--=`/`--=x` 报 13 项完整歧义候选；`--b` 报 7 项 base 系列候选；歧义与未知选项保留完整 `--body`（含 `=值`）；无参数选项带值时报规范名；唯一前缀与精确匹配保持 GNU 语义。
  - `--help`/`--version` 改为解析循环内立即输出退出，去掉延迟标志：`--help --bogus`、`--help -w` 先输出帮助，`--bogus --help` 报未知选项，`--help=1`/`--version=1` 先拒绝参数。
  - 额外操作数改用 `cut::quote_to` 引用，覆盖空名、空格、单引号、反斜杠、换行等特殊字符。
- **路径与诊断**：
  - 复用 `csplit::input_operand_path` 做词法路径校验，不使用 `Shell::abs_path` 归一化；缺失、空名、特殊文件名等用 `cut::put_filename`（`quotef`）引用并通过 `errno_text` 输出 `No such file or directory`；`f/`、`f/.`、`f//`、`f/..`、`f/nope` 报 `Not a directory`；目录报 `basenc: read error: Is a directory`；`d/../f` 与 `./f` 正常工作。
- **编码/解码语义**：
  - base16 与 base2 的 `-i`（ignore-garbage）路径不再忽略 `=`：遇 `=` 返回解码错误并输出 `basenc: invalid input`，与 GNU 保留 `=` 后由解码器拒绝的语义一致；其他非法字符仍按 `-i` 忽略。
  - z85 解码累加改用 `u64`，五字符块计算超过 `u32::MAX` 时判 `invalid input` 且不输出该块（例如 `#0000`、`$0000`、`%zzzz` 均报错，`%0000` 正常解出 `ff 22 80 b2`）。
  - `Z85Encoder` 宽行换行不再经 `push('\n')` 触发缓冲边界分支，改为必要时 flush 后直接追加 `\n` 并清零列计数，修复换行处偶发额外空行。

### `scripts/shell-exec-selftest.rs`（21003 → 21097 行，MD5 `257d344698df59ef3e21bce66027475a`）

- 新增 `test_shell_posix_661_basenc_gnu_parity` 87 条 `expect` 断言（含 setup），总计 checks 由 10871 增至 10958：帮助完整 MD5/字节数/页脚/前缀缩写、帮助与版本立即退出、参数拒绝与前后顺序、空前缀及前缀歧义候选顺序、未知长选项带等号、多编码 last-one-wins、缺失编码与额外操作数引用、wrap 边界与溢出、路径缺失/非目录/目录/规范化/特殊文件名引用、z85 换行精确输出、z85 溢出边界、base16/base2 `-i` 保留 `=` 报错、base2 八字节解码。
- 既有 basenc 用例预期未改动。

## 验证

- GNU 8.32 差分矩阵 1491 项：1487 项逐字节一致，仅 4 项为 `--version` 类 nsh 品牌串差异（`TOTAL 1491 BRAND_ONLY 4 OTHER_DIFFS 0`）；覆盖八种编码的编码/解码、空输入与不同长度、换行、非法字符、`-i`、wrap 边界、z85 溢出边界、帮助/版本、全部长短选项/前缀/歧义/顺序、多编码 last-one-wins、路径/引用/额外操作数。
- 探针重建 exit=0；release 构建 exit=0，仅既有 5 条 lib warning（dot、ifs_len、in_word、item_len、on）。
- shell-exec 10958 checks 0 failures；shell-scan 196/0；check-host exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS；check-memcalls 13/13；check-proccalls 46/46。
- 本批无 UI 改动，未做 QEMU 截图。

## 边界

- `--version` 保留 nsh 品牌串；帮助固定按 GNU `LC_ALL=C` 输出。
- 路径解析基于 `csplit::input_operand_path` 与 VFS stat 模拟，打开失败按 `EACCES`、读取失败按 `EIO`，不模拟 Linux 全部 errno、权限与符号链接。
- nsh 单参数 255 字节上限使超长 base2 解码输入不能整体放进命令行；差分矩阵中 base2 解码长数据项跳过，八字节解码由 selftest 覆盖。
- Linux 环境不具备 Windows 构建脚本、EFI/ISO、EFI MD5 与 GPG 签名验证条件。
