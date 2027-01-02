# 第701批：WPS Office 兼容层扩展与 wpsdemo 原生自测

> 日期：2027-01-02
> 目标：支持 WPS 软件（WPS Office 启动/注册表/中文界面/输入法/主题/本地化路径）
> 分支：`feat/wps-office-compat`（基于 `upstream/main` `b16e4a9d7`）

## 1. 背景与边界

用户提出「支持 wps 软件」。WPS Office 是大型 Qt/CEF 桌面套件，其完整安装包还依赖
多线程、SEH、COM 组件、Office 文档引擎与网络服务，本仓库的纯内核 Win32 层不可能
直接运行完整 WPS 安装程序。本批按既有 Win32 兼容批次（PR #114 / 第 693 批）的
诚实边界推进：**扩展 WPS Office 启动与中文界面路径最常导入的 Win32 API，补齐
Unicode 窗口/消息/GDI 全链路、中文 locale/code page、Shell 已知文件夹、OLE 初始化、
IMM32 输入法上下文、uxtheme/DWM/winmm 基础入口，并提供可验证的原生 Win32 样例
`wpsdemo.exe` 与宿主回归**。本批不伪造 WPS 安装/运行截图，也不声称已经可以安装完整
WPS 安装包；真实 WPS 安装运行仍需要后续多线程/SEH/Qt/CEF 与 COM 组件里程碑。

## 2. Win32 API 扩展（71 个，`WIN32_API_COUNT` 381 → 452）

改动文件：`kernel/win32.h`、`kernel/win32.c`。新增第二十八批 API 枚举、`g_api[]`
映射、`win32_api_wps()` 分发与内建 DLL 名单（`imm32.dll`、`uxtheme.dll`、
`dwmapi.dll`、`winmm.dll`）。`WIN32_THUNK_PAGES=8` 仍可容纳 452 个 thunk。

### 2.1 Unicode 窗口/消息/窗口管理（user32.dll）

- `RegisterClassExW` / `CreateWindowExW` / `MessageBoxW`：宽字符类名、标题、消息框
  统一转 UTF-8 后复用 A 版窗口层；注册类结构经 `WIN32_ARGV_VA+0x900` 临时副本传递。
- `GetMessageW` / `PeekMessageW` / `DispatchMessageW` / `DefWindowProcW` /
  `PostMessageW` / `SendMessageW`：补全 Unicode 消息循环；`DispatchMessageW` 与
  `DispatchMessageA` 共用 GUI 用户态分发 stub（`win32_api_entry` 与延迟绑定路径同步
  放行）。`PeekMessageW` 修正为标准 Windows 参数顺序（`LPMSG` 在 RCX、`HWND` 在
  RDX），调用 `gui_pull` 时交换成其 GetMessage 形状，保留原 `PeekMessageA` 语义兼容
  `msgdemo.c`。
- `win32_wnd_t` 新增 `cls[32]` 记录注册类名；`GetClassNameA/W`、`FindWindowA/W`、
  `GetWindowThreadProcessId`、`IsWindow`、`GetActiveWindow`、`GetForegroundWindow`、
  `GetSysColor`、`LoadCursorW`、`LoadIconW`、`RegisterWindowMessageW`（FNV-1a
  稳定映射到 0xC000–0xFFFF）。
- `SetWindowTextW`、`GetWindowTextW`、`GetWindowTextLengthW`、`DrawTextW`。
- `CharUpperW` / `CharLowerW` / `CharUpperBuffW` / `CharLowerBuffW`：仅转换指定长度
  缓冲，不越界写 NUL（Buff 版本按字符数原地改写）。

### 2.2 GDI 字体/DC 与宽字符绘制（gdi32.dll）

- `CreateFontW`、`CreateFontIndirectW`、`GetObjectW`（返回 92 字节 LOGFONTW，
  含 `lfHeight=-16`、`lfWeight=400` 与 `Microsoft YaHei` 字体名）。
- `GetDeviceCaps`（HORZRES/VERTRES/BITSPIXEL/PLANES/LOGPIXELSX/LOGPIXELSY/COLORRES）、
  `CreateCompatibleDC`、`CreateCompatibleBitmap`、`DeleteDC`、`BitBlt`、
  `GetTextFaceW`（返回 `Microsoft YaHei`）。
- `TextOutW`、`GetTextExtentPoint32W`：宽字符转 UTF-8 复用显示列表，保持 16px 行高
  与 `measure_text` 宽度估算。

### 2.3 本地化与代码页（kernel32.dll）

- `GetUserDefaultUILanguage`、`GetSystemDefaultUILanguage`、`GetSystemDefaultLangID`。
- `GetLocaleInfoW/A`：内置 zh-CN（0x0804）/ en-US（0x0409）常用 `LOCALE_*` 表，
  覆盖语言名、国家、货币（¥ / $）、日期/时间格式、数字分组、一周/月份名称、ISO 代码
  与代码页（936 / 1252）；支持 `LOCALE_RETURN_NUMBER` 数值写出与缓冲区不足
  `ERROR_INSUFFICIENT_BUFFER(122)`。A 版按 UTF-8 输出。
- `GetStringTypeW`：CT_CTYPE1/2/3 分类（字母/数字/空白/标点/控制/十六进制/中文
  表意文字标记），支持负 count 的 NUL 结尾字符串。
- `IsValidLocale`。

### 2.4 Shell / COM / 输入法 / 主题 / DWM / 多媒体

- shell32：`SHGetKnownFolderPath`（GUID 字节序匹配 LocalAppData、RoamingAppData、
  Documents、Desktop、Profile、Program Files、Program Files (x86)、Windows、Fonts，
  经 `arena_carve` 分配并由 `CoTaskMemFree` 释放）；`SHGetSpecialFolderPathW`；
  `win32_shell_folder` 补 Program Files (x86)/ProgramData/Windows Fonts/Music/
  Videos/Pictures/Public Documents；`IsUserAnAdmin` 返回 TRUE。
- ole32：`OleInitialize`/`OleUninitialize` 成功返回 S_OK；`CoCreateInstance` 写出空
  接口指针并返回 `REGDB_E_CLASSNOTREG(0x80040154)`，便于调用方回退内置实现。
- imm32：`ImmGetContext`、`ImmReleaseContext`、`ImmGetOpenStatus`、
  `ImmSetOpenStatus`、`ImmGetDefaultIMEWnd`、`ImmNotifyIME`、
  `ImmAssociateContext`、`ImmGetConversionStatus`、`ImmSetConversionStatus`；
  `win32_gui_t` 新增 `imm_ctx/imm_conv/imm_open` 状态。
- uxtheme：`IsAppThemed`、`IsThemeActive`、`OpenThemeData`、`CloseThemeData`。
- dwmapi：`DwmIsCompositionEnabled`（写 TRUE）、`DwmExtendFrameIntoClientArea`、
  `DwmSetWindowAttribute`（返回 S_OK）。
- winmm：`timeGetTime`（基于 `sched_ticks()*10ms`）、`PlaySoundW`。

## 3. 原生自测样例 `wpsdemo.exe` 与构建接入

- 新增 `user/win32compat/samples/wpsdemo.c`：无 CRT、`novus_win32_main` 入口、
  `-nostdlib -nostartfiles` 原生 Win32 样例，含 67 条 `check()` 断言，覆盖：
  1. zh-CN/en-US `GetLocaleInfoW/A`（含数值 LCID、货币、ISO639）、`GetStringTypeW`、
     `IsValidLocale`；
  2. `CharUpperW`/`CharLowerW`/`CharUpperBuffW`/`CharLowerBuffW`、字体创建/查询、
     `GetDeviceCaps`、兼容 DC/BitBlt、`GetTextFaceW`、`GetTextExtentPoint32W`；
  3. `SHGetKnownFolderPath`（LocalAppData/Documents）+ `CoTaskMemFree`、
     `SHGetSpecialFolderPathW`、`IsUserAnAdmin`、OLE 初始化/`CoCreateInstance` 回退、
     `HKCU\Software\Kingsoft\Office\6.0\Common` 注册表写入/读取；
  4. `RegisterClassExW`/`CreateWindowExW` Unicode 窗口、`GetClassNameW/A`、
     `GetWindowTextW`/`SetWindowTextW`/`GetWindowTextLengthW`、`FindWindowW/A`、
     `IsWindow`、`GetWindowThreadProcessId`、`RegisterWindowMessageW`、`GetSysColor`、
     `LoadCursorW`/`LoadIconW`、`PeekMessageW`/`DispatchMessageW` 触发 WndProc 绘制
     （`TextOutW`、`DrawTextW`）与 `PostMessageW` 自定义消息、`GetActiveWindow`/
     `GetForegroundWindow`、9 个 IMM32 调用、uxtheme、DWM、winmm。
- `Makefile`：`WIN32_BINS` 加入 `out/win32/wpsdemo.exe`，新增专属链接规则，链接
  `-lshell32 -lole32 -limm32 -luxtheme -ldwmapi -lwinmm`；`build/win32_blobs.h` 生成
  规则加入 `k_app_wpsdemo_exe`。
- `kernel/apps.c`：`g_win32[]` 登记 `{"wpsdemo.exe", k_app_wpsdemo_exe, ...}`。

## 4. 宿主回归 `scripts/win32_wps_test.py`

`unittest` 用例 3 个，自动被 `scripts/ci_host.py` 的 `python -m unittest discover
-s scripts -p "*_test.py"` 发现执行：

1. `test_api_count_matches_enum_and_table`：`WIN32_API_COUNT == 452`、枚举 452 个
   唯一 ID、`g_api[]` 456 行（含历史别名）ID 均在枚举内、71 个 WPS API 均在表中且
   DLL 列正确。
2. `test_wps_dispatch_cases_and_builtin_dlls`：71 个新枚举全部由 `win32_api_wps()`
   分发；`imm32/uxtheme/dwmapi/winmm` 已在内建 DLL 名单。
3. `test_wpsdemo_imports_resolve`：纯 Python 解析 `out/win32/wpsdemo.exe` 的 PE32+
   导入表，确认 10 个导入 DLL、全部导入函数（≥40 个）都能在 `g_api[]` 中解析，并检查
   `RegisterClassExW/CreateWindowExW/DispatchMessageW/PeekMessageW/PostMessageW/
   DrawTextW/GetClassNameW/GetWindowTextW/CharUpperW/TextOutW/SHGetKnownFolderPath/
   DwmIsCompositionEnabled/ImmGetContext/OpenThemeData` 确实被样例导入。

## 5. 验证结果

- Windows（MSYS2）`make all -j4`：**exit=0，0 warning**；生成 `out/NOVUS.EFI`
  13,698,690 字节，`out/win32/wpsdemo.exe` 41,369 字节。
- `python3 -m unittest scripts.win32_wps_test -v`：**3 tests OK**。
- `python3 scripts/check_svc_abi.py`：**17/17 passed**（本批未改 syscall/ABI）。
- 宿主机全套 `scripts/ci_host.py`：结果见下方「最终验证记录」。
- **未完成项/诚实边界**：本机未安装 `qemu-system-x86_64`，未做 QEMU 实机启动与
  `wpsdemo.exe` 桌面运行截图；因此第 701 批只把 WPS 所需兼容面从「缺失」推进到
  「API 与原生样例已编入并可静态解析」，没有把真实 WPS Office 安装运行标为完成。
  后续在 QEMU 中运行 `wpsdemo.exe` 应输出 `[WPS] ALL PASS 67/67`，实际实机结果待补。

## 6. 最终验证记录

- 宿主机全套 `scripts/ci_host.py`：**198 PASS / 0 FAIL，`CI_EXIT=0`**；其中
  `python-unittest` 项 62 个 unittest 全部 `OK`（含本批 `scripts/win32_wps_test.py`
  的 3 个用例）。
（注：以下为 `scripts/ci_host.py` 结束后回填的完整记录）
