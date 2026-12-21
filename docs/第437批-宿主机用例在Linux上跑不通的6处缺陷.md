# 第 437 批：宿主机用例套件在 Linux 上根本跑不起来（6 处缺陷）

本轮不再往内核里塞新逻辑，而是先解决一个更靠前的问题：**`scripts/ci_host.py` 这套 171 个宿主机用例，一直是「只能在 Windows/MSYS 上跑」的**。

起因是构建搬机器：用户的明确要求是「构建啥的都给我放 192.168.1.54 上跑，一只在那里给我闪 msys 窗口烦死了」。54 是 Ubuntu 26.04（16 核 / 29 GiB），把仓库放上去之后构建 `exit=0`，但 `ci_host.py` 第一次跑就 **6 个用例失败**（165 PASS / 6 FAIL）。逐个查下来，6 个失败都不是「新代码写坏了」，而是**用例本身和用例框架把 Windows 平台特性当成了通用事实**——这正是「只在 Windows 上验证过」的测试基础设施的典型症状：Windows 上永远绿，换个宿主就炸，而且炸得毫无提示（126 / 空日志）。

## 一、问题

### 1. `kernel/net_ntp.c`：局部变量叫 `unix`，撞上 glibc 的特性宏

`ntp_to_unix_ns()` 里有 `INT64 unix = ...`，后面 4 处用它。glibc 的 `<unistd.h>`（实际是 `<features.h>`）把 `unix` 定义成**对象式宏 `1`**，于是这一行在 Linux 上被预处理成 `INT64 1 = ...`，报：

```
error: expected identifier or '(' before numeric constant
```

`time-selftest.sh` 与 `net-ntp-selftest.sh` 都直接 `#include "kernel/net_ntp.c"`，两个用例一起挂。Windows 的 mingw 头文件没有这条宏，所以本地一直绿。

### 2. `scripts/vfs-longpath-selftest.c`：`snprintf` 的静态分析越界（`-Werror=format-truncation`）

```c
char chain[VFS_PATH_MAX];        /* 256 */
char victim[VFS_PATH_MAX + 8u];  /* 264 */
snprintf(victim, sizeof(victim), "%s/victim.tmp", chain);
```

gcc 必须假设 `chain` 里能放 `VFS_PATH_MAX - 1 = 255` 个字符，于是最长输出 255 + 11 = 266 字节，**266 可能大于 264**，`-Werror=format-truncation` 直接失败。第二轮修的时候把 `victim` 提到 +16（272 够了 266），gcc 接着对下游 `snprintf(longer, sizeof(longer), "%sX", victim)` 报同样的错（`victim` 现在能放 271 字符，+1 = 272，而 `longer` 也是 272，**边界正好顶死**）。最终定值：源缓冲 +16、派生缓冲 +32 / +64，让每一条 `snprintf` 都留出可证明的余量。

### 3. `scripts/nuspy-{parse,exec}-selftest.rs`：内联模块里的 `#[path]` 前缀规则

两个用例都用这种方式把 `apps/src/py/*.rs` 编进来：

```rust
pub mod py {
    #[path = "../../apps/src/py/arena.rs"]
    pub mod arena;
    ...
}
```

rustc 对**内联模块**里的 `#[path]` 会额外加一层前缀：`<本文件目录>/<模块名>/`，也就是实际去找 `scripts/py/../../apps/src/py/arena.rs`。Windows 在打开文件时会字面归一化 `..`，中间目录 `scripts/py` **不必存在**；Linux 不做这个假设，`scripts/py` 不存在就直接失败。实测：

```
$ ls scripts/py/../../apps/src/py/arena.rs   → No such file or directory
$ ls apps/src/py/arena.rs                    → 2718 bytes
```

### 4. `scripts/hostbash.py::case_command`：`exec` 一个没有 +x 的脚本 → 126

用例启动器的做法是：

```python
[shell, "-c", 'cd "$1" || exit 1; shift; exec "$@"', "novus-host-case", root, *rest]
```

`rest` 就是 `["scripts/xxx.sh"]`，于是最后一句是 `exec scripts/xxx.sh`——**要求文件有可执行位**。仓库索引里这些 `.sh` 是 `100644`，Linux 上 `exec` 直接 `EACCES` → `126`，日志为空。MSYS 则按 shebang 自行解释脚本、不看 mode，所以 Windows 上无论如何都是绿的。这一条同时打掉 `ci_host_test.py` 的两个用例（它们用 `Path.write_text` 造夹具，同样没有 +x）：

- `test_success_and_optional_discovery`：期望 0，实得 1
- `test_failure_does_not_skip_other_groups`：期望 7，实得 126

## 二、改法

| 位置 | 改法 | 为什么是这里 |
| --- | --- | --- |
| `kernel/net_ntp.c` | `INT64 unix` → `INT64 unix_ns`（4 处），并留注释说明 glibc 的 `unix=1` | 变量名撞系统宏属于源码级缺陷，改名字比在用例里 `#undef unix` 干净——用例只是把文件编进来，不该为了编得动去改被编的语义 |
| `scripts/vfs-longpath-selftest.c` | `victim` +16、`longer` +32、`fresh` +16、`toobig` +64 | 每条 `snprintf` 的「最长可能输出」都小于目标缓冲，静态分析可证；用例本身断言的字符串长度（255/256）一个没动 |
| `scripts/nuspy-parse-selftest.rs`、`scripts/nuspy-exec-selftest.rs` | 12 行的内联模块 + 6 个 `#[path]` → 一个**外置模块** `#[path = "../apps/src/py/mod.rs"] pub mod py;` | 外置模块的 `#[path]` 相对**本文件目录**，两个平台语义一致；`apps/src/py/mod.rs` 本来就列着同样的子模块，不用维护第二份清单 |
| `scripts/nuspy-exec-selftest.sh` | rustc 加 `--edition 2021` | 改走 `mod.rs` 之后会连带编进 `ffi.rs`，它的 `use core::ffi::c_void;` 需要 2018+ 的 extern prelude；默认 2015 edition 报 `cannot find core in the crate root` |
| `scripts/hostbash.py::case_command` | 不再把脚本从 argv 里 shift 掉，而是**把 shell 一起传回去**：`exec "$@"` 变成 `exec bash scripts/x.sh` | 只需要读权限、不看 mode；`$0` 仍是 `scripts/x.sh`（多个用例靠 `$(dirname "$0")` 求 ROOT），行为在两个平台完全一致 |
| `scripts/hostbash_test.py` | 更新 argv 断言（`["/usr/bin/bash", "scripts/x.sh"]`），新增 `test_the_script_is_fed_to_the_shell_not_exec_d` | 原来那条断言把旧契约写死了；新用例明确「脚本是喂给 shell 的，不是 exec 的」，防止有人把 `exec "$@"` 改回去 |

## 三、用例

- `time-selftest.sh`、`net-ntp-selftest.sh`：24 checks / 0 failures（`net-ntp`，含 `[TIME-TEST] PASS`）——修的是**被编进来的内核源码**，用例断言未改。
- `vfs-longpath-selftest.sh`：121 checks / 0 failures。
- `nuspy-parse-selftest.sh`：127 checks / 0 failures。
- `nuspy-exec-selftest.sh`：360 cases generated / 370 checks / 0 failures（`359 cases, 0 failures`）。
- `python-unittest`：59 个用例（原 58 + 新增 1）全绿，含之前失败的两个入口/退出码用例。
- 全套 `scripts/ci_host.py`：**171 PASS / 0 FAIL，`CI_EXIT=0`**（Linux 54 上）。

## 四、证据

**构建（在 192.168.1.54 上，按用户要求构建不再上本机）**

```
make -j16 all && make iso    → out/NOVUS.EFI, out/novus-live.iso
[54-build] EFI + ISO ok 2026-12-21T15:43:11+08:00
exit=0                        （/home/zcy/build.log 末行）
x86_64-w64-mingw32-gcc ... -c kernel/net_ntp.c -o build/kernel_net_ntp.o
                              （build.log 里可见 net_ntp.c 被真实重编，不是跳过的）
```

产物（54）：

| 文件 | 字节 | md5 |
| --- | --- | --- |
| `out/NOVUS.EFI` | 6,154,022 | `3a0b7031b1dad30461b6181da9ff7720` |
| `out/novus-live.iso` | 72,939,520 | `eddaf24351218a1dc4eea377520e9114` |

EFI 的 md5 与本轮改动前（436 批在 54 上的构建）**完全相同**——这是预期的：`unix` → `unix_ns` 只是局部变量改名，`-O2` 生成的目标代码字节不变，而这个 md5 一致本身也说明本轮没有意外改动内核行为。ISO 同理。

**全套宿主机用例（54，Linux）**

```
$ bash /home/zcy/run_ci.sh
PASS=171 FAIL=0
[PASS] python-unittest - 1.266s
CI_EXIT=0
```

对照：改之前同一台机器是 165 PASS / 6 FAIL。

**Windows 侧回归（本机，只跑单点，不再在本机跑整轮构建）**

```
net-ntp: 24 checks, 0 failures
[TIME-TEST] PASS
[VFSLONGPATH-TEST] 121 checks, 0 failures
nuspy-parse-selftest: 127 checks, 0 failures
nuspy-exec-selftest: 359 cases, 0 failures
Ran 59 tests ... OK          （python -m unittest discover -s scripts -p '*_test.py'）
```

也就是说：**改动在 Windows 上依旧全绿，在 Linux 上从 6 挂变成全绿**，不是「换个平台换一批红」。

## 五、本轮没做到的

- 54 上的仓库仍是 `--depth 1` 的浅克隆，所以「上游有新提交就 merge」这一步在 54 上还做不了；本轮同步是在本机做的（`upstream/main` 与本分支比对 `0 29`，**上游 main 无新提交**）。
- 本机仍然不适合跑整轮构建（`apps` 的 Rust fat-LTO 在本机会挂死，407/433/436 批反复验证过），所以本轮只在本机做了单点用例与单元测试回归，构建证据全部来自 54。
- 「构建一律在 54 上跑」这件事目前是**手工+SSH**（`/home/zcy/run_build.sh`、`/home/zcy/run_ci.sh`），还没有做成一条从本机一键触发并把日志/产物拉回来的流水线；下一步可以补一个 `scripts/build_remote.py`（rsync/patch 上传 → 远端构建 → 取回 `build.log` 与产物 md5）。

## 六、待办清单更新

- 已完成：**新增**「宿主机用例在 Linux 上跑不通（6 处平台假设）」→ 本轮清零，全套 171 个用例在 Linux 上 `CI_EXIT=0`。这条同时是待办 4（给宿主机用例补非理想设备）的前置：用例得先能在 Linux 上跑，才谈得上在那里跑「写缓存丢失 / 部分扇区写」这类注入。
- 待办 1（8 MiB 系统卷 + 1 MiB staging 空间偏紧）、2（浏览器其它 scheme/URL 缺口）、3（扫 sched/ahci/novusfs/ntfs/ext4 的 TODO）、5（UI/交互层可截图缺陷）、6（长会话反复开关窗口后键盘不来）**均未动**，留给后续批次。
