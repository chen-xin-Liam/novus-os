# 驱动单元测试（tests/unit）

宿主侧、无需 QEMU 的驱动分层回归入口：

| 测试 | 覆盖范围 |
|---|---|
| [`driver-layout.sh`](driver-layout.sh) | `drivers/` 目录骨架、`include/novus/` 公共头、Makefile/module 构建接线、probe 声明、旧 `kernel/<driver>.*` 路径与裸头文件包含清零，以及 `novus/driver.h` 的独立编译 |

运行：

```bash
bash tests/unit/driver-layout.sh
```

驱动级宿主自检（AHCI CFIS、xHCI 字段、USB defer、HID Push/Pop、网络协议栈等）仍位于 `scripts/*-selftest.sh`，由 `make check-host` 与 `tools/ci.mk` 的各门禁驱动；本目录只收口分层契约本身。
