# 驱动 QEMU 回归（tests/qemu）

[`driver-boot.sh`](driver-boot.sh) 按存储控制器逐项启动 `out/novus-live.iso`，
检查串口 `[BOOT] mounts applied`（或旧 `[MOUNT]`）、`[ND] demo desktop painted`
与 fatal 标记，任一场景失败即退出码 1（不像旧 `qtest.sh` 用 `|| true` 吞掉启动失败）。

```bash
make iso
bash tests/qemu/driver-boot.sh                 # IDE / AHCI / NVMe / xHCI USB
bash tests/qemu/driver-boot.sh usb             # 仅跑一个控制器
bash tests/qemu/driver-boot.sh --timeout 120   # 慢机器放宽启动等待
```

串口日志与原样 QEMU 输出保存在 `out/qemu/drivers/`；`OVMF_CODE` / `OVMF_VARS`
从 `configs/host_paths.sh` 读取并可用环境变量覆盖。

通用桌面 / 输入 / xHCI 枚举冒烟见 [`docs/qemu-smoke.md`](../../docs/qemu-smoke.md)
与 `scripts/qemu-smoke.sh`；老的四盘矩阵脚本保留在根目录 `qtest.sh`。
