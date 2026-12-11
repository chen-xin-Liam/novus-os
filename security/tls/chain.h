/**
 * Novus OS - WebPKI certificate chain validation.
 *
 * Verifies leaf -> intermediates -> trust anchor: each certificate's
 * signature against the next issuer, CA basicConstraints, validity window,
 * and the leaf hostname. Returns 0 when the chain is trusted for `host`.
 */
#ifndef NOVUS_TLS_CHAIN_H
#define NOVUS_TLS_CHAIN_H

#include "x509.h"

typedef struct {
    const UINT8 *der;
    UINT32 len;
} x509_der_t;

/* Failure reasons. Every one of these used to be a bare -1, which made a
 * refused signature algorithm indistinguishable from a forged signature, an
 * expired certificate, or a hostname mismatch: the caller could only say "the
 * chain failed". These codes are stable and small enough to log as hex. */
#define CHAIN_OK                 0
#define CHAIN_ERR_PARSE          (-1)
#define CHAIN_ERR_EXPIRED        (-2)
#define CHAIN_ERR_ISSUER_NOT_CA  (-3)
#define CHAIN_ERR_SIG_UNSUPPORTED (-4)
#define CHAIN_ERR_SIG_BAD        (-5)
#define CHAIN_ERR_ANCHOR_EXPIRED (-6)
#define CHAIN_ERR_HOSTNAME       (-7)
#define CHAIN_ERR_NO_ANCHOR      (-8)
#define CHAIN_ERR_KEY_UNSUPPORTED (-9)

/* Diagnosis only: the x509_sig_t value the last verify pass refused with
 * CHAIN_ERR_SIG_UNSUPPORTED (0 when the last failure was something else). */
extern INT32 tls_chain_last_sig_alg;

/* certs[0] = leaf, certs[1..count-1] = intermediates in order; `root` is the
 * trusted anchor. Returns CHAIN_OK on success, a CHAIN_ERR_* code otherwise. */
INT32 tls_chain_verify(const x509_der_t *certs, UINT32 count, const x509_der_t *root,
                       UINT64 now_unix, const char *host,
                       void (*sha256)(const UINT8 *, UINT64, UINT8 *));

/* Same, but with a set of trust anchors (the production vendor root bundle).
 * The anchor is selected by matching the topmost certificate's issuer Name
 * against each root's subject Name, with a bounded fallback scan. */
INT32 tls_chain_verify_set(const x509_der_t *certs, UINT32 count,
                           const x509_der_t *roots, UINT32 nroots,
                           UINT64 now_unix, const char *host,
                           void (*sha256)(const UINT8 *, UINT64, UINT8 *));

#endif /* NOVUS_TLS_CHAIN_H */
