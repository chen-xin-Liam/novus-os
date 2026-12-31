# 第 580 批：实现 split -C/--line-bytes 行字节切分

## 背景与问题

`apps/src/shell/split.rs` 此前只用显式报错拒绝 `-C/--line-bytes`（长选项输出 `split: --line-bytes is not supported`，短选项输出 `split: -C/--line-bytes is not supported`），帮助文本也没有该选项。GNU split 的 `-C SIZE` 语义是按字节流切分，但尽量在记录分隔符（默认 `\n`，可用 `-t` 指定）处断开：

- 当前文件达到 SIZE 时，若最后一个字节就是分隔符，直接结束该文件；
- 若块内存在分隔符但末字节不是分隔符，保留到最后一个分隔符（含）在当前文件，把最后一段不完整记录移到下一个文件；
- 若块内没有任何分隔符，按 SIZE 硬切；
- 恰好在 EOF 达到 SIZE 且末字节不是分隔符但块内出现过分隔符时，同样在最后分隔符处切开；
- 空输入不生成文件；支持 `-t SEP`、后缀/前缀/`--verbose` 等既有选项。

## 实现

`apps/src/shell/split.rs`（737 行，MD5 `700f474cfd8c2fbe906651bbd7e95e42`）：

1. `Mode` 新增 `LineBytes(u64)`；长选项 `--line-bytes` 与短选项 `-C` 复用 `parse_size`、`size_overflow`，零值与溢出诊断文案与 `-b` 一致（`invalid number of bytes: '0': Numerical result out of range` / `...: Value too large for defined data type`），并继续通过 `set_mode` 拒绝多模式混用。
2. `OutSet` 新增 `rdwr: bool` 字段，仅 `LineBytes` 模式以 `O_RDWR|O_CREAT|O_TRUNC` 打开输出文件，其他模式仍用 `O_WRONLY`，不影响既有路径。把原 `open_next` 拆为 `open_fresh`（只生成文件名、打开、递增序号并返回 fd）和 `open_next`（先关闭旧 fd 再调用它）。
3. 新增 `OutSet::move_tail(sep_end, file_len)`：在旧文件仍打开时调用 `open_fresh` 打开下一个文件，`lseek` 到 `sep_end` 后用 `IO_MAX` 缓冲读出尾部记录写入新文件，再对旧文件 `ftruncate(sep_end)`，关闭旧 fd 并把 `self.fd` 切到新 fd；任何读写/截断失败都报 `split: write error` 并收尾两个 fd。
4. 新增 `run_line_bytes`：以 `IO_MAX` 缓冲流式读入，不缓存整行/整个输入（内存 O(缓冲)，不受 SIZE 上限限制）。逐段写到「当前文件长度不超过 limit」的边界；块内扫描最后一个分隔符位置 `sep_end`。在每次还有后续字节且 `file_len == limit` 时执行分出逻辑：有内部最后分隔符则 `move_tail` 并把 `file_len` 置为尾部长度、`sep_end=0`，否则直接关闭开新文件；EOF 后再按 GNU 规则处理一次「恰好满 limit 且末字节非分隔符」的切分，最后关闭输出。
5. 帮助文本加入 `-C, --line-bytes=SIZE` 行，命令分发加入 `Mode::LineBytes(n) => run_line_bytes(...)`；删除两处 unsupported 拒绝分支。

## 验证

- `shell-exec-selftest.sh`：6290 → **6299 checks / 0 failures**（新增 9 条 `split.m580_*`：基本切分、恰好满 limit、超长行硬切、EOF 不完整尾记录、`-t :`、`--line-bytes` 长选项、`--verbose`、零值与溢出诊断）。`scripts/shell-exec-selftest.rs` 11240 行，MD5 `6dff288b97877eb2f315dace81b17ab7`。
- 差分测试：`/tmp/fuzz580_c.py` 随机生成 150 组数据（长度 0–45、多种字符集、limit 1–20、随机 `-t :` / `-a 2`），与 GNU coreutils 8.32（`LC_ALL=C`）逐文件比对字节内容，**0 差异**；另有 15 组手工边界样本内容一致（产出文件存在性也一致）。差分日志 `/tmp/fuzz-580-c.log`。
- `shell-scan-selftest.sh`：196 checks / 0 failures（日志 `/home/user/.novus-tools/shell-scan-580.log`）。
- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-580.log`）。
- `make check-host`（`HOSTCC=/home/user/.novus-tools/ccwrapbin/cc`）：180 PASS / 0 FAIL，日志 `/home/user/.novus-tools/check-host-580.log`。
- `check_memcalls.py` 13/13、`check_proccalls.py` 46/46。
- 上游同步：开工 `git fetch upstream main`，`rev-list --left-right --count upstream/main...HEAD` = `0 141`，**上游 main 无新提交**。

## 边界与说明

- `split -n/--number`、`--filter` 仍未实现；本批只补 `-C/--line-bytes`。
- 既有 `sed s///e` 外部命令报错文案、`invalid reference` 缺少 GNU `-e expression #1, char N:` 前缀等差异未改。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows 构建脚本/junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
