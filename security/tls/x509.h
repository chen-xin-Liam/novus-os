/**
 * Novus OS - minimal X.509 (DER) parser + signature verification.
 *
 * Extracts the tbsCertificate span, signature value/algorithm, validity,
 * basicConstraints CA flag and subjectPublicKeyInfo, and verifies the
 * certificate signature with an issuer RSA or P-256 ECDSA key using the
 * already-verified RSA / P-256 primitives.
 */
#ifndef NOVUS_TLS_X509_H
#define NOVUS_TLS_X509_H

#include "../novu/novu_format.h"

typedef enum {
    X509_SIG_UNKNOWN = 0,
    X509_SIG_RSA_PKCS1_SHA256 = 1,
    X509_SIG_ECDSA_SHA256 = 2,
    /* Recognised but not implemented yet. They are classified instead of
     * collapsing into UNKNOWN so a chain failure can name the algorithm that
     * was actually refused: modern CA chains sign intermediates with SHA-384
     * long before they ever reach a leaf, and "unknown algorithm" gives the
     * reader no way to tell a missing verifier from a corrupt signature. */
    X509_SIG_RSA_PKCS1_SHA384 = 3,
    X509_SIG_RSA_PKCS1_SHA512 = 4,
    X509_SIG_RSA_PSS_SHA256 = 5,
    X509_SIG_ECDSA_SHA384 = 6,
    X509_SIG_ECDSA_SHA512 = 7,
    X509_SIG_ECDSA_SHA1 = 8,
    X509_SIG_RSA_PKCS1_SHA1 = 9
} x509_sig_t;

typedef struct {
    const UINT8 *der;
    UINT32 der_len;
    const UINT8 *tbs;      /* whole tbsCertificate TLV */
    UINT32 tbs_len;
    const UINT8 *sig;      /* signatureValue bytes */
    UINT32 sig_len;
    x509_sig_t sig_alg;
    const UINT8 *spki;     /* whole SubjectPublicKeyInfo TLV */
    UINT32 spki_len;
    const UINT8 *not_before;
    UINT32 nb_len;
    const UINT8 *not_after;
    UINT32 na_len;
    const UINT8 *san;      /* subjectAltName extnValue (DER) */
    UINT32 san_len;
    /* Whole Name TLVs (tag+length+content). Used to match a certificate's
     * issuer against a trust anchor's subject when several roots are loaded. */
    const UINT8 *issuer;
    UINT32 issuer_len;
    const UINT8 *subject;
    UINT32 subject_len;
    int is_ca;
} x509_cert_t;

INT32 tls_x509_parse(const UINT8 *der, UINT32 len, x509_cert_t *out);

/* EC curves this build can verify. The value is the coordinate width in bytes,
 * so callers can size their buffers from it. */
#define X509_EC_MAX 48
typedef enum {
    X509_EC_NONE = 0,
    X509_EC_P256 = 32,
    X509_EC_P384 = 48
} x509_ec_t;

/* Extract the certificate's own RSA public key (n points into `der`). */
INT32 tls_x509_pubkey_rsa(const x509_cert_t *c, const UINT8 **n, UINT32 *n_len,
                          UINT32 *e);
/* Extract the certificate's own P-256 public key. */
INT32 tls_x509_pubkey_ec(const x509_cert_t *c, UINT8 qx[32], UINT8 qy[32]);
/* Curve-aware variant: reports the curve (from the SPKI algorithm parameters)
 * and returns the affine coordinates right-aligned in 48-byte buffers, so a
 * P-256 key lands in the low 32 bytes. */
INT32 tls_x509_pubkey_ec_curve(const x509_cert_t *c, x509_ec_t *curve,
                               UINT8 qx[X509_EC_MAX], UINT8 qy[X509_EC_MAX]);

/* Verify this certificate's signature against an issuer key. */
INT32 tls_x509_verify_rsa(const x509_cert_t *c, const UINT8 *n, UINT32 n_len,
                          UINT32 e,
                          void (*sha256)(const UINT8 *, UINT64, UINT8 *));
INT32 tls_x509_verify_ecdsa(const x509_cert_t *c, const UINT8 qx[32],
                            const UINT8 qy[32],
                            void (*sha256)(const UINT8 *, UINT64, UINT8 *));
/* ECDSA over whichever digest this certificate's signature algorithm names,
 * on the curve the issuer key actually uses. `curve` and the coordinates come
 * from tls_x509_pubkey_ec_curve(). SHA-384 is computed here. */
INT32 tls_x509_verify_ecdsa_curve(const x509_cert_t *c, x509_ec_t curve,
                                  const UINT8 qx[X509_EC_MAX],
                                  const UINT8 qy[X509_EC_MAX],
                                  void (*sha256)(const UINT8 *, UINT64,
                                                 UINT8 *));
/* RSA PKCS#1 v1.5 over the digest named by the certificate's signature
 * algorithm (SHA-256 via the callback, or SHA-384 computed here). */
INT32 tls_x509_verify_rsa_alg(const x509_cert_t *c, const UINT8 *n, UINT32 n_len,
                              UINT32 e,
                              void (*sha256)(const UINT8 *, UINT64, UINT8 *));

/* 1 when notBefore <= now_unix <= notAfter, 0 when expired/not yet valid,
 * -1 when the time strings cannot be parsed. */
int tls_x509_valid_at(const x509_cert_t *c, UINT64 now_unix);

/* 1 when `host` matches a dNSName in the subjectAltName (wildcards match a
 * single leftmost label), 0 otherwise. */
int tls_x509_hostname_match(const x509_cert_t *c, const char *host);

#endif /* NOVUS_TLS_X509_H */
