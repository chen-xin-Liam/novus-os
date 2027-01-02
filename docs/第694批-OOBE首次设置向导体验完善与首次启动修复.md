# 第 694 批：OOBE 首次设置向导体验完善与首次启动存储修复

- 基线：`upstream/main=82ce935ab2709c5e97bdc1ccd1e72f6ff93ea43a`（开工 `git ls-remote` 核对上游 HEAD 无新提交）
- 分支：`feat/oobe-ux`
- 目标：按桌面用户习惯重做首次启动设置向导（OOBE），并修复导致向导无法完成首次配置的系统分区写满和 32 MiB ESP 引导缺陷。

## 本轮落地

### 1. OOBE 首次设置向导体验完善（`apps/src/bin/oobe/main.rs`）

- 侧栏步骤导航：记录 `max_step`，已访问步骤可点击回跳；语言、时区、外观、使用条款、账户、完成六步状态清晰。
- 语言与时区联动：语言切换时为首次使用推荐时区（简体中文 → UTC+8 / 北京，English → UTC+0），但用户手动调整过时区后不再覆盖；简体中文用户开局默认 UTC+08:00。
- 时区页：大号 UTC 偏移卡片与 `− / +` 整点调整按钮，另加 6 个常用城市预设芯片（北京 / 东京 / 伦敦 / 巴黎 / 纽约 / 洛杉矶），3×2 布局无重叠。
- 外观页：三张主题卡片（浅色 / 深色 / 跟随时间）与 5 个强调色，选色即时反映在预览卡片上。
- 使用条款页：可滚动条款正文、滚动条与 `当前条 / 总条数` 计数，空格键勾选，绘制真实对勾；未勾选时进入下一步有明确提示。
- 账户页：用户名 / 密码 / 确认密码三段焦点切换；新增「显示密码」开关，密码打点显示可切换为明文；实时校验两次密码一致性与至少 4 位长度，输入时清理旧错误。
- 汇总页：四行摘要（语言 / 时区 / 外观 / 账户），时区行同时显示 `UTC+08:00 · 北京`，每行可点击「更改」返回对应步骤调整；失败时显示可读原因与返回码。
- 底部交互：按步骤显示键盘提示（滚轮/↑↓ 浏览条款、空格勾选等），统一上一步/下一步/「完成并进入桌面」按钮位置，1024×768 下逐页检查无文字重叠。
- 原有行为保持：调用 `sinfo::accept_terms` 同步条款状态，提交 `SESSION_OP_SETUP` 创建账户并进入桌面。

### 2. 首次启动系统分区写满根因修复（`kernel/sysapps.c`）

- 现象：在桌面镜像完成 OOBE 全流程时最终报「请先同意使用条款」（内核返回 `-35`），实盘检查 `/Novus/kernel/core/terms.cfg` 为 0 字节。
- 根因：8 MiB NovusFS 系统分区经 `fonts/font.bin`（约 3.5 MiB）与首次启动 `sysapps_seed()` 写入内置应用（含 3.1 MiB `nsh.nuc`）后 1886/1886 数据块全部占满，后续 `terms.cfg`、`timezone.cfg`、`users.db` 等创建后写入返回 ENOSPC；`terms_accept()` 写失败不置接受标记，`SESSION_OP_SETUP` 拒绝创建账户。
- 修复：
  - 新增 `SYSAPP_RESERVE_BLOCKS=512`（2 MiB）用户数据预留；写每个内置应用前计算数据块 + 间接索引块需求，若空闲块不足以容纳需求与预留，则跳过写盘并保留内核内嵌副本。
  - 启动器已有内嵌 blob 回退路径，因此跳过的应用（如 `nsh.nuc`）仍可正常运行。
  - 只在确认空间足够后替换旧文件；`novusfs_creat` 成功而 `novusfs_write_direct` 失败时删除新建的 0 字节 inode，避免残留空文件。

### 3. 32 MiB FAT16 ESP BPB 修复（`tools/mkfat/mkfat.c`）

- 32 MiB ESP 模板的 `total_sectors=65536` 超出 16 位字段，原实现把 TotSec16 与 TotSec32 同时写 0，导致 OVMF 把磁盘视为零扇区并落到 UEFI Shell（`failed to load Boot0002`）。
- 修复：FAT16 分支在 `total_sectors < 0x10000` 时写 TotSec16 并保持 TotSec32=0；否则 TotSec16=0、TotSec32=`total_sectors`。重建后的 `out/novus-desktop.img` ESP BPB 实测 `ts16=0, ts32=65536`，无需手工改镜像即可直接启动 OOBE。

### 4. 组件清单检查路径修复（`scripts/check_components.py`）

- `check_components.py` 仍检查旧路径 `apps/src/bin/oobe.rs` / `setup.rs`，而实际源码已迁到 `oobe/main.rs` / `setup/main.rs`，导致 `rust-oobe-terms`、`rust-setup-terms` 两项恒失败。
- 将两处路径更新为实际文件后，组件清单检查 23/23 通过，条款双语内容与 OOBE 接受门槛断言恢复生效。

## 验证

- 组件与文档检查：`python3 scripts/check_components.py` 23/23 通过（`out/ci/components-abi.json`）；`python3 scripts/check_docs_links.py` 0 broken / 364 local links（383 files）。

- 构建（Windows MSYS2，x86_64-unknown-none）：
  - `make all -j4` exit=0；`out/apps/oobe.bin` 92264 字节；`out/NOVUS.EFI` 13317592 字节。
  - `make disk-img` exit=0；`out/novus-desktop.img` 64 MiB（ESP 32 MiB + NovusFS 8 MiB）。
- QEMU 全流程（云主机 vm，OVMF，`-machine q35,vmport=off -accel tcg -smp 2 -m 2048`，AHCI `ide-hd`，全新构建镜像未手工改 BPB）：
  - 串口 `[BOOT] first run: starting the setup guide`、`[USER] [APP] oobe up`；逐页截图核对语言 / 时区 / 外观 / 条款 / 勾选 / 账户 / 汇总，无重叠。
  - 键盘完整流程：中文 → 默认 UTC+08:00 北京 → 浅色 → 空格勾选条款 → 账户 `novus` / `test1234` → 汇总显示 `UTC+08:00 北京` → Enter 后 OOBE 关闭并进入桌面，串口随后出现 `settings up`、`Hello, Novus!`、`fileman up`、`taskman up`。
- 实盘写入验证（`file.locking=off`，无 `-snapshot`，走完 OOBE 后解析 NovusFS）：
  - `terms.cfg` inode size=24（`VNTR` + `1.0.0`），`timezone.cfg` size=8（`VTZB` + UTC+8），`users.db` size=88，均已非空落盘。
  - 系统分区空闲块 510（修复前为 0）；`oobe.nuc` 92376 字节 / 24 blocks、`settings.nuc` 100364 字节 / 26 blocks、`fileman.nuc` 105408 字节 / 27 blocks 成功 seed；`nsh.nuc` 按预留策略跳过、保持内嵌副本。
  - 再次启动同一镜像：不再出现 `first run: starting the setup guide` / OOBE，直接出现 `[APP] session manager up`。
- 未验证边界：QEMU 模拟环境，未在真实物理机验证 OOBE 键鼠/显示；未构建 ISO，未运行完整宿主机全量测试套件。

## 关键文件

- `apps/src/bin/oobe/main.rs`
- `kernel/sysapps.c`
- `tools/mkfat/mkfat.c`
- `scripts/check_components.py`
- `docs/第694批-OOBE首次设置向导体验完善与首次启动修复.md`
- `docs/系统能力完成度总表.md`
- `ROADMAP.md`
