# nus-python C 侧核心实现计划

## 目标
为 Novus OS 的 apps crate 实现一个完整的 MicroPython 级别 Python 解释器 C 侧核心，包含字节码 VM + 对象模型 + GC + arena allocator。

## 硬约束
- 编译命令：`x86_64-w64-mingw32-gcc -ffreestanding -fno-builtin -nostdlib -c XXX.c`
- 不能链接任何标准 C 库
- 可用头文件：`kernel.h`（提供 `memcpy/memset/memcmp`）
- 类型用标准 C99 `<stdint.h>` + `<stddef.h>`（kernel.h 间接包含 uefi.h，但我们只用 stdint）

## 创建目录
```bash
mkdir -p apps/src/py
```

## 文件创建顺序（按依赖关系）

### 1. `apps/src/py/py.h` — 共享头文件
所有类型定义、常量、对象结构体、帧结构体。包含：
- `#pragma pack(push, 1)` / `#pragma pack(pop)` 防对齐问题
- `#define PY_IMPORT` 宏标记导出
- 所有 `typedef` 和 `struct`

**关键结构（需 pack(1) 防止 Rust/C 跨语言对齐差异）：**
```
PyKind 枚举（14 种对象类型）
PyObject 头（4 字节：kind + mark + refcnt）
PyInt（head + 8 字节 value）
PyFloat（head + 8 字节 value）
PyStr（head + 2 + 2 + flexible data[]）
PyList（head + len + cap + items 指针）
PyDict（开放寻址哈希表）
PyCode（字节码对象）
PyFunction（code + globals + closure）
PyClass（name + attrs + base）
PyInstance（cls + attrs）
PyFrame（locals + globals + stack + ip + sp 等）
```

### 2. `apps/src/py/arena.c` — Arena Allocator
从 arena.h 改为直接在 py.h 定义接口。实现：
- `static uint8_t py_arena_buf[PY_ARENA_BYTES]` — 256KB 静态数组
- `static uint32_t py_arena_used` — 当前已用
- `py_arena_init()` — 清零 used
- `py_arena_alloc(size, align)` — bump 分配，对齐返回
- `py_arena_reset()` — memset 清零整个 arena + reset used

**注意**：`memcpy/memset` 从 kernel.h 来（freestanding 版本），用 NOVUS_MEMORY_ABI 兼容。

### 3. `apps/src/py/obj.h` — 对象模型接口声明
所有 `py_*_new` 函数 + list/dict/str 操作函数声明。

### 4. `apps/src/py/obj.c` — 对象模型实现
- `py_int_new` / `py_float_new` / `py_str_new` / `py_none` / `py_true` / `py_false`
- `py_list_new` + append/get/pop（简化 slice）
- `py_dict_new` + setitem/getitem（开放寻址，arena 内分配槽位）
- `py_tuple_new` + setitem/getitem
- `py_function_new` / `py_code_new` / `py_class_new` / `py_instance_new`
- `py_str_hash`（FNV-1a）
- `py_is_truthy` / `py_eq` / `py_compare`（对象比较）
- `py_inc_ref` / `py_dec_ref`（refcount，GC 辅助）

### 5. `apps/src/py/gc.c` — 标记-清扫 GC
- `py_gc_collect()`：
  1. 清所有对象 mark bit
  2. 从 roots（globals dict、当前 frame 栈、模块表）开始标记
  3. 遍历 arena 找未标记对象 → 回收到 per-kind free list（简化版可直接 reset arena，但那会丢 globals）
- 触发点：`obj.c` 中 alloc 后检查 `used > 80%`

### 6. `apps/src/py/vm.h` — VM 入口声明
导出 `py_vm_init` / `py_vm_clear` / `py_vm_exec` / `py_vm_eval` + opcode 枚举。

### 7. `apps/src/py/vm.c` — 字节码解释主循环
核心 switch(opcode) 分发：

**LOAD 类：** LOAD_CONST / LOAD_FAST / STORE_FAST / LOAD_GLOBAL / STORE_GLOBAL / LOAD_NAME / LOAD_ATTR / STORE_ATTR / LOAD_SUBSCR / STORE_SUBSCR

**BINARY：** ADD / SUB / MUL / DIV / MOD / FLOORDIV / POWER / AND / OR / XOR / LSHIFT / RSHIFT

**UNARY：** NEG / POS / INVERT / NOT

**COMPARE：** == != < <= > >= is is not in not in

**JUMP：** JUMP_ABSOLUTE / POP_JUMP_IF_FALSE / POP_JUMP_IF_TRUE

**CALL/RETURN：** CALL_FUNCTION / RETURN_VALUE

**BUILD：** BUILD_LIST / BUILD_TUPLE / BUILD_DICT / BUILD_SET / MAKE_FUNCTION

**OTHER：** POP_TOP / DUP_TOP / ROT_TWO / IMPORT_NAME / LOAD_BUILD_CLASS / BUILD_CLASS

**CALL_FUNCTION 约定：**
- 内建函数：BUILTIN_TABLE 查表 → 调用 C 函数指针
- 用户函数：创建新 frame（locals 从 args unpack），递归执行 code

**异常系统（简化）：** raise 设置 frame 异常指针 → 向上 pop 找 except handler

## 编译验证
逐个编译每个 .c 文件，记录结果：
```bash
cd /home/dev/novus-os/novus-os
x86_64-w64-mingw32-gcc -ffreestanding -fno-builtin -nostdlib \
  -Iapps/src/py -Ikernel -c apps/src/py/XXX.c -o /tmp/py_XXX.o 2>&1
```

## 风险点 / 待解决
1. **浮点数**：`-nostdlib` 没有 `double` 运算库。mingw-w64 自带 soft-float 支持，需验证
2. **异常系统**：先用简化版，后续扩展
3. **GC 与 globals 共存**：arena reset 太粗暴，需实现真正的标记-清扫
4. **Rust 链接**：最终需要确认 novuslib_rs.lib 的构建脚本会把 .o 合进去

## 预计产出
| 文件 | 预计行数 | 职责 |
|------|---------|------|
| py.h | ~200 | 类型/结构/常量定义 |
| arena.c | ~50 | bump allocator |
| obj.h | ~50 | 对象模型接口 |
| obj.c | ~500 | 对象创建/操作/哈希/比较 |
| gc.c | ~150 | 标记-清扫 |
| vm.h | ~40 | VM 入口 |
| vm.c | ~800 | 字节码解释主循环 |
| **合计** | **~1790** | |
