# 第 435 批：FAT / exFAT 卷的「剩余空间」永远是未知（同一处钩子，三条后端都缺）

## 一、问题

上一批（434）补上了 NTFS 的 `vfs_fs_t::statfs`。把四条可读后端排在一起看，
问题不是一个后端漏了转接，而是**只有 NovusFS 和 ext4 答得出来**：

| 后端 | `statfs` | 结果 |
| --- | --- | --- |
| NovusFS（`fs/vfs.c:nv_statfs`） | 有 | 正常 |
| ext4（`fs/ext4/vfs_ext4.c:v_statfs`） | 有 | 正常 |
| NTFS（434 批补） | 有 | 正常（数 `$Bitmap`） |
| **FAT** | **无** | **ESP、U 盘全部答未知** |
| **exFAT** | **无** | **32 GB 以上卡（Windows 默认格式）答未知** |
| ISO 9660 | 无 | 只读光盘，暂无需要 |

`SYS_STATFS` → `vfs_space_path()` → `vfs_fs_t::statfs` 是 `df`、
文件管理器状态行、以及任何「写之前先看够不够」的唯一入口。FAT 是 ESP 的文件
系统、也是最常见的 U 盘格式；exFAT 是 Windows 给大容量卡/盘默认选的格式。这
两条后端答未知，等于用户插上 U 盘后系统无法告诉他还有多少空间，而同一根 U 盘
在 Windows 上立刻答得出来。

和 NTFS 一样，这不是漏了一行转接：**FAT 和 exFAT 都没有空闲簇计数器**。

- FAT 的空闲簇 = 分配表里值为 0 的表项数。表项的宽度随卷变化（12/16/32 位），
  12 位表项还会跨字节、跨扇区；表的长度按卷大小预留，**超出 `cluster_count`
  的表项是保留标记，不是空闲空间**（把它们算进去会虚报可用空间）。
- exFAT 的空闲簇 = 根目录里那条 0x81 分配位图里为 0 的位数，一个簇一位；
  位图长度按簇数向上取整到字节，**最后一个字节里超出簇数的填充位不属于卷**。
  这条位图没有流扩展项、没有 FAT 链，是连续分配的。

## 二、改法

**FAT**（`fs/fat/fat.c` 新增 `fat_statfs()`）：

- 入口闸门：`mounted`/`sec_per_clus`/`cluster_count`/`fat_size` 任一为 0 → `-1`；
- 只扫第一份 FAT（各份内容相同）；
- FAT32/FAT16 按 512 字节扇区解码（每扇区 128 / 256 项），FAT12 按**三扇区窗口**
  （1536 字节 = 512 组 = 1024 项，3 的整数倍，12 位表项不会跨窗口断在半路）
  成对解码（偶簇取低 12 位、奇簇取高 12 位）；
- 只统计簇号 `2 .. max_cluster`（`max_cluster = cluster_count + 1`，与
  `fat_chain_ok()` 接受的范围一致），簇 0/1 是介质字节与 EOC 标记；
- 任一扇区读失败立即 `-1`，不返回部分结果；
- 输出 `total = cluster_count * sec_per_clus * 512`、
  `free = free_clusters * sec_per_clus * 512`、`fstype = "fat12"/"fat16"/"fat32"`。

`fs/fat/vfs_fat.c` 增加 `a_statfs()` 并在 `fat_vfs_init()` 里
`view->statfs = a_statfs;`；`fs/fat/fat.h` 增加声明。

**exFAT**（`fs/exfat/exfat.c` 新增 `statfs_fs()`）：

- 从根目录（`fs->nodes[0].first`）扫描 32 字节目录项，找 0x81 分配位图表项，
  取 `FirstCluster`（偏移 20）、`DataLength`（偏移 24）；
- 位图长度必须覆盖 `(clusters + 7) / 8` 字节，短了直接 `-1`（不拿不完整的表
  去算空间）；首簇必须合法；
- 位图按连续流读取（`stream_t`，一次一个扇区），逐位统计 0；
- 只数前 `clusters` 位，最后一字节的填充位不入账；
- 读失败 / 找不到 0x81 → `-1`；
- `exfat_mount()` 里补 `view->statfs = statfs_fs;`。

两者的共同约定：**答不出来就答「未知」（-1），绝不答 0**——0 空闲等于告诉
用户盘满了，调用方可能据此拒绝写入或提示清理。

## 三、用例

**`scripts/fat-statfs-selftest.c` + `.sh`**（63 条断言）：用合成设备建三种卷，
每个卷都做同一组检查：

| 卷 | 几何 | 覆盖点 |
| --- | --- | --- |
| FAT12 | 2880 扇区、9 扇区 FAT、224 根项、1 扇区/簇、2856 簇 | 12 位表项成对解码、跨窗口 |
| FAT16 | 8192 扇区、32 扇区 FAT、512 根项、8127 簇 | 16 位表项 |
| FAT32 | 700000 扇区、700 扇区 FAT、8 扇区/簇、87408 簇 | 32 位表项；FAT 尾部填满 `0x0FFFFFFF`（格式化器的写法） |

每个卷的检查：`total` 等于簇数 × 簇大小；`free` 等于（簇数 − 已用簇）× 簇大小；
把簇 0/1 写成 0 后 `free` **不变**（它们不是数据簇）；再标记一个簇后重新调用
`free` 立刻下降（说明每次回介质读表，没有缓存）；`fat_vfs_init()` 后
`view.statfs` 非空且数值一致；三个出参传 `NULL` 的组合；设备读失败 → `-1`；
`mounted = 0` → `-1`。

**`scripts/exfat-statfs-selftest.c` + `.sh`**（18 条断言）：合成 500 簇
（位图 63 字节）的 exFAT 卷，含完整引导区校验和（sector 1..8 的
`0xaa550000` 尾巴、sector 11 的重复校验和），覆盖：

- 空位图 → 全空闲；
- 逐位标记簇 2、3、250、500（最后簇）→ 空闲按 1 簇递减（证明「第 N 位 = 簇 N+2」）；
- 把最后一字节的填充位（簇数 500 → 位 500..503）置 1 → 空闲**不变**；
- `NULL` 出参组合；
- 设备读失败 → `-1`；删掉 0x81 表项 → `-1`；把位图长度写短 1 字节 → `-1`。

两个用例都登记进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`（`ntfs-statfs-selftest.sh` 之后）。

## 四、证据

- 正向：`[FAT-STATFS] 63 checks, 0 failures`、`[EXFAT-STATFS] 18 checks, 0 failures`。
- **反向 1（钩子缺失 = 改前真实状态）**：注释掉 `view->statfs = a_statfs;` →
  `FAIL line 212/213`，`63 checks, 6 failures`；注释掉 `view->statfs = statfs_fs;`
  → `FAIL line 176: view.statfs != NULL`。
- **反向 2（簇号范围差一）**：把 FAT16 分支的 `c >= 2u` 改成 `c >= 1u`
  （等于把簇 0/1 的空表项当空闲）→ `63 checks, 3 failures`
  （三处 `free == …` 全部对不上）。
- 构建：`build_sync.cmd` 末行 `exit=0`；`out/novus-live.iso` 72,988,672 B，
  md5 `B00B0A4FCE86367A85F65A30DE85FF49`；`out/NOVUS.EFI` 6,197,448 B。
- 镜像内证据：`objdump -t out/NOVUS.EFI` 有 `fat_statfs`
  （sec 1，`0xb5230`）以及 `exfat_mount`/`exfat_probe`/`exfat_unmount`
  ——FAT 侧的新函数以全局符号进镜像；exFAT 侧 `statfs_fs` 是 static，被内联，
  没有独立符号，其行为由宿主机用例（链接真实的 `fs/exfat/exfat.c`）证明。
- 全套 `ci_host.py`：170 PASS / 0 FAIL（434 批 168 + 新增 2）。

## 五、本轮没做到的

- ISO 9660 仍无 `statfs`（只读光盘，容量固定，暂无调用方需要）；
- FAT 的容量统计每次都把整个 FAT 扫一遍：8 MiB 的 ESP 只有几十 KB 表，
  代价可忽略；几 GB 的 FAT32 盘 FAT 有几 MB，单次 `df` 会读这几 MB
  （机械 U 盘上约几十毫秒），没有加缓存——加了就要处理「别的系统同时改了盘」
  导致的陈旧值；
- 文件管理器把余量显示到状态行取决于 Rust 侧应用，本批只保证内核答得出。

## 六、待办清单更新

- 划掉 434 批新增的「FAT/exFAT 的 statfs（同类缺口）」。
- 待办第 3 条（扫降级路径）继续：`df` 现在覆盖 NovusFS / ext4 / NTFS / FAT /
  exFAT 五种后端，只剩 ISO 9660。
