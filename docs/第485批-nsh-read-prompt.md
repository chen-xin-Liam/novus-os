# 第 485 批：nsh `read -p prompt`

## 问题

nsh 的 `cmd_read()` 只识别 `-r/-s/-d/-n/-N`，`read -p 'P: ' x` 被当作非法选项：

```
read: -p: invalid option
read: usage: read [-rs] [-d delim] [-n nchars] [-N nchars] [--] [name ...]
```

脚本里常见的交互提示写法（`read -p "Continue? " ans`、`read -rp "Name: " n`，值既可紧跟在 `-p` 后也可作为下一个参数）因此全部失败。

## 改法

- **`apps/src/shell/cmds.rs`**（+15 −7 行，282554 B）
  - 选项解析新增 `b'p'`，与 `-d/-n/-N` 共用「参数紧跟本词（`-pP:`）或吃下一个参数（`-p P:`）」的取值分支，结果存入 `prompt: Option<&[u8]>`。
  - 在校验完所有选项与变量名之后、读取输入循环之前，若存在提示则把提示原样写入命令输出 `out`（不加换行），与 bash 一致：非法选项/非法标识符不会先吐出一条提示。
  - 更新 usage 字符串与函数文档注释列出 `[-p prompt]`。
- **`scripts/shell-exec-selftest.rs`**（+42 −5 行，280269 B）
  - 新增 `test_shell_posix_485`（9 组用例）：基本提示+多变量、紧贴参数 `-pP:`、无变量名写 `REPLY`、选项簇 `-srp`、空提示、`< /dev/null` EOF 时仍输出提示且 rc=1、与 `-d` 同用；`-p` 缺参数报 `option requires an argument`；非法变量名与非法选项不输出提示。
  - 6 处旧 usage 期望同步加入 `[-p prompt]`。

## 反向对照（修前实测）

只保留新测试、把 `apps/src/shell/cmds.rs` 换成修前版本重建后运行 `scripts/shell-exec-selftest.sh`（`/tmp/sel485_before.out`）：`[SHELL-EXEC-TEST] 2214 checks, 15 failures`（9 组新用例 + 6 处旧 usage 文本），例如：

```
FAIL readp.basic: ... out="read: -p: invalid option\n..."
FAIL readp.err.ident: ... out="read: -p: invalid option\n..."
```

## 验证证据

- 修后 `scripts/shell-exec-selftest.sh`：`[SHELL-EXEC-TEST] 2214 checks, 0 failures`（`/tmp/sel485.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan485.out`）。
- nsh release 构建 `cargo build --release --target x86_64-unknown-none --bin nsh`：`BUILD_RC=0`（`/tmp/nsh485_after_build.log`）。
- 全套宿主机用例：`env -u CC PATH=/home/user/.cargo/bin:$PATH RUSTC=... make HOSTCC=/tmp/ccwrapbin/cc check-host` 返回 `MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost485.log`）。
- 上游 `chen-xin-Liam/novus-os` main 无新提交（`git rev-list --left-right --count upstream/main...HEAD` = `0 44`）。
- 本轮无 UI 改动，未做 QEMU 截图；云主机缺 mingw g++/clang 兼容工具链，未产出 EFI/ISO。

## 备注

- nsh 剩余未做项：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read -t/-a/-u/-e/-i`、`test` 权限/链接/时间戳类、`~user`、大数精确格式化等。
- 用户待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL、3) 其它 fs/kernel 降级路径、5) 界面交互缺陷、6) 长会话反复开关窗口键盘失灵本批未动。
