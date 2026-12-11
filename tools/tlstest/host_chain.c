/**
 * Host-side check of the certificate-chain verifier against a real chain.
 *
 * The guest cannot tell you *why* a chain was rejected without a debug build,
 * so this repro drives security/tls/chain.c directly on the host:
 *
 *   gcc -Isecurity -Isecurity/novu -Isecurity/tls -o host_chain \
 *       tools/tlstest/host_chain.c tools/tlstest/sha256.c \
 *       security/tls/{asn1,rsa,p256,p384,sha512,x509,chain}.c
 *   ./host_chain example.com leaf.der int1.der int2.der root.der
 *
 * Arguments: host name, then DER files ordered leaf -> ... -> root (the last
 * one is used as the trust anchor). Prints each certificate's signature
 * algorithm and the resulting CHAIN_* code.
 */
#include <stdio.h>
#include <stdlib.h>

#include "chain.h"

void novus_sha256_host(const UINT8 *data, UINT64 len, UINT8 *out);

static void host_sha256(const UINT8 *d, UINT64 n, UINT8 *out) {
    novus_sha256_host(d, n, out);
}

static UINT8 *slurp(const char *path, UINT32 *len) {
    FILE *f = fopen(path, "rb");
    UINT8 *buf;
    long n;
    if (!f) {
        fprintf(stderr, "open %s failed\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (UINT8 *)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = (UINT32)n;
    return buf;
}

static const char *sig_name(INT32 a) {
    switch (a) {
    case X509_SIG_RSA_PKCS1_SHA256: return "rsa-sha256";
    case X509_SIG_RSA_PKCS1_SHA384: return "rsa-sha384";
    case X509_SIG_RSA_PKCS1_SHA512: return "rsa-sha512";
    case X509_SIG_RSA_PKCS1_SHA1:   return "rsa-sha1";
    case X509_SIG_RSA_PSS_SHA256:   return "rsa-pss-sha256";
    case X509_SIG_ECDSA_SHA256:     return "ecdsa-sha256";
    case X509_SIG_ECDSA_SHA384:     return "ecdsa-sha384";
    case X509_SIG_ECDSA_SHA512:     return "ecdsa-sha512";
    case X509_SIG_ECDSA_SHA1:       return "ecdsa-sha1";
    default:                        return "unknown";
    }
}

static const char *err_name(INT32 rc) {
    switch (rc) {
    case CHAIN_OK: return "OK";
    case CHAIN_ERR_PARSE: return "PARSE";
    case CHAIN_ERR_EXPIRED: return "EXPIRED";
    case CHAIN_ERR_ISSUER_NOT_CA: return "ISSUER_NOT_CA";
    case CHAIN_ERR_SIG_UNSUPPORTED: return "SIG_UNSUPPORTED";
    case CHAIN_ERR_SIG_BAD: return "SIG_BAD";
    case CHAIN_ERR_ANCHOR_EXPIRED: return "ANCHOR_EXPIRED";
    case CHAIN_ERR_HOSTNAME: return "HOSTNAME";
    case CHAIN_ERR_NO_ANCHOR: return "NO_ANCHOR";
    case CHAIN_ERR_KEY_UNSUPPORTED: return "KEY_UNSUPPORTED";
    default: return "?";
    }
}

int main(int argc, char **argv) {
    x509_der_t certs[8];
    UINT8 *blobs[16];
    UINT32 lens[16];
    int n, i;
    INT32 rc;
    UINT64 now = 0;
    const char *env = getenv("NOW_UNIX");

    if (argc < 4) {
        fprintf(stderr, "usage: %s host leaf.der [...] root.der\n", argv[0]);
        return 2;
    }
    if (env) now = strtoull(env, NULL, 10);

    n = argc - 2; /* DER files */
    if (n < 2 || n > 9) return 2;
    for (i = 0; i < n; i++) {
        blobs[i] = slurp(argv[i + 2], &lens[i]);
        if (!blobs[i]) return 2;
        certs[i].der = blobs[i];
        certs[i].len = lens[i];
    }
    for (i = 0; i < n; i++) {
        x509_cert_t c;
        x509_ec_t curve;
        UINT8 qx[X509_EC_MAX], qy[X509_EC_MAX];
        if (tls_x509_parse(certs[i].der, certs[i].len, &c) != 0) {
            printf("cert[%d]: parse FAILED\n", i);
            continue;
        }
        printf("cert[%d]: sig=%s ca=%d tbs=%u bytes\n", i,
               sig_name((INT32)c.sig_alg), c.is_ca, (unsigned)c.tbs_len);
        if (tls_x509_pubkey_ec_curve(&c, &curve, qx, qy) == 0) {
            printf("         key=EC P-%u\n", (unsigned)curve * 8u);
        } else {
            const UINT8 *mod;
            UINT32 mod_len, e;
            if (tls_x509_pubkey_rsa(&c, &mod, &mod_len, &e) == 0) {
                printf("         key=RSA %u bits e=%u\n",
                       (unsigned)mod_len * 8u, (unsigned)e);
            } else {
                printf("         key=unsupported\n");
            }
        }
    }

    rc = tls_chain_verify(certs, (UINT32)(n - 1), &certs[n - 1], now,
                          argv[1], host_sha256);
    printf("chain: rc=%d %s (last_sig_alg=%s)\n", (int)rc, err_name(rc),
           sig_name(tls_chain_last_sig_alg));
    return rc == CHAIN_OK ? 0 : 1;
}
