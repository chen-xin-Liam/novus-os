/**
 * Novus OS - SHA-384 / SHA-512 (FIPS 180-4, see sha512.h).
 *
 * One 80-round compression core serves both digests: they differ only in the
 * initial state and in how much of the 64-byte output is kept. Written here
 * rather than routed through the Rust SHA-512 because the TLS 1.2/1.3 clients
 * take a plain function pointer and the certificate path must not depend on a
 * module being loaded.
 */
#include "sha512.h"

static const UINT64 K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full,
    0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
    0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull,
    0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
    0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull, 0x2de92c6f592b0275ull,
    0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full,
    0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull,
    0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull,
    0x92722c851482353bull, 0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
    0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull,
    0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
    0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull,
    0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull,
    0xc67178f2e372532bull, 0xca273eceea26619cull, 0xd186b8c721c0c207ull,
    0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull,
    0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
    0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};

static const UINT64 IV512[8] = {
    0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull,
    0xa54ff53a5f1d36f1ull, 0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
    0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};

static const UINT64 IV384[8] = {
    0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull, 0x9159015a3070dd17ull,
    0x152fecd8f70e5939ull, 0x67332667ffc00b31ull, 0x8eb44a8768581511ull,
    0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull};

static UINT64 ror64(UINT64 x, UINT32 n) { return (x >> n) | (x << (64u - n)); }

static void sha512_block(UINT64 s[8], const UINT8 *p) {
    UINT64 w[80];
    UINT64 a, b, c, d, e, f, g, h;
    UINT32 i;

    for (i = 0; i < 16; i++) {
        w[i] = ((UINT64)p[i * 8] << 56) | ((UINT64)p[i * 8 + 1] << 48) |
               ((UINT64)p[i * 8 + 2] << 40) | ((UINT64)p[i * 8 + 3] << 32) |
               ((UINT64)p[i * 8 + 4] << 24) | ((UINT64)p[i * 8 + 5] << 16) |
               ((UINT64)p[i * 8 + 6] << 8) | (UINT64)p[i * 8 + 7];
    }
    for (i = 16; i < 80; i++) {
        UINT64 s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        UINT64 s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = s[0]; b = s[1]; c = s[2]; d = s[3];
    e = s[4]; f = s[5]; g = s[6]; h = s[7];
    for (i = 0; i < 80; i++) {
        UINT64 S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        UINT64 ch = (e & f) ^ ((~e) & g);
        UINT64 t1 = h + S1 + ch + K512[i] + w[i];
        UINT64 S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        UINT64 maj = (a & b) ^ (a & c) ^ (b & c);
        UINT64 t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
    s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}

/* Core: hash `len` bytes into the 64-byte state, then copy `keep` bytes out. */
static void sha512_core(const UINT8 *data, UINT64 len, UINT8 *out, UINT32 keep,
                        const UINT64 *iv) {
    UINT64 s[8];
    UINT8 tail[256];
    UINT64 total = len;
    UINT32 i, tail_len;

    for (i = 0; i < 8; i++) s[i] = iv[i];
    while (len >= 128u) {
        sha512_block(s, data);
        data += 128;
        len -= 128u;
    }
    /* Padding: 0x80, zeros, 128-bit big-endian bit count. 128*2 covers both
     * the "fits after the 0x80" and "needs one more block" cases. */
    tail_len = (UINT32)len;
    for (i = 0; i < tail_len; i++) tail[i] = data[i];
    tail[tail_len++] = 0x80u;
    {
        UINT32 padded = (tail_len <= 112u) ? 128u : 256u;
        for (i = tail_len; i < padded; i++) tail[i] = 0;
        {
            UINT64 bits = total << 3;
            /* High 64 bits of the 128-bit length: always 0 for inputs below
             * 2^61 bytes, which covers every certificate and record here. */
            for (i = 0; i < 8; i++) tail[padded - 16 + i] = 0;
            for (i = 0; i < 8; i++) {
                tail[padded - 8 + i] = (UINT8)(bits >> (56u - 8u * i));
            }
        }
        sha512_block(s, tail);
        if (padded == 256u) sha512_block(s, tail + 128);
    }
    for (i = 0; i < keep; i++) {
        out[i] = (UINT8)(s[i >> 3] >> (56u - 8u * (i & 7u)));
    }
}

void tls_sha512(const UINT8 *data, UINT64 len, UINT8 out[64]) {
    sha512_core(data, len, out, 64u, IV512);
}

void tls_sha384(const UINT8 *data, UINT64 len, UINT8 out[48]) {
    sha512_core(data, len, out, 48u, IV384);
}
