"""Build the deflate fixture for the "fixed / dynamic / fixed" block order.

A Verified bug in apps/src/inflate.rs: the fixed Huffman tables are built once
and never rebuilt, so a stream whose block order is fixed -> dynamic -> fixed
decodes its third block with the *dynamic* trees left over from the second.
The result is not an error but silently wrong output (the fixture below comes
out as "ABB" instead of "ABC"), which is the worst failure mode for a browser:
the page renders with corrupted text.

The fixture is assembled one bit at a time and then checked against zlib
itself, so it is a stream a reference implementation accepts - not something
invented to fit the decoder.

Run: python3 scripts/browser-inflate-mixed-gen.py
"""

import zlib

# Fixed-Huffman literal/length codes (RFC 1951 3.2.6), written MSB first.
def fixed_lit(bw, sym):
    if sym < 144:
        bw.code(0x30 + sym, 8)
    elif sym < 256:
        bw.code(0x190 + sym - 144, 9)
    elif sym < 280:
        bw.code(sym - 256, 7)
    else:
        bw.code(0xC0 + sym - 280, 8)


class BW:
    """Deflate bit order: values LSB first, Huffman codes MSB first."""

    def __init__(self):
        self.b = bytearray()
        self.cur = 0
        self.n = 0

    def bit(self, v):
        if v & 1:
            self.cur |= 1 << self.n
        self.n += 1
        if self.n == 8:
            self.b.append(self.cur)
            self.cur = 0
            self.n = 0

    def bits(self, v, n):
        for i in range(n):
            self.bit((v >> i) & 1)

    def code(self, c, n):
        for i in range(n - 1, -1, -1):
            self.bit((c >> i) & 1)

    def done(self):
        if self.n:
            self.b.append(self.cur)
        return bytes(self.b)


def build():
    bw = BW()

    # Block 1: fixed Huffman, final=0, literal 'A' + end of block.
    bw.bits(0, 1)
    bw.bits(1, 2)
    fixed_lit(bw, ord("A"))
    fixed_lit(bw, 256)

    # Block 2: dynamic Huffman, final=0, literal 'B' + end of block.
    #
    # 257 literal/length code lengths: only 'B' (66) and end-of-block (256)
    # have length 1, all others zero. One distance code, length 1 (never used).
    # The code-length alphabet needs symbols 1 (a one-bit length) and 18 (a run
    # of zeros), so HCLEN = 18 covers the entry for symbol 1 at order index 17.
    bw.bits(0, 1)
    bw.bits(2, 2)          # BTYPE = 10, dynamic
    bw.bits(257 - 257, 5)  # HLIT  = 0 -> 257 literal/length codes
    bw.bits(1 - 1, 5)      # HDIST = 0 -> 1 distance code
    bw.bits(18 - 4, 4)     # HCLEN = 14 -> 18 code-length code lengths

    order = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]
    cl_len = {1: 1, 18: 1}
    for sym in order[:18]:
        bw.bits(cl_len.get(sym, 0), 3)

    # Canonical codes over (symbol 1, symbol 18) with length 1 each: symbol 1
    # gets code 0, symbol 18 gets code 1.
    def clen1():
        bw.code(0, 1)

    def clen18(repeat):
        bw.code(1, 1)
        bw.bits(repeat - 11, 7)

    clen18(66)      # lengths 0..65   = 0
    clen1()         # length 66       = 1  ('B')
    clen18(138)     # lengths 67..204 = 0
    clen18(51)      # lengths 205..255 = 0
    clen1()         # length 256      = 1  (end of block)
    clen1()         # length 257      = 1  (distance code 0)

    # Literal/length symbols 66 and 256, both length 1: 66 -> code 0, 256 -> 1.
    bw.code(0, 1)   # 'B'
    bw.code(1, 1)   # end of block

    # Block 3: fixed Huffman again, final=1, literal 'C' + end of block.
    bw.bits(1, 1)
    bw.bits(1, 2)
    fixed_lit(bw, ord("C"))
    fixed_lit(bw, 256)

    return bw.done()


def main():
    stream = build()
    got = zlib.decompress(stream, -15)
    print("hex:", stream.hex())
    print("zlib says:", got)
    assert got == b"ABC", got


if __name__ == "__main__":
    main()
