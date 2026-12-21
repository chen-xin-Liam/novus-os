# 第 425 批：ISO 9660 的 Rock Ridge 长文件名跟随 "CE" 续区

## 现象

在 Linux / macOS 上直接用 `xorriso`、`genisoimage -R` 烧出来的光盘（没有 Joliet），
长文件名在 Novus 里列成 8.3 大写标识符。文件名一长，`NM` 条目就装不进目录记录，
光盘把剩下的名字放进续区、记录里只留一个 `CE` 指针，而 `fs/iso9660/iso9660.c`
明确不跟：

```c
 * A continuation area ("CE") is not followed: a name split across one keeps
 * the ISO identifier rather than half of the long one. Damaged or over-long
 * entries stop the walk, and the caller falls back to the ISO name.
```

这不是边角料：目录记录长度只有一个字节，`PX`(36) + `TF`(26) + `NM` 一加起来，
名字超过百来个字节就会溢出 255，于是常见的正常长文件名（比如
`Quarterly report 2026 final.pdf`）都走 `CE`。受影响的表现是：`ls` 里看到的
是 `REPORT.TXT`，按卷本该给出的名字去打开必然 miss，用户只能靠 8.3 名碰运气。

## 根因

`rr_name()` 只读记录自带的那一段 System Use Area，遇到 `CE` 当成不认识的内容跳过。
而且它每次只处理一段区域，`NM` 的"还有后续"标志（flags bit0）一旦置位就直接
按失败处理——续区这一环整个缺位。

## 修法（`fs/iso9660/iso9660.c`）

- 新增 `rr_acc_t`：把拼名字的中间状态（已收字节数、`pending`、`overlong`、
  `pseudo`）从一段区域里提出来，跨区域累积。
- 新增 `rr_walk()`：走一段 SUSP 区域，把 `NM` 的字节追加进累积器，并记下第一个
  `CE` 的三元组（续区块号 / 区内偏移 / 长度，字段在 entry 偏移 4/12/20，LE 与 BE
  各一份，这里取 LE）。
- `rr_name()` 改成带 `iso9660_fs_t *`，按 `CE` 读续区继续走：
  - `RR_CE_MAX = 2048`：续区长度是盘上的数据，读之前必须设上限，否则一个坏记录
    就是"任意块任意长度"的读；
  - `RR_CE_DEPTH = 3`：`CE` 可以指向另一个带 `CE` 的区域，链必须有界（也能挡住
    指向自己的环）；
  - 读盘失败、长度超限、层数超限、`pending` 未闭合、收到 `.`/`..` 伪名，一律退回
    ISO 标识符——半个名字比 8.3 更糟，因为它指向一个根本不存在的文件。

有 Joliet 的盘不受影响（Joliet 名优先，`fs->rr` 仍按根记录的 `SP` 决定）。

## 证据

`scripts/iso9660-selftest.c` 里新增三个记录 + 两个续区扇区：

- `REPORT.TXT;1`：记录里只有 `NM("Quarterly report ", pending=1)` + `CE(36,0,len)`，
  续区扇区 36 里是 `NM("2026 ", pending=1)` + `NM("final.pdf")`，即名字跨两段区域、
  续区内部再分两片。断言列表里出现 `Quarterly report 2026 final.pdf`、且不再出现
  `REPORT.TXT`，按新名字 `iso9660_lookup()` 命中。
- `CELOOP.TXT;1`：续区扇区 37 里的 `CE` 指回自己（`37,0,38`），链在第 3 跳停下，
  名字退回 `CELOOP.TXT`。
- `CEBAD.TXT;1`：`CE` 指向 LBA 9999（超出 2 MiB 镜像），读失败，退回 `CEBAD.TXT`，
  目录本身仍然可用。

结果：`[ISO9660-TEST] 206 checks, 0 failures`（上一批是 168）。

反向验证：把 `RR_CE_DEPTH` 临时改成 `0u`（等价于"不跟续区"），同一用例立刻
`2 failures` —— `FAIL line 955: has_name(&ls, "Quarterly report 2026 final.pdf")`、
`FAIL line 956: !has_name(&ls, "REPORT.TXT")`；改回 `3u` 后 0 failures。说明新增
断言确实压在 `CE` 这条路径上，不是本来就能过。

整套宿主机用例：162/162 pass。构建 `build_sync.cmd` 末行 `exit=0`。

QEMU：q35 + OVMF 从光盘启动到桌面，串口 `live root from RAM`、`mounts applied`、
`fileman / taskman / settings up`、`Hello, Novus!`、`nxprobe: NX enforced`、
`DWM double buffered`，`warn|error|fail` 计数 0；截图见"运行时间 0 分 18 秒"、
"7 个任务 · 3 个窗口"、"41 / 2999 MB"、任务栏 `21:20 / 2026/12/20`。本批没有改 UI，
QEMU 只作回归证据（活动盘的根就是从 ISO 9660 读出来的）。

## 仍未做

- `CE` 只跟了 3 跳、单段续区上限 2048 字节：真正常的盘不会到这一步，到了就退回
  8.3 名。
- Rock Ridge 的 `SL`（符号链接）、`PX`（权限）、`TF`（时间戳）仍未解析，目录项
  权限/时间仍是 ISO 默认值。
- `RR_MOVED` 目录、多段（multi-session）盘未处理。
