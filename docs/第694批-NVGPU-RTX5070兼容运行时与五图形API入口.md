# 第 694 批：NVGPU RTX 5070 兼容运行时与五图形 API 入口

- 分支：`feat/nvgpu-rtx5070`（基于 `upstream/main` `82ce935ab2709c5e97bdc1ccd1e72f6ff93ea43a`）
- 目标：为 Novus OS 增加英伟达 RTX 5070（GB205，PCI `10de:2f04`）识别与可调用的 CUDA / OpenCL / Vulkan / DirectX / OpenGL 兼容入口。

## 实现内容

1. **设备查询**：`include/nvgpu/nvgpu.h`、`drivers/gpu/drm/nvgpu.c`
   - 识别 NVIDIA Blackwell SKU：RTX 5070（GB205 / 12288 MiB）、RTX 5070 Ti / 5080（GB203 / 16384 MiB）、RTX 5090（GB202 / 32768 MiB）。
   - 内核态通过 `gpu_vendor()/gpu_device()/gpu_mmio_phys()` 读取真实 PCI 身份；查询结果如实标明 `backend=software`、`GSP_REQUIRED`，不把软件后端伪装成硬件加速。
2. **共享执行引擎**
   - 1 MiB 设备内存池（4 KiB 页，32 个句柄，越界访问拒绝，支持重叠 copy 语义）。
   - NVK 字节码计算 VM：16 个 32 位寄存器、立即数/算术/移位/字节与字访存/线程索引/条件分支；每线程最多 4096 步、网格最多 65536 线程；非法 opcode、越界 PC、越界访存均失败关闭。
   - 软件光栅表面：4 个 256×256 ARGB 表面，支持清屏、裁剪矩形、双绕序重心三角形与像素读回。
3. **五套 API 兼容入口**
   - `nvgpu_cuda_launch`、`nvgpu_opencl_enqueue`、`nvgpu_vulkan_dispatch`、`nvgpu_dx_dispatch` 共用计算 VM。
   - `nvgpu_vulkan_draw_triangle`、`nvgpu_dx_draw_triangle`、`nvgpu_gl_draw_triangle` 共用软件光栅表面；OpenGL 另有既有 NCOpenGL 固定点渲染器（`SYS_NCGL=83`）。
   - 统一网关 `nvgpu_call(op, a, b, c, d)` 与 `SYS_NVGPU=84`（`kernel/svc.h/.c`、`kernel/trap.c`、`kernel/kmain.c`、`apps/src/sys.rs`），用户指针经 `user_copy` 双向拷贝。
4. **构建与预检同步**
   - `Makefile` 将 `drivers/gpu/drm/nvgpu.c` 编入内核；`SVC_OP_MAX` 83→84；`scripts/check_svc_abi.py` 同步 op_max=84，`check-svc` 17/17 PASS。
   - cppcc 新增 `nvgpu_call(op, a, b, c, d) -> long` 内建（`user/cppcc/src/sema.rs`、`x86_64.rs`）：NUC 目标按 `rdi,rsi,rdx,r10,r8` 发 `mov eax,84; syscall`，Win64 目标给出明确不支持诊断。
   - 公共头 `include/nvgpu/nvgpu.h` 用 `__cppcc__` 分支提供纯整数类型、具名结构体与枚举常量，cppcc 可无 libc 直接包含；新增 `user/cppcc/examples/nvgpu_probe.cc` 演示查询设备与 API 支持位。

## 验证

- `scripts/nvgpu-selftest.sh`（`-DNVGPU_HOST`）：**193 checks, 0 failures, 193 PASS**
  - 设备查询：RTX 5070 / 5070 Ti / 5080 / 5090、Intel 机型返回 `NO_DEVICE`、API 查询与拒绝路径。
  - 内存池：分配/读写/填充/拷贝/越界/释放/容量上限。
  - 计算 VM：向量加在 CUDA/OpenCL/Vulkan/DX 四个入口均得正确结果；越界 STW 返回 `RANGE`；非法 opcode/grid/kernel_words/nargs 失败。
  - 图形：清屏、矩形裁剪、三角形内外像素、三套 API 光栅入口、网关表面操作与错误句柄。
- `make all -j4`：EXIT=0，`out/NOVUS.EFI` 链接成功，`nvgpu.c` 零警告。
- `python3 scripts/check_svc_abi.py`：17/17 PASS。
- cppcc：`make cppcc` 成功；`cargo test --manifest-path user/cppcc/Cargo.toml --test compile_api` 6 passed（含 `nvgpu_probe.cc` NUC 编译）；`build/tools/cppcc -I include user/cppcc/examples/nvgpu_probe.cc -o nvgpu_probe.nuc` 写出 8352 字节 NUC。
- 既有 `tests/win64_pe.rs` 的 `win32_api_table_and_shared_time_id_are_consistent` 失败与本批无关（既有 Win32 导入表数量差异）。

## 如实边界（未完成项）

- **没有实现 RTX 5070 硬件加速**：Turing→Blackwell 需要签名 GSP 固件、显存/通道/pushbuffer 协商，仓库没有也不应伪造该固件；`gpu2d.c` 与 NVGPU 均保留软件/固件帧缓冲兜底。
- **不是完整的 Khronos/微软合规实现**：没有 SPIR-V/GLSL 编译器、Vulkan 对象/描述符/WSI、CUDA PTX/CUBIN、OpenCL C 前端、Direct3D COM/WDDM；当前提供的是可运行、可单测的同名兼容子集与统一引擎。
- 未在真实 RTX 5070 机器上启动取证；QEMU 没有 NVIDIA 设备，只验证了非 NVIDIA 降级路径可编译和宿主机全套用例。
