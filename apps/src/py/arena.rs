//! nus-python - Rust-side bump arena allocator.
//!
//! Mirrors the C-side arena: 256 KiB fixed buffer, bump allocation with
//! reset. All AST nodes, code objects and string slices live here.
//! No `Vec`, no `String`, no `Box` — only raw pointers into the arena.

#![allow(dead_code)]

/// Total bytes the Rust arena gets. C-side has its own 256 KiB; this one
/// is a separate pool used purely for the compiler/parser/AST — the
/// runtime values go through the C arena.
pub const ARENA_BYTES: usize = 256 * 1024;

pub struct Arena {
    pub base: *mut u8,
    pub len: usize,
    pub used: usize,
    buf: [u8; ARENA_BYTES],
}

impl Arena {
    pub fn new() -> Arena {
        Arena {
            base: core::ptr::null_mut(),
            len: ARENA_BYTES,
            used: 0,
            buf: [0u8; ARENA_BYTES],
        }
    }

    pub fn base_ptr(&mut self) -> *mut u8 {
        if self.base.is_null() {
            self.base = self.buf.as_mut_ptr();
        }
        self.base
    }

    /// Allocate `size` bytes with given alignment. Returns null on OOM.
    pub fn alloc(&mut self, size: usize, align: usize) -> *mut u8 {
        self.base_ptr();
        let mask = align - 1;
        let aligned = (self.used + mask) & !mask;
        if aligned + size > self.len {
            return core::ptr::null_mut();
        }
        let p = unsafe { self.base.add(aligned) };
        self.used = aligned + size;
        // Zero-fill so GC scanning and sentinel reads are safe.
        unsafe {
            core::ptr::write_bytes(p, 0u8, size);
        }
        p
    }

    /// Allocate `size` bytes, no alignment guarantee beyond natural u8.
    pub fn alloc_raw(&mut self, size: usize) -> *mut u8 {
        self.alloc(size, 8)
    }

    /// Allocate a copy of `bytes` inside the arena, return a byte-slice ptr.
    pub fn alloc_bytes(&mut self, bytes: &[u8]) -> *mut u8 {
        let p = self.alloc(bytes.len(), 1);
        if p.is_null() {
            return p;
        }
        unsafe {
            core::ptr::copy_nonoverlapping(bytes.as_ptr(), p, bytes.len());
        }
        p
    }

    /// Allocate a T-sized, T-aligned slot. Returns null on OOM.
    pub fn alloc_t<T>(&mut self) -> *mut T {
        let size = core::mem::size_of::<T>();
        let align = core::mem::align_of::<T>();
        let p = self.alloc(size, align);
        p as *mut T
    }

    /// Reset the arena. All previously allocated pointers become invalid.
    pub fn reset(&mut self) {
        self.used = 0;
    }

    pub fn used(&self) -> usize {
        self.used
    }

    pub fn capacity(&self) -> usize {
        self.len
    }
}

impl Default for Arena {
    fn default() -> Self {
        Self::new()
    }
}
