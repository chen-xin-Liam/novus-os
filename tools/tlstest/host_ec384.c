/**
 * Host-side self-test for the SHA-384 and P-384 primitives added for real CA
 * chains (intermediates signed ecdsa-with-SHA384 on a P-384 key).
 *
 * Build and run on the host, not part of the OS image:
 *   gcc -Isecurity -Isecurity/novu -Isecurity/tls -o host_ec384 \
 *       tools/tlstest/host_ec384.c security/tls/sha512.c security/tls/p384.c
 *
 * The vector was produced with OpenSSL 4.1: a fresh secp384r1 key signs
 * "novus-p384-selftest\n" with SHA-384, and the digest / public key / (r,s)
 * are baked in below. The digest check doubles as a SHA-384 known-answer test
 * (FIPS 180-4 "abc" vector), so a broken padding path fails before the curve
 * arithmetic is even reached.
 */
#include <stdio.h>
#include <string.h>

typedef unsigned char UINT8;
typedef unsigned long long UINT64;
typedef int INT32;

void tls_sha384(const UINT8 *data, UINT64 len, UINT8 out[48]);
void tls_sha512(const UINT8 *data, UINT64 len, UINT8 out[64]);
INT32 tls_p384_ecdsa_verify(const UINT8 qx[48], const UINT8 qy[48],
                            const UINT8 r[48], const UINT8 s[48],
                            const UINT8 hash[48]);

static int hex2bin(const char *hex, UINT8 *out, int out_len) {
    int i;
    for (i = 0; i < out_len; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (UINT8)v;
    }
    return 0;
}

static int failures;

static void check(int cond, const char *what) {
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) failures++;
}

int main(void) {
    static const char *MSG = "novus-p384-selftest\n";
    static const char *DIGEST =
        "2f11912c5429fed299c6a10256cf050f3c3d2858e9bc971a37147a9eb37947d6"
        "5b3b528a31f37ef981e0966294bc203f";
    static const char *QX =
        "d8ff278d8fa2c23c3664080454bb09dba301228c1246f0e21b113e707bc32c54"
        "6a5ae5b3646c4d80ff7a87bff9086efc";
    static const char *QY =
        "85b4a27cccd27219292586a226a4f43ffcb42fabf4c97cb90642616636ead092"
        "02b9a38d50c513c76ce8ade4c23bf1f9";
    static const char *R =
        "70b19b2ad95eac84c649a1baff74e776b0c616ff474da6aca9377d219fd7e6b2"
        "04209f8a6731f35261a0629191a28ad0";
    static const char *S =
        "296b80477568861c69f9260ca560f9ea202eb90b0a1ad2c147ff402833bab786"
        "2634c113a4ea9c4130440b7a191ae8b0";

    UINT8 dg[48], qx[48], qy[48], r[48], s[48], tmp[48];
    UINT8 abc384[48], abc512[64];
    static const UINT8 ABC384[48] = {
        0xcb,0x00,0x75,0x3f,0x45,0xa3,0x5e,0x8b,0xb5,0xa0,0x3d,0x69,
        0x9a,0xc6,0x50,0x07,0x27,0x2c,0x32,0xab,0x0e,0xde,0xd1,0x63,
        0x1a,0x8b,0x60,0x5a,0x43,0xff,0x5b,0xed,0x80,0x86,0x07,0x2b,
        0xa1,0xe7,0xcc,0x23,0x58,0xba,0xec,0xa1,0x34,0xc8,0x25,0xa7};
    static const UINT8 ABC512[64] = {
        0xdd,0xaf,0x35,0xa1,0x93,0x61,0x7a,0xba,0xcc,0x41,0x73,0x49,
        0xae,0x20,0x41,0x31,0x12,0xe6,0xfa,0x4e,0x89,0xa9,0x7e,0xa2,
        0x0a,0x9e,0xee,0xe6,0x4b,0x55,0xd3,0x9a,0x21,0x92,0x99,0x2a,
        0x27,0x4f,0xc1,0xa8,0x36,0xba,0x3c,0x23,0xa3,0xfe,0xeb,0xbd,
        0x45,0x4d,0x44,0x23,0x64,0x3c,0xe8,0x0e,0x2a,0x9a,0xc9,0x4f,
        0xa5,0x4c,0xa4,0x9f};

    tls_sha384((const UINT8 *)"abc", 3, abc384);
    check(memcmp(abc384, ABC384, 48) == 0, "SHA-384 FIPS vector \"abc\"");
    tls_sha512((const UINT8 *)"abc", 3, abc512);
    check(memcmp(abc512, ABC512, 64) == 0, "SHA-512 FIPS vector \"abc\"");

    tls_sha384((const UINT8 *)MSG, strlen(MSG), dg);
    check(hex2bin(DIGEST, tmp, 48) == 0 && memcmp(dg, tmp, 48) == 0,
          "SHA-384 over the test message matches OpenSSL");

    hex2bin(QX, qx, 48);
    hex2bin(QY, qy, 48);
    hex2bin(R, r, 48);
    hex2bin(S, s, 48);
    check(tls_p384_ecdsa_verify(qx, qy, r, s, dg) == 0,
          "P-384 ECDSA accepts the OpenSSL signature");

    memcpy(tmp, dg, 48);
    tmp[47] ^= 0x01;
    check(tls_p384_ecdsa_verify(qx, qy, r, s, tmp) != 0,
          "P-384 ECDSA rejects a one-bit digest change");

    tmp[47] ^= 0x01;
    memcpy(tmp, r, 48);
    tmp[47] ^= 0x01;
    check(tls_p384_ecdsa_verify(qx, qy, tmp, s, dg) != 0,
          "P-384 ECDSA rejects a one-bit r change");

    memcpy(tmp, qy, 48);
    tmp[0] ^= 0x80;
    check(tls_p384_ecdsa_verify(qx, tmp, r, s, dg) != 0,
          "P-384 ECDSA rejects a wrong public key");

    printf("%s\n", failures ? "FAILURES" : "all checks passed");
    return failures ? 1 : 0;
}
