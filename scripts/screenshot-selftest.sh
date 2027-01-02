#!/usr/bin/env bash
# Host-side regression test for the screenshot tool's pure logic
# (apps/src/screenshot_core.rs): PNG encoder, rectangle math, long-capture
# stitching and filename formatting. Also decodes the emitted PNGs with
# Python's zlib to prove they are ordinary PNG files.
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "screenshot-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-screenshot"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/screenshot-selftest.rs \
    -o "$OUT_DIR/screenshot-selftest"
"$OUT_DIR/screenshot-selftest" "$OUT_DIR/png"

python3 - "$OUT_DIR/png" <<'PY'
import struct, sys, zlib

base = sys.argv[1]

def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', 'bad signature'
    p = 8
    idat = b''
    chunks = []
    while p + 12 <= len(data):
        ln = struct.unpack('>I', data[p:p+4])[0]
        ty = data[p+4:p+8]
        body = data[p+8:p+8+ln]
        crc = struct.unpack('>I', data[p+8+ln:p+12+ln])[0]
        assert crc == zlib.crc32(ty + body) & 0xffffffff, ('crc', ty)
        chunks.append(ty)
        if ty == b'IHDR':
            w, h, depth, ctype, comp, filt, inter = struct.unpack('>IIBBBBB', body)
            assert (depth, ctype, comp, filt, inter) == (8, 2, 0, 0, 0)
        elif ty == b'IDAT':
            idat += body
        p += 12 + ln
    assert p == len(data)
    assert chunks == [b'IHDR', b'IDAT', b'IEND'], chunks
    raw = zlib.decompress(idat)
    return w, h, raw

for name, w, h in [('small', 3, 2), ('sub', 5, 4), ('big', 11000, 2)]:
    ww, hh, raw = read_png(f'{base}.{name}.png')
    assert (ww, hh) == (w, h), (name, ww, hh)
    assert len(raw) == h * (1 + w * 3), (name, len(raw))
    for r in range(h):
        assert raw[r * (1 + w * 3)] == 0
print('screenshot-selftest: python zlib decode ok (3 PNGs)')

# Exact pixel check for the small 3x2 image.
_, _, raw = read_png(f'{base}.small.png')
exp = bytes([0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99,
             0, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01, 0x02, 0x03])
assert raw == exp, (raw.hex(), exp.hex())

# Exact pixel check for the multi-block image.
_, _, raw = read_png(f'{base}.big.png')
want = open(f'{base}.big.raw', 'rb').read()
assert raw == want, ('big pixels differ', len(raw), len(want))
print('screenshot-selftest: pixel data matches (small + 2-block 11000x2)')
PY
