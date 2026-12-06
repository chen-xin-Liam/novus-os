# 计划：在 apps/src/sys.rs 追加 fs syscall 模块

## 现状
- sys.rs 末尾（第 472 行）是 `gfx3d_query` 函数，之后无其他内容
- 所有 syscall 通过 `call(nr, a, b, c, d)` 或 `transport_call` 调度，fs syscall 编号都 ≥ 8，走 service 路径（`is_transport` 不包含它们）

## 变更
在文件末尾追加以下内容（一个 `pub mod fs` 模块）：

```rust

/* ---- File-system syscalls (kernel/svc.h, service operations 8-21) ----- */

pub mod fs {
    use crate::sys::call;

    pub const O_RDONLY: u32 = 0;
    pub const O_WRONLY: u32 = 1;
    pub const O_RDWR:   u32 = 2;
    pub const O_CREAT:  u32 = 0x40;
    pub const O_TRUNC:  u32 = 0x200;
    pub const O_APPEND: u32 = 0x400;

    pub const EOF: i32 = -1;

    #[no_mangle] pub fn open(path: *const u8, path_len: u32, flags: u32, mode: u32) -> i32 { call(8, path as u64, path_len as u64, flags as u64, mode as u64) as i32 }
    #[no_mangle] pub fn read(fd: i32, buf: *mut u8, buf_len: u32) -> i32 { call(9, fd as u64, buf as u64, buf_len as u64, 0) as i32 }
    #[no_mangle] pub fn write(fd: i32, buf: *const u8, buf_len: u32) -> i32 { call(10, fd as u64, buf as u64, buf_len as u64, 0) as i32 }
    #[no_mangle] pub fn close(fd: i32) -> i32 { call(11, fd as u64, 0, 0, 0) as i32 }
    #[no_mangle] pub fn stat(path: *const u8, path_len: u32, out: *mut u8, out_len: u32) -> i32 { call(12, path as u64, path_len as u64, out as u64, out_len as u64) as i32 }
    #[no_mangle] pub fn opendir(path: *const u8, path_len: u32) -> i32 { call(13, path as u64, path_len as u64, 0, 0) as i32 }
    #[no_mangle] pub fn readdir(dir_fd: i32, buf: *mut u8, buf_len: u32) -> i32 { call(14, dir_fd as u64, buf as u64, buf_len as u64, 0) as i32 }
    #[no_mangle] pub fn mkdir(path: *const u8, path_len: u32, mode: u32) -> i32 { call(15, path as u64, path_len as u64, mode as u64, 0) as i32 }
    #[no_mangle] pub fn unlink(path: *const u8, path_len: u32) -> i32 { call(20, path as u64, path_len as u64, 0, 0) as i32 }
    #[no_mangle] pub fn rename(old_path: *const u8, old_len: u32, new_path: *const u8, new_len: u32) -> i32 { call(21, old_path as u64, old_len as u64, new_path as u64, new_len as u64) as i32 }
}
```

## 注意点
1. `crate::svc::call` 应该是 `crate::sys::call`（因为这些 syscall 编号不在 `is_transport` 里，由 `sys::call` 正确分发到 service 路径）
2. 任务描述写的是 `use crate::svc;` + `svc::call(...)`，但查看文件结构：`call` 函数定义在当前 `sys` 模块内（第 40 行），模块内直接用 `call(...)` 即可，模块外要用 `crate::sys::call(...)`
3. 保持 `#[no_mangle]` 以便 C/汇编互操作
4. 追加位置：第 472 行 `gfx3d_query` 闭合花括号之后

## 执行的 Edit
- `old_string` = `gfx3d_query` 函数末尾的 `}`（第 472 行）
- `new_string` = 原内容 + 新模块代码
