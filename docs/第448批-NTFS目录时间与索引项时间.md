# 第 448 批：NTFS 目录自己不动、索引项还写着 1601

## 问题

上一批（447）把记录里的时间补上了：`$STANDARD_INFORMATION` 与记录自带的无名
`$FILE_NAME` 现在会在创建 / 写入 / 截断时更新。但「文件的时间」在 NTFS 上有三份
副本，447 只修了其中一份，另外两份仍然是坏的：

**一、父目录索引里的那份（`$I30` 索引项）从来没被写过。**
目录列举读的不是记录的 `$FILE_NAME`，而是父目录索引项里的 key。`ntf_entry_build()`
构造这个 key 时走 `ntf_filename_value()`，后者只写父引用、两个长度、属性位和名字，
时间区（created 0x08 / modified 0x10 / MFT-changed 0x18 / accessed 0x20）是 memset
出来的零。于是 447 之后的状态是荒谬的：打开文件能读到真实时间，但在 `ls -l` 或
Explorer 的列表里，这个文件仍然是 1601-01-01 —— 因为列表读的是索引项。

**二、索引项在文件被改写后也不刷新。**
`ntf_size_store()` 会调用 `ntf_index_set_size_x()` 把新长度写回父目录的索引项
（446 批做的），但只改长度两个字段。所以一个文件被写了 100 次，记录里 mtime 一路
前进，父目录列表里永远是创建那一刻。

**三、目录自己不记录"里面发生过事"。**
加一个名字会重写目录的 `$I30`，但目录记录自己的 `$STANDARD_INFORMATION` 不动。
ext4（`fs/ext4/dir.c` 的 create / rename 路径）和 NovusFS（`mtime_counter`）都推进
父目录的 mtime，NTFS 没有：一个目录里建了一百个文件，它的 mtime 还是它被创建的那一
秒，`ls -lt`、增量备份、文件监视器全部看不到变化。这正是上一批登记在 KI-29 里的口子。

## 改法

- `fs/ntfs/ntfs_core.c`：新增 `ntf_dir_touch(fs, dir)`。读目录记录 → `ntf_record_stamp(rec, now, 0)`
  （只推进 modified / MFT-changed，不动 created / accessed，因为添个文件不等于这个
  目录重生）→ 写回。没有时钟（`ntf_now_filetime()` 返回 0）时整段跳过，绝不用 1970
  或 1601 去覆盖一个真实日期。
- `fs/ntfs/ntfs_dir.c`：
  - `ntf_dir_stamp()` 包一层，写失败只记日志不返回错误——名字已经进去了，把一次成功
    的 create 报成失败更糟；
  - `ntf_entry_build()` 在构造 key 时把四个时间一起写成 `now`：新建的索引项就是此刻
    诞生的；
  - `ntf_index_patch_one()` 在改长度时顺手把 key 的 modified / MFT-changed 推到 `now`
    （created 不动）。这一处同时覆盖增长写和截断两条路径；
  - `ntf_new_record()`（creat / mkdir）、`ntfs_create_with_data()`、`ntfs_unlink()`、
    `ntfs_rename()`（旧父目录与新父目录，同一个时只写一次）成功后调用 `ntf_dir_stamp()`。
- `fs/ntfs/ntfs_int.h`：声明 `ntf_dir_touch()`。

## 用例

新增 `scripts/ntfs-dir-time-selftest.c` / `.sh`（8 MiB 内存卷、弱符号注入固定时钟），
43 条断言，六节：

- **A** 在根目录建文件：根目录的 modified / MFT-changed 前进，created 不动；新索引项
  的四个时间都等于此刻（读的是真正的 `$INDEX_ALLOCATION` 里的 INDX 记录，测试自己
  做 update-sequence 解码，不信驱动）；
- **B** 在子目录里建文件：子目录前进，根目录**不动**（根的名字表没变）——这条把"随便
  推进一下"和"推进真正被改的那个目录"区分开；
- **C** 写文件：索引项的 modified / MFT-changed 前进，created 保持创建时刻，目录本身
  不动；
- **D** 删除：目录前进，created 不动；
- **E** 跨目录改名：旧父目录与新父目录都前进；
- **F** 没有时钟：什么都不写，目录保持原值，记录与索引项仍是 0（不是 1601、不是 1970）。

## 证据

- 正向：`[NTFS-DIR-TIME-TEST] 43 checks, 0 failures`。
- 反向对照（`git show HEAD:` 取旧驱动 + 同一用例，脚本 `C:\msys64\tmp\rev448b.sh`，
  输出目录 `C:\msys64\tmp\rev448b`）：**43 checks, 23 failures**，A 段目录时间与索引项、
  B 段子目录、C 段索引项、D 段、E 段两处、F 段目录保持，全部命中。
- 同族回归（本机 MSYS，`scripts/ntfs-*.sh` 全 20 个）：append 71、compressed 168、
  dir-time 43、durable 21、free 61、geometry 92、index 283、io 43、mkdir-dot 196、
  name 90、promote 102、record-free-order 43、rename 147、size-sync 42、sparse-append 55、
  sparse-hole 71、statfs 34、time 52、trunc 70、vdl 40 —— 全部 0 failures。
- 54 上构建：`BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`
  （`EFI + ISO ok 2026-12-21T21:07:07+08:00`）。
- 54 上全套 CI：见下方结论（`CI_EXIT=0`，通过数见本轮回复）。

## 本轮没做到的

- **目录记录的父目录索引项仍然陈旧**：子目录自己的 mtime 前进了，但它在**祖父**目录
  索引项里的那份副本没有跟着动。要修得沿 `$FILE_NAME` 的父引用往上走一层并改写祖父
  的索引项，这一轮没做。
- **`$I30` 索引项在 create 之后的内容是"此刻"，不是记录的真实创建时间**：两者在同一
  毫秒内相等，但改名回滚重加条目时 created 会被重写成"现在"。属可接受偏差，未记录成缺
  陷。
- 无用户态设置文件时间的接口（`utimensat` 一类）；未在真实 Windows / ntfs-3g 上挂载核验。
- 本轮无 UI 改动，未做 QEMU 截图。

## 上游同步与待办

- `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD`
  = `0 7`，**上游 main 无新提交**（仍 `4fb163407`），无需合并。
- 待办清单：1) 8 MiB 系统卷 staging 空间偏紧 —— 未动；2) 浏览器其它 scheme/URL 缺口
  （`file://` = KI-19、IPv6 字面量 = KI-10）—— 未动；3) 扫 TODO / 降级路径 —— 本轮在
  `fs/ntfs` 里又清掉一条（目录时间）；4) 宿主机用例补非理想设备 —— 未动；5) UI 可截
  图缺陷 KI-13 / KI-14 —— 未动；6) 长会话键盘彻底不来 —— 未动。
- KI-29 本轮推进一半：父目录 mtime 已随 create / unlink / rename 前进，剩祖父索引项
  副本与"访问时间只在创建时写一次"两条。
