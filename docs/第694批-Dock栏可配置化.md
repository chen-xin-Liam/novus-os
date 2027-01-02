# 第 694 批：桌面 Dock 栏可配置化（对齐/尺寸/透明度/自动隐藏/组件开关）

- 基线：`upstream/main=82ce935ab2709c5e97bdc1ccd1e72f6ff93ea43a`
- 分支：`feat/dock-config`
- 目标：为用户实际看到的内核 GUI shell 桌面 Dock（Liquid Glass 胶囊）补齐运行时配置能力，并在快速设置卡内提供可视化控制。

## 本轮落地

### 1. Dock 配置模块（`graphics/nd_dock.h`、`graphics/nd_dock.c`）

- 新增 `nd_dock_cfg_t`：`version`、`align`、`size`、`opacity`、`auto_hide`、`show_search`、`show_tray`、`show_clock`、`show_dots`。
- 对齐：`ND_DOCK_ALIGN_CENTER` / `LEFT` / `RIGHT`；尺寸：`SMALL` / `MEDIUM` / `LARGE`（图标缩放千分比 860 / 1000 / 1160）；透明度/材质：`GLASS`（原玻璃）/ `FROSTED`（磨砂）/ `SOLID`（不透明）。
- 设置项 id `ND_DOCK_SET_ALIGN/SIZE/OPACITY/AUTO_HIDE/SHOW_SEARCH/SHOW_TRAY/SHOW_CLOCK/SHOW_DOTS`（0..7）与 `ND_DOCK_SET_RESET`（8）。
- API：`nd_dock_cfg()`、`nd_dock_version()`、`nd_dock_scale()`、`nd_dock_set()`、`nd_dock_reset()`；默认设置保持原外观（居中、中号、玻璃、不自动隐藏、搜索/托盘/时钟/运行圆点全开）。

### 2. Dock 动态布局与渲染（`graphics/nd_demo.c`）

- 重写 `dock_geom()`：按配置计算胶囊 pill 的宽高，搜索、应用图标、托盘、时钟槽位及起始 x；支持居中/靠左/靠右（左右各 12px 边距），小屏自动夹取避免溢出。
- 时钟宽度保持 `ng_ui_px(96)` 避免日期被裁；应用图标、托盘、搜索图标按 `nd_dock_scale()` 缩放；运行小圆点仅在对应应用运行时绘制。
- 组件开关控制搜索按钮、托盘图标、时钟日期、运行圆点的创建；快速设置卡与开始菜单锚点随 Dock 对齐方式夹取到屏幕内。
- 快速设置卡（`ND_QUICK_H` 352→548）新增“Dock 栏”配置区：对齐（左/中/右）、尺寸（小/中/大）、材质（玻璃/磨砂/不透明）、自动隐藏（关/开）与恢复默认，以及 Dock 组件四个开关（搜索/托盘/时钟/圆点）；变更后 `dock_apply()` 重建桌面并用 `g_reopen_quick` 保持快速设置卡打开。
- 自动隐藏：`dock_autohide_tick()` 根据游标位置在 0 与 `dg.h` 之间平滑步进；底部触发带为 `s->h - ng_ui_px(40)`（修复原 8px 触发带被游标 y 夹取不可达的问题），指针进入 Dock 区域或开始菜单/快速设置卡打开时保持显示。

### 3. 材质支持（`graphics/nd.h`、`graphics/nd_liquid.c`、`graphics/nvgui.h/.c`）

- 新增 `nd_liquid_panel_alpha(s, r, radius, fill_alpha)`，`nd_liquid_panel()` 复用该接口。
- `ng_panel` 增加 `glass` 字段与 `ng_panel_glass(w, level)`：0 默认玻璃、1 磨砂（alpha dark=204/light=188）、2 不透明（使用 `win_bg` 与圆角 rim）。

### 4. sysinfo IPC 与 Rust 客户端

- `kernel/sysinfo.h/.c`：新增 `SYSINFO_REQ_DOCK=0x0327` / `SYSINFO_RSP_DOCK=0x0328`、`sysinfo_dock_t`（`id:u8 + pad3 + value:u32`）与 16 字节 `sysinfo_dock_rsp_t`；`req_dock()` 支持查询/设置/重置。
- `apps/src/sinfo.rs`：新增 `REQ_DOCK/RSP_DOCK`、`DockConfig`、`DOCK_*` 常量、`dock(port)`、`set_dock(port, id, value)`。
- `Makefile`、`scripts/display-selftest.sh` 编译列表加入 `graphics/nd_dock.c`。

## 验证

- Windows msys 构建：`make all -j4` exit=0；`make iso-force -j4` exit=0；最终 ISO md5 `e1344c11205a6828fa7eddd23a787012`（88487936 字节）。
- 宿主机自测：`scripts/display-selftest.sh` exit=0（[ND] selftest PASS，display metrics/icons/cleanup/repaint PASS）；`scripts/blkdev-selftest.sh` 20 checks passed；`scripts/check_svc_abi.py` 17/17 passed；`scripts/check_components.py` 21/23（2 项 OOBE/installer terms 为既有失败）。
- QEMU 1024×768 实机验证：
  - 默认 Dock 正常显示（居中、中号、玻璃）。
  - 点击托盘网络图标打开快速设置卡，Dock 配置区完整显示在屏幕内；保持打开状态下切换选项，卡片不关闭。
  - “大号”：Dock 变大；卡片左移并避开。
  - “居右”：Dock 到右侧且卡片夹到右边。
  - “磨砂”“不透明”：材质逐级变化，不透明为实体白色胶囊。
  - “自隐 关→开”：关闭快速设置并点击桌面后 Dock 收起到底部细边，仅保留 lip。
  - 自动弹出阈值修复（`h - ng_ui_px(40)`）后已重建 ISO 并启动 QEMU，实测游标 y 可到达底部触发带（y≈748 / 768），但受 QEMU 输入事件延迟影响，弹出动作本身未在运行时完成复验。
- 边界：配置为内存态（与主题一致），重启回默认，未落盘持久化；未改动旧的独立 Rust `taskbar` 应用；小屏（如 640×480）快速设置卡高度 548 可能溢出未单独验证。
