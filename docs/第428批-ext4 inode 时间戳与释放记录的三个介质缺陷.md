# 第 428 批：ext4 inode 时间戳从来没写过 + 释放记录在介质上是非法 inode

日期：2026-12-21　分支：`fix/nightly-bugfixes`　镜像 md5：`C1EB9134BCB0666C9CE1237FB89BA1E6`

## 现象

Novus-OS 建的 ext4 卷，用本系统挂回来一切正常；把同一块盘挂到 Linux 上，
`ls -l` 里每个文件都是 `Jan 1 1970`：

```
$ debugfs -R "stat <13>" times.img
ctime: 0x00000000 -- Thu Jan  1 07:30:00 1970
atime: 0x00000000 -- Thu Jan  1 07:30:00 1970
mtime: 0x00000000 -- Thu Jan  1 07:30:00 1970
```

更严重的是 `e2fsck`：一块刚从本系统"正常删除文件"后落盘的镜像，`e2fsck -fn`
报五条错误、退出码 4：

```
Inode 12 is in use, but has dtime set.  Fix? no
Inode 12 has corrupt extent header.  Clear inode? no
Unattached zero-length inode 12.  Clear? no
Unattached inode 12
Inode bitmap differences:  +12
novus: ********** WARNING: Filesystem still has errors **********
```

也就是说：本系统写出来的 inode 记录，别的操作系统叫它"坏 inode"。

## 根因（三个独立缺陷，都在 inode 记录的介质表示上）

**1. 时间戳从来没写过。** `fs/ext4/ext4.h` 的 `ext4_inode_t` 只有 `links /
size / blocks / flags / i_block` 这几个字段，`ext4_inode_read()` /
`ext4_inode_write()` 也只搬这些；`i_atime(0x08) / i_ctime(0x0C) /
i_mtime(0x10) / i_dtime(0x14)` 四个位置从头到尾没人碰，建出来的 inode 全是 0。
后果不只是"日期难看"：`tar`、`make`、`rsync` 的增量判断全靠 mtime，
1970 会让它们认为源比目标旧，增量备份直接失效；删除的 inode `i_dtime` 也是 0，
恢复工具和 fsck 无法区分"已释放"和"删一半"。

**2. 释放的 inode 还挂着链接数。** 真 ext4 在最后一个名字被 unlink 时把
`i_links_count` 减到 0；本驱动的 `ext4_unlink()` 走完 truncate 就直接
`ext4_free_inode()`，链接数原样留在 1。位图说"这个 inode 空闲"、记录说"它还
有一个名字"——`e2fsck` 的判定是"inode is in use, but has dtime set"，
接着把它当孤儿接进 `lost+found`，用户就得到一个凭空出现的空文件。

**3. truncate 把 i_block 整个清零，但 inode 还带着 extents 标志。**
`EXT4_INODE_FLAG_EXTENTS(0x80000)` 的语义是"这 60 字节是一棵 extent 树"，
而 extent 树的"没有块"要写成一个合法的零条目头（魔数 `0xF30A`、entries 0、
max 4、depth 0）。清零后标志还在，任何别的 ext4 实现（包括 e2fsck、Linux
内核）读到的就是"标志说有树、内容全是 0"——`has corrupt extent header`。
`ext4_creat()` / `ext4_mkdir()` 建 inode 时是**正确**装了空头的，只有 truncate
把它抹掉了，所以这个缺陷只在"文件被截断/删除之后"才现形。

## 修法

1. **结构与读写**（`fs/ext4/ext4.h`、`fs/ext4/inode.c`）：`ext4_inode_t` 加
   `atime / ctime / mtime / dtime` 四个字段；`ext4_inode_read()` 读
   `0x08 / 0x0C / 0x10 / 0x14`，`ext4_inode_write()` 写同四处。
   `ext4_inode_read/write` 是"读-改-写就地打补丁"的，所以老文件既有的时间戳
   不会被本系统抹掉——这点有专门用例守着。
2. **一个墙钟，放在头文件**（`fs/ext4/ext4_int.h`）：
   `ext4_now()` 取 `rtc_unix()`（内核那份 RTC 时间；弱引用，宿主用例自己提供），
   **返回 0 表示"这台机器没有时钟，不要打戳"**——宁可不说，也不谎称 1970。
   `ext4_stamp_modify()` 只在有时钟时写 ctime/mtime。
   两个函数都写成头文件里的 `static inline`：`ext4-dir-grow-selftest.sh` 只链
   `dir.c + csum.c`，helper 放在 `inode.c` 会让它 undefined reference（这个坑
   本轮实际踩到并修掉了）。
3. **打戳点**（`fs/ext4/inode.c`、`fs/ext4/dir.c`）：
   - `ext4_creat()` / `ext4_mkdir()`：三个时间 = 现在，`i_dtime = 0`；
   - `ext4_write()`：在 `if (changed)` 分支写 inode 之前 ctime/mtime 往前推；
   - `ext4_inode_truncate()`：读到 inode 后立刻打戳（两条分支共用）；
   - `ext4_mkdir()` 的父目录、`ext4_unlink()` 删目录时的父目录：`links` 变了
     就跟着打戳。
4. **释放记录写对**（`fs/ext4/dir.c` 的 `ext4_unlink()`）：truncate 成功、
   `ext4_free_inode()` 之前，读回 inode 记录写两件事——`i_dtime = now`
   （有时钟才写）和 **`i_links_count = 0`**（有没有时钟都写，这一条与时钟无关）。
5. **truncate 保留合法的 extent 头**：新增 `ext4_inode_blocks_reset()`
   （`fs/ext4/ext4_int.h`），清零 i_block 后，若 inode 带 extents 标志就装上
   零条目头；`ext4_inode_truncate()` 的三处清零调用都换成它。
   `dir.c` 的 `inode_cleared_after_truncate()` 同步改成"零条目 extent 头也算
   已清空"，否则 unlink 的失败回滚会把自己的正常状态误判成"没清干净"。

## 证据

新用例 `scripts/ext4-times-selftest.c`（自带 `rtc_unix()` 覆盖弱引用；`raw_inode()`
用 `ext4_inode_block()` 直接从镜像字节里取 inode 记录，**不走驱动解析器**）：

| 检查 | 结果 |
| --- | --- |
| 正向 `scripts/ext4-times-selftest.sh` | **39 checks, 0 failures** |
| 反向 1：不写 `i_links_count = 0` + 不装空 extent 头 | **3 failures**（`truncate: extent header kept, zero entries`、`unlink: raw i_links_count is zero`、`unlink: extent header still legal`） |
| 反向 2：`ext4_now()` 恒返回 0（全系统不打戳） | 19 failures |
| 恢复后复跑 | 39 checks, 0 failures |

8 组场景：① creat 三时间 = 现在、dtime = 0（结构体 + 原始字节双查）；
② write 后 ctime/mtime 变、atime 不动；③ 第二次写 mtime 再变；④ mkdir 自身
三时间 + 父目录 mtime 跟随；⑤ `ext4_inode_read()`→`ext4_inode_write()` 原样
回写不改戳（守住"就地打补丁"性质）；⑥ truncate 后 ctime/mtime 变、dtime 仍 0，
**且 i_block 是一个合法的零条目 extent 头**；⑦ unlink 后原始 `i_dtime` = 删除
时刻、**`i_links_count` = 0**、extent 头仍合法；⑧ 时钟为 0 时三时间保持 0。

**外部工具交叉验证（云主机 Linux，e2fsck 1.46.5 / debugfs）**：
用例在 unlink 之后同步并另存一份镜像快照（`<img>.unlink.img`），拿真工具读它：

| 镜像 | e2fsck -fn | 说明 |
| --- | --- | --- |
| 修复前 `adc677bc…` | **rc=4**，"Inode 12 is in use, but has dtime set" + "corrupt extent header" + "Unattached inode 12" + 位图差异 | 本批的三个缺陷都在这一张图上现形 |
| 修复后 `4a70c6cd…` | **rc=0**，`novus: 12/1024 files (0.0% non-contiguous), 71/2048 blocks`，无 WARNING | 同一时刻、同一操作序列，介质完全自洽 |

修复后 `debugfs` 对同一条释放记录的读数：

```
Inode: 12   Type: regular    Mode:  0644   Flags: 0x80000
Links: 0   Blockcount: 0
 ctime: 0x6553f358 -- Wed Nov 15 06:23:20 2023   (1700000600)
 mtime: 0x6553f358 -- Wed Nov 15 06:23:20 2023
 dtime: 0x6553f358 -- Wed Nov 15 06:23:20 2023
EXTENTS:
```

`0x6553F358 = 1700000600`，正是用例里设定的删除时刻；`Links: 0`；
`EXTENTS:` 下为空（零条目头）。整张成品镜像（`times.img`）`e2fsck -fn` 同样
rc=0。

构建/整机：

- `build_sync.cmd` 末行 `exit=0`，镜像 72,988,672 B，md5
  `C1EB9134BCB0666C9CE1237FB89BA1E6`；
- 全套 `scripts/ci_host.py`：**163 条全绿**（新增 `ext4-times-selftest.sh`
  一条，上一批 162）；`ext4-trunc-free-fail` 里那条"truncate 后 i_block 全 0"
  的老断言也跟着改成"零条目 extent 头"，同批 74/72 checks 全 0 failures；
- QEMU（云主机 `vm`，q35+OVMF，光盘 + AHCI 系统盘）：vm 侧 `n428.iso` md5
  `c1eb9134…` 与 Windows 侧一致；串口 `live root from RAM`、`mounts applied`、
  `fileman, taskman, settings up`、`Hello, Novus!`、`nxprobe: NX enforced`、
  `DWM double buffered`；截图 `/tmp/nov/q428.png`（1024×768）见「运行时间 0 分
  19 秒」「7 个任务 · 3 个窗口」「41 / 2997 MB」、IPC 5654 发出 / 11 队列满、
  任务栏 `22:52` / `2026/12/20`。本批未改 UI，QEMU 只作回归证据。

## 没做 / 仍然缺的

- **读文件不更新 atime**：`i_atime` 只在创建时写一次。每次读都刷新意味着每次读
  都要多一次元数据写（`relatime` 之外的路径），代价与本轮目标不匹配。
- **部分父目录没打戳**：目录的 mtime/ctime 只在代码本来就要重写该 inode 的路径
  上更新（mkdir 的父目录、rmdir 的父目录）。`ext4_unlink()` 删普通文件、
  `dir_add_entry()` 建普通文件、`ext4_rename()` 的两侧父目录与移动 inode 的
  ctime 都没有额外补写——为了一个时间戳引入新的失败面不划算。
- **crtime（0x90）没写**：需要 `inode_size > 128` 且 `extra_isize` 足够，
  属于另一条校验链。
- **32 位秒**：2038 之后溢出，等 ext4 的 64 位时间字段（`i_ctime_extra`）再做。
- 之前记录的其它项（8 MiB 系统卷 staging 后空间偏紧、浏览器其它 scheme、
  NTFS 的 INDX 分裂、长会话反复开关窗口后键盘不来）本批未动。
