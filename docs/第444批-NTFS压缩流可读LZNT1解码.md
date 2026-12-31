# 第 444 批：NTFS 压缩流从「一律拒绝」改成真能读——补 LZNT1 解码器与压缩单元遍历

## 一、问题

440 批（`docs/第440批-NTFS压缩加密流被当成明文.md`，KI-26）发现 NTFS `$DATA` 属性头 `0x0C` 处的 16 位 flags 里 `0x0001` 是 **LZNT1 压缩**、`0x4000` 是 EFS 加密，而本驱动根本没读过它：压缩文件顺着一条合法的 runlist 读出来的是**编码后的字节**——长度对、内容全错、没有任何错误码，看起来像一次成功的复制。

440 批的处理是**读、写、截断三条路一律拒绝**（打印 `is LZNT1-compressed` 后返回 -1）。这比交出垃圾好得多，但它把整类文件变成了死路：Windows 的资源管理器「压缩属性」、`compact /c`、以及大量安装包/日志/游戏资源就是这种形态。一个 NTFS 分区里只要有几个压缩目录，那些目录在 Novus 里就完全打不开。

LZNT1 是**有公开格式、可以纯解码**的：它不需要重新编码就能把字节还原出来。拒绝读只是当时没有解码器，不是格式不允许。

## 二、改法

### 1. 解码器 `fs/ntfs/lznt1.c`

`lznt1_decompress(src, slen, dst, dcap, *out_len)` 是纯函数、无分配、无全局状态，格式如下：

- 流由 chunk 组成，每个 chunk 以 16 位头开始：低 12 位 = `payload_len - 1`，bit 15 = 「本 chunk 是压缩的」，bit 12..14 = 签名，**必须是 `0b011`**；
- 头为 `0x0000` 视为零填充，停止解码（单元比它占的簇短时，编码器/格式化把余下填零）；
- 只剩 1 个字节视为簇尾填充，停止；
- 未压缩 chunk（bit 15 = 0）：payload 原样拷到输出；
- 压缩 chunk：payload 是一串「1 个 flags 字节 + 最多 8 个 token」，flags 的 bit 由低到高对应这 8 个 token，0 = 字面量（1 字节），1 = 两字节 back-reference：**长度 = 低 12 位 + 3**、**距离 = 高 4 位 + 1**；
- back-reference 只允许落在**本 chunk 已输出的 4 KiB 窗口内**（`dist > dp - chunk_start` 即畸形），phrase 也不许越过 4 KiB 窗口；
- 任何越界、签名不符、payload 超出已读长度、phrase 溢出窗口，一律返回 -1——**不返回半截结果**。

### 2. 压缩单元遍历（`fs/ntfs/ntfs_core.c`）

`ntfs_attr_t` 新增 `comp_exp`，取自非驻留属性头 **`0x22`**（压缩单元指数；0 按 4 处理，超过 6 拒绝）。一个压缩单元有且只有三种形态，runlist 就是判据：

| 单元内已分配簇数 | 含义 | 处理 |
|---|---|---|
| 0 | 稀疏单元 | 输出全零，不读介质 |
| = `2^comp_exp` | 编码器压不小，单元原样存 | 走 `ntf_run_read` 直接读（可以跨多个 run） |
| 0 < k < `2^comp_exp` | k 个簇装的是整个单元的 LZNT1 流 | 要求这 k 个簇由**从单元首簇开始的那一条 run 连续持有**，读到 `raw` 后 `lznt1_decompress` 到 `dec`，解出不足单元长度时尾部补零 |

Windows 不会把一个压缩单元拆到两条 run 里，也不会让单元的首簇落在单元以外的 VCN 上；这两种形状直接判畸形（`is LZNT1-compressed and a compression unit does not decode, refusing`），而不是「尽力解一点」。

`ntfs_data_read()` 的分支变成三路：EFS → 仍然拒绝（文案不变）；LZNT1 → `ntf_data_read_lznt1()`；其余 → 原来的 `ntf_run_read()`。写与 truncate 依旧由 `ntf_data_unwritable()` 拦住（本驱动不会重新编码，硬写会把「布局说是压缩的、字节其实不是」的文件留在盘上），文案改成 `cannot re-encode it`。

### 3. 构建接线

`Makefile` 里 `fs/ntfs/ntfs_core.c` 之后插入 `fs/ntfs/lznt1.c`；`scripts/ntfs-compressed-selftest.sh` 的编译行加上同一个源文件；新增 `scripts/lznt1-selftest.sh`，并把它注册进 `scripts/ci_host.py`。

**连带修的一处回归**：`ntfs_core.c` 现在引用 `lznt1_decompress()`，而宿主机用例是**各自**编译 `ntfs_core.c` 的（每个 `.sh` 都自己写一遍源文件清单），所以除 `ntfs-compressed-selftest.sh` 之外的 **16 个 `scripts/ntfs-*.sh`**（append/durable/free/geometry/index/io/mkdir-dot/name/promote/record-free-order/rename/size-sync/sparse-append/sparse-hole/statfs/trunc）全都因为缺一个符号而链接失败。这一条是 54 上的全套 CI 抓出来的（`16 FAIL`，全部是 NTFS 用例、耗时都 0.7–0.9 s，典型链接期失败），本批已给这 16 个脚本的编译行补上 `fs/ntfs/lznt1.c`，并在本机逐个复跑确认 17 个 NTFS 用例全部 `rc=0`。

## 三、用例

**新增 `scripts/lznt1-selftest.c`（28 条断言）**：只测解码器本身，不碰文件系统。覆盖 raw chunk、纯字面量、字面量+回引、零填充结束、坏签名、payload 越界、chunk 首之前引用、phrase 跨 4 KiB 窗、输出缓冲不足、`literal + 4095 字节回引`填满整块、两个 4 KiB raw chunk、跨 chunk 继续解码、空输入。

**`scripts/ntfs-compressed-selftest.c` 从 125 条扩到 151 条**（+26），新增三节：

- **§K 压缩文件读回正确内容**：造一个 2 簇（8192 B）文件，`flags |= 0x0001`、`comp_exp = 4`，介质上只写 2 个 chunk（各 `03 B0 02 5A FC 0F`：字面量 `Z` + 4095 字节回引，整块填 `0x5A`）。断言：整文件读出等于 8192 个 `0x5A`；**跨 chunk 偏移**（4000 起 200 字节）对；**末端只读 1 字节**（8191 起 64 请求）返回 1 且字节为 `0x5A`。
- **§L 解不出的流整条拒绝**：把 chunk 的签名字节改坏 → 返回 -1，且调用方缓冲区首尾仍是 `0xEE`（没被写半截）；复原签名、清掉 flags 后 → 读出的是介质上的原始字节（证明 §K 的成功不是「恰好等于原始字节」）。
- **§M 整单元已分配时不解码**：4 簇文件 + `comp_exp = 2`（单元 = 4 簇，正好填满）→ 走 raw 路径，读出等于写入内容。

## 四、证据

**本机（msys gcc，`-Wall -Wextra -Werror`）**：`bash scripts/lznt1-selftest.sh` → `lznt1 selftest: 28 checks, 0 failures`；`bash scripts/ntfs-compressed-selftest.sh` → `ntfs compressed/encrypted selftest: 151 checks, 0 failures`。

**反向验证**（在 `ntf_data_read_lznt1()` 入口插 `return -1;`，即退回 440 批「压缩流一律拒绝」，只改这一处）：`151 checks, 10 failures`，失败项全部落在新节上——§K 的 6 条（整文件、跨 chunk、末端）、§M 的 2 条，以及 §B/§E 里「能解码的流不该报 bad unit」的 2 条：

```
FAIL line 261: log_has("is LZNT1-compressed and a compression unit does not decode")
FAIL line 346: lines >= 1u
FAIL line 406: ntfs_data_read(&fs, zrec, 0u, got, 2u * CS) == (int)(2u * CS)
FAIL line 407: memcmp(got, want, 2u * CS) == 0
FAIL line 411: ntfs_data_read(&fs, zrec, 4000u, got, 200u) == 200
FAIL line 412: memcmp(got, want + 4000u, 200u) == 0
FAIL line 415: ntfs_data_read(&fs, zrec, 2u * CS - 1u, got, 64u) == 1
FAIL line 416: got[0] == 0x5Au
FAIL line 459: ntfs_data_read(&fs, rrec, 0u, got, 4u * CS) == (int)(4u * CS)
FAIL line 460: memcmp(got, big, 4u * CS) == 0
```

改回后复跑，两个用例回到 151/0 与 28/0。

**构建（54 上跑，本机不起 msys 窗口）**：`bash /home/zcy/run_build.sh` → `/home/zcy/build.log` 末行 `exit=0`（`[54-build] EFI + ISO ok 2026-12-21T19:16:37+08:00`），日志里确有 `-c fs/ntfs/lznt1.c -o build/fs_ntfs_lznt1.o`（真编译，`-Wall -Wextra` 无告警）。

`out/NOVUS.EFI` md5 `8022a67c1a0dc4ceff0b60c5b7d20cb2`（443 批 `2a1cb461…`，变了）；`out/novus-live-1.6.0.iso` 72,955,904 B md5 `74310ad2030739fe586731daab4f3843`。

**54 上全套 `ci_host.py`**：**175 PASS / 0 FAIL / `CI_EXIT=0`**（443 批基线 174 条，本批新增 `lznt1-selftest.sh`）。其中 `[PASS] lznt1-selftest.sh` 与 `[PASS] ntfs-compressed-selftest.sh` 在列，16 个此前链接失败的 `ntfs-*.sh` 也全部回到 PASS。

> 过程记录：本批第一次跑全套 CI 时是 `159 PASS / 16 FAIL`，16 条全是被 `ntfs_core.c` 新引用拖垮的 NTFS 用例（都给它们补了 `fs/ntfs/lznt1.c` 之后重跑才到 175/0）。这条留在这里，因为它正是「必须跑全套」的理由——单跑改了的那几个 `.sh` 是看不出这个回归的。

## 五、本轮没做到的

- **不能写、不能 truncate 压缩文件**：本驱动不会重新编码（要把改过的字节重新压成 LZNT1 单元才能保持「布局说是压缩的」这个一致性），所以写/截断仍然拒绝。这是本批有意保留的边界，不是遗漏。
- **EFS 仍无解码器**：没有私钥/证书链的支撑，这条读不了。
- 用例里的 NTFS 记录是**手工构造**的，不是在一张真实的 Windows 压缩卷上端到端验证的：`ntfs-compressed-selftest` 直接用 `ntfs_create_with_data()` 造记录再改属性头，所以它证明的是「给定这种字节布局，驱动读出的内容正确」，不证明「Windows 实际写出来的布局就是这样」——布局依据是 [MS-XCA] 与 NTFS 属性头的公开定义。
- 单元指数上限 6（64 簇）：更大的单元会被拒（要一次缓冲两份单元，内存代价翻倍）。
- 跨两条 run 的压缩单元、以及首簇不在单元起点的单元被拒（Windows 不产生这种形状）。

## 六、待办清单更新

- KI-26 从「压缩流读不了」改成「压缩流能读、写与 EFS 仍拒绝」，`docs/已知问题.md` 已同步。
- 待办 2（浏览器 scheme 缺口）、4（非理想设备用例）、5（UI 可截图缺陷）、6（长会话键盘失效）未动。
- 新增可跟进项：真实 Windows 压缩卷上的端到端验证（需要一张带压缩目录的 NTFS 镜像与 QEMU 侧的读文件路径），以及压缩文件的写入（要重新编码）。
