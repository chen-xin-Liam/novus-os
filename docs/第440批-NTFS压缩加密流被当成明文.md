# 第 440 批：NTFS 的压缩流与加密流被当成明文交出去

## 一、问题

NTFS 记录里 `$DATA` 属性头的 `0x0C` 处有 16 位 flags：`0x0001` = LZNT1 压缩，`0x4000` = EFS 加密，`0x8000` = 稀疏。本驱动从来没读过这个字段：

```
$ git show HEAD:fs/ntfs/ntfs_core.c | grep -c "0x0C"
0                        # 属性头的 flags 字段一次都没被读过
$ git show HEAD:fs/ntfs/ntfs_core.c | grep -in "lznt1\|efs\|compress"
1268:  ntf_st16(na + 0x22, 0u);           /* no compression unit */
```

`ntfs_attr_load()` 里关于属性头只取了 `out->non_resident = a[8];`，`a + 0x0C` 那两字节从头到尾没人看；唯一与压缩有关的代码是格式化器把 compression unit 写成 0，所以**系统自己造的卷永远不会有这两个标志**——它们只会出现在从 Windows 带过来的 NTFS 盘上，而那正是这张盘的主要用途（和 Windows 共享）。

两个后果都是静默的：

**① 读。** LZNT1 压缩文件的 runlist 是一条完全合法的 runlist——压缩单元的数据按簇顺序排在那里，只是每个单元的头两个字节是压缩块头（`0x3000 | 长度` 标志 + 块长）。`ntfs_data_read()` 拿 `ntf_run_read()` 顺着 runlist 读，读出来的就是**编码后的字节**：调用方（文件管理器、`cp`、浏览器打开本地文件）拿到一段长度正确、内容全错的数据，没有任何错误码。用户看到的是"复制出来的文件是乱的"，而系统从头到尾没有说过一句话。EFS 加密文件更糟：读出来的是密文，如果被当文本打开，等于把密文当正文渲染。

**② 写与截断。** 写路径把明文直接写进一个按 LZNT1 单元组织（每单元 16 簇、单元头记录本单元压缩后长度）的流里：压缩单元头没有更新、单元长度对不上，Windows 侧下次读取会按错误的边界解压，结果是文件损坏或整个单元被丢弃。`ntfs_data_truncate()` 更直接：它会把 runlist 重排成"新长度需要的簇数"，而压缩流的簇数与文件长度的关系不是它算的那条式子，重排之后这条流在 Windows 里就是坏的。

三条路共同的根因不是"少写一个解码器"，而是**驱动没有任何地方知道自己拿到的是编码流**——日志里没有提示，状态栏没有提示，用户无法判断"这个文件复制出来是乱的"到底是介质坏了还是系统不支持。

## 二、改法

不做 LZNT1/EFS 解码器（那是另一个量级的工程），做**明确拒绝 + 一次可查的提示**，让失败可见：

1. `fs/ntfs/ntfs.h`：新增 `NTFS_ATTR_F_COMPRESSED 0x0001u`、`NTFS_ATTR_F_ENCRYPTED 0x4000u`、`NTFS_ATTR_F_SPARSE 0x8000u`；`ntfs_attr_t` 增加 `UINT16 flags;`（注释指向 `NTFS_ATTR_F_*`，并说明稀疏位由 `ntfs_run_t.sparse` 另行表示，这里保留原值供调用方判断）。
2. `fs/ntfs/ntfs_core.c`：
   - `ntfs_attr_load()` 在 `out->non_resident = a[8];` 之后加 `out->flags = ntf_le16(a + 0x0C);`。
   - 新增 `static int ntf_data_encoded(UINT16 flags, UINT32 rec)`：无相关位返回 0；命中则用 `static UINT32 reported`（上限 8 次）打印一次 `[NTFS] record <hex> is LZNT1-compressed; this driver cannot decode it, refusing` 或 `... is EFS-encrypted; ...`，返回 1。上限 8 是为了让"打开一个装满压缩文件的目录"不至于把串口刷满，同时保证至少有一条能看见。
   - `ntfs_data_read()`：闸门放在 `size = ntf_le64(a + 0x30); if (off >= size) return 0;` **之后**——读到 EOF 仍然返回 0，这不是错误，不能因为文件被压缩就把"读完了"变成"失败了"。之后 `if (ntf_data_encoded(ntf_le16(a + 0x0C), rec) != 0) return -1;`。
   - `ntfs_data_write()`：`ntfs_attr_load()` 之后插 `if (at.non_resident != 0u && ntf_data_encoded(at.flags, rec) != 0) { kfree(at.value); return -1; }`。
   - `ntfs_data_truncate()`：`if (found == 0 || alen < NTFS_ATTR_HDR) return -1;` 之后插 `if (recbuf[off_a + 8] != 0u && ntf_data_encoded(ntf_le16(recbuf + off_a + 0x0C), rec) != 0) return -1;`。
3. **只看非常驻路径**。常驻值永不被编码：LZNT1 只在值大到装不进记录（约 700 字节）时才会启用压缩，EFS 的数据根本放不进记录（加密后的元数据另存 `$EFS` 属性）。所以三条闸门全部写在"非常驻"分支里，常驻值即使 flags 上带着这两位也照常读——**这是刻意划出的边界**，用例 H 专门钉住它，防止将来有人把闸门提前、把所有带标志的文件一律拒掉。

## 三、用例

新增 `scripts/ntfs-compressed-selftest.c` / `.sh`（登记进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`，`ntfs-sparse-hole-selftest.sh` 之后），**125 条断言**（A–J）：

- `kputs` 被重定向到全局 `g_log` 缓冲，所以能断言**拒绝的措辞**（而不仅仅是返回 -1）：只报 `-1` 的话，把闸门退化成"所有非常驻读都失败"也能过。
- `set_data_flags(rec, flags)` 直接改记录里 `$DATA` 头 `0x0C` 的两个字节再 `ntfs_record_write()`，不经过任何驱动写路径——夹具不依赖被测代码。
- A：普通 8 KiB 文件读通、逐字节比对。
- B：置 `0x0001` 后读返回 -1、日志含指定句式、**调用方缓冲没被写入**（读之前填 `0xEE`，读完之后首尾仍是 `0xEE`）、`off >= size` 仍返回 0。
- C：清标志后读回原字节（证明拒绝过程没有动介质）。
- D：写被拒，文件内容与大小都没变。
- E：`ntfs_data_truncate()` 被拒，大小与内容都没变。
- F：`0x4000` 走 EFS 文案，且**不含** LZNT1 文案（两个标志的提示不能串）。
- G：`0x8000` 稀疏仍可读（稀疏是支持的特性）；`0x8000 | 0x0001` 仍拒绝（稀疏不能把压缩"洗白"）。
- H：**常驻值置压缩位仍能读出 64 字节**——拒绝边界只覆盖非常驻流。
- I：连读 64 次，日志行数 `>= 1` 且 `<= 8`（限额生效，既不静默也不刷屏）。
- J：置位后 sync / unmount / remount，标志仍在、读仍拒；清位后读回原字节。

## 四、证据

**正向（54）**：`bash scripts/ntfs-compressed-selftest.sh` → `ntfs compressed/encrypted selftest: 125 checks, 0 failures`，rc=0。

**反向验证（54，`/tmp/neg440.py`，四组各自从备份恢复后只改一处）**：

```
no-read    rc=1  ... 70 failures
           FAIL line 218: ntfs_data_read(&fs, rec, 0u, rd, 8u * CS) == -1
           FAIL line 219: log_has("is LZNT1-compressed; this driver cannot decode it, refusing")
           FAIL line 221: rd[0] == 0xEEu && rd[8u * CS - 1u] == 0xEEu
           FAIL line 254/255: EFS 文案缺失
no-write   rc=1  FAIL line 235: ntfs_data_write(...) == -1
           FAIL line 240/249/264/320: memcmp(rd, before, 8u * CS) == 0
no-trunc   rc=1  FAIL line 244: ntfs_data_truncate(...) == -1
           FAIL line 245: data_size_of(rec) == 8u * CS
           FAIL line 248/249: 读回长度与内容对不上
overbroad  rc=1  FAIL line 224: ntfs_data_read(&fs, rec, 8u * CS, rd, 16u) == 0
           FAIL line 281/282: 常驻文件读不出来（闸门提前到常驻分支的代价）
restored
```

四组各自只打掉自己那一个守卫，互不代办；`overbroad` 那一组同时证明"常驻不拒绝"这条边界被断言钉住了。

**构建（在 192.168.1.54 上跑，本机不起 msys 窗口）**：`bash /home/zcy/run_build.sh` → `BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，日志第 7 行可见 `x86_64-w64-mingw32-gcc ... -c fs/ntfs/ntfs_core.c -o build/fs_ntfs_ntfs_core.o`（真重编，不是跳过）。

**产物**：`out/NOVUS.EFI` md5 `c23abcbc4a400bc883da86ec0e09f631`（439 批为 `6ed4b37b…`，变了——本轮只有 `ntfs.h` / `ntfs_core.c` 参与内核链接）；`out/novus-live-1.6.0.iso` 72,939,520 B md5 `fa819d988bc5aa2f40ed20a5a2b105ef`。镜像内证据：`objdump -t out/NOVUS.EFI` 有 `ntfs_data_read`（`0xbd350`）与 `ntfs_data_truncate`（`0xbd560`）；`ntf_data_encoded` 是 `static`，被内联进三个调用点，没有独立符号（其行为由链接真实 `fs/ntfs/ntfs_core.c` 的宿主机用例证明）。

**全套用例（54）**：`173 PASS / 0 FAIL / CI_EXIT=0`（439 批 172 + 本轮新增 1），新增那条 `[PASS] ntfs-compressed-selftest.sh`。

## 五、本轮没做到的

- 没有实现 LZNT1 解压和 EFS 解密，只是明确拒绝并把原因打到串口（这也是本轮"修到能用"的边界：从"静默返回垃圾"变成"明确报错"，但压缩文件在 Novus 里仍然读不了）。
- 没有 QEMU 截图：本批不动 UI，按 434/435/438/439 的口径处理。
- 压缩文件在**写**路径上被拒之后，文件管理器能否把这个 -1 变成一条用户可见的提示，没有单独验证（本批只保证驱动层返回 -1 且不动机质）。
- 稀疏位 `0x8000` 保留在 `flags` 里但没有新增语义：稀疏的补零仍由 `ntfs_run_t.sparse` 表示，两处信息没有合并。

## 六、待办清单更新

- 3) 扫 `fs/ntfs/*` 的降级路径：LZNT1/EFS 这条从"完全没看见"变成"明确拒绝"，解码器仍未实现（与 ext4 非 block-mapped 并列，属大工程）。
- 1)、2)、4)、5)、6) 本轮未动。
