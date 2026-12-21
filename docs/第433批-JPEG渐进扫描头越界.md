# 第 433 批：渐进式 JPEG 的扫描头没校验，越界读表 + 越界写堆

日期：2026-12-21　分支：`fix/nightly-bugfixes`

## 一、SOS 头里的 Ss/Se 被直接当数组下标用

`graphics/nd_jpeg.c` 的 `jp_parse_sos()` 解析扫描头时只把两个字节读进
`d->ss` / `d->se`，一个检查都没有：

```c
d->ss = d->p[sos_pos + 5 + ns * 2];
d->se = d->p[sos_pos + 6 + ns * 2];
d->ah = d->p[sos_pos + 7 + ns * 2] >> 4;
d->al = d->p[sos_pos + 7 + ns * 2] & 15;
```

而渐进式解码的两个块函数直接拿它们当循环上下界和表下标：

```c
static void jp_block_prog_first(jp_dec_t *d, short *co) {
  int k = d->ss;
  ...
  while (k <= d->se) {
    ...
    co[jp_nat[k]] = (short)(jp_extend(jp_bits_receive(b, s), s) << d->al);
  }
```

`jp_nat[]` 是 64 项的 zig-zag 常量表，`co` 是一块 64 个 short 的系数槽。规范里
Ss/Se 只能是 0..63 且 Ss ≤ Se，代码却信任了文件：

* `Se = 200` 时 `k` 走到 64..200，**越界读 `jp_nat[]` 136 项**；
* 读到的那个字节被当成系数序号写进 `co[]`，而 `jp_nat[]` 之后的常量既可能
  > 63（直接写飞），也可能落在 `co[]` 里的错误位置（画错但不报错）；
* `nd_jpeg_decode()` 全程不报错，返回 **0（成功）**。

`jp_block_prog_refine()`（逐次逼近的细化扫描）用的是同一对边界，同样的越界。

这不是理论问题：`jpeg-sos-selftest` 里那个 8×8 单分量帧，系数区只有 128 字节，
`Se = 200` 的实际效果是**在分配块后 27 字节处落笔**（面板被写成 `0x01`），
堆上相邻的元数据就成了受害者。镜像查看器、桌面壁纸、OOBE 预览都走这条解码器，
一张构造过的 `.jpg` 就够。

## 二、改法

`jp_parse_sos()` 读完四个字段后分两种情况：

* **渐进式（SOF2）**：`ss > se || se > 63` → `-1`；`ah > 13 || al > 13` → `-1`。
  13 是硬上限：系数是 16 位有符号短整型，第 15 位是符号位，`Al = 13` 是最后一个
  还能细化到的位面。
* **顺序式（SOF0/SOF1）**：这四个字节在顺序扫描里根本不被读取，野生文件里见过
  写成 `0/0` 或其他值的编码器，它们都能正常解出来。所以这里**归一化**成
  `0 / 63 / 0 / 0` 而不是拒绝——把"编码器写得随意但能看"的文件挡在门外是退步。

拒绝发生在扫描数据被解之前，`nd_jpeg_decode()` 走正常的失败清理路径，不再有
半解状态。

## 三、用例

新增 `scripts/jpeg-sos-selftest.c` + `.sh`，直接 `#include "../graphics/nd_jpeg.c"`
编译发行版解码器本身（不复制代码），配一个带毒面板的分配器：

* `kmalloc` 每次给出的缓冲区前面 16 字节 `0xCD` 头面板、后面 512 字节 `0xAB`
  尾面板；
* **面板在 `kfree()` 里检查**——解码器返回前自己就把平面释放了，只在 `decode()`
  返回后查会漏掉（这是本轮第一次跑没报 violation 的原因）；
* 合成帧构造器 `build(&j, sof, ss, se)`：8×8 单分量、DQT/DHT/SOS/熵数据/EOI 齐全，
  AC 表 counts[0] = 2 且两个符号都是 `0x01`（run 0 / size 1），于是任意比特都解成
  "一个系数、无零游程"，100 组 `FF 00` 填充位足够把 `k` 推到 200。

六个用例，12 条断言：

| # | 帧 | 期望 |
| --- | --- | --- |
| 1 | 渐进 `Ss=64 Se=200` | `-1`，面板完好 |
| 2 | 渐进 `Ss=0 Se=64`（刚好越过块尾一个） | `-1`，面板完好 |
| 3 | 渐进 `Ss=63 Se=0`（空带） | `-1`，面板完好 |
| 4 | 渐进 `Ss=0 Se=0`（合法 DC 扫描） | `0`，面板完好 |
| 5 | 基线 `Ss=0 Se=63` | `0`，面板完好 |
| 6 | 基线 `Ss=64 Se=200`（乱写但顺序扫描不读） | `0`，面板完好 |

`scripts/ci_host.py` 的 `OPTIONAL_SHELL` 里登记了 `jpeg-sos-selftest.sh`。

## 四、证据

| 项 | 结果 |
| --- | --- |
| 修前（HEAD 版 `nd_jpeg.c` 编同一用例） | `[JPEG-SOS] 12 checks, 4 failures, 1 panel violations`，rc=1；`FAIL free: tail panel of #1 (size 128) byte +26 = 0x01 (store 27 bytes past the end of the allocation)` + 3 条 `decode(...) == -1` 失败（三个非法帧全部被当成成功解出） |
| 修后 | `[JPEG-SOS] 12 checks, 0 failures, 0 panel violations`，rc=0 |
| 既有 JPEG 用例 | `imgview-fit: 32 checks, 0 failures`；`imgview-gif: 60 checks / 0 failures`；`display-selftest.sh` 两条 `[TEST] ... PASS` |
| 夹具 | `scripts/data/*.jpg` 五张全是 SOF=0xC0 基线（`imgview-12mp` / `-exif6` / `-photo` / `-port` / `-small`），渐进路径此前**没有真实文件覆盖**，本批的合法渐进帧是合成帧 |
| 构建 | `build_sync.cmd` 末行 `exit=0`；`out/novus-live.iso` 72,988,672 B，md5 `DDEA168133FDC2EB755F73393A2CFCC5`；云主机 `md5sum` 一致 |
| 镜像内校验码 | `objdump -d out/NOVUS.EFI` 的 `nd_jpeg_decode` 里有 `cmp $0x3f,%ecx` 紧跟 `cmp $0xd,%dl` / `cmp $0xd,%r11b` —— `se > 63`、`ah/al > 13` 两道闸门确实在镜像里 |
| 全套用例 | `ci_host.py` **167 PASS / 0 FAIL**（432 批基线 166 + 本批新增 1 条 `jpeg-sos-selftest.sh`） |
| QEMU | `qrun_net.sh q433 -cdrom n433.iso`：串口 `[info] [BOOT] deferred phase done` / `[DWM] double buffered: two scanout objects`，无 panic；截图 1024×768 桌面壁纸（JPEG 由本解码器解出）+ 设置页（运行时间 / 内存 42 MB / 7 任务·3 窗口）+ 文件管理器「此电脑/应用」14 项 |

> 全套用例第一次跑时机器上还有 14 个 `rustc` 在跑 fat-LTO，`nuspy-exec-selftest.sh`
> 被 120 s 超时判失败（`166 PASS / 1 FAIL`）；机器空下来后同一条 `ci_host.py`
> 重跑是 `167 PASS / 0 FAIL`，失败项与本次改动无关。

## 五、本轮没做到的：imgview 的重链

`graphics/nd_jpeg.c` 在 `apps/build.rs` 的 `rerun-if-changed` 列表里，改它会强制
重编 Rust 应用侧（17 个 bin，每个都是 fat LTO 链接）。本机实测：

* 全量：14 个 `rustc` 并行跑 47 分钟，一个 bin 都没落地；
* 只重链 `imgview`（`imgview_jpeg.c` 内嵌 `nd_jpeg.c`，是唯一受影响的应用）：
  累计 2500 s CPU 后 CPU 计时不再增长（工作集只有 70 MB、系统还有 4.2 GB 空闲，
  不是换页），进程挂住，两次尝试都一样。

所以本批的 ISO 里**`imgview.bin` 仍是上一批的旧解码器**（39,608 B，未含本修复），
内核侧（桌面壁纸、OOBE 预览）已经是修好的版本。缓存用例覆盖的是同一份
`graphics/nd_jpeg.c` 源码，但"应用侧二进制已修复"这一点本轮没有做到，留到下一轮。

## 六、本轮的环境问题（如实记录）

这台机器上 `make` 走 `build/rust-apps`（经 `C:\novusb` junction，或直接用中文
路径 `C:\Users\张辰宇\Downloads\novus-os-main`）时，`rustc` 编译 `novus-apps`
会稳定失败：

```
error: failed to copy bitcode to object file: 另一个程序正在使用此文件，进程无法访问。 (os error 32)
```

同一个 crate 在纯 ASCII 的空目标目录里第一次编译是正常的（7 秒出 rlib），
对已存在的 rlib 重新编译则复现上述错误。本轮为了拿到 `exit=0` 的 ISO，沿用上一批
的 `out/apps/*.bin` 并把 `build/apps.stamp.406`、`build/novusd.stamp.reuse406`
的时间戳对齐到它们之后，让 make 跳过 Rust 两步、只重编内核并重新打包 ISO；
Makefile 本身没有改。这属于本机工具链/路径问题，不是仓库里的代码缺陷。
