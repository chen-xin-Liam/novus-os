/* Host regression: one TLS record must leave in one send() call.
 *
 * rec_write() used to hand the 5-byte record header to io.send() on its own and
 * the body in a second call. The stack sends every call as its own TCP segment,
 * so the peer read a 5-byte record followed by an orphan body: on the wire the
 * TLS 1.2 ClientHello showed up as "16 03 03 00 65" and then a separate
 * 101-byte packet. A patient server still copes, but every handshake costs an
 * extra packet and anything on the path gets a malformed-looking record to
 * judge.
 *
 * The crypto primitives are stubs here: this checks framing only, so the
 * encryptor copies plaintext to ciphertext and writes a zero tag, which keeps
 * the lengths and the layout honest without pulling in the whole cipher stack.
 */
#include <stdio.h>
#include <string.h>

#include "../security/tls/tls12_client.c"

/* ---- crypto stand-ins (framing test only) ------------------------------- */

void asn1_init(asn1_reader_t *r, const UINT8 *buf, UINT32 len) {
    r->p = buf;
    r->end = buf + len;
}
int asn1_next(asn1_reader_t *r, UINT8 *tag, const UINT8 **val, UINT32 *len) {
    (void)r; (void)tag; (void)val; (void)len;
    return -1;
}
int asn1_enter(asn1_reader_t *r, UINT8 tag, asn1_reader_t *out) {
    (void)r; (void)tag; (void)out;
    return -1;
}
int asn1_peek(const asn1_reader_t *r, UINT8 *tag) { (void)r; (void)tag; return -1; }
int asn1_next_full(asn1_reader_t *r, UINT8 *tag, const UINT8 **val, UINT32 *len,
                   const UINT8 **tlv, UINT32 *tlv_len) {
    (void)r; (void)tag; (void)val; (void)len; (void)tlv; (void)tlv_len;
    return -1;
}
int asn1_uint(const UINT8 *val, UINT32 len, UINT64 *out) {
    (void)val; (void)len; (void)out;
    return -1;
}

INT32 gcm_encrypt(const UINT8 *key, UINT32 key_len, const UINT8 iv[12],
                  const UINT8 *aad, UINT32 aad_len, const UINT8 *pt,
                  UINT32 pt_len, UINT8 *ct, UINT8 tag[16]) {
    (void)key; (void)key_len; (void)iv; (void)aad; (void)aad_len;
    memcpy(ct, pt, pt_len);
    memset(tag, 0, 16);
    return 0;
}
INT32 gcm_decrypt(const UINT8 *key, UINT32 key_len, const UINT8 iv[12],
                  const UINT8 *aad, UINT32 aad_len, const UINT8 *ct,
                  UINT32 ct_len, const UINT8 tag[16], UINT8 *pt) {
    (void)key; (void)key_len; (void)iv; (void)aad; (void)aad_len; (void)tag;
    memcpy(pt, ct, ct_len);
    return 0;
}
INT32 chacha20poly1305_encrypt(const UINT8 key[32], const UINT8 nonce[12],
                               const UINT8 *aad, UINT32 aad_len,
                               const UINT8 *pt, UINT32 pt_len, UINT8 *ct,
                               UINT8 tag[16]) {
    return gcm_encrypt(key, 32, nonce, aad, aad_len, pt, pt_len, ct, tag);
}
INT32 chacha20poly1305_decrypt(const UINT8 key[32], const UINT8 nonce[12],
                               const UINT8 *aad, UINT32 aad_len,
                               const UINT8 *ct, UINT32 ct_len,
                               const UINT8 tag[16], UINT8 *pt) {
    return gcm_decrypt(key, 32, nonce, aad, aad_len, ct, ct_len, tag, pt);
}

tls_hash_t tls_hash_sha256(void (*sha256_fn)(const UINT8 *, UINT64, UINT8 *)) {
    tls_hash_t h;
    h.hash = sha256_fn;
    h.out_len = 32;
    h.block_len = 64;
    return h;
}
void tls_x25519(UINT8 out[32], const UINT8 scalar[32], const UINT8 point[32]) {
    (void)scalar; (void)point;
    memset(out, 0, 32);
}

void tls_prf_sha256(void (*sha256)(const UINT8 *, UINT64, UINT8 *),
                    const UINT8 *secret, UINT32 secret_len, const char *label,
                    UINT32 label_len, const UINT8 *seed, UINT32 seed_len,
                    UINT8 *out, UINT32 out_len) {
    (void)sha256; (void)secret; (void)secret_len; (void)label; (void)label_len;
    (void)seed; (void)seed_len;
    memset(out, 0, out_len);
}

INT32 tls_rsa_pkcs1_sha256_verify(const UINT8 *n, UINT32 n_len, UINT32 e,
                                  const UINT8 *sig, UINT32 sig_len,
                                  const UINT8 digest[32]) {
    (void)n; (void)n_len; (void)e; (void)sig; (void)sig_len; (void)digest;
    return -1;
}
INT32 tls_rsa_pkcs1_sha384_verify(const UINT8 *n, UINT32 n_len, UINT32 e,
                                  const UINT8 *sig, UINT32 sig_len,
                                  const UINT8 digest[48]) {
    (void)n; (void)n_len; (void)e; (void)sig; (void)sig_len; (void)digest;
    return -1;
}
INT32 tls_rsa_pss_sha256_verify(const UINT8 *n, UINT32 n_len, UINT32 e,
                                const UINT8 *sig, UINT32 sig_len,
                                const UINT8 digest[32],
                                void (*sha256)(const UINT8 *, UINT64, UINT8 *)) {
    (void)n; (void)n_len; (void)e; (void)sig; (void)sig_len; (void)digest;
    (void)sha256;
    return -1;
}

INT32 tls_chain_verify(const x509_der_t *certs, UINT32 count,
                       const x509_der_t *root, UINT64 now_unix, const char *host,
                       void (*sha256)(const UINT8 *, UINT64, UINT8 *)) {
    (void)certs; (void)count; (void)root; (void)now_unix; (void)host; (void)sha256;
    return -1;
}
INT32 tls_chain_verify_set(const x509_der_t *certs, UINT32 count,
                           const x509_der_t *roots, UINT32 nroots,
                           UINT64 now_unix, const char *host,
                           void (*sha256)(const UINT8 *, UINT64, UINT8 *)) {
    (void)certs; (void)count; (void)roots; (void)nroots; (void)now_unix;
    (void)host; (void)sha256;
    return -1;
}

INT32 tls_p256_ecdsa_verify(const UINT8 qx[32], const UINT8 qy[32],
                            const UINT8 r[32], const UINT8 s[32],
                            const UINT8 hash[32]) {
    (void)qx; (void)qy; (void)r; (void)s; (void)hash;
    return -1;
}
INT32 tls_p256_pubkey(const UINT8 priv[32], UINT8 qx[32], UINT8 qy[32]) {
    (void)priv; (void)qx; (void)qy;
    return -1;
}
INT32 tls_p256_ecdh(const UINT8 priv[32], const UINT8 peer_x[32],
                    const UINT8 peer_y[32], UINT8 out_x[32]) {
    (void)priv; (void)peer_x; (void)peer_y; (void)out_x;
    return -1;
}

/* ---- fake transport that records every send ----------------------------- */

typedef struct {
    int calls;
    int bad;              /* set when a send would break the invariant */
    UINT32 total;
    UINT32 lens[8];       /* bytes handed to each send */
    UINT8 hdr[8][5];      /* record header seen at the front of each send */
    UINT8 first[64];
    UINT32 first_len;
} capture_t;

static int fake_send(void *ctx, const UINT8 *buf, UINT32 len) {
    capture_t *cap = (capture_t *)ctx;
    int i = cap->calls;
    cap->calls++;
    if (i < 8) {
        cap->lens[i] = len;
        if (len >= 5u) memcpy(cap->hdr[i], buf, 5);
    }
    if (cap->calls == 1) {
        cap->first_len = len < sizeof(cap->first) ? len : (UINT32)sizeof(cap->first);
        memcpy(cap->first, buf, cap->first_len);
    }
    if (cap->calls > 1) cap->bad = 1;   /* one record must be one send */
    cap->total += len;
    return 0;
}
static int fake_recv(void *ctx, UINT8 *buf, UINT32 max) {
    (void)ctx; (void)buf; (void)max;
    return -1;
}

static int checks, failures;
static void check(int ok, const char *what) {
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void expect_record(int enc, UINT8 type, UINT32 len, UINT32 want_total,
                          const char *label) {
    static UINT8 payload[REC_MAX];
    static char msg[160];
    tls12_client_t c;
    capture_t cap;
    UINT32 i, want_body;
    int rc;

    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.io.send = fake_send;
    c.io.recv = fake_recv;
    c.io_ctx = &cap;
    c.enc = enc;
    c.iv_len = 4;                 /* GCM-style explicit nonce */
    c.key_len = 16;
    for (i = 0; i < len; i++) payload[i] = (UINT8)(i * 7u + 3u);

    rc = rec_write(&c, type, payload, len);
    want_body = enc ? 8u + len + 16u : len;

    snprintf(msg, sizeof(msg), "%s: rec_write rc", label);
    check(rc == 0, msg);
    snprintf(msg, sizeof(msg), "%s: exactly one send (%d)", label, cap.calls);
    check(cap.calls == 1, msg);
    snprintf(msg, sizeof(msg), "%s: total %u bytes (want %u)", label, cap.total,
             want_total);
    check(cap.total == want_total, msg);
    snprintf(msg, sizeof(msg), "%s: header carries record length", label);
    check(cap.first_len >= 5 && cap.first[0] == type && cap.first[1] == 0x03 &&
              cap.first[2] == 0x03 &&
              (((UINT32)cap.first[3] << 8) | cap.first[4]) == want_body,
          msg);
    if (!enc && len >= 16u) {
        snprintf(msg, sizeof(msg), "%s: body follows the header in the same send",
                 label);
        check(memcmp(cap.first + 5, payload, 16) == 0, msg);
    }
    if (enc && len >= 16u) {
        snprintf(msg, sizeof(msg), "%s: ciphertext sits right after the header",
                 label);
        check(memcmp(cap.first + 13, payload, 16) == 0, msg);
        snprintf(msg, sizeof(msg), "%s: sequence number advances", label);
        check(c.c_seq == 1, msg);
    }
}

/* A payload past the 2^14 record limit has to become several records: a single
 * record may never advertise more than 16384 bytes, and a peer that reads the
 * length field is entitled to reject one that does. */
static void expect_fragmented(UINT8 type, UINT32 len, const char *label) {
    static UINT8 payload[65536u];
    static char msg[160];
    tls12_client_t c;
    capture_t cap;
    UINT32 i, off, want_calls;
    int rc;

    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.io.send = fake_send;
    c.io.recv = fake_recv;
    c.io_ctx = &cap;
    c.enc = 0;
    for (i = 0; i < len; i++) payload[i] = (UINT8)(i * 13u + 5u);

    rc = rec_write(&c, type, payload, len);
    want_calls = (len + 16383u) / 16384u;

    snprintf(msg, sizeof(msg), "%s: rec_write rc", label);
    check(rc == 0, msg);
    snprintf(msg, sizeof(msg), "%s: %u records (%d sends)", label, want_calls,
             cap.calls);
    check((UINT32)cap.calls == want_calls, msg);
    snprintf(msg, sizeof(msg), "%s: total bytes", label);
    check(cap.total == len + 5u * want_calls, msg);
    for (off = 0, i = 0; i < want_calls; i++) {
        UINT32 chunk = len - off > 16384u ? 16384u : len - off;
        snprintf(msg, sizeof(msg), "%s: record %u length field", label, i);
        check(cap.hdr[i][0] == type &&
                  (((UINT32)cap.hdr[i][3] << 8) | cap.hdr[i][4]) == chunk,
              msg);
        snprintf(msg, sizeof(msg), "%s: record %u size", label, i);
        check(cap.lens[i] == chunk + 5u, msg);
        off += chunk;
    }
}

int main(void) {
    /* The ClientHello that used to go out as 5 + 101 bytes. */
    expect_record(0, 22u, 101u, 106u, "plain ClientHello");
    /* An empty record (a 1-byte CCS body covers the degenerate case too). */
    expect_record(0, 20u, 1u, 6u, "plain one-byte CCS");
    expect_record(0, 22u, 0u, 5u, "plain empty body");
    /* A full-size handshake fragment: 16384 bytes of handshake payload. */
    expect_record(0, 22u, 16384u, 16389u, "plain max-size record");
    /* The encrypted path must keep the same one-send shape. */
    expect_record(1, 23u, 58u, 5u + 8u + 58u + 16u, "encrypted app data");
    expect_record(1, 22u, 0u, 5u + 8u + 0u + 16u, "encrypted empty body");
    /* Past the record limit the data is split instead of being truncated or
     * advertised as one oversized record. */
    expect_fragmented(23u, 16385u, "one byte over the limit");
    expect_fragmented(23u, 40000u, "two and a half records");

    printf("%d checks / %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
