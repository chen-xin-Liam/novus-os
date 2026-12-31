# 第 446 批：NTFS 的「有效数据长度」从来没被读过——预分配的文件尾把介质残留当正文交出去

## 1. 问题

NTFS 每个非常驻 `$DATA` 属性头里有两个长度字段：

- `0x30`（Allocated Size）：分配给这个流多少簇；
- `0x28`（Data Size）：文件的逻辑长度，也就是 `stat` 报出去的大小；
- `0x38`（Initialized Size / Valid Data Length，下文 VDL）：**这个流里真正被写过的字节数**。

两者之间（`[VDL, Data Size)`）的字节属于文件，但从来没被写过，NTFS 规定读出来是零。Windows 会产生这种形态的地方很多：`SetFileValidData()` 把文件长度直接拉到很大、下载器先 `SetEndOfFile()` 再顺序填、数据库或虚拟机镜像预分配后渐进写入。这些簇被分配了，但介质上留着的是**分配之前那块空间里的东西**——前一个被删文件的内容，或者同一时刻另一个文件的簇。

本驱动在 446 批之前的状态是自相矛盾的：

- 写路径**一直在维护** `0x38`：`ntfs_data_write()` 每次写都把 `0x38` 抬到写入末尾，`ntfs_data_truncate()` 把它归零，`ntfs_append` 系列也跟着同步；
- 读路径**一次都没读过**它：`ntfs_data_read()` 拿到 `Data Size` 就把请求原样交给 `ntf_run_read()`，从介质上读。

于是同一份盘，在 Windows 里读预分配尾部是零，在 Novus 里读出来是残留字节：长度正确、错误码是 0，`cp` 出来的文件比源文件多一段「别人的数据」。这与 441 批修的 ext4 未写 extent 是同一类问题——静默把介质残留当文件内容交出去——只是 ext4 的线索是 extent 的 bit 15，NTFS 的线索是属性头的 `0x38`。

另一半是写路径的漏洞：既然读开始尊重 VDL，那么「写入落在 VDL 之后、把 VDL 抬过原来那段空隙」就会把空隙里的残留字节一次性发布成文件内容。读路径修好之后这个洞必须一起堵上，否则只是把泄漏从「读出来」挪到「写完读出来」。

## 2. 改法

`fs/ntfs/ntfs_core.c`：

- `ntfs_attr_load()` 非驻留分支读 `0x38` 存进 `out->init_size`，并钳到 `data_size`——记录说「已初始化数据比文件还长」是损坏，不能拿这个字段把读操作带到文件之外，钳制而不是拒绝（钳制后仍能读出前 `data_size` 字节，比整条拒绝更接近可用）；
- `ntfs_data_read()` 非驻留分支：先把 `vdl` 钳到 `size`（同一条理由），然后分三种情况
  - `off >= vdl`：整段请求都在 VDL 之后，`memset(buf, 0, len)`，返回 `len`；
  - 跨边界：`tail = off + len - vdl`，只读 `want = len - tail` 字节，读完 `memset(buf + want, 0, tail)`，返回 `len`；
  - 完全在 VDL 之内：照旧读，行为不变。
  返回长度始终等于调用方要到的有效长度（`size` 钳制之后的 `len`），「读到文件末尾之外」仍然是返回 0，语义没变。
- `ntfs_data_write()` 非驻留写路径：原有「`off > data_size` 时先 `ntf_zero_gap()` 把 `[data_size, off)` 清零」之后新增一段——当 `init_size < data_size` 时，把 `[init_size, min(off, span))`（且不超过 `data_size`）也先清零。两个作用：写进来的数据前面那段「属于文件但没写过」的字节在 VDL 抬过去之后必须读作零；写落在 VDL 之后的预分配尾部时，也不会把 `[VDL, off)` 的残留字节顺带发布出去。

EFS 拒绝、`size` 钳制顺序、`at.non_resident` 判断、压缩流的 `ntf_data_read_lznt1()` 分支都保持原样——压缩流的 VDL 同样按零读（`want` 先被 VDL 收窄，剩下的尾部在这里补零，不会走解码器）。

## 3. 用例

新增 `scripts/ntfs-vdl-selftest.c` + `scripts/ntfs-vdl-selftest.sh`（登记进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`，`ntfs-sparse-hole-selftest.sh` 之后），**40 条断言**：

- 夹具：2 簇文件（簇大小按用例自带的小簇算），`plant_stale()` 把第二个簇整簇写成 `0xA5 ^ (i*7)` 模拟「分配前这块空间里的残留」；`set_vdl()` 直接改记录里 `$DATA` 头 `0x38`（不经过被测写路径，夹具独立）；
- §A VDL = 1 簇、`data_size` = 2 簇：整文件读 2 簇，前半等于原文、后半**全零**；跨边界读 `CS-4, 8` → 前 4 字节原文 + 后 4 字节零；纯尾部读 `CS+100, 16` → 16 字节零且返回 16；`off = 2CS` 返回 0；
- §B `VDL = 0`（刚 `SetEndOfFile` 还没写）：整文件读全零；
- §C `VDL = 3CS > data_size`（损坏记录）：钳到 `data_size`，仍读出真实的 2 簇原文——证明钳制没有把可用数据一起丢掉；
- §D 先 `VDL = CS` 再写 `CS+8, 4` 字节：返回 4，读回 `[CS, CS+8)` 全零、`[CS+8, CS+12)` 等于刚写入的字节、`[CS+12, 2CS)` 仍全零；
- §E remount 后 `at.init_size == CS+12`、`at.data_size == 2CS`，读出仍正确——VDL 是落盘的字段，不是内存里的临时状态。

## 4. 证据

- 正向（54）：`ntfs vdl selftest: 40 checks, 0 failures`。
- **反向验证**（把 `if (vdl > size) { vdl = size; }` 临时改成 `vdl = size;`，即退回「完全按 VDL 裁剪」的过度修复）：`40 checks, 6 failures`，失败项是 `line 189 all_zero(rd + CS, CS)`（byte 0 = a5，残留泄漏回来）、`line 195`、`line 200`、`line 210`（byte 0 = 05）、`line 232`（byte 0 = f1）、`line 251`；改回后 40/0。
- 同族回归（本机 msys，全部 0 failures）：`ntfs-sparse-hole` 71、`ntfs-compressed` 168、`ntfs-io` 43、`ntfs-sparse-append` 55、`ntfs-append` 71、`ntfs-trunc` 70、`ntfs-size-sync` 42、`ntfs-durable` 21（flushes=3 cuts=3）。
- 构建在 192.168.1.54 上跑：`/home/zcy/build.log` 末行 `exit=0`（`[54-build] EFI + ISO ok 2026-12-21T19:53:07+08:00`），`out/NOVUS.EFI` md5 `89bc3928d5061e16410f8ae69a9d347a`（445 批 `6e16ead6…`）、`out/novus-live-1.6.0.iso` 72,955,904 B md5 `9943e3d3ef54028dcd4bca2d5cb7fa8b`。
- 54 上全套 `ci_host.py`：**176 PASS / 0 FAIL / `CI_EXIT=0`**（445 批 175 + 本轮新增 1），`[PASS] ntfs-vdl-selftest.sh - 0.815s` 在列。

## 5. 本轮没做到的

- 没有实现 `SetFileValidData` 的等价操作：本驱动不会「只把 `data_size` 拉大、把 `0x38` 留在原处」，写多少就把 VDL 抬到多少。也就是说 Novus 自己产生的预分配尾只能靠 `truncate` 到末尾再写回来，没有「先占位后填」的接口。
- 不会把 VDL 往回缩（`FSCTL_SET_ZERO_DATA` 之外的「丢弃已初始化数据」语义没有入口）。
- 压缩流的 VDL 只在读取端按零处理，没有拿真实 Windows「压缩 + 预分配」的镜像验证过；本批的夹具是非压缩文件。
- 写路径为了不发布残留字节，会把 `[init_size, off)` 先清零再写，写落在很远的位置时会多出一次整段清零的 I/O。这是正确性优先的取舍，未做「只在必要时清零」的优化。

## 6. 上游同步与待办更新

- `git fetch upstream main`（chen-xin-Liam/novus-os，SSH `id_ed25519_zcy`）后 `git rev-list --left-right --count upstream/main...HEAD` = `0 5`：**上游 main 无新提交**（仍 `4fb163407`），本轮无需合并、无需重跑上游改动。
- 待办清单：第 3 条「继续扫 `fs/ntfs` 的降级路径」中本批划掉一条（`$DATA` 的 `0x38` 未读）；第 1、2、4、5、6 条不变。
