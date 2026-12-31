# 第 478 批：nsh 无引号 `$@` / `${@:off[:len]}` 按 `$IFS` 字段拆分

## 问题

第 475–477 批补齐了带引号的 `"$@"`、`"${@:...}"` 逐个位置参数分词，以及 `"${*:...}"` 按 `$IFS` 首字符连接；但无引号的 `$@`、`${@}`、`${@:offset[:length]}` 仍走 `expand_var()`，只按参数用空格（`@`）或 `$IFS` 首字符（`*`）拼成单个词，不按 `$IFS` 做字段拆分。Bash 中无引号的这些展开会把每个选中参数按 `$IFS` 拆成多个字段，前缀贴第一个字段、后缀贴最后一个字段，空参数不产生字段但仍分隔前后字段。

```
nsh$ set -- 'a b' c ''; printf '<%s>' $@; echo
<a b c >                       # Bash: <a><b><c>
nsh$ set -- 'a b' c ''; printf '<%s>' x$@y; echo
<xa b c y>                     # Bash: <xa><b><c><y>
nsh$ set -- 'a b' c ''; printf '<%s>' ${@:2}; echo
<c >                           # Bash: <c>
nsh$ IFS=:; set -- a:b c; printf '<%s>' x$@y; echo
<xa:b cy>                      # Bash: <xa><b><cy>
```

## 改法

1. **`apps/src/shell/parse.rs`**（+155 行，114041 → 120259 B）
   - 新增 `ifs_delim_kind(shell, b) -> u8`：`$IFS` 未设置时只把空格/Tab/换行当 IFS 空白分隔符；`$IFS` 已设置时按其中字节判断，空白分隔符返回 `1`（连续空白合并、不产生空字段），非空白分隔符返回 `2`（即使字段为空也结束一个字段，如 `IFS=:; set -- :` 仍产生一个空参数），其余返回 `0`。
   - 新增 `push_unquoted_pos_range()`：遍历选中的位置参数（下标 0 仍是 `nsh`），每个参数按 `IFS` 流式拆字段：非分隔字节用 `push_char(..., quoted=false)` 写入（保留通配符展开资格），分隔符处调用 `finish_word()` 落地字段，最后一个字段留在 `w` 中给后缀拼接；参数之间先清掉上一字段以形成边界；`IFS=` 为空时参数内部不拆，但参数之间仍各自成字段；所选参数全为空时，已有前缀仍单独成词，后缀另起一词（零个参数则不拆分，`x$@y` 仍是 `xy`）。
   - `parse_command()` 无引号状态在调用 `expand_var()` 前识别 `$@` / `${@}`（`quoted_at_len`）和 `${@:` 切片（`quoted_at_slice_len`）：非重定向且非赋值形式时用新函数拆字段，切片范围复用 `eval_pos_slice()`，算术错误仍经 `set_arith_err()` 上报；赋值形式（`x=$@`、`x=${@:2}`）和重定向目标保持原来的连接行为。
2. **`scripts/shell-exec-selftest.rs`**（+44 行，259581 → 262211 B）
   - 新增 `test_shell_posix_478` **+19 条**（2081 → **2100**，`uat.*`）：`$@`/`${@}` 默认 IFS 拆分、前后缀贴首尾、切片 `offset`/`length`、`IFS=:` 不拆含空格参数但拆冒号、`IFS=` 空值仍分隔参数、赋值保持连接（`$@` 与切片）、零参数 `x$@y` 保持 `xy`、单个空参数 `x$@y` 为 `xy`、带引号 `"$@"` 行为不变、多空白合并。
   - 期望值以本机 msys bash 5.3.20 `LC_ALL=C` 探针核对（`$0` 在 nsh 固定为 `nsh`）。

## 反向对照

`C:\msys64\tmp\rev478c` 用 `git archive HEAD apps scripts lib`（HEAD 为第 477 批 `1b7692ac23f450d9eba798ef1535de12fb522a3c`，旧 `parse.rs` 114041 B）配 478 批新 `scripts/shell-exec-selftest.rs`：

- 构建 `TAR_RC=0`、`EXTRACT_RC=0`、`REV_BUILD_RC=0`，运行 `REV_RUN_RC=1`，输出 `[SHELL-EXEC-TEST] 2100 checks, 13 failures`（`C:\msys64\tmp\rev478c_full.out`）。
- 旧输出证据：`uat.basic` → `<a b c >`（期望 `<a><b><c>`）；`uat.affix` → `<xa b c y>`；`uat.slice` → `<c >`；`uat.ifs.colon` → `<a b c >`（期望 `<a b><c>`）；`uat.ifs.colon.split` → `<xa:b cy>`（期望 `<xa><b><cy>`）；`uat.ifs.empty` → `<a b c >`；`uat.multi.ws` → `<a  b c>`（期望 `<a><b><c>`）。
- 19 条新用例中 6 条旧实现本来通过（赋值两条、零参数、单个空参数、带引号不变、空 IFS 切片），13 条失败。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 2100 checks, 0 failures`（`C:\msys64\tmp\sel478.out`，编译 RC=0、运行 RC=0）
- 本机 scan：`[SHELL-SCAN-TEST] 196 checks, 0 failures`（`C:\msys64\tmp\scan478.out`，编译 RC=0、运行 RC=0）
- 54 构建：上传 `parse.rs`（120259 B）和 `shell-exec-selftest.rs`（262211 B）到 `/home/zcy/novus`；`/home/zcy/build.log` 278 行，第 89 行 `apps: nsh 319568 bytes`（477 批 317872，+1696），第 277 行 `[54-build] EFI + ISO ok 2026-12-22T12:14:48+08:00`，第 278 行 `exit=0`；`build.done=BUILD_RC=0`。
- 54 产物：`out/NOVUS.EFI` 6,256,831 B md5 `ac79cc70b02dda43d3d7e70a6c1cce43`（477 批 6,255,295 B `9375178f5fb67b8e242a437aeceacc32`）；`out/novus-live-1.6.0.iso` 73,054,208 B md5 `b619b9cc4929abb1c59ed1172f69c60a`（477 批 `225f28ec6a44f46e2c6b3286a3da59c1`）。
- 54 全套 CI：`/home/zcy/ci.log` 182 行，**180 PASS / 0 FAIL**、`CI_RC=0`；`out/ci/host/shell-exec-selftest.sh.log` 末行 `[SHELL-EXEC-TEST] 2100 checks, 0 failures`；`out/ci/host/shell-scan-selftest.sh.log` 末行 `[SHELL-SCAN-TEST] 196 checks, 0 failures`；第 179 行 scan、第 180 行 exec、第 181 行 python-unittest、第 182 行 `CI_EXIT=0`；`ci.done=CI_RC=0`。

## 备注

- 上游 main 本轮无新提交（`0 37`，仍 `4fb1634079477109fba520e3d1046f7efa186d86`）。
- 54 构建机 `/home/zcy/novus` 的 HEAD 仍为 `6e440c350ead32bb0f3187da92f1b3242d2f3a21` 且工作树带其它脏改，EFI/ISO MD5 仅对应那台构建机当前工作树，不完全等价本地上游 HEAD 的干净构建；上传的两个文件与该树内尺寸一致，CI 中 2100 条用例全过有效。
- 本轮无 UI 改动，未做 QEMU 截图。
- 未做：`$*`/`${*...}`/`$ @` 之外的普通变量展开仍不做完整 IFS 字段拆分（nsh 既有设计）；无引号 `${@:...}` 在重定向目标中仍保持连接；待办 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) kernel/sched.c、kernel/ahci.c、fs/novusfs.c、fs/ntfs.c、fs/ext4.c 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 UI 缺陷 6) 长会话反复开关窗口键盘失灵 均未动。