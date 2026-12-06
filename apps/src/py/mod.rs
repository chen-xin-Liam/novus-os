//! nus-python — MicroPython-level Python 3.x interpreter for Novus OS.
//!
//! `no_std`, x86_64-unknown-none. The Rust side parses Python source into an
//! AST, lowers to a simplified bytecode, and hands execution to the C-side
//! VM implemented in `arena.c`, `obj.c`, `vm.c`, `gc.c` in this same folder.
//!
//! Opcode values live in [`bc`] and MUST stay in lockstep with the `PyOpcode`
//! enum in `apps/src/py/py.h` (C-side).

#![no_std]

pub mod bc;
pub mod ast;
pub mod lexer;
pub mod parser;
pub mod compiler;
pub mod ffi;
pub mod arena;
pub mod stdlib;

/// The single built-in string for "out of memory" — no String allocator.
pub const OOM: &[u8] = b"nus-python: out of arena memory\n";
pub const SYNTAX_ERR: &[u8] = b"nus-python: syntax error\n";
