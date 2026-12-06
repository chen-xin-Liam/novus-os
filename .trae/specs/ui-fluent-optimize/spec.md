# Novus OS UI 全面 Fluent Design 优化 — 产品需求文档

## Overview

* **Summary**: 对 Novus OS 的完整 UI 界面进行全面重构与优化，严格对标 Windows 11/12 Fluent Design 规范，打造具有云母（Mica）效果、亚克力半透明材质、符合 Windows 官方圆角参数体系、流畅自然微交互动效的现代化操作系统视觉体验。

* **Purpose**: 将现有 UI 从"类 Windows"提升为"对标 Windows"，建立统一完整的视觉设计系统，确保界面所有元素 100% 符合 Fluent Design 语言，提升用户体验品质与专业度。

* **Target Users**: Novus OS 的最终用户、UI 开发者、追求 Windows 原生操作体验的用户群体。

## Goals

* 完整实现 Windows 11 Fluent Design 核心视觉效果：Mica 桌面渐变、Acrylic 半透明材质、正确的圆角参数体系

* 建立统一完整的视觉设计系统：规范字体层级、适配明暗双主题、标准化间距与组件样式

* 精细化交互反馈：悬停、点击、聚焦状态匹配 Windows 原生操作习惯

* 实现平滑自然的页面切换与组件状态转场动画

* 全分辨率适配：覆盖 1024×768 到 4K 及以上显示场景

* 保持极简设计原则，信息层级清晰、去除冗余装饰

* 保持所有现有功能操作的直观性与易用性

## Non-Goals

* 不引入 GPU 加速渲染管线（保持当前纯 CPU 2D 绘制架构）

* 不引入全新窗口管理协议或破坏现有 v1/v1.1 display list 协议

* 不引入硬件相关的动画加速（如 DirectX DWM）

* 不改变 Novus OS 的系统功能或架构设计

* 不引入第三方字体或图片资源格式

## Background & Context

Novus OS 已有一套基于 `tools/themegen/theme.toml` → `nd_theme.c`（C）+ `theme.rs`（Rust）的设计令牌生成体系，以及 NovusGUI 控件库（`graphics/nvgui.h`/`.c`）和 Novus-WM 窗口管理器（`wm/novus-wm/nwm.c`）。已完成的工作包括：

**已有优势**：

1. 统一的 token 体系：语义色表自动生成，支持 light/dark 双主题
2. 基本的圆角体系：`radius_control=6`、`radius_card=10`、`radius_pill=18`
3. 已有 `nd_glass_rect()` 玻璃/亚克力效果原语（`nd_core.c`）
4. 已有窗口淡入动画（ease-out cubic，8帧）
5. 已有桌面壳层、任务栏、开始菜单、快捷设置面板
6. 窗口管理器已实现 `NWM_OP_ROUND_FILL/ROUND_FRAME` 等圆角原语
7. 应用层统一使用 `ui::*()` 访问器取色，不使用字面颜色

**与 Windows 11 Fluent Design 的关键差距**：

1. **Mica 效果**：当前 canvas\_top/bottom 仅是简单双色渐变，缺少 Windows 11 Mica 特有的"底色 + 噪音纹理 + 半透明叠层"三层结构
2. **Acrylic 效果**：`nd_glass_rect` 参数粗糙（透明度固定、模糊半径硬编码），缺少真正的"背景采样 + 高斯模糊 + 颜色着色"三段式
3. **圆角参数**：Win11 标准为窗口圆角 12px、卡片圆角 8px、控件圆角 4px，当前 6/10/18 有偏差
4. **字体层级**：当前仅 2 档（scale 1 = 12px, scale 2 = 24px），Win11 有 7 档层级（Caption/Body/Body Strong/Subtitle/Title/Large Title/Display）
5. **交互动效**：悬停态无过渡动画（瞬间切换），缺少焦点环 2px accent 内嵌效果，缺少按压态内缩反馈
6. **微交互体系**：缺少任务栏图标悬停预览气泡、窗口切换 Alt-Tab 效果、开始菜单展开/收缩动画、通知/Toast 滑入
7. **间距体系**：当前 4 的倍数网格（4/8/12/16/24），Win11 使用 4px 基础网格但有不同组合
8. **阴影体系**：当前 14px 硬编码扩散，Win11 使用分层阴影（depth 1-4）

## Functional Requirements

### FR-1: 设计令牌体系升级

* 扩展 `theme.toml`，增加 Windows Fluent Design System 完整语义 token 集

* 增加阴影分层体系（elevation 1-4）

* 增加动效时长与缓动曲线 token

* 增加 7 档字体层级 token（caption/body/body\_strong/subtitle/title/large\_title/display）

* 自动重新生成 `graphics/nd_theme.c`、`graphics/nd_theme.h`、`apps/src/theme.rs`

### FR-2: Mica 效果实现

* 桌面画布使用三层 Mica 渲染：基础颜色渐变 + 低对比度纹理叠加 + 半透明颜色着色

* 支持 Mica 深浅变体（Mica Dark/Light Alt）

* 性能可控（不增加显著渲染成本）

### FR-3: Acrylic 半透明材质增强

* `nd_glass_rect` 重构为真正的 Acrylic 渲染管线：背景像素采样 → 加权平均模糊 → 颜色混合 → 噪点纹理

* 透明度参数可调（80%-200% 范围）

* 应用于窗口标题栏、开始菜单、快捷设置、任务栏等浮层组件

### FR-4: 窗口管理器 Fluent 重构

* 窗口圆角从 10px 修正为 12px（Windows 11 标准）

* 窗口阴影从单一 14px 改为分层 shadow（主 shadow + 次 shadow 柔化）

* 标题栏绘制：Acrylic 半透明 + 1px 低对比底部描边

* 窗口打开/关闭动画升级为 ease-out + scale 组合

* 窗口激活/失焦状态切换有平滑过渡

### FR-5: 桌面壳层全面优化

* 任务栏：居中悬浮胶囊、Acrylic 半透明、运行中应用指示 3px accent 条、系统托盘图标

* 开始菜单：480×560 浮层、Acrylic 材质、已固定应用网格 + 推荐 + 用户/电源页脚

* 快捷设置：340×340 浮层、主题三段选择、强调色 2×4 色板、壁纸预览

* 桌面水印：Novus OS / Novus Fluent 左下

* 桌面图标列：右侧竖排磁贴，跟随壁纸亮度自适应文字颜色

### FR-6: 控件组件库 Fluent 统一

* 按钮：primary（accent填充+6px圆角）/secondary（card+stroke）/ghost / danger 四种

* 列表行：26px 高、5px 圆角、选中态 selection + 3×16 accent 条

* 导航栏：选中项 row\_sel + accent 条，未选中 dim

* 进度条：8px 高、4px 圆角，accent 填充 + 轨道 stroke

* 卡片：10px 圆角（升级后为 8px）+ 1px stroke + subtle 悬停

* 所有组件统一字体、间距、颜色 token 引用

### FR-7: 内置应用 UI 优化

* 设置（Settings）：左导航 + 卡片流；个性化页主题三段、颜色色板、背景预览

* 文件管理器（Fileman）：紧凑头部 + 列表行 + 空态

* 任务管理器（Taskman）：概览卡 + 进程表 + 状态色

* 网络（Netman）：状态卡 + 设备行 + 连通性测试

* 设备管理器（Devmgmt）：树形设备 + 属性面板

### FR-8: 交互反馈系统

* 悬停过渡：80ms ease-out 从默认态到悬停态

* 按压反馈：按下内缩 1px 或填充加深

* 焦点环：2px accent 内嵌，圆角跟随控件

* 键盘导航：Tab 顺序、Enter 触发、Esc 返回、↑↓ 选择、Space 勾选

### FR-9: 分辨率适配

* 设计基准分辨率 1920×1080（shell）和应用各自的设计分辨率

* UI 缩放范围 70%-160%（per mille）

* 最小支持 1024×768

* 4K 及以上分辨率下所有元素按比例放大

* 窗口最小尺寸约束 120×48

## Non-Functional Requirements

### NFR-1: 性能

* 每帧窗口合成时间 ≤ 16ms（60fps 目标）

* Acrylic/Mica 效果渲染不使帧时间增加超过 30%

* display list 预算：每窗 120 shapes、160 texts

* 应用每屏 ≤ 36 shapes、32 texts

### NFR-2: 兼容性

* 现有应用的 display list 协议完全兼容（向后兼容）

* 不破坏 M6/M7 编译的应用

* 主题 token 增加字段不删除旧字段

### NFR-3: 可访问性

* 正文与背景对比度 ≥ 4.5:1

* 强调色不用于小字号正文

* 键盘全操作可完成所有常见任务

### NFR-4: 可维护性

* 所有颜色/间距/圆角访问必须通过 `ui::*()` / `nd_tokens()` 访问器

* 禁止组件和页面出现字面颜色值

* 新组件绘制遵循"fill → frame → text"顺序

* 生成文件提交仓库，普通构建不需要 Python

## Constraints

* **技术约束**：纯 CPU 2D 绘制，无 GPU 加速；display list 协议不能破坏性变更

* **性能约束**：每一帧有严格预算，Acrylic 模糊需优化（box blur pass 2×3 是最低成本方案）

* **字体约束**：ASCII 5×7 点阵放大 2 倍，中文 16×16 点阵（非 TrueType）

* **内存约束**：窗口 display list 固定 120 shapes + 160 texts + 10 windows

* **依赖约束**：`tools/themegen/themegen.py` 生成脚本必须保持可运行

## Assumptions

* 目标运行环境支持 16-bit RGB/ARGB 帧缓冲

* 已有硬件至少提供 1024×768 分辨率

* RTC 时间读取可用（用于自动主题切换）

* 所有背景图片资源已就位或可降级为纯色

## Acceptance Criteria

### AC-1: 主题令牌体系完整

* **Type**: `rule`

* **Given**: 执行 `python3 tools/themegen/themegen.py` 后

* **When**: 检查生成的 `nd_theme.h` 和 `theme.rs`

* **Then**: 包含完整的 Windows Fluent Design 语义 token 集：15+ 颜色 token、3+ 阴影等级、7 档字体层级、动效时长 token

* **Pass Condition**: 编译成功通过，无新字段遗漏或类型不匹配

* **Evidence**: 编译日志、生成文件 diff

### AC-2: 桌面 Mica 视觉正确

* **Type**: `rubric`

* **Dimension**: 桌面 Mica 渐变与 Windows 11 设计匹配度

* **Scale**: 1-5

* **Anchors**: 1=仅双色渐变；3=基础渐变+轻微噪点；5=三层 Mica+适当噪点+颜色着色

* **Pass Threshold**: >= 4

* **Evidence**: 实际启动画面截图对比 Windows 11 参考图

### AC-3: 窗口 Acrylic 标题栏

* **Type**: `rule`

* **Given**: 打开任何应用窗口后

* **When**: 观察窗口标题栏区域

* **Then**: 标题栏呈现半透明玻璃材质，其下壁纸颜色可部分透出，无明显方块感或色彩溢出

* **Pass Condition**: 标题栏区域能看到模糊的背景，颜色与下方壁纸/桌面协调

* **Evidence**: 窗口截图、像素采样

### AC-4: 窗口管理器 Fluent 视觉

* **Type**: `rubric`

* **Dimension**: 窗口外观与 Windows 11 原生窗口相似度

* **Scale**: 1-5

* **Anchors**: 1=矩形+硬边；3=圆角+软阴影+亚克力；5=12px圆角+分层shadow+精确标题栏样式+正确 caption 按钮

* **Pass Threshold**: >= 4

* **Evidence**: 窗口截图 + Windows 11 参考对比

### AC-5: 明暗主题同步切换

* **Type**: `rule`

* **Given**: 在设置或快捷设置中切换主题模式（浅色/深色/跟随时间）

* **When**: 切换后一个渲染周期内

* **Then**: 桌面壳层、所有窗口标题栏、所有内置应用、开始菜单、快捷设置面板同时切换为对应主题，无组件残留旧主题

* **Pass Condition**: 全屏切换后无任何组件颜色错误或遗漏

* **Evidence**: 主题切换前后对比截图、`nd_theme_version()` bump 确认

### AC-6: 所有 UI 无字面颜色

* **Type**: `rule`

* **Given**: 搜索所有 C/Rust UI 绘制代码

* **When**: 排除主题 token 生成文件、`tools/themegen/` 和硬件初始化 RGB 宏定义后

* **Then**: 不出现任何硬编码的 RGB 颜色值（如 `0xFF...`、`ND_RGB(...)` 等）

* **Pass Condition**: Grep 搜索返回零结果

* **Evidence**: `grep -rn "ND_RGB(0x\|0x[0-9A-Fa-f]\{6,8\}" graphics/nvgui.c apps/src/ui.rs apps/src/bin/`

### AC-7: 任务栏 Fluent 悬浮胶囊

* **Type**: `rubric`

* **Dimension**: 任务栏设计与 Windows 11 相似度

* **Scale**: 1-5

* **Anchors**: 1=纯矩形任务栏；3=悬浮+圆角+基本图标；5=居中悬浮胶囊+正确圆角+运行指示点+系统托盘+时钟双行

* **Pass Threshold**: >= 4

* **Evidence**: 任务栏截图

### AC-8: 开始菜单与快捷设置

* **Type**: `rubric`

* **Dimension**: 开始菜单与快捷设置的 Fluent Design 完成度

* **Scale**: 1-5

* **Anchors**: 1=简陋浮层；3=有结构但缺少 Acrylic 和动画；5=Acrylic 材质+正确布局+流畅展开动画

* **Pass Threshold**: >= 4

* **Evidence**: 展开截图、动画录制

### AC-9: 交互动效流畅性

* **Type**: `rubric`

* **Dimension**: 悬停/点击/聚焦状态反馈与 Windows 11 的匹配度

* **Scale**: 1-5

* **Anchors**: 1=状态瞬间切换无过渡；3=有简单填充变化；5=80ms ease-out 过渡+按压内缩+焦点环 2px accent

* **Pass Threshold**: >= 4

* **Evidence**: 交互过程录制/逐帧分析

### AC-10: 分辨率全范围适配

* **Type**: `rule`

* **Given**: 在 1024×768、1920×1080、3840×2160 三种分辨率下

* **When**: 打开桌面、开始菜单、设置窗口

* **Then**: 所有 UI 元素无越界、无裁切、字体和间距按比例缩放合理

* **Pass Condition**: 无任何控件被裁剪或溢出屏幕边界

* **Evidence**: 三种分辨率截图验证

### AC-11: 构建和烟雾测试通过

* **Type**: `rule`

* **Given**: 执行完整构建脚本

* **When**: `make all` 完成后

* **Then**: 编译无错误、无警告、`make test` / `nd_selftest()` 通过所有检查

* **Pass Condition**: 构建退出码 0，selftest PASS

* **Evidence**: 构建日志、selftest 输出 `[ND] selftest PASS`

### AC-12: display list 预算不超限

* **Type**: `rule`

* **Given**: 启动所有内置应用

* **When**: 检查应用日志或 COM1 输出

* **Then**: 无 `display list over ... budget` 警告出现

* **Pass Condition**: 日志中零 budget 告警

* **Evidence**: 串口/日志文件 grep

### AC-13: 极简设计符合原则

* **Type**: `rubric`

* **Dimension**: 界面简洁度与信息层级清晰度

* **Scale**: 1-5

* **Anchors**: 1=信息杂乱/装饰过多；3=功能完整但有冗余；5=信息层级清晰+无冗余装饰+重点突出

* **Pass Threshold**: >= 4

* **Evidence**: 主界面、设置页面、开始菜单等关键页面人工评审

### AC-14: 对比度与可访问性

* **Type**: `rule`

* **Given**: 使用对比度检测工具采样所有文本/背景对

* **When**: 在浅色和深色主题下分别测试

* **Then**: 正文与背景对比度 ≥ 4.5:1，强调色仅用于可操作元素和焦点环

* **Pass Condition**: 所有组合通过 WCAG AA 标准

* **Evidence**: 对比度采样报告

## Open Questions

* [ ] 窗口打开/关闭/切换动画的时长和缓动曲线是否完全对齐 Windows 11（200-300ms + ease-out）还是在当前硬件性能下需要折中？

* [ ] Acrylic 模糊是否在低端硬件上提供降级模式（如跳过模糊、仅做半透明）？

* [ ] 是否需要增加更多字体层级（如 Display）？当前点阵字体限制下字体层级差异有限。

* [ ] 任务栏悬停预览（Peek）窗口缩略图是否在本次范围内？

* [ ] 通知 Toast 系统是否在本次 UI 优化范围内？

## 差距分析总结

| 维度      | 当前状态                 | 目标状态（Windows 11 Fluent） | 差距 |
| ------- | -------------------- | ----------------------- | -- |
| Mica    | 双色 canvas 渐变         | 三层 Mica（底+噪点+着色）        | 中  |
| Acrylic | nd\_glass\_rect 固定参数 | 背景采样+box blur+颜色混合+噪点   | 大  |
| 窗口圆角    | 10px                 | 12px                    | 小  |
| 阴影      | 单一 14px              | 分层 elevation 1-4        | 中  |
| 字体层级    | 2 档                  | 7 档                     | 大  |
| 交互动画    | 状态瞬间切换               | 80-300ms ease-out 过渡    | 大  |
| 微交互     | 基础                   | Peek/Alt-Tab/Toast/滑动展开 | 大  |
| 间距      | 4×n 网格               | Windows 设计间距体系          | 小  |
| 分辨率     | 70-160% scale        | 全覆盖但待精细验证               | 中  |

