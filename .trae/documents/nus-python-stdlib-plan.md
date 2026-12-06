# nus-python P0 标准库实现计划

## 背景
- Novus OS freestanding C 环境（`-ffreestanding -fno-builtin -nostdlib`）
- py.h 还不存在（Block B 并行开发），本实现对 py.h 做最小假设
- 项目根：`//wsl.localhost/Debian/home/dev/novus-os/novus-os`
- 输出目录：`apps/src/py/stdlib/`（需新建）

## 依赖 py.h 的最小假设
每个 `.c` 文件开头前置声明所需类型/结构体，**不等 py.h**。但按约定 Block B 会提供 `apps/src/py/py.h`，所以实现里用 `#include "py.h"` 并附带 fallback 前置声明。

```c
/* py.h 会提供的最小集合（此处先前置声明） */
typedef enum { PY_NONE, PY_INT, PY_FLOAT, PY_STR, PY_BOOL, PY_LIST, PY_DICT } PyKind;
typedef struct PyObject { PyKind kind; } PyObject;
typedef struct PyFuncEntry { const char *name; void *func; } PyFuncEntry;
/* Arena 内存分配由 VM 层提供，此处用 extern 声明 */
extern void *py_arena_alloc(size_t n);
extern char *py_str_new(const char *data, size_t len);
```

---

## 文件清单与实现策略

### 1. `apps/src/py/py.h`（先写，作为 Block B 接口合约）
- 15-20 行，仅定义 PyKind、PyObject 前置、PyFuncEntry、arena allocator 签名
- 所有模块共用

### 2. `apps/src/py/stdlib/math_impl.h` — 头文件
- 导出 py_math_* 函数声明、常量、PyFuncEntry 表 extern

### 3. `apps/src/py/stdlib/math_impl.c` — 核心数学库（~350-400 行）

**freestanding C 下的数学实现策略**：
- `fabs`: `x < 0 ? -x : x`
- `floor/ceil/trunc`: 通过 double 的 bit-level 整数部分提取，处理负数
  - floor: `floor(x) = trunc(x) - (x < 0 && x != trunc(x))`
  - ceil: `ceil(x) = trunc(x) + (x > 0 && x != trunc(x))`
- `sqrt`: **牛顿迭代**，收敛判断 `|x - guess*guess| < eps*|x|`，初始猜测用 bit trick
- `exp`: 范围归约 `exp(x) = 2^k * exp(r)`，其中 r ∈ [-0.5, 0.5]，然后 **Taylor 级数** `exp(r) = Σ r^n/n!` 到 20 阶
- `log`: `log(x) = k*log(2) + log(m)`，m ∈ [1,2)，用 **Newton** 解方程 `exp(y) - m = 0`，或直接 Taylor
- `sin/cos`: **范围归约**到 [-π/4, π/4]，再用 **Taylor 级数**（到 15 阶）+ 恒等式转换
- `tan`: `sin/cos`（注意 cos 接近 0 时返回 inf）
- `pow`: `pow(x,y) = exp(y * log(x))`（x>0），特殊值单独处理
- `log2`: `log(x) / log(2)`
- `log10`: `log(x) / log(10)`
- `isinf`: 通过 double 位模式（指数全 1 且尾数 0）
- `isnan`: 通过 double 位模式（指数全 1 且尾数非 0）
- `degrees/radians`: `x * 180.0 / PI` 反向

**精度**：double 级别（~15 位有效数字），误差 < 1e-12

**PyFuncEntry 导出表**：
```c
struct PyFuncEntry py_math_table[] = {
    {"fabs",    py_math_fabs},
    {"floor",   py_math_floor},
    {"ceil",    py_math_ceil},
    {"trunc",   py_math_trunc},
    {"sin",     py_math_sin},
    {"cos",     py_math_cos},
    {"tan",     py_math_tan},
    {"sqrt",    py_math_sqrt},
    {"pow",     py_math_pow},
    {"exp",     py_math_exp},
    {"log",     py_math_log},
    {"log2",    py_math_log2},
    {"log10",   py_math_log10},
    {"degrees", py_math_degrees},
    {"radians", py_math_radians},
    {"isinf",   py_math_isinf},
    {"isnan",   py_math_isnan},
};
int py_math_table_len = 17;
double py_math_pi = 3.14159265358979323846;
double py_math_e  = 2.71828182845904523536;
```

所有 `py_math_*` 函数签名统一：`double py_math_xxx(double x)` 或带两个参数。PyFuncEntry.func 是 `void*`，VM 侧负责用正确 ABI cast。

### 4. `apps/src/py/stdlib/json_impl.h` — 头文件
- 导出 py_json_loads / py_json_dumps 签名
- PyObject 依赖 py.h

### 5. `apps/src/py/stdlib/json_impl.c` — JSON 解析/序列化（~300-350 行）

**json_loads**（递归下降解析器）：
- 输入：`const uint8_t *buf, size_t len`
- 输出：`PyObject*`（通过 arena 分配）
- Tokenizer + Parser 合一（scanner 模式，维护 pos 索引）
- 支持：`{}` → PyDict, `[]` → PyList, `"..."` → PyStr, 数字 → PyInt/PyFloat, `true/false/null` → PyBool/PyNone
- 简化：不做转义解析，不做 Unicode 处理，深度限制 MAX_DEPTH=100

**json_dumps**（递归序列化）：
- 输入：`PyObject*`
- 输出：`char*`（arena 分配的 null-terminated byte slice）
- 支持反方向类型映射
- 简化：字符串不做转义，紧凑输出无缩进

### 6. `apps/src/py/stdlib/time_impl.c` — time 模块（~60 行）
- 骨架实现，不直接 call syscall
- 声明 VM 层会桥接的 extern：
  ```c
  extern double py_sys_time(void);     // VM 实现：syscall 69 → LocalTime → seconds
  extern void py_sys_sleep(double s);  // VM 实现：sleep_ticks
  ```
- `time.time()` → 调用 py_sys_time()
- `time.sleep(secs)` → 调用 py_sys_sleep()
- `time.strftime(fmt, struct_time)` → 简化实现，只支持几个基本格式符
- PyFuncEntry 导出表

### 7. `apps/src/py/stdlib/sys_impl.c` — sys 模块（~80 行）
- 静态常量字符串定义：
  - `sys_version = "nus-python 3.11 (MicroPython subset)"`
  - `sys_platform = "novus-os"`
  - `sys_path = "/Novus/lib/python3/"`
- `sys.argv`: VM 层 extern `py_sys_argv()` 返回
- `sys.modules`: VM 层维护的 PyDict，此处声明 extern
- `sys.stdout/sys.stderr`: VM 层提供的对象引用
- `sys.exit(code)`: 声明 extern `py_sys_exit(int)` 由 VM 实现（raise SystemExit 或直接 syscall exit）

### 8. `apps/src/py/stdlib/io_impl.c` — StringIO/BytesIO（~100 行）
- 两个结构体：`PyStringIO`（内部 char buffer + size + pos + closed flag）、`PyBytesIO`（内部 uint8_t buffer）
- 方法函数：
  - `sio_new(buf)`, `sio_read(n)`, `sio_write(data)`, `sio_seek(pos)`, `sio_getvalue()`, `sio_close()`, `sio_tell()`
  - `bio_new(buf)`, 同理
- 导出 PyMethodTable 风格的函数指针数组，VM 按方法名查找调用

### 9. `apps/src/py/stdlib/builtins.rs` — Rust 内建函数注册表（~40 行）
- 按用户要求列出所有内建函数名
- `pub const BUILTIN_NAMES: &[&[u8]] = &[...]`
- 可选：增加 `BUILTIN_COUNT` 常量
- 纯名字表，实际函数桥接由 VM 层另写

---

## 编译验证
所有 .c 文件用 freestanding 方式单独编译：
```bash
mkdir -p apps/src/py/stdlib
cd apps/src/py/stdlib
for f in *.c; do
  x86_64-w64-mingw32-gcc -ffreestanding -fno-builtin -nostdlib -c "$f" -I.. -o /tmp/$(basename $f .c).o 2>&1
done
```
如果 py.h 未就绪，math_impl.c 和 json_impl.c 会因为缺少类型定义失败。处理方案：让每个 .c 文件自带最小前置声明（见上文），使 **不依赖 py.h 也能编过**。

## 预期行数
| 文件 | 预估 |
|------|------|
| py.h | ~20 |
| math_impl.h | ~15 |
| math_impl.c | ~380 |
| json_impl.h | ~10 |
| json_impl.c | ~320 |
| time_impl.c | ~60 |
| sys_impl.c | ~80 |
| io_impl.c | ~100 |
| builtins.rs | ~40 |
| **合计** | **~1025** |

## 风险点
1. **py.h 版本漂移**：Block B 正在写 py.h，我这边的前置声明可能不一致。缓解：每个 .c 用自己的前置声明 + `#ifndef _PY_H_` 守卫。
2. **Taylor 级数精度**：sin/cos/exp/log 的级数展开必须保证 double 精度。需要做范围归约把参数压到小区域。
3. **pow(x,y) 边界情况**：pow(0,0)、pow(负数, 小数)、pow(1, anything)、pow(anything, 0) 需要显式处理。
4. **freestanding C 的 printf**：编译时我们用 -c 只生成 .o，不链接，所以不用关心 _start。
