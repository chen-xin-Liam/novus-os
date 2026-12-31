# 第 484 批：NovusFS 主超级块写失败但字节已落地时回滚

## 问题

`novusfs_super_flush()` 依次写主超级块（块 0）与备份超级块（块 1），再调用 `blkdev_flush()` 作为提交屏障。原代码只处理了「主超级块写成功、备份写失败」后的不一致：把旧超级块写回主、备两份。但如果**主超级块写调用返回错误，字节却已经完整落到介质**（控制器晚一拍报错、写回缓存写完才报错，或部分 4 KiB 写里超级块结构本身完整），失败分支只恢复内存里的 magic/version 等字段，并未覆盖介质上的新主超级块：

- 备份槽仍留旧版本，主槽却是 CHECKSUM 有效的新版本；
- `novusfs_mount()` 会比较两份有效副本并选择较新的那份，于是选中调用方已被告知「失败」的新超级块；
- 其中推进过的 WAL 指针让下一次挂载重放已报告的失败事务。复现中 `truncate` 返回 -1，但重挂载后文件大小从 12288 变成 0。

## 改法

- **`fs/novusfs/super.c`**（+14 行，20779 B）
  - `novusfs_super_flush()` 主超级块写失败且存在上一版 `old` 时，类似备份写失败分支：把 `old` 写回主超级块并调用 `blkdev_flush()`，无论写调用是否又返回错误都执行 flush（错误返回不代表没有落地）；任一步失败打印 `WARN superblock rollback incomplete after primary write failed`，随后调用 `super_restore_stamp(fs, &old)` 恢复内存代际字段并返回 -1。
- **`scripts/novusfs-commit-fail-selftest.c`**（+51 行，15664 B）
  - 设备桩新增 `fail_sb_primary_land`：对主超级块写入先 `memcpy` 整块到介质再返回 -1，模拟「报错但字节已落地」；新增 `primary_land_fired` 计数。
  - Pass 5：挂载、创建 `f` 并写入 3 块数据后，打开该故障标志执行 `novusfs_truncate()`；要求 `rc != 0`、内存中文件仍为 `FILE_LEN`，卸载再重挂后仍为 `FILE_LEN` 且字节逐一匹配。

## 反向对照（修前实测）

先只改测试、不改 `super.c`，运行 `scripts/novusfs-commit-fail-selftest.sh`（`/tmp/cf_before.out`）：

```
FAIL line 471: size == FILE_LEN
FAIL line 472: file_matches(ino)
[COMMIT-FAIL] primary write error with bytes landed: truncate rc=-1, remount size=0
[COMMIT-FAIL-TEST] 172 checks, 2 failures
```

## 验证证据

- 修后 `scripts/novusfs-commit-fail-selftest.sh`：`truncate rc=-1, remount size=12288`，`[COMMIT-FAIL-TEST] 172 checks, 0 failures`（`/tmp/cf_after.out`）。
- 全套宿主机用例：`env -u CC PATH=/tmp/ccwrapbin:... make HOSTCC=/tmp/ccwrapbin/cc check-host` 返回 `MK_RC=0`，**180 PASS / 0 FAIL**（`/tmp/checkhost484.log`）；其中 `novusfs-super-selftest.sh`、`novusfs-crash-selftest.sh`、`novusfs-commit-fail-selftest.sh`、`novusfs-partial-write-selftest.sh` 均 PASS。
- 上游 `chen-xin-Liam/novus-os` main 无新提交（`git rev-list --left-right --count upstream/main...HEAD` = `0 43`，仍 `4fb1634079477109fba520e3d1046f7efa186d86`）。
- 本轮无 UI 改动，未做 QEMU 截图；云主机缺 mingw g++/clang 兼容工具链，未产出 EFI/ISO。

## 备注

- 待办 4) 的「非理想设备」测试本批补上了「写报错但整块已落地」的超级块场景（第 483 批前已有 `novusfs-partial-write-selftest` 的部分扇区写与 `novusfs-crash-selftest` 的写缓存丢失）。
- 未动：待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL、3) 其它 fs/kernel 降级路径、5) 界面交互缺陷、6) 长会话反复开关窗口键盘失灵；nsh 其余待做项未动。
