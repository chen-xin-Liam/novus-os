/**
 * Novus OS - unified UI language pack registry (generated).
 *
 * Sources: tools/langgen/strings*.toml (en-US) and
 * tools/langgen/packs/<code>.toml (additional packs). Keys are the
 * Simplified Chinese source strings, sorted by UTF-8 bytes so lookup
 * is a binary search. Pack order matches graphics/nd_lang.h.
 */

#include "nd_lang.h"
#include <assert.h>
#include <stddef.h>

#if ND_LANG_COUNT != 4
#error "langgen: update ND_LANG_COUNT and pack ids in graphics/nd_lang.h"
#endif

typedef struct {
  const char * const zh;
  const char * const en;
} nd_lang_pair_t;

typedef struct {
  const char * const code;
  const char * const native;
  const char * const english;
  const nd_lang_pair_t * const pairs;
  const size_t count;
} nd_lang_pack_t;

static const nd_lang_pair_t g_pairs[] = {
  {"  发", "  TX"},
  {"  错", "  ERR"},
  {" 丢弃", " dropped"},
  {" 个任务 · 强调色", " tasks · accent"},
  {" 分", " min"},
  {" 发出 /", " sent /"},
  {" 秒", " s"},
  {"%     历史采样", "%     history"},
  {"1280 × 800 · 32 位色", "1280 × 800 · 32-bit colour"},
  {"2D 渲染与控件演示", "2D rendering & widget demo"},
  {"CPU 使用率", "CPU usage"},
  {"CPU 占用按采样周期内非 idle 任务 tick 计算", "CPU usage counts non-idle task ticks per sample"},
  {"EFI 系统分区", "EFI system partition"},
  {"Live 会话", "Live session"},
  {"M1–M3  引导 / 内核 / 内存与中断", "M1–M3  Boot / kernel / memory and interrupts"},
  {"M4–M5  进程与地址空间 / 2D 渲染与控件", "M4–M5  Processes and address spaces / 2D and widgets"},
  {"M6      IPC 与窗口管理器", "M6      IPC and window manager"},
  {"M8–M9   Rust 应用 / 中文与 Win11 桌面", "M8–M9   Rust apps / Chinese and the Win11 desktop"},
  {"Novus OS 0.9（M9）", "Novus OS 0.9 (M9)"},
  {"Novus OS 图形安装程序：四步完成系统安装。", "Novus OS graphical installer: four steps to a working system."},
  {"Novus OS 登录", "Novus OS sign-in"},
  {"Novus OS 设置", "Novus OS Settings"},
  {"Novus OS：内核 C + 用户态 Rust，Novus Fluent 桌面", "Novus OS: C kernel + Rust userland, Novus Fluent desktop"},
  {"Novus 使用 GPT：一个 EFI 系统分区和一个 NovusFS 系统分区。", "Novus uses GPT: one EFI system partition and one NovusFS system partition."},
  {"Novus 用户", "Novus user"},
  {"Novus 虚拟机", "Novus virtual machine"},
  {"Novus-WM · 双缓冲合成", "Novus-WM · double-buffered compositing"},
  {"NovusFS 系统分区", "NovusFS system partition"},
  {"PS/2 键盘与鼠标", "PS/2 keyboard and mouse"},
  {"Ping 网关", "Ping gateway"},
  {"Rust（no_std，扁平镜像）", "Rust (no_std, flat image)"},
  {"TCP 回显测试", "TCP echo test"},
  {"UEFI 启动顺序中包含新磁盘的 EFI 分区", "The UEFI boot order includes the new disk's EFI partition"},
  {"open/write/read 往返通过", "open/write/read round trip passed"},
  {"x86_64 · 64 位", "x86_64 · 64-bit"},
  {"上一步", "Back"},
  {"上级", "Up"},
  {"上页", "Prev"},
  {"下一步", "Next"},
  {"下一步需要确认整盘擦除", "The next page asks you to confirm the erase"},
  {"下页", "Next"},
  {"不可用", "Unavailable"},
  {"不能结束任务管理器自身", "The task manager cannot end itself"},
  {"不落盘，重启恢复默认", "Not saved; defaults return on reboot"},
  {"个性化", "Personalisation"},
  {"中文", "Chinese"},
  {"主题", "Theme"},
  {"主题跟随时间（19:00 后深色）", "Theme follows the clock (dark after 19:00)"},
  {"云母蓝", "Mica blue"},
  {"以太网", "Ethernet"},
  {"任务已结束", "Task ended"},
  {"任务数", "Tasks"},
  {"任务正在退出", "The task is exiting"},
  {"任务管理器", "Task manager"},
  {"会话已登录", "Session signed in"},
  {"使用 NX 保护数据页", "Protect data pages with NX"},
  {"使用条款", "Terms of Use"},
  {"光纤/SFP", "Fiber/SFP"},
  {"共", "of"},
  {"共享内存规范", "Shared memory spec"},
  {"关于", "About"},
  {"关于本系统", "About this system"},
  {"关机", "Shut down"},
  {"内存", "Memory"},
  {"内存不足", "Out of memory"},
  {"内存数据来自内核分页器", "Memory data comes from the kernel pager"},
  {"内核", "Kernel"},
  {"内核安装服务", "Kernel install service"},
  {"内置应用的运行状态", "Running built-in apps"},
  {"内置点阵字体、裁剪与透明混合", "Built-in bitmap font, clipping, alpha blending"},
  {"内置目录", "Built-in directories"},
  {"再次点击确认结束", "Click again to confirm"},
  {"写入中断", "Writing stopped"},
  {"写入分区表", "Writing partition table"},
  {"写入分区表前可以取消", "You can cancel before the partition table is written"},
  {"写入前会再次确认", "You will confirm again before writing"},
  {"写入安装数据失败", "Could not write the installation data"},
  {"写入引导分区", "Writing boot partition"},
  {"写入引导分区与系统镜像", "Write the boot and system partitions"},
  {"写入往返测试", "Write round-trip test"},
  {"写入系统分区", "Writing system partition"},
  {"准备中", "Preparing"},
  {"分区大小由镜像自动计算，按 1 MiB 对齐。", "Sizes are derived from the images, aligned to 1 MiB."},
  {"分区布局", "Partition layout"},
  {"分区表", "Partition table"},
  {"分区表、引导分区与系统分区都将被重建", "The partition table, boot partition and system partition will be rebuilt"},
  {"分区表已写入，无法取消；完成后可重启", "The partition table is written; cancelling is no longer possible. Reboot when done."},
  {"切换 CR3", "Switch CR3"},
  {"列出所有整块磁盘；灰色项附有不可选原因。", "Every whole disk is listed; greyed rows say why they cannot be used."},
  {"列表", "List"},
  {"创建目录失败", "Could not create the directory"},
  {"创建账户", "Create account"},
  {"创建进程", "Create process"},
  {"创建首个账户，用户名仅支持 ASCII", "Create the first account; ASCII usernames only"},
  {"刷新", "Refresh"},
  {"勾选后才能继续", "Tick the box to continue"},
  {"勾选确认后才能开始", "Tick the box before starting"},
  {"协议", "Licence"},
  {"即将安装到", "Installing to"},
  {"取消", "Cancel"},
  {"只读介质", "Read-only media"},
  {"可启动", "Available"},
  {"可用", "Available"},
  {"可移除介质", "Removable media"},
  {"同意并继续", "Accept and continue"},
  {"名称", "Name"},
  {"启动", "Start"},
  {"在此输入", "Type here"},
  {"地址", "Address"},
  {"壁纸", "Wallpaper"},
  {"安装 Novus OS", "Install Novus OS"},
  {"安装介质与磁盘", "Installation medium and disks"},
  {"安装介质可以拔出，系统不再依赖它", "You can remove the installation medium; the system no longer needs it"},
  {"安装会做什么", "What the installer does"},
  {"安装会重建分区表，原磁盘上的系统与文件将无法恢复。", "The partition table is rebuilt; systems and files on the disk cannot be recovered."},
  {"安装会重建分区表，目标磁盘上的全部数据将被永久清除。", "Installation rebuilds the partition table and permanently erases all data on the target disk."},
  {"安装前请确认", "Before you continue"},
  {"安装失败", "Installation failed"},
  {"安装失败不会影响正在运行的实时系统", "A failed install does not affect the running live system"},
  {"安装完成", "Installation complete"},
  {"安装完成后重启，并从新磁盘启动", "Reboot from the new disk after installation"},
  {"安装完成后需要重启，并从新磁盘启动。", "When it finishes you must reboot from the new disk."},
  {"安装方案", "Installation plan"},
  {"安装未完成", "Installation incomplete"},
  {"安装程序会写入引导分区与系统分区，并重建完整性树。", "The installer writes the boot and system partitions and rebuilds the integrity tree."},
  {"安装程序会把一份完整的系统写入所选磁盘。", "The installer writes a complete system to the selected disk."},
  {"安装程序已启动", "Installer started"},
  {"安装系统", "Install system"},
  {"安装语言", "Installer language"},
  {"安装需要一块未分区的本机磁盘。", "Installation needs an unpartitioned local disk."},
  {"完成", "Finish"},
  {"完成前请确认", "Before you finish"},
  {"完整性树校验通过", "Integrity tree verified"},
  {"完整性校验", "Integrity check"},
  {"完整性校验失败", "Integrity check failed"},
  {"容量太小（至少 64 MiB）", "Too small (64 MiB minimum)"},
  {"密码", "Password"},
  {"将清除整盘数据", "This erases the whole disk"},
  {"尝试次数过多，请稍后再试", "Too many attempts; try again later"},
  {"就绪", "Ready"},
  {"已关闭 NX 保护", "NX protection disabled"},
  {"已写入", "Written"},
  {"已切换到中文", "Switched to Chinese"},
  {"已切换到浅色主题", "Switched to the light theme"},
  {"已切换到深色主题", "Switched to the dark theme"},
  {"已切换到该应用", "Switched to the running app"},
  {"已切换语言", "Language switched"},
  {"已发出 ping", "Ping sent"},
  {"已取消", "Cancelled"},
  {"已启动", "Started"},
  {"已启动应用", "App started"},
  {"已启用 NX 保护", "NX protection enabled"},
  {"已固定", "Pinned"},
  {"已在运行", "Already running"},
  {"已应用强调色", "Accent applied"},
  {"已应用设置", "Settings applied"},
  {"已更换桌面背景", "Wallpaper changed"},
  {"已有分区表，可能属于其他系统", "Has a partition table, possibly another OS"},
  {"已注销", "Signed out"},
  {"已结束所选应用", "Selected app ended"},
  {"已获取租约", "Lease acquired"},
  {"已连接", "Connected"},
  {"带 WAL 与 Merkle 完整性树的系统镜像", "System image with WAL and a Merkle integrity tree"},
  {"应用", "Apply"},
  {"建测试目录", "Create test directory"},
  {"建议", "What to try"},
  {"开始安装", "Start installation"},
  {"引导分区", "Boot partition"},
  {"引导加载器与系统映像模板（FAT）", "Boot loader and system image template (FAT)"},
  {"强调色", "Accent colour"},
  {"强调色用于按钮、选中条与焦点环", "Accent marks buttons, selection bars and focus rings"},
  {"当前", "Now"},
  {"当前是实时系统，安装不会影响正在运行的这一份。", "This is a live system; installing does not touch the running copy."},
  {"当前没有可显示的任务", "No tasks to display"},
  {"必须同意协议才能继续", "You must accept the agreement to continue"},
  {"快速设置", "Quick settings"},
  {"性能", "Performance"},
  {"总进度", "Overall progress"},
  {"成功", "OK"},
  {"我已知晓：目标磁盘上的全部数据会被清除", "I understand: everything on the target disk will be erased"},
  {"我已阅读并同意", "I have read and agree"},
  {"打开", "Open"},
  {"打开安装程序", "Open installer"},
  {"拖动标题栏、点击控件、Tab 切换焦点", "Drag the title bar, click controls, Tab to focus"},
  {"持久化", "Persistence"},
  {"按 Enter 继续", "Press Enter to continue"},
  {"控件", "Widgets"},
  {"控件与列表", "Controls & lists"},
  {"控件演示", "Widget demo"},
  {"推荐", "Recommended"},
  {"掩码", "Mask"},
  {"搜索应用、设置与文件", "Search apps, settings and files"},
  {"收", "RX"},
  {"整盘数据将被永久清除", "All data on the disk will be erased permanently"},
  {"文件", "File"},
  {"文件    选项    查看", "File    Options    View"},
  {"文件管理器", "Files"},
  {"文件系统", "File system"},
  {"文件读写失败", "File I/O failed"},
  {"文本框", "Text box"},
  {"方案", "Plan"},
  {"无法写入分区表", "Could not write the partition table"},
  {"无法启动", "Could not start"},
  {"无法启动该应用", "Could not start the app"},
  {"无法打开目录", "Could not open the directory"},
  {"无法挂载新的系统分区", "Could not mount the new system partition"},
  {"无法撤销，也无法从本安装程序恢复。", "This cannot be undone or recovered from the installer."},
  {"无法结束该应用", "Could not end the app"},
  {"无法连接系统服务", "Could not reach the system service"},
  {"无线", "Wireless"},
  {"无驱动", "No driver"},
  {"映射页面", "Map page"},
  {"显示", "Display"},
  {"显示与控件", "Display & controls"},
  {"晨雾灰", "Morning grey"},
  {"暂停", "Suspended"},
  {"未启动", "Not started"},
  {"未测试", "Not tested"},
  {"未知", "Unknown"},
  {"未连接", "Disconnected"},
  {"本协议依据 GPLv2 分发 Novus OS，不提供任何担保。", "Novus OS is distributed under GPLv2 with no warranty of any kind."},
  {"本地账户", "Local account"},
  {"本机需要至少 2 GiB 内存", "The machine needs at least 2 GiB of RAM"},
  {"架构", "Architecture"},
  {"树", "Tree"},
  {"校验完整性树", "Verifying integrity tree"},
  {"桌面", "Desktop"},
  {"桌面背景", "Wallpaper"},
  {"检查 NX 保护", "Check NX protection"},
  {"检查磁盘连接与容量后重试", "Check the disk connection and capacity, then retry"},
  {"欢迎", "Welcome"},
  {"欢迎使用", "Welcome"},
  {"正在使用", "In use"},
  {"正在安装", "Installing"},
  {"正在运行", "Running"},
  {"没有可用的整块磁盘", "No usable whole disk"},
  {"没有正在运行的内置应用", "No built-in app is running"},
  {"注销", "Sign out"},
  {"浅色", "Light"},
  {"测试目录已创建", "Test directory created"},
  {"测试目录已存在", "Test directory already exists"},
  {"深色", "Dark"},
  {"滑块", "Slider"},
  {"滚轮或上下键浏览条款", "Scroll or use Up/Down to read the terms"},
  {"版本", "Version"},
  {"版本与实现说明", "Version and implementation notes"},
  {"状态", "State"},
  {"状态      PID       CPU ticks    时间片", "State     PID       CPU ticks    Slice"},
  {"玫瑰", "Rose"},
  {"琥珀", "Amber"},
  {"用户会话", "User session"},
  {"用户协议", "Licence agreement"},
  {"用户名", "Username"},
  {"用户态", "Userland"},
  {"登录", "Sign in"},
  {"登录失败：检查用户名和密码", "Sign-in failed: check the username and password"},
  {"登录成功", "Signed in"},
  {"登录窗口保持运行；请登录、注销或关机", "The sign-in window stays open; sign in, sign out or shut down"},
  {"目录", "Directory"},
  {"目标磁盘", "Target disk"},
  {"目标磁盘上的所有数据都会被清除", "Everything on the target disk will be erased"},
  {"目标磁盘可能已经不再是可以启动的系统盘。", "The target disk may no longer be a bootable system disk."},
  {"石墨", "Graphite"},
  {"确认", "Confirm"},
  {"确认安装", "Confirm installation"},
  {"确认磁盘名称与容量后再继续。", "Check the disk name and capacity before continuing."},
  {"确认结束", "Confirm end"},
  {"磁盘", "Disk"},
  {"空闲", "Idle"},
  {"窗口已关闭", "Window closed"},
  {"窗口数", "Windows"},
  {"窗口裁剪，避免窗口越界渲染", "Window clipping keeps drawing inside the frame"},
  {"立即重启", "Restart now"},
  {"等待", "Waiting"},
  {"类型", "Type"},
  {"系统", "System"},
  {"系统任务受保护，无法结束", "System tasks are protected and cannot be ended"},
  {"系统分区", "System partition"},
  {"系统安装程序", "System installer"},
  {"系统已写入目标磁盘。", "The system is on the target disk."},
  {"系统已就绪", "System ready"},
  {"系统盘文件系统", "System file system"},
  {"紫", "Purple"},
  {"红", "Red"},
  {"结束", "End"},
  {"结束任务", "End task"},
  {"结束失败：任务不存在或权限不足", "Could not end: no such task or not permitted"},
  {"继续", "Continue"},
  {"继续即表示你理解并接受以上条款。", "Continuing means you understand and accept these terms."},
  {"绿", "Green"},
  {"网关", "Gateway"},
  {"网关 10.0.2.2", "Gateway 10.0.2.2"},
  {"网络", "Network"},
  {"网络已连接", "Network connected"},
  {"若磁盘已写入部分数据，可重新安装覆盖", "If part of the disk was written, installing again overwrites it"},
  {"获取中…", "Requesting…"},
  {"蓝", "Blue"},
  {"虚拟", "Virtual"},
  {"规划中", "Planned"},
  {"计数与测试", "Counters and tests"},
  {"设备", "Device"},
  {"设备信息与实时资源", "Device info and live resources"},
  {"设备数", "Devices"},
  {"设置", "Settings"},
  {"该应用已在运行", "The app is already running"},
  {"该系统任务不可结束", "System tasks cannot be ended"},
  {"语言", "Language"},
  {"请先同意使用条款", "Please accept the Terms of Use first"},
  {"请勿关闭电源或拔出目标磁盘。", "Do not power off or unplug the target disk."},
  {"请确保已备份需要的文件。", "Make sure you have backed up anything you need."},
  {"请确认已备份需要的文件，并已连接稳定电源。", "Make sure your files are backed up and the machine is on stable power."},
  {"读取中", "Reading"},
  {"读取目录失败", "Could not read the directory"},
  {"账户已创建并登录", "Account created and signed in"},
  {"账户已存在或尚未创建", "Account already exists or has not been created"},
  {"资源", "Resources"},
  {"超时", "Timed out"},
  {"超时（静态地址）", "Timed out (static address)"},
  {"跟随时间", "Auto"},
  {"输入", "Input"},
  {"输入用户名和密码", "Enter your username and password"},
  {"过程不联网，也不改动 UEFI 固件设置。", "It does not use the network or change UEFI firmware settings."},
  {"运行", "Running"},
  {"运行时间", "Uptime"},
  {"返回", "Back"},
  {"这是分区，不是整块磁盘", "This is a partition, not a whole disk"},
  {"这是最后一次可以返回的页面。", "This is the last page you can go back from."},
  {"进度", "Progress"},
  {"进程", "Processes"},
  {"进程：", "Process:"},
  {"进行中…", "Running…"},
  {"连接 10.0.2.2:9000", "Connecting to 10.0.2.2:9000"},
  {"退出", "Exited"},
  {"退出码 0", "Exit code 0"},
  {"选中一行后点运行", "Select a row and press Run"},
  {"选择一个进程以结束任务", "Select a process to end"},
  {"选择一块整盘作为目标", "Choose one whole disk as the target"},
  {"选择一块标记为“可用”的磁盘", "Choose a disk marked Available"},
  {"选择安装语言", "Choose the installer language"},
  {"选择目录后点打开，或运行文件测试", "Select a directory and open it, or run a file test"},
  {"选择磁盘", "Select a disk"},
  {"选择语言后，安装界面会立即切换。", "The installer switches language immediately."},
  {"速率", "Speed"},
  {"里程碑", "Milestones"},
  {"重启", "Restart"},
  {"重启后从新磁盘启动，进入首次设置。", "Reboot from the new disk to finish first-time setup."},
  {"重建完整性树并校验", "Rebuild and verify the integrity tree"},
  {"重试", "Retry"},
  {"链路", "Link"},
  {"需要可写持久 NovusFS 磁盘才能创建账户", "Creating an account needs a writable persistent NovusFS disk"},
  {"需要后续驱动里程碑", "Needs a later driver milestone"},
  {"青", "Teal"},
  {"青瓷", "Celadon"},
  {"项", "items"},
  {"颜色", "Colour"},
  {"颜色与应用外观", "Colour and app appearance"},
  {"首次启动会要求创建本地账户", "The first boot asks you to create a local account"},
  {"首次启动前请阅读并同意使用条款。", "Read and accept the Terms of Use before first boot."},
  {"首次启动：创建本地账户", "First boot: create a local account"},
  {"（空）", "(empty)"},
};
#define ND_PAIR_COUNT ((size_t)(sizeof(g_pairs) / sizeof(g_pairs[0])))

static const nd_lang_pair_t g_pairs_ja_jp[] = {
  {"KiB/s 收", "KiB/s ダウンロード"},
  {"KiB/s 读", "KiB/s 読み取り"},
  {"上一步", "戻る"},
  {"下一步", "次へ"},
  {"中文", "中国語"},
  {"主题", "テーマ"},
  {"任务已结束", "タスクを終了しました"},
  {"任务数", "タスク数"},
  {"任务管理器", "タスク マネージャー"},
  {"保存位置", "保存先"},
  {"关于", "バージョン情報"},
  {"关于本系统", "このシステムについて"},
  {"关机", "シャットダウン"},
  {"内存", "メモリ"},
  {"内置应用的运行状态", "組み込みアプリの実行状態"},
  {"写", "書き込み"},
  {"创建账户", "アカウントの作成"},
  {"发", "送信"},
  {"取消", "キャンセル"},
  {"同意并继续", "同意して続行"},
  {"在线", "オンライン"},
  {"安装", "インストール"},
  {"安装失败", "インストール失敗"},
  {"安装完成", "インストール完了"},
  {"安装方案", "インストール プラン"},
  {"安装系统", "システムをインストール"},
  {"安装语言", "インストール言語"},
  {"完成", "完了"},
  {"实时曲线 · 500 ms 采样（空格暂停，R 重置）", "リアルタイム曲線 · 500 ms サンプル（Space で一時停止、R でリセット）"},
  {"实时曲线 · 已暂停（空格继续，R 重置）", "リアルタイム曲線 · 一時停止中（Space で再開、R でリセット）"},
  {"峰值", "ピーク"},
  {"已切换到中文", "中国語に切り替えました"},
  {"已切换到浅色主题", "ライト テーマに切り替えました"},
  {"已切换到深色主题", "ダーク テーマに切り替えました"},
  {"已切换语言", "言語を切り替えました"},
  {"已取消", "キャンセルしました"},
  {"已启动应用", "アプリを起動しました"},
  {"已应用强调色", "アクセント カラーを適用しました"},
  {"已应用设置", "設定を適用しました"},
  {"已更换桌面背景", "デスクトップの背景を変更しました"},
  {"已用", "使用中"},
  {"已结束所选应用", "選択したアプリを終了しました"},
  {"常用", "よく使う"},
  {"应用", "アプリ"},
  {"开始安装", "インストール開始"},
  {"快速设置", "クイック設定"},
  {"我已阅读并同意", "内容を読み、同意します"},
  {"打开", "開く"},
  {"搜索应用、设置与文件", "アプリ、設定、ファイルを検索"},
  {"收", "受信"},
  {"文件", "ファイル"},
  {"文件管理器", "ファイル エクスプローラー"},
  {"文件系统", "ファイル システム"},
  {"时钟来源", "時計のソース"},
  {"显示", "ディスプレイ"},
  {"显示与控件", "表示とコントロール"},
  {"本地账户", "ローカル アカウント"},
  {"核心", "コア"},
  {"桌面", "デスクトップ"},
  {"桌面背景", "デスクトップの背景"},
  {"正在安装", "インストール中"},
  {"没有正在运行的内置应用", "実行中の組み込みアプリはありません"},
  {"浅色", "ライト"},
  {"深色", "ダーク"},
  {"用户协议", "使用許諾契約"},
  {"登录", "サインイン"},
  {"硬件时钟", "ハードウェア クロック"},
  {"确认安装", "インストールの確認"},
  {"磁盘", "ディスク"},
  {"窗口已关闭", "ウィンドウを閉じました"},
  {"窗口数", "ウィンドウ数"},
  {"立即重启", "今すぐ再起動"},
  {"系统", "システム"},
  {"系统分区", "システム パーティション"},
  {"系统已就绪", "システムの準備ができました"},
  {"结束任务", "タスクの終了"},
  {"继续", "続行"},
  {"网络", "ネットワーク"},
  {"网络已连接", "ネットワークに接続済み"},
  {"设备信息与实时资源", "デバイス情報とリアルタイム リソース"},
  {"设置", "設定"},
  {"该应用已在运行", "このアプリは既に実行中です"},
  {"语言", "言語"},
  {"资源", "リソース"},
  {"资源监视器", "リソース モニター"},
  {"跟随时间", "時刻に追従"},
  {"运行时间", "稼働時間"},
  {"返回", "戻る"},
  {"退出", "終了"},
  {"退出码 0", "終了コード 0"},
  {"选择安装语言", "インストール言語の選択"},
  {"选择磁盘", "ディスクの選択"},
  {"选择语言后，安装界面会立即切换。", "言語を選択すると、インストーラーの画面がすぐに切り替わります。"},
  {"重启", "再起動"},
  {"颜色", "色"},
  {"颜色与应用外观", "色とアプリの外観"},
};
#define ND_JA_JP_COUNT ((size_t)(sizeof(g_pairs_ja_jp) / sizeof(g_pairs_ja_jp[0])))

static const nd_lang_pair_t g_pairs_zh_tw[] = {
  {"KiB/s 收", "KiB/s 下載"},
  {"KiB/s 读", "KiB/s 讀取"},
  {"上一步", "上一步"},
  {"下一步", "下一步"},
  {"中文", "中文"},
  {"主题", "主題"},
  {"任务已结束", "工作已結束"},
  {"任务数", "工作數"},
  {"任务管理器", "工作管理員"},
  {"保存位置", "儲存位置"},
  {"关于", "關於"},
  {"关于本系统", "關於本系統"},
  {"关机", "關閉電源"},
  {"内存", "記憶體"},
  {"内置应用的运行状态", "內建應用程式的執行狀態"},
  {"写", "寫入"},
  {"创建账户", "建立帳戶"},
  {"发", "傳送"},
  {"取消", "取消"},
  {"同意并继续", "同意並繼續"},
  {"在线", "線上"},
  {"安装", "安裝"},
  {"安装失败", "安裝失敗"},
  {"安装完成", "安裝完成"},
  {"安装方案", "安裝方案"},
  {"安装系统", "安裝系統"},
  {"安装语言", "安裝語言"},
  {"完成", "完成"},
  {"实时曲线 · 500 ms 采样（空格暂停，R 重置）", "即時曲線 · 500 ms 取樣（空白鍵暫停，R 重設）"},
  {"实时曲线 · 已暂停（空格继续，R 重置）", "即時曲線 · 已暫停（空白鍵繼續，R 重設）"},
  {"峰值", "峰值"},
  {"已关闭 NX 保护", "已關閉 NX 保護"},
  {"已切换到中文", "已切換為中文"},
  {"已切换到浅色主题", "已切換到淺色主題"},
  {"已切换到深色主题", "已切換到深色主題"},
  {"已切换语言", "已切換語言"},
  {"已取消", "已取消"},
  {"已启动应用", "已啟動應用程式"},
  {"已应用强调色", "已套用強調色"},
  {"已应用设置", "已套用設定"},
  {"已更换桌面背景", "已更換桌面背景"},
  {"已用", "已使用"},
  {"已结束所选应用", "已結束所選應用程式"},
  {"常用", "常用"},
  {"应用", "應用程式"},
  {"开始安装", "開始安裝"},
  {"快速设置", "快速設定"},
  {"我已阅读并同意", "我已閱讀並同意"},
  {"打开", "開啟"},
  {"搜索应用、设置与文件", "搜尋應用程式、設定與檔案"},
  {"收", "接收"},
  {"文件", "檔案"},
  {"文件管理器", "檔案總管"},
  {"文件系统", "檔案系統"},
  {"时钟来源", "時鐘來源"},
  {"显示", "顯示"},
  {"显示与控件", "顯示與控制項"},
  {"本地账户", "本機帳戶"},
  {"核心", "核心"},
  {"桌面", "桌面"},
  {"桌面背景", "桌面背景"},
  {"正在安装", "正在安裝"},
  {"没有正在运行的内置应用", "沒有正在執行的內建應用程式"},
  {"浅色", "淺色"},
  {"深色", "深色"},
  {"用户协议", "使用者授權合約"},
  {"登录", "登入"},
  {"硬件时钟", "硬體時鐘"},
  {"确认安装", "確認安裝"},
  {"磁盘", "磁碟"},
  {"窗口已关闭", "視窗已關閉"},
  {"窗口数", "視窗數"},
  {"立即重启", "立即重新啟動"},
  {"系统", "系統"},
  {"系统分区", "系統分區"},
  {"系统已就绪", "系統已就緒"},
  {"结束任务", "結束工作"},
  {"继续", "繼續"},
  {"网络", "網路"},
  {"网络已连接", "網路已連線"},
  {"设备信息与实时资源", "裝置資訊與即時資源"},
  {"设置", "設定"},
  {"该应用已在运行", "該應用程式已在執行"},
  {"语言", "語言"},
  {"资源", "資源"},
  {"资源监视器", "資源監視器"},
  {"跟随时间", "跟隨時間"},
  {"运行时间", "執行時間"},
  {"返回", "返回"},
  {"退出", "結束"},
  {"退出码 0", "結束碼 0"},
  {"选择安装语言", "選擇安裝語言"},
  {"选择磁盘", "選擇磁碟"},
  {"选择语言后，安装界面会立即切换。", "選擇語言後，安裝介面會立即切換。"},
  {"重启", "重新啟動"},
  {"颜色", "色彩"},
  {"颜色与应用外观", "色彩與應用程式外觀"},
};
#define ND_ZH_TW_COUNT ((size_t)(sizeof(g_pairs_zh_tw) / sizeof(g_pairs_zh_tw[0])))

static const nd_lang_pack_t g_packs[ND_LANG_COUNT] = {
  {"zh-CN", "简体中文", "Chinese (Simplified)", NULL, 0u},
  {"en-US", "English", "English", g_pairs, ND_PAIR_COUNT},
  {"ja-JP", "日本語", "Japanese", g_pairs_ja_jp, ND_JA_JP_COUNT},
  {"zh-TW", "繁體中文", "Chinese (Traditional)", g_pairs_zh_tw, ND_ZH_TW_COUNT},
};

#define ND_PACK_COUNT ((size_t)(sizeof(g_packs) / sizeof(g_packs[0])))

static int pair_cmp(const char *a, const char *b) {
  const unsigned char *pa = (const unsigned char *)a;
  const unsigned char *pb = (const unsigned char *)b;

  while (*pa != 0 && *pa == *pb) {
    pa++;
    pb++;
  }
  return (int)*pa - (int)*pb;
}

static int code_ieq(const char *a, const char *b) {
  while (*a != 0 && *b != 0) {
    unsigned char ca = (unsigned char)*a;
    unsigned char cb = (unsigned char)*b;

    if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
    if (ca != cb) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == 0 && *b == 0;
}

/* Half-open binary search: the upper bound is a count, never a key. */
static const char *pack_lookup(const nd_lang_pair_t *pairs, size_t count,
                               const char *zh) {
  size_t lo = 0u;
  size_t hi = count;

  if (pairs == NULL || zh == NULL) {
    return NULL;
  }
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2u;
    int c = pair_cmp(zh, pairs[mid].zh);

    if (c == 0) {
      return pairs[mid].en;
    }
    if (c < 0) {
      hi = mid;
    } else {
      lo = mid + 1u;
    }
  }
  return NULL;
}

static const nd_lang_pack_t *pack_at(UINT32 lang) {
  if (lang >= (UINT32)ND_PACK_COUNT) {
    return NULL;
  }
  return &g_packs[lang];
}

UINT32 nd_lang_pack_count(void) { return (UINT32)ND_PACK_COUNT; }

const char *nd_lang_pack_code(UINT32 lang) {
  const nd_lang_pack_t *p = pack_at(lang);

  return (p != NULL) ? p->code : NULL;
}

const char *nd_lang_pack_native(UINT32 lang) {
  const nd_lang_pack_t *p = pack_at(lang);

  return (p != NULL) ? p->native : NULL;
}

const char *nd_lang_pack_english(UINT32 lang) {
  const nd_lang_pack_t *p = pack_at(lang);

  return (p != NULL) ? p->english : NULL;
}

/* Resolve a locale code such as "ja-JP", "ja", "zh-TW" or "en-US". */
UINT32 nd_lang_by_code(const char *code) {
  size_t i;

  if (code == NULL || *code == 0) {
    return ND_LANG_COUNT;
  }
  for (i = 0u; i < ND_PACK_COUNT; i++) {
    if (code_ieq(code, g_packs[i].code)) {
      return (UINT32)i;
    }
  }
  if (code_ieq(code, "zh") || code_ieq(code, "zh-cn") ||
      code_ieq(code, "zh-hans")) {
    return ND_LANG_ZH;
  }
  if (code_ieq(code, "en") || code_ieq(code, "en-us") ||
      code_ieq(code, "en-gb")) {
    return ND_LANG_EN;
  }
  if (code_ieq(code, "ja") || code_ieq(code, "ja-jp")) {
    return ND_LANG_JA;
  }
  if (code_ieq(code, "zh-tw") || code_ieq(code, "zh-hant") ||
      code_ieq(code, "zh-hk") || code_ieq(code, "zh-mo")) {
    return ND_LANG_ZH_TW;
  }
  return ND_LANG_COUNT;
}

/* Translate a Chinese source string through one pack, then the en-US
 * pack, then hand the source back so the UI never blanks. */
const char *nd_lang_translate(UINT32 lang, const char *zh) {
  const nd_lang_pack_t *p;
  const char *t;

  if (zh == NULL) {
    return NULL;
  }
  if (lang >= ND_LANG_COUNT || lang == ND_LANG_ZH) {
    return zh;
  }
  p = &g_packs[lang];
  t = pack_lookup(p->pairs, p->count, zh);
  if (t != NULL) {
    return t;
  }
  if (lang != ND_LANG_EN) {
    p = &g_packs[ND_LANG_EN];
    t = pack_lookup(p->pairs, p->count, zh);
    if (t != NULL) {
      return t;
    }
  }
  return zh;
}

/* Legacy English lookup: translated text or the source unchanged. */
const char *nd_lang_lookup(const char *zh) {
  return nd_lang_translate(ND_LANG_EN, zh);
}

#if defined(static_assert)
static_assert(ND_PAIR_COUNT > 0, "language table must not be empty");
#endif
