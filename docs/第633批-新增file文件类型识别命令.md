# 第 633 批：新增 `file` 文件类型识别命令

日期：2026-12-26

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 195`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f093525e68c999be57fbd20420225a1e627b1ca`，本批无新提交需要合并（HEAD 前序为 `bfd1ea9412837838496cd4a2f86587703bb6e1de`）。

## 新增内容

1. **`apps/src/shell/file.rs`**（1486 行，MD5 `f949f88f3e4b1353a6701c0bb6bdeab0`）——GNU `file` 5.41 常用子集的无堆实现
   - **类型识别**（读取每个输入前 4 KiB 进行魔数/文本分析）：
     - 基础：空文件 `empty`（MIME `inode/x-empty`）、单字节 `very short file (no magic)`、目录 `directory`（`inode/directory`）、缺失文件 `cannot open \`name' (No such file or directory)`（rc=0，与 GNU `file` 一致）。
     - 文本：ASCII（`ASCII text`，`us-ascii`）、UTF-8（`Unicode text, UTF-8 text` / BOM 内容非空时的 `UTF-8 (with BOM) text`，`utf-8`）、UTF-16 BOM LE/BE（`Unicode text, UTF-16, little-endian/big-endian text`，`utf-16le`/`utf-16be`）、ISO-8859（`ISO-8859 text`，`iso-8859-1`）、Non-ISO extended-ASCII（`unknown-8bit`）；行尾标注覆盖 LF 正常、无行尾、CR、CRLF 及混排（`with ..., line terminators`），ESC 出现时追加 `with escape sequences`。
     - 二进制魔数：PNG（IHDR 宽高/位深/颜色类型/隔行）、GIF87a/89a（版本/宽高）、JPEG/JFIF（版本/单位/密度/段长）、PDF（版本号）、gzip、bzip2（块大小）、xz（校验类型 NONE/CRC32/CRC64/SHA-256）、ZIP（空包、本地头版本/压缩方法/加密位；要求存在中央目录或 EOCD 索引以防截断头部误判）、POSIX tar（校验 ustar 与头部 checksum）；其他回退 `data`。
     - ELF（32/64 位、LSB/MSB）：解析类型、机器、版本、OSABI、程序头 PT_INTERP/PT_DYNAMIC、节头 SHT_SYMTAB/SHT_DYNAMIC、DT_FLAGS_1(DF_1_PIE)；输出 `pie executable`/`shared object`/`relocatable`/`core file`、`statically linked`/`dynamically linked`、`interpreter ...`、`stripped`/`not stripped`、`no program header`/`no section header`；MIME 区分 `application/x-executable`、`application/x-pie-executable`、`application/x-sharedlib`、`application/x-object`、`application/x-coredump`。
   - **选项**：`-b/--brief`、`-i/--mime`（type+encoding）、`--mime-type`、`--mime-encoding`、`-N/--no-pad`（默认按最长操作数宽度在分隔符后补空格，`-` 以原始长度 1 参与宽度但显示为 `/dev/stdin`）、`-0/--print0`（文件名后写 NUL 再输出 `: `）、`-F/--separator`（紧贴/分离/`=` 形式，支持空串与含空格分隔符）、`-L/--dereference`、`-h/--no-dereference`、`-n/-S/-k/-p` 兼容无操作开关、`-v/--version`、`--help`、`--`；长选项支持唯一前缀与 GNU 歧义候选提示，短选项支持簇与操作数后选项置换。
   - **帮助/错误/退出码**：`--help` 复制 GNU file 5.41 帮助（3196 字节，rc=0）；无参数、未知选项、非法短选项、歧义长选项、给无参选项赋值、缺参输出 GNU 对应诊断与短用法（rc=1）；`-v/--version` 输出 `file (Novus OS nsh) 1.0`（rc=0）；识别成功/缺失文件均 rc=0。
   - **明确拒绝**：libmagic 规则/解压/调试类选项（`-m/-c/-C/-d/-e/-f/-l/-P/-r/-s/-z/-Z` 及 `--magic-file/--uncompress/.../--apple/--extension` 等）返回 `file: option ... is not supported by nsh file` rc=1，不静默误处理。
   - **无堆实现**：全部识别缓冲与描述缓冲均在栈上固定大小（4 KiB/512 字节），不分配堆内存。

2. **注册**
   - `apps/src/shell/mod.rs`（2008 → 2009 行，+1 行，MD5 `aa2d1514a42051b78f261597db854fb5`）：声明 `mod file;`。
   - `apps/src/shell/cmds.rs`（13215 → 13217 行，+2 行，MD5 `5ed6df8db96cbb26469fd431a33fd926`）：导入 `cmd_file`，在 `BUILTINS` 注册 `file`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（15150 → 15527 行，+377 行，MD5 `df8cf3b5a549acac1ee0fdff43a41153`）：新增 11 个夹具构造步骤与 175 项 `nfile.*` 用例，覆盖上述全部文本/魔数/ELF 夹具的描述与 MIME、`-b`/`--mime-*`、多文件对齐、`-N`、`-0`、`-F`/`--separator`、短簇与长前缀、操作数后选项、`--`、stdin（含多文件宽度与 `/dev/stdin` 标签）、目录、缺失文件、帮助/版本、未知/歧义/缺参/不支持选项与退出码。

## 验证

- 上游同步：`upstream/main=1f093525e68c999be57fbd20420225a1e627b1ca`，`git rev-list --left-right --count upstream/main...HEAD` = `0 195`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`file.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-633.log`）。
- `bash scripts/shell-exec-selftest.sh`：**8432 → 8618 checks（+186，含 11 setup + 175 用例），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，**180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch633.rc=0`，日志 `/home/user/.novus-tools/check-host-633.log`）**。
- GNU `file` 5.41 差分（宿主机 `/usr/bin/file`，probe 重建后逐命令比较退出码与 stdout+stderr 合流输出）：312 项基础/多文件/选项用例中 306 项退出码与输出逐字节一致；6 项为已记录差异（gzip 截断后缀 2 项、`-m` 不支持诊断 1 项、`--apple` 不支持 1 项、版本品牌 2 项）；另 stdin 9 项全部逐字节一致。

## 已知边界

- 仅读取每个输入前 4 KiB；不实现 libmagic 规则引擎、任意文件类型表、压缩包递归解压、magic 编译/调试或 `--apple`/`--extension`；未覆盖的魔数回退为 `data`（`application/octet-stream; charset=binary`）。
- gzip 仅识别头并输出基础描述（可带 `from Unix`），不复刻 GNU 的 mtime、原文件名、max compression 与 `truncated` 诊断；ELF 省略 BuildID/GNU ABI 备注/notes 等附加字段，仅实现常见 ELF32/64 LSB/MSB 头部、链接与 stripped 判断（含 DF_1_PIE）；ZIP 仅解析空包与本地头基础字段。
- NovusFS 无符号链接，`-L/-h` 接受但行为一致；`-F`/`--separator` 仅实现 GNU 的 `name<sep><pad><desc>` 形式；不支持选项明确报错 rc=1。
- 帮助文本与 GNU file 5.41 一致（3196 字节）；版本输出为 nsh 品牌 `file (Novus OS nsh) 1.0`；诊断与 stdout 共用单一 Sink。
- 无 UI 改动，未做 QEMU 截图。