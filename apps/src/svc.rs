//! The single service entry (kernel/svc.h).
//!
//! An application used to reach the kernel through a numbered syscall
//! table. The numbers are still the same, but they are now *service
//! operations*: the request travels over the IPC transport to the "svc"
//! port, and the kernel answers in the caller's own memory. Nothing comes
//! back through the inbox, so the window events queued there are never in
//! the way.

use core::sync::atomic::{AtomicU64, Ordering};

use crate::ipc;

pub const REQ: u16 = 0x0601;

const PORT_NAME: &[u8] = b"svc\0";

/// One request. `out` points at the i64 in the caller's memory that the
/// kernel writes the result into.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Req {
    pub op: u32,
    pub flags: u32,
    pub a: u64,
    pub b: u64,
    pub c: u64,
    pub d: u64,
    pub out: u64,
}

static PORT: AtomicU64 = AtomicU64::new(0);

fn port() -> u64 {
    let p = PORT.load(Ordering::Relaxed);

    if p != 0 {
        return p;
    }
    let Some(id) = ipc::lookup(PORT_NAME) else {
        return 0;
    };
    PORT.store(id, Ordering::Relaxed);
    id
}

/// Run one service operation. The result is what the kernel wrote into
/// this frame's memory; a refused operation reports -1.
pub fn call(op: u64, a: u64, b: u64, c: u64, d: u64) -> i64 {
    let mut result: i64 = -1;
    let p = port();

    if p == 0 {
        return -1;
    }
    let req = Req {
        op: op as u32,
        flags: 0,
        a,
        b,
        c,
        d,
        out: (&mut result as *mut i64) as u64,
    };
    if ipc::send(p, REQ, ipc::F_SYNC, ipc::bytes_of(&req)) != 0 {
        return -1;
    }
    /* The kernel wrote this through a user pointer during the send. Read it
     * as volatile so the compiler cannot cache the pre-call value. */
    unsafe { core::ptr::read_volatile(&result as *const i64) }
}
