# 第 692 批：NCOpenGL CPU 固定点软渲染、cppcc `ncgl_call` 内建与 `SYS_NCGL`

- 日期：2026-12-31
- 分支：`feat/nc-opengl`
- 基线：`upstream/main=42e3e1e185098b96236b2eaf2e16b5a3dcddafb2`（本批在 Windows 最新 main 上应用并签名提交；vm 侧开发基线为本地 `upstream/main=b623cbd`，最终以 Windows 侧同步后的上游为准）

## 本轮范围

1. 新增 NCOpenGL 固定点 CPU OpenGL 1.x 子集：上下文管理、清屏/视口、矩阵栈与正交/透视投影、图元（点/线/线环/线带/三角形/条带/扇形/四边形）、颜色插值与纹理采样、深度测试、背面剔除、Alpha 混合、读回像素与错误状态。
2. 新增统一调用 ABI `ncgl_call(op, ctx, a, b, c, d)`：宿主机直连核心实现，Novus NUC 上由 cppcc 生成 `syscall 83`（`SYS_NCGL`），内核 trap 分发到 `ncgl_sys_call` 并按任务 `pid` 隔离上下文；矩阵与纹理指针参数先经 `user_copy()` 拷入内核缓冲。
3. cppcc 新增 `ncgl_call` 内建（6 参数，返回 `long`）；公共头 `include/ncgl/ncgl.h` 无浮点、cppcc 可直接包含；`include/ncgl/ncgl.hpp` 为宿主 C++ 提供 `ncgl::Context` 与 float 便捷封装。
4. 宿主回归与 C++ 回归：`scripts/ncgl-selftest.{c,sh}`（55 checks）与 `scripts/ncgl-cxx-selftest.{cpp,sh}`，注册进 `scripts/ci_host.py`；cppcc `tests/compile_api.rs` 增加 NUC 编译用例。

## 关键实现

- `include/ncgl/ncgl.h`：16.16 固定点类型与 OpenGL 兼容常量，`NCGL_OP_*` 稳定操作码，无浮点内联 API（`ncglCreateContext`/`ncglClear`/`ncglOrthox`/`ncglPerspectivex`/`ncglRotatex`/`ncglBegin`/`ncglVertex3x`/`ncglTexImage2D`/`ncglReadPixel` 等）。
- `drivers/gpu/drm/ncgl.c`：CPU 光栅器核心（同一源码以 `NCGL_HOST` 编译宿主测试、否则编进内核）；固定点矩阵乘法、整数 `sqrt`/sin 表、六平面裁剪、重心坐标光栅、透视校正颜色/纹理、Z 缓冲、背面剔除、Alpha 混合；纹理最大 64×64，支持 NEAREST/LINEAR、REPEAT/CLAMP_TO_EDGE。宿主模式下 `ncgl_call` 的参数/返回宽度使用 `intptr_t`（Linux LP64 上等价 `long`，Windows MinGW LLP64 下仍可无损承载指针），内核/目标 ABI 保持 `long`。
- 内核接入：`include/ncgl` 目录纳入公共头；`kernel/svc.h` 增加 `SYS_NCGL=83` 且 `SVC_OP_MAX=83`；`kernel/svc.c` 注册 `ncgl`（transport=1，无额外 capability，由 trap handler 按 pid 隔离）；`kernel/trap.c` `g_syscalls[]` 注册 `ncgl_sys_call`；`kernel/kmain.c` 在 `gfx3d_init()` 后调用 `ncgl_init()` 执行启动自检并打印 `[NCGL] ... selftest PASS`；`drivers/gpu/drm/ncgl_kernel.h` 提供内核声明；`Makefile` 加入 `drivers/gpu/drm/ncgl.c`。
- cppcc：`user/cppcc/src/sema.rs` 注册内建 `ncgl_call`；`user/cppcc/src/x86_64.rs` 在 NUC 调用序列中把 6 个参数装入 `rdi,rsi,rdx,r10,r8,r9` 并发出 `mov eax,83; syscall`（Win64 目标给出明确不支持诊断）；`user/cppcc/examples/ncgl_triangle.cc` 演示固定点三角形绘制与像素校验。
- 宿主机 C++ 头：`include/ncgl/ncgl.hpp` 提供 `ncgl::Context`（RAII 销毁、float 顶点/矩阵/颜色/纹理坐标封装）和 `fixed_from_float`/`float_from_fixed`。

## 测试与验证

- `scripts/ncgl-selftest.sh`：55 checks / 0 failures，覆盖上下文创建与销毁、参数校验与错误码、清屏/视口、三角形光栅与边界、颜色插值、深度测试（LESS 保持前像素、LEQUAL 覆盖）、背面剔除、Alpha 混合、2×2 NEAREST 纹理四象限采样、矩阵栈与 `LoadMatrixx`/`MultMatrixx`、90° Z 轴旋转、透视投影、线/线环/三角形带/扇形、读回越界与第二上下文隔离。
- `scripts/ncgl-cxx-selftest.sh`：PASS，C++17 编译 `ncgl.hpp` 并以 float API 绘制、深度、矩阵、纹理上传、错误检查；脚本显式传 `-DNCGL_HOST` 以匹配宿主 ABI。
- `user/cppcc`：`cargo test --lib` 59 passed；`cargo test --test compile_api` 5 passed（含 `ncgl_triangle.cc` NUC 编译产物校验）；`cargo run --bin cppcc -- -I include examples/ncgl_triangle.cc` 成功写出 12381 字节 NUC。
- `python3 scripts/check_svc_abi.py`：17/17 passed（`SVC_OP_MAX=83`、84 行注册表、transport 对齐、g_syscalls 完整）；Windows 侧解决文档冲突后复跑同为 17/17。
- `HOSTCC=... make precheck`：4/4 PASS（20 个改动文件，静态分析 0 finding）。
- `HOSTCC=... python3 scripts/ci_host.py`：183/183 PASS（含新增两项 NCOpenGL 用例）。
- Windows MinGW-w64 gcc/g++ 16.2 直接编译并运行宿主回归：`ncgl-selftest` 55 checks / 0 failures，`ncgl-cxx-selftest` PASS（`-DNCGL_HOST`，临时目录设为 ASCII 路径以规避 MSYS 中文 TEMP 路径问题）；`check_docs_links.py` 0 broken / 316 links。`check_version_consistency.py` 在 Windows 临时 worktree 因缺少本地 `v0.0.2` tag 报 15/16（既有环境问题）。
- 内核 C 语法检查：`gcc -fsyntax-only` 对 `drivers/gpu/drm/ncgl.c`、`kernel/svc.c`、`kernel/trap.c` 通过（当前 vm 无 MinGW/Windows 构建环境，未做完整内核 release 构建、EFI/ISO 镜像与 QEMU 实机截图；这些项目需在具备交叉编译器的环境补验）。

## 已知边界

- NCOpenGL 是 CPU 固定点子集（无浮点、整数角度精度到度），不是完整 OpenGL 2.1：不含着色器/GLSL、显示列表、mipmap、多重采样、帧缓冲对象、硬件加速或显示器扫描输出；上下文最大 2 个、纹理最大 64×64、默认帧缓冲上限 512×384。
- 内核启动自检仅在 GUI 启动路径调用 `ncgl_init()`；未在 QEMU 中实际验证 `SYS_NCGL` 端到端调用（cppcc NUC 产物加载执行需实机环境）。
- `user/cppcc` 既有 `tests/win64_pe.rs` 存在与本批无关的 `win32_api_table_and_shared_time_id_are_consistent` 失败（144 vs 143），本批未改动该表。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `Makefile` | 1062 | `e525a3e55ca7e90bce4db27bcfd384ee` |
| `apps/src/sys.rs` | 637 | `08ab86eb3df75bfdab44f4e067a32289` |
| `drivers/gpu/drm/ncgl.c` | 1314 | `39875e0d63d7b6a366e9fec6d644e608` |
| `drivers/gpu/drm/ncgl_kernel.h` | 15 | `c062973aa7424ea020dd957e0edb6d48` |
| `include/ncgl/ncgl.h` | 269 | `6e4dee5d0b0240d4d5c3d2a02abbf490` |
| `include/ncgl/ncgl.hpp` | 106 | `ad7d965c1be70c8e4ddd80b38cd71d67` |
| `kernel/kmain.c` | 1790 | `8bc1a99e5e46192e411825dfd78f3709` |
| `kernel/svc.c` | 332 | `d5dbed0cb6851147d112e0d9b544f889` |
| `kernel/svc.h` | 202 | `059582dcf1995f5de700740b688dc78e` |
| `kernel/trap.c` | 2433 | `ef836845eb9e3c50185e351f12bda97e` |
| `scripts/check_svc_abi.py` | 282 | `df7dda5b40b49d6261186cb84961c4fa` |
| `scripts/ci_host.py` | 585 | `bea564d71a2053906605334a5f9eabb6` |
| `scripts/ncgl-cxx-selftest.cpp` | 73 | `a0fcf48fb0900f3d07c2af6fc4d22f48` |
| `scripts/ncgl-cxx-selftest.sh` | 23 | `62c59053aa3d734269b928d910fd1fb1` |
| `scripts/ncgl-selftest.c` | 298 | `f6160af1a3af7e6394531e607a9a31dd` |
| `scripts/ncgl-selftest.sh` | 9 | `7ee123339ad350cdc450ebcbf208f3c5` |
| `user/cppcc/examples/ncgl_triangle.cc` | 47 | `b641c64b88b47428c592d53e6b80f8ca` |
| `user/cppcc/src/sema.rs` | 1420 | `3e0cb0f58e29b918700044b3128f0437` |
| `user/cppcc/src/x86_64.rs` | 1784 | `d92c679a7c03ee64645db0e1257a21ce` |
| `user/cppcc/tests/compile_api.rs` | 61 | `e6603379c747f425ba2693d31c680ffe` |
