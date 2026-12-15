/* Host regression for the P-256 ECDHE path in security/tls/p256.c.
 *
 * The browser's ClientHello used to offer x25519 as the only group, so a peer
 * without X25519 answered with a handshake_failure alert and no https page ever
 * loaded there. The fix adds secp256r1, which means the ECDH itself has to be
 * right: a wrong shared secret produces a wrong pre-master secret, and the
 * failure then shows up only as "bad record mac" halfway through the handshake.
 *
 * This program prints, for the scalars given on the command line,
 *   QA, QB, Z(dA,QB), Z(dB,QA)
 * and the wrapper script checks those against an independent pure-Python
 * implementation of the same curve. Agreement on the shared secret from both
 * sides is what proves the ladder and the affine conversion, not just that the
 * two calls agree with each other.
 */
#include <stdio.h>
#include <string.h>

#include "../security/tls/p256.c"

static int parse_hex(const char *s, UINT8 out[32]) {
    int i;
    for (i = 0; i < 32; i++) {
        int hi, lo;
        char a = s[2 * i], b = s[2 * i + 1];
        if (!a || !b) return -1;
        hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : -1;
        lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : -1;
        if (hi < 0 || lo < 0) return -1;
        out[i] = (UINT8)((hi << 4) | lo);
    }
    return s[64] == '\0' ? 0 : -1;
}

int main(int argc, char **argv) {
    UINT8 da[32], db[32];
    UINT8 qax[32], qay[32], qbx[32], qby[32];
    UINT8 za[32], zb[32];
    int i;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <dA hex32> <dB hex32>\n", argv[0]);
        return 2;
    }
    if (parse_hex(argv[1], da) != 0 || parse_hex(argv[2], db) != 0) {
        fprintf(stderr, "bad hex\n");
        return 2;
    }
    if (tls_p256_pubkey(da, qax, qay) != 0 || tls_p256_pubkey(db, qbx, qby) != 0) {
        fprintf(stderr, "keygen failed\n");
        return 1;
    }
    if (tls_p256_ecdh(da, qbx, qby, za) != 0 || tls_p256_ecdh(db, qax, qay, zb) != 0) {
        fprintf(stderr, "ecdh failed\n");
        return 1;
    }
    for (i = 0; i < 32; i++) printf("%02x", qax[i]);
    printf("\n");
    for (i = 0; i < 32; i++) printf("%02x", qay[i]);
    printf("\n");
    for (i = 0; i < 32; i++) printf("%02x", qbx[i]);
    printf("\n");
    for (i = 0; i < 32; i++) printf("%02x", qby[i]);
    printf("\n");
    for (i = 0; i < 32; i++) printf("%02x", za[i]);
    printf("\n");
    for (i = 0; i < 32; i++) printf("%02x", zb[i]);
    printf("\n");
    return 0;
}
