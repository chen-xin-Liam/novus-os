//! Rust-side digest helpers. The actual SHA-256 implementation lives in the C hot path.

use crate::ffi;

pub use crate::ffi::Sha256;

/// Lower-case hex encoding of a 32-byte digest.
pub fn hex(digest: &[u8; 32], out: &mut [u8; 64]) {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    for (i, &b) in digest.iter().enumerate() {
        out[i * 2] = HEX[(b >> 4) as usize];
        out[i * 2 + 1] = HEX[(b & 0x0f) as usize];
    }
}

/// Verify that a signature/update blob matches its expected digest.
pub fn matches(blob: &[u8], expected: &[u8; 32]) -> bool {
    let digest = ffi::sha256(blob);
    let mut diff = 0u8;
    for i in 0..32 {
        diff |= digest[i] ^ expected[i];
    }
    diff == 0
}

/// Deterministic object id from a path and rule id.
pub fn object_id(path: &[u8], rule_id: u32) -> u64 {
    let h = ffi::fnv1a32(path, 0x811c_9dc5);
    ((h as u64) << 32) | (rule_id as u64)
}
