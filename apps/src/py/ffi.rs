//! nus-python — Rust ↔ C FFI boundary.
//!
//! Declares every C-side entry point that the Rust lexer/parser/compiler
//! and the nuspython binary need. The C symbols live in the 9 .c files under
//! apps/src/py/ and are linked flat into novuslib_rs.lib via build.rs.
//!
//! The opaque `PyObject` struct below is purely a type marker — the Rust
//! side never dereferences it; only the C VM knows the layout (see py.h).

#![allow(dead_code)]

use core::ffi::c_void;

/// Opaque handle to a Python object (mirrors C-side `PyObject *`).
#[repr(C)]
pub struct PyObject { _private: [u8; 0] }

// ---------------------------------------------------------------------------
// Arena
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_arena_init();
    pub fn py_arena_reset();
    pub fn py_arena_used() -> u32;
    pub fn py_arena_cap() -> u32;
    pub fn py_arena_alloc(size: u32, align: u32) -> *mut u8;
}

// ---------------------------------------------------------------------------
// VM lifecycle
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_vm_init();
    pub fn py_vm_clear();
    pub fn py_vm_exec(bc: *const u8, bc_len: u32, globals: *mut c_void) -> i32;
    pub fn py_vm_exec_blob(blob: *const u8, blob_len: u32, globals: *mut c_void) -> i32;
    pub fn py_vm_eval(bc: *const u8, bc_len: u32) -> i32;
    pub fn py_vm_get_last_exception() -> *mut c_void;
}

// ---------------------------------------------------------------------------
// Singletons
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_none() -> *mut PyObject;
    pub fn py_true() -> *mut PyObject;
    pub fn py_false() -> *mut PyObject;
}

// ---------------------------------------------------------------------------
// Object constructors
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_int_new(n: i64) -> *mut PyObject;
    pub fn py_float_new(d: f64) -> *mut PyObject;
    pub fn py_str_new(buf: *const u8, len: u16) -> *mut PyObject;
    pub fn py_bool_new(b: i32) -> *mut PyObject;
    pub fn py_list_new() -> *mut PyObject;
    pub fn py_dict_new() -> *mut PyObject;
    pub fn py_tuple_new(items: *mut *mut PyObject, len: u16) -> *mut PyObject;
    pub fn py_set_new() -> *mut PyObject;
    pub fn py_code_new(
        bc: *const u8, bc_len: u32,
        consts: *mut *mut PyObject, nconsts: u16,
        names: *mut *mut PyObject, nnames: u16,
        varnames: *mut *mut PyObject, nvarnames: u16,
    ) -> *mut PyObject;
    pub fn py_function_new(code: *mut c_void, globals: *mut PyObject) -> *mut PyObject;
    pub fn py_class_new(name: *mut PyObject, base: *mut c_void) -> *mut PyObject;
    pub fn py_instance_new(cls: *mut c_void) -> *mut PyObject;
    pub fn py_module_new(name: *mut c_void) -> *mut PyObject;
    pub fn py_exception_new(cls: *mut c_void, args: *mut PyObject) -> *mut PyObject;
    pub fn py_builtin_new(name: *mut c_void, fn_ptr: *const u8) -> *mut PyObject;
}

// ---------------------------------------------------------------------------
// Dict / list helpers (compiler populates builtins / namespace dicts)
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_dict_get(dict: *mut PyObject, key: *mut PyObject) -> *mut PyObject;
    pub fn py_dict_set(dict: *mut PyObject, key: *mut PyObject,
                       val: *mut PyObject) -> i32;
    pub fn py_list_append(list: *mut PyObject, item: *mut PyObject) -> i32;
}

// ---------------------------------------------------------------------------
// GC / refcount
// ---------------------------------------------------------------------------

extern "C" {
    pub fn py_gc_collect();
    pub fn py_gc_mark_root(root: *mut PyObject);
    pub fn py_inc_ref(o: *mut PyObject);
    pub fn py_dec_ref(o: *mut PyObject);
    pub fn py_kind(o: *mut PyObject) -> u8;
}
