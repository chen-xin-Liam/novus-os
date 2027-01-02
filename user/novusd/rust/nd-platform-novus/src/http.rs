//! SYS_HTTPS client wrapper used by online scanning.

use super::syscalls::sys;

const SYS_HTTPS: u64 = 26;
const HTTP_METHOD_GET: u8 = 0;
const HTTP_FLAG_PLAIN: u8 = 0x01;
const HTTP_FLAG_H3: u8 = 0x02;

/// Mirrors `user_https_req_t` in security/novu/novu_format.h (packed, 532B).
#[repr(C, packed)]
struct HttpsReq {
    host: [u8; 128],
    path: [u8; 192],
    port: u16,
    method: u8,
    reserved: u8,
    range_start: u64,
    range_len: u32,
    response_cap: u32,
    cookie: [u8; 192],
}

const _: [(); 532] = [(); core::mem::size_of::<HttpsReq>()];

/// Fetch a URL into `out`. The kernel returns HTTP headers + body; callers
/// parse or strip the header block in `nd_core::online::parse_response`.
pub fn get(url: &[u8], out: &mut [u8]) -> Result<usize, i32> {
    if out.is_empty() {
        return Err(-1);
    }
    let mut host = [0u8; 128];
    let mut path = [0u8; 192];
    let (port, tls) = nd_core::online::parse_url(url, &mut host, &mut path)?;
    let req = HttpsReq {
        host,
        path,
        port,
        method: HTTP_METHOD_GET,
        reserved: if tls { HTTP_FLAG_H3 } else { HTTP_FLAG_PLAIN },
        range_start: 0,
        range_len: 0,
        response_cap: out.len().min(u32::MAX as usize) as u32,
        cookie: [0u8; 192],
    };
    let rc = sys::call(
        SYS_HTTPS,
        core::ptr::addr_of!(req) as u64,
        out.as_mut_ptr() as u64,
        out.len() as u64,
        0,
    );
    if rc <= 0 {
        Err(-1)
    } else {
        Ok(rc as usize)
    }
}
