# 第 447 批：NTFS 记录的时间戳从来没写过（4 个时间 × 2 份副本全是 1601-01-01），属性位还写错了偏移

日期：2026-12-21　分支：`fix/nightly-bugfixes`　上游：`upstream/main` = `4fb163407`（无新提交）

## 1. 问题

NTFS 每个 MFT 记录里有两份时间：

| 副本 | 字段 | 偏移 |
| --- | --- | --- |
| `$STANDARD_INFORMATION`（0x10） | created / modified / MFT-changed / accessed | `0x00 / 0x08 / 0x10 / 0x18` |
| 无名 `$FILE_NAME`（0x30）的值 | created / modified / MFT-changed / accessed | `0x08 / 0x10 / 0x18 / 0x20`（`0x00` 是父目录引用） |

Windows 资源管理器显示与排序用的是 SI 那一份，Linux 的 `ls -l`、`stat` 读的也是同四个字段。而本驱动：

1. `ntfs_dir.c:ntf_record_build()` 里 `$STANDARD_INFORMATION` 的 48 字节值是 `memset(v, 0, 48u)` 之后**只写了一个标记位**，四个时间全是 0 —— FILETIME 0 就是 **1601-01-01T00:00:00Z**。`$FILE_NAME` 同理（`ntf_filename_value()` 只写父引用、两个容量、flags、名字，时间区全零）。于是本系统建的每个文件、每个目录在 Windows 上都是 `1601-01-01`，在 Linux 上是「1601-01-01」或「未知」。
2. 写与截断只改 `$DATA` 的 `0x28/0x30/0x38`，**从不碰记录里的时间**。所以一个文件被改过多少次，它的「修改时间」仍等于创建时间（而创建时间本身是 1601）。
3. 顺带发现的第二个缺陷：属性标志位（`FILE_ATTRIBUTE_ARCHIVE 0x20`、`FILE_ATTRIBUTE_DIRECTORY 0x10`）被写在了 SI 值的 **`0x00`** 而不是 **`0x20`**。`0x00` 是 creation time 的低 32 位，于是：
   - 创建时间 = 32 ticks（`1601-01-01T00:00:00.0000032`，显示出来就是 1601-01-01）；
   - 真正的属性字段为 0，文件在 Windows 上「没有任何属性」。`ntfs_format.c` 里 `$MFT`、`$MFTMirr`、根目录三条记录是同一处错误。

这三条合起来是同一件事：**记录的头两段（时间 + 属性）不是"没实现"，而是写错了位置且从不更新**。对用户的影响：任何按时间排序/筛选（下载目录按修改时间、备份工具按 mtime 增量）在本系统写过之后全部失效；拷到 Windows 上整批文件显示 1601 年。

## 2. 改法

新增 `fs/ntfs/ntfs_int.h`：

- `extern UINT64 rtc_unix(void) __attribute__((weak));` —— 和 `fs/ext4/ext4_int.h` 用的是同一份内核时钟（`kernel/rtc.c`），弱引用让宿主机用例可以注入固定时钟，也让「没有时钟」的构建保持原样而不是写入 1970。
- `ntf_now_filetime()`：`rtc_unix() * 10^7 + 116444736000000000`（FILETIME = 1601 起的 100ns）。**时钟返回 0 视为"没有时间"**（RTC 读失败/无 RTC），返回 0 表示不写，避免把"没对时"变成一个自信的错误日期。
- `void ntf_record_stamp(UINT8 *rec, UINT64 now, int birth);` 声明。

新增 `fs/ntfs/ntfs_core.c:ntf_record_stamp()`：按属性链走一遍记录（只认常驻的 0x10 / 0x30），

- SI：`birth` 时写 created（0x00）与 accessed（0x18），两种情况都写 modified（0x08）与 MFT-changed（0x10）；
- FN：`birth` 时写 created（0x08）与 accessed（0x20），两种情况都写 modified（0x10）与 MFT-changed（0x18）。

调用点四处：

| 位置 | 语义 |
| --- | --- |
| `ntfs_dir.c:ntf_record_build()` 末尾、写记录之前 | 新建（文件/目录）：四个时间都是当前时间，即 birth |
| `ntfs_core.c:ntfs_data_write()` 常驻分支，写记录之前 | 写入即修改：modified / MFT-changed 前进，created 不动 |
| `ntfs_core.c:ntfs_data_write()` 非常驻分支的"写长度"块 | 同上；这里**特意在长度没变时也置 `grow=1`**，否则同长度原地覆盖（编辑器保存、`dd conv=notrunc`）不会更新修改时间 |
| `ntfs_dir.c:ntf_size_store()` | 长度变化（写长、截断）：`ntfs_size_sync` / `ntfs_size_set` 都经过这里，一次覆盖两条路径 |

属性位错位一并改正：`ntf_record_build()` 的 `ntf_st32(v, 0x20u)` → `ntf_st32(v + 0x20u, 0x20u)`；`ntfs_format.c` 的 `$MFT`、`$MFTMirr` 两条 `ntf_st32(val, 0x20u)` 与根目录的 `ntf_st32(val, 0x10u)` 同样改到 `+ 0x20u`。

不改的东西：`$DATA` 的三个长度（`0x28/0x30/0x38`，446 批的 VDL 语义）、索引项里的文件名与大小副本（`ntfs_size_sync`）、压缩/加密判定。目录自身的 mtime 在"增删名字"时**没有**改（见第 5 节）。

## 3. 用例

新增 `scripts/ntfs-time-selftest.c` + `.sh`（编译 `fs/ntfs/ntfs_core.c lznt1.c ntfs_dir.c ntfs_format.c`），8 MiB 内存卷，用弱符号 `rtc_unix()` 注入可控时钟，断言全部是**精确数值**（`unix * 10^7 + 116444736000000000`）而不是"变了没"：

| 段 | 内容 | 断言 |
| --- | --- | --- |
| A | 创建 `a.txt` | SI 四个时间 == 创建时刻；FN 四个时间 == 创建时刻；SI 修改时间非 0；created == modified；SI 属性 == `0x20`；根目录 SI 属性 == `0x10`（格式器那三处） |
| B | 时钟 +60s，写 4096 字节（常驻→非常驻） | SI/FN modified、MFT-changed == 新时刻；**created 仍是创建时刻**；长度 4096 |
| C | 时钟 +60s，同长度原地覆盖 4096 字节 | 长度不变、SI/FN modified 前进、created 不动；首字节确实是新写进去的 `'o'`（证明不是空写） |
| D | 时钟 +60s，`ntfs_data_truncate()` | 长度 0；SI/FN modified 前进；created 不动 |
| E | 时钟 +60s，`ntfs_mkdir("sub")`，再在其下建 `inside.txt` | 目录 SI/FN 创建时间 == 那一刻；子文件 created == 它自己的创建时刻（不是父目录的） |
| F | 时钟设为 0（无时钟）再建 `z.txt` | SI created/modified 与 FN created 全为 0 —— 不写 1601，也不写 1970 |

用例登记进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`（在 `"ntfs-vdl-selftest.sh"` 之后，带同风格注释；CI 是显式列表，不自动发现）。

## 4. 证据

**正向**（本轮代码）：`[NTFS-TIME-TEST] 52 checks, 0 failures`，rc=0。

**反向**（把 `ntfs_core.c / ntfs_dir.c / ntfs_format.c / ntfs.h / ntfs_int.h` 换成 `git show HEAD:` 的版本，用同一份用例编译运行）：

```
[NTFS-TIME-TEST] 52 checks, 31 failures
```

失败项按段：A 段 `si_time(rec,0x08)==ft(create)`、`fn_time` 四条、`si_attr==0x20`、根目录 `si_attr==0x10`；B/C/D 段 modified / FN 时间 / "created 不动"；E 段目录与子文件创建时间；F 段无时钟时 created != 0（旧代码在该位置写的是 `0x20` = 32 ticks）。也就是说这份用例在旧代码上确实红。

**同族回归**（本机 MSYS，`HOSTCC=gcc`）：`ntfs-time` 52/0、`ntfs-size-sync` 42/0、`ntfs-io` 43/0、`ntfs-index` 283/0、`ntfs-vdl` 40/0、`ntfs-trunc` 70/0 —— 全部 0 failures。

**构建**（192.168.1.54，`/home/zcy/run_build.sh`）：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，`[54-build] EFI + ISO ok 2026-12-21T20:41:17+08:00`；
`out/NOVUS.EFI` 6,160,525 B md5 `ffe47c6c4484e78296a69f4137ea230c`（446 批 `89bc3928…`），`out/novus-live-1.6.0.iso` 72,955,904 B md5 `9339e593ba60a1c6dd85c7adcf7332be`。

**全套宿主机用例**（192.168.1.54，`/home/zcy/run_ci.sh` → `scripts/ci_host.py`）：`CI_EXIT=0`，**177 PASS / 0 FAIL**（446 批 176），`[PASS] ntfs-time-selftest.sh - 0.815s` 在列。

## 5. 本轮没做到的

- **目录的修改时间没跟着名字变化走**：`ntfs_mkdir` / `ntfs_create` / `ntfs_unlink` / `ntfs_rename` 改的是父目录的索引（`ntf_index_add/remove`），父目录记录本身的 modified / MFT-changed 没动。Windows 在增删改名字时会更新父目录 mtime，所以「目录的 mtime」这一项仍与 Windows 不一致；本轮只把被创建/被写的**对象自己**修对。这一条留下了对照用例（父目录时间不前进），需要时单独一批做。
- **访问时间（accessed）只在创建时写一次**：读文件不改 accessed。Windows 默认也关掉了 last-access 更新（`NtfsDisableLastAccessUpdate`），所以不追。
- **不是"设置文件时间"接口**：没有 `utimensat` 等价的用户态入口（本系统 VFS 没有这条 syscall），这里只是让内核自己写的记录带上真实时间。
- 宿主机用例只证明"介质上的字段对"，没有在真实 Windows 或 Linux ntfs-3g 上挂载核验（两者都需要外部机器）。

## 6. 上游同步与待办更新

- 开工 `git fetch upstream main`：`upstream/main` = `4fb1634079477109fba520e3d1046f7efa186d86`，`git rev-list --left-right --count upstream/main...HEAD` = `0 6` → **上游 main 无新提交**，无需合并。
- 待办清单：第 3 条（扫 `fs/ntfs` 等处的降级路径与"从未读/从未写"的字段）继续推进，本轮划掉"NTFS 记录的时间与属性位"一条。第 1、2、4、5、6 条未动。
- 新记录的已知限制见 `docs/已知问题.md` 的 KI-29。
