# 从 LVGL 学到的 UI 做法与 Novus 的取舍

本文记录读 [lvgl/lvgl](https://github.com/lvgl/lvgl) 之后，哪些设计被 Novus 采纳、
哪些刻意不采纳，以及本轮落地的改动。目标不是把 LVGL 搬进来，而是让 `nvgui`
的控件库在交互细节上向它看齐。

## 1. LVGL 的骨架

| 概念 | LVGL 的做法 | 说明 |
| --- | --- | --- |
| 对象树 | `lv_obj_t`，每个控件挂在父对象下，子对象随父对象移动/隐藏/删除 | 一切控件的共同基类 |
| 部件（part） | 一个控件由多个部件组成：`main`、`scrollbar`、`indicator`、`knob`、`items`… | 类似 CSS 伪元素，用来分别描样式 |
| 样式与状态 | 样式属性（背景、边框、圆角、透明度、变换…）+ 状态选择器 `LV_STATE_*`（default / pressed / focused / disabled / checked / edited…） | 同一控件在不同状态下解析出不同属性，绘制代码不写 `if (pressed)` 分支 |
| 动画 | `lv_anim`：按时间把属性从 from 插值到 to，配 `lv_anim_path_ease_out` 等缓动曲线 | 状态切换是渐变而不是跳变 |
| 布局 | flex / grid 自动排版，取代手写 x/y | 尺寸变化时控件自动重排 |
| 事件 | `lv_event_t`，支持冒泡到父对象 | 子控件不必逐一挂回调 |
| 失效重绘 | 只标记发生变化的区域（invalid area），下一次刷新只重绘这些矩形 | 与 Novus 的 damage 矩形同构 |
| 输入设备 | `lv_indev` 把指针/键盘/编码器抽象成同一套事件 | 输入与控件解耦 |

## 2. Novus 已有的对应物

| 能力 | Novus 现状（本轮之前） |
| --- | --- |
| 对象树 | `ng_widget_t` 的 `parent/first/next`，固定池 `NG_POOL_SIZE` 分配，无堆分配 |
| 部件 | 没有显式部件概念，各 `draw_*` 直接按控件类型绘制 |
| 状态 | `NG_ST_HOVER / PRESSED / FOCUS / DRAG` 位，但每个 `draw_*` 各自写 `if` 选颜色 |
| 动画 | 没有控件级动画（窗口打开渐显在 `nwm.c` 里按帧数实现） |
| 布局 | `ng_layout()` 只做父坐标偏移累加，位置由调用方给定 |
| 事件 | `ng_dispatch()` 命中测试 + 捕获 + 焦点遍历，够用 |
| 失效重绘 | `ng_damage` 矩形列表 + `ng_take_damage_region()` |
| 输入 | `nd_input.h` 已把鼠标/键盘/PS2/USB 抽象成 `nd_event_t` |

## 3. 本轮落地：状态权重动画

设计语言要求「悬停 80 ms 过渡到 subtle」，但此前 `draw_button()` 是
`if (state & NG_ST_HOVER)` 直接换色，状态一变就跳。照 LVGL 的
`lv_anim` + 状态样式，把外观改成**状态权重的函数**：

- `ng_widget_t` 增加 `hover_p` / `press_p`（0..1000 的进度），`ng_tick()` 每个
  shell tick 推进一步。shell tick 是 100 Hz，所以
  `NG_ANIM_HOVER_TICKS = 8` 正好 80 ms，`NG_ANIM_PRESS_TICKS = 3` 约 30 ms。
- 进度经 `ng_anim_weight()` 映射成 0..255 的权重，缓动曲线用 LVGL
  `lv_anim_path_ease_out` 同形的 `ng_ease_out_cubic()`（整数运算，内核不需要浮点）。
- 绘制端用 `ng_color_mix(a, b, weight)` 在「静止色」和「悬停/按下色」之间插值，
  不再按状态位硬切。已接入：
  - 药丸按钮：背景色、文字色、玻璃体透明度（150 → 186 → 212）都随权重变化；
  - 图标瓦片（开始菜单固定项、任务栏图标）：指针底板按权重淡入，图标墨色向强调色过渡；
  - 图标按钮（`NG_ICON`）：悬停/按下底板同样按权重淡入。
- `ng_tick()` 只在权重真的变化时才给控件记 damage，静止时每帧零开销
  （`ng_tick()` 返回 0，不产生重绘）。
- 禁用控件不参与动画：目标权重直接为 0，视觉上保持「不可点」。
- 钩子接在 `nd_demo_idle()`（WM 路径每个 tick 调一次）与 `nd_demo_tick()`
  （无 WM 的 M5 路径），都在收集 damage 之前。

对应 LVGL 的映射：`hover_p/press_p` 相当于 LVGL 的状态样式选择，`ng_tick()` 相当于
`lv_timer_handler()` 里的动画推进，`ng_ease_out_cubic()` 就是
`lv_anim_path_ease_out`。

## 4. 刻意不做的事

- **不把 LVGL 本体搬进内核**：项目是全栈自研（见 README），LVGL 需要
  `malloc`/`free`、显示 flush 回调、tick 源与输入设备驱动；而 `nvgui` 已经
  是保留式控件树 + damage 矩形，与现有 WM 协议、主题令牌体系直接对接。
  引入一份 30+ 控件、数百文件的第三方库会与现有绘制路径并存，收益不抵成本。
- **不引入 XML/可视化编辑**：LVGL 推荐用 LVML 描述界面，Novus 的界面在 C/Rust
  代码里构建，现有构建链与测试（`display-selftest.sh`）已覆盖。

## 5. 还没做的（按价值排序）

1. **样式表**：把散在各 `draw_*` 里的状态配色收敛成一张「部件 × 状态 → 颜色/圆角/边框」
   的表（LVGL 的 `lv_style_t`），新控件只写部件表、不写绘制分支。
2. **flex 布局**：`ng_layout()` 目前只做偏移累加；行/列排布与间距由调用方手算。
3. **滚动容器**：`NG_LIST` / `NG_TREE` 只有滚动条与 `top`，没有惯性滚动与拖拽滚动。
4. **更多控件动画**：开关滑块位移、滑块 knob 悬停放大、复选框勾选过渡。
5. **事件冒泡**：目前命中测试只把事件交给最深的控件，父容器收不到通知。

## 6. 验证

- `bash scripts/display-selftest.sh`：新增 `check_state_animation()`，断言缓动曲线
  端点/单调性/中点（`ease_out(500) > 500`、`ease_in_out(500) == 500`、
  `ease_in_out(250) + ease_in_out(750) == 1000`）、`ng_color_mix` 端点与中点、
  悬停 8 tick 收敛到 1000、按下 3 tick 收敛并产生 damage、禁用控件不产生动画、
  中间权重确实改变按钮像素。
- `make -j4 all` 与 `make smoke`：x86_64 桌面正常启动、`[ND] demo desktop painted`。
