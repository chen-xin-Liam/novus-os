// Host self-test for the in-OS C compiler engine (`apps/src/shell/cc_engine.rs`).
// Build & run: sh scripts/cc-selftest.sh
#[path = "../apps/src/shell/cc_engine.rs"]
mod cc_engine;
use cc_engine::{compile, DiagSink, FileIo};

struct Io;
impl FileIo for Io {
    fn read_file(&mut self, _p: &str, _o: &mut [u8]) -> Option<usize> { None }
}
struct IncIo;
impl FileIo for IncIo {
    fn read_file(&mut self, p: &str, out: &mut [u8]) -> Option<usize> {
        if p.ends_with("defs.h") {
            let s = b"#define FROM_HEADER 77\n";
            out[..s.len()].copy_from_slice(s);
            Some(s.len())
        } else { None }
    }
}
struct D { n: usize }
impl DiagSink for D {
    fn diag(&mut self, m: &[u8]) { self.n += m.len(); }
}

fn main() {
    let program = br#"
#define N 5
struct Point { int x; int y; };
int g = 7;
char msg[] = "global";
long add(long a, long b) { return a + b; }
long fact(long n) { if (n <= 1) return 1; return n * fact(n - 1); }
int main() {
    int a[5];
    int i;
    long sum = 0;
    for (i = 0; i < N; i = i + 1) { a[i] = i * i; sum += a[i]; }
    struct Point p;
    struct Point *q = &p;
    p.x = 3; p.y = 4; q->x += 10;
    char buf[16];
    strcpy(buf, "abc");
    printf("sum=%d px=%d py=%d fact=%d g=%d\n", sum, p.x, p.y, fact(6), g);
    printf("add=%d msg=%s buf=%s\n", add(2,3), msg, buf);
    int j = 0;
    while (j < 4) { j++; if (j == 2) { continue; } putchar('0' + j); }
    puts("");
    int init[3] = {10, 20, 30};
    printf("init=%d,%d,%d\n", init[0], init[1], init[2]);
    return (sum == 30 && p.x == 13 && fact(6) == 720 && init[2] == 30) ? 0 : 1;
}
"#;
    let mut out = [0u8; cc_engine::OUT_MAX];
    let mut d = D { n: 0 };
    let n = match compile(b"/tmp/a.c", program, &mut Io, 2, &mut out, &mut d) {
        Some(n) => n,
        None => { eprintln!("FAIL: valid program rejected ({} diag bytes)", d.n); std::process::exit(1); }
    };
    assert!(n > 48 && &out[0..4] == b"NUC!", "bad NUC header");
    let entry = u32::from_le_bytes([out[8], out[9], out[10], out[11]]);
    let segc = u16::from_le_bytes([out[12], out[13]]);
    let text_va = u64::from_le_bytes(out[48 + 8..48 + 16].try_into().unwrap());
    let text_sz = u64::from_le_bytes(out[48 + 16..48 + 24].try_into().unwrap());
    assert!(segc >= 3, "expected text/rodata/data segments");
    assert!(text_sz >= 16 && (entry as u64) < text_sz, "entry outside text");
    assert!(text_va != 0);

    let mut d2 = D { n: 0 };
    let mut out2 = [0u8; cc_engine::OUT_MAX];
    let ok = compile(b"/tmp/bad.c", b"int main( { return ; }", &mut Io, 2, &mut out2, &mut d2);
    assert!(ok.is_none() && d2.n > 0, "syntax error must report diagnostics");

    let mut d3 = D { n: 0 };
    let mut out3 = [0u8; cc_engine::OUT_MAX];
    let inc = br#"#include "defs.h"
int main() { return FROM_HEADER; }
"#;
    let n3 = compile(b"/tmp/inc.c", inc, &mut IncIo, 2, &mut out3, &mut d3)
        .expect("local #include should resolve through FileIo");
    assert!(n3 > 48 && &out3[0..4] == b"NUC!");
    println!("cc-selftest PASS ({} bytes, entry {:#x}, text {:#x}+{})", n, entry, text_va, text_sz);
}
