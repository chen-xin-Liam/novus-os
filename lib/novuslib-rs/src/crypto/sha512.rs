//! SHA-512 (FIPS PUB 180-4), self-contained and dependency free.
//!
//! SHA-256 would not do for Ed25519: RFC 8032 derives the secret scalar,
//! the per-message nonce and the challenge from SHA-512, and the 512-bit
//! digest is reduced modulo the group order. Everything else mirrors
//! crypto/sha256.rs - streaming API, no allocation, no formatting.

/// Round constants: the first 64 bits of the fractional parts of the cube
/// roots of the first 80 primes.
const K: [u64; 80] = [
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f,
    0xe9b5dba58189dbbc, 0x3956c25bf348b538, 0x59f111f1b605d019,
    0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242,
    0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
    0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3,
    0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65, 0x2de92c6f592b0275,
    0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f,
    0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc,
    0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6,
    0x92722c851482353b, 0xa2bfe8a14cf10364, 0xa81a664bbc423001,
    0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
    0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99,
    0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb,
    0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc,
    0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915,
    0xc67178f2e372532b, 0xca273eceea26619c, 0xd186b8c721c0c207,
    0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba,
    0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
    0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a,
    0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
];

/// Initial hash value: the first 64 bits of the fractional parts of the
/// square roots of the first 8 primes.
const H0: [u64; 8] = [
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b,
    0xa54ff53a5f1d36f1, 0x510e527fade682d1, 0x9b05688c2b3e6c1f,
    0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
];

/// SHA-384 initial hash value (first 64 bits of the fractional parts of
/// the square roots of the 9th through 16th primes).
const H384: [u64; 8] = [
    0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
    0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4,
];

/// Streaming SHA-512 state.
pub struct Sha512 {
    state: [u64; 8],
    block: [u8; 128],
    used: usize,
    total: u64,
}

impl Sha512 {
    pub const fn new() -> Self {
        Sha512::with_initial(H0)
    }

    /// Shared constructor for SHA-384, which uses the same compression
    /// function with a different initial state and a truncated digest.
    const fn with_initial(state: [u64; 8]) -> Self {
        Sha512 {
            state,
            block: [0u8; 128],
            used: 0,
            total: 0,
        }
    }

    pub fn update(&mut self, data: &[u8]) {
        self.total += data.len() as u64;
        let mut i = 0usize;
        while i < data.len() {
            self.block[self.used] = data[i];
            self.used += 1;
            /* Compress as soon as the block is full; see the note in
             * sha256.rs - the padding in finish() lands exactly on a
             * block boundary, so a deferred compress would lose it. */
            if self.used == 128 {
                self.compress();
                self.used = 0;
            }
            i += 1;
        }
    }

    fn compress(&mut self) {
        let mut w = [0u64; 80];
        let mut i = 0usize;
        while i < 16 {
            let o = i * 8;
            w[i] = ((self.block[o] as u64) << 56)
                | ((self.block[o + 1] as u64) << 48)
                | ((self.block[o + 2] as u64) << 40)
                | ((self.block[o + 3] as u64) << 32)
                | ((self.block[o + 4] as u64) << 24)
                | ((self.block[o + 5] as u64) << 16)
                | ((self.block[o + 6] as u64) << 8)
                | (self.block[o + 7] as u64);
            i += 1;
        }
        while i < 80 {
            let x = w[i - 15];
            let y = w[i - 2];
            let s0 = x.rotate_right(1) ^ x.rotate_right(8) ^ (x >> 7);
            let s1 = y.rotate_right(19) ^ y.rotate_right(61) ^ (y >> 6);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
            i += 1;
        }

        let mut a = self.state[0];
        let mut b = self.state[1];
        let mut c = self.state[2];
        let mut d = self.state[3];
        let mut e = self.state[4];
        let mut f = self.state[5];
        let mut g = self.state[6];
        let mut h = self.state[7];

        i = 0;
        while i < 80 {
            let s1 = e.rotate_right(14) ^ e.rotate_right(18) ^ e.rotate_right(41);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = h
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(28) ^ a.rotate_right(34) ^ a.rotate_right(39);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            h = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
            i += 1;
        }

        self.state[0] = self.state[0].wrapping_add(a);
        self.state[1] = self.state[1].wrapping_add(b);
        self.state[2] = self.state[2].wrapping_add(c);
        self.state[3] = self.state[3].wrapping_add(d);
        self.state[4] = self.state[4].wrapping_add(e);
        self.state[5] = self.state[5].wrapping_add(f);
        self.state[6] = self.state[6].wrapping_add(g);
        self.state[7] = self.state[7].wrapping_add(h);
    }

    /// Pad, finish and return the 64-byte digest.
    pub fn finish(mut self) -> [u8; 64] {
        let bit_len = self.total.wrapping_mul(8);
        // 0x80, zeros, then the 128-bit big-endian bit count (the high
        // 64 bits are always zero here: total is a u64 byte count).
        let mut tail = [0u8; 144];
        let zeros = (112 + 128 - (self.used + 1)) % 128;
        tail[0] = 0x80;
        let mut i = 0usize;
        while i < 8 {
            tail[1 + zeros + 8 + i] = (bit_len >> (56 - 8 * i)) as u8;
            i += 1;
        }
        self.update(&tail[..(1 + zeros + 16)]);

        let mut out = [0u8; 64];
        i = 0;
        while i < 8 {
            let v = self.state[i];
            let mut k = 0usize;
            while k < 8 {
                out[i * 8 + k] = (v >> (56 - 8 * k)) as u8;
                k += 1;
            }
            i += 1;
        }
        out
    }
}

/// One-shot SHA-512 over `data`.
pub fn sha512(data: &[u8]) -> [u8; 64] {
    let mut h = Sha512::new();
    h.update(data);
    h.finish()
}


/// Streaming SHA-384 (FIPS 180-4): SHA-512 compression with the SHA-384
/// initial state, returning the first 48 bytes of the final state.
pub struct Sha384 {
    inner: Sha512,
}

impl Sha384 {
    pub const fn new() -> Self {
        Sha384 { inner: Sha512::with_initial(H384) }
    }

    pub fn update(&mut self, data: &[u8]) {
        self.inner.update(data);
    }

    pub fn finish(self) -> [u8; 48] {
        let full = self.inner.finish();
        let mut out = [0u8; 48];
        out.copy_from_slice(&full[..48]);
        out
    }
}

/// One-shot SHA-384 over `data`.
pub fn sha384(data: &[u8]) -> [u8; 48] {
    let mut h = Sha384::new();
    h.update(data);
    h.finish()
}
