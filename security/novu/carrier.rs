//! On-disk layout shared by novupkg and nsh. See novu_format.h.
//! Old writers placed 16 extra bytes between the header and manifest.
//! Always use the stored offsets and include any padding in the signed body.
pub const HEADER_SIZE: usize = 0x80;

/// Match the manifest and payload bounds used by the kernel's novu verifier.
pub fn sections_fit(bytes: &[u8], signed_end: usize) -> bool {
    if signed_end < HEADER_SIZE || signed_end > bytes.len() {
        return false;
    }
    let word = |i: usize| {
        u32::from_le_bytes([bytes[i], bytes[i + 1], bytes[i + 2], bytes[i + 3]]) as usize
    };
    for field in [0x28, 0x38] {
        let start = word(field);
        let len = word(field + 4);
        if start < HEADER_SIZE || start > signed_end || len > signed_end - start {
            return false;
        }
    }
    true
}
