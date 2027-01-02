/**
 * Novus OS - self-developed SSH-2 server transport (RFC 4251-4254).
 *
 * The engine is freestanding C and transport agnostic: callers feed it
 * raw TCP bytes and drain queued output bytes. It implements the
 * standard OpenSSH wire protocol subset needed for a real OpenSSH client
 * to connect and run commands:
 *
 *   - identification exchange and binary packet protocol
 *   - key exchange: curve25519-sha256 (and @libssh.org alias)
 *   - host key: ssh-ed25519
 *   - cipher: aes128-ctr, MAC: hmac-sha2-256, compression: none
 *   - user auth: publickey (ssh-ed25519) and password
 *   - connection: session channel, pty-req/env, exec, shell/exit-status
 *
 * The host key seed and authorized client key are passed in by the
 * caller; the engine keeps no global state and never allocates.
 */
#ifndef NOVUS_SSH_SERVER_H
#define NOVUS_SSH_SERVER_H

#include "../novu/novu_format.h"
#include "../tls/aes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SSH_SERVER_IDENT "SSH-2.0-NovusSSH_0.1"
#define SSH_HOST_KEY_ALG "ssh-ed25519"
#define SSH_MAX_IN       16384u
#define SSH_MAX_OUT      65536u
#define SSH_MAX_PACKET   8192u
#define SSH_MAX_CMD      512u
#define SSH_MAX_OUT_CHUNK 3000u
#define SSH_MAX_PASSWORD 64u
#define SSH_MAX_USER     32u

typedef struct {
    /* 32-byte Ed25519 host key seed (private). */
    UINT8 host_seed[32];
    /* 32-byte Ed25519 public key authorized for publickey login. If all
     * zero, publickey auth is disabled. */
    UINT8 auth_pub[32];
    /* Optional password login; empty disables password auth. */
    char  password[SSH_MAX_PASSWORD];
    UINT32 password_len;
    /* Optional required username; empty accepts any user name. */
    char  username[SSH_MAX_USER];
    UINT32 username_len;
} ssh_server_cfg_t;

typedef struct {
    void *ctx;
    /* SHA-256 callback (kernel passes novus_rs_sha256; host harness
     * passes its own or the Rust FFI). */
    void (*sha256)(const UINT8 *data, UINT64 len, UINT8 out[32]);
    /* Random bytes for cookie, padding, and ephemeral key seeds. */
    void (*rng)(void *ctx, UINT8 *out, UINT32 len);
    /* Execute a command line for an SSH exec/shell request. Write stdout
     * to out/cap, set *out_len and *exit_code. Return 0 on success. */
    int (*exec)(void *ctx, const char *cmd, UINT32 cmd_len,
                char *out, UINT32 cap, UINT32 *out_len,
                UINT32 *exit_code);
} ssh_server_ops_t;

typedef struct {
    UINT8  active;          /* output stream initialized          */
    UINT8  phase;
    UINT8  in_enc;          /* incoming packets are encrypted      */
    UINT8  out_enc;         /* outgoing packets are encrypted      */
    UINT8  authed;
    UINT8  channel_open;
    UINT8  shell_mode;
    UINT8  pty_allocated;
    UINT8  exec_done;
    UINT8  done;
    UINT8  kex_sent;

    ssh_server_cfg_t cfg;
    ssh_server_ops_t ops;
    UINT8  host_pub[32];

    /* Identification strings (without CRLF). */
    UINT8  v_c[256];
    UINT32 v_c_len;
    UINT8  v_s[64];
    UINT32 v_s_len;

    /* KEXINIT payloads, saved for the exchange hash. OpenSSH clients
     * advertise long algorithm lists (the 9.5 host-key list alone is
     * over 400 bytes), so this is sized for a full KEXINIT packet. */
    UINT8  i_c[4096];
    UINT32 i_c_len;
    UINT8  i_s[2048];
    UINT32 i_s_len;

    UINT8  session_id[32];
    UINT8  k_mpint[64];
    UINT32 k_mpint_len;

    /* AES-CTR state for each direction. */
    aes_ctx_t aes_c2s;
    aes_ctx_t aes_s2c;
    UINT8  ctr_c2s[16];
    UINT8  ctr_s2c[16];
    UINT8  ks_c2s[16];
    UINT32 ks_off_c2s;
    UINT8  ks_s2c[16];
    UINT32 ks_off_s2c;
    UINT8  mac_key_c2s[32];
    UINT8  mac_key_s2c[32];
    UINT32 in_seq;
    UINT32 out_seq;

    /* Stream buffers. */
    UINT8  inbuf[SSH_MAX_IN];
    UINT32 inlen;
    UINT8  outbuf[SSH_MAX_OUT];
    UINT32 outlen;
    UINT8  tx_pending[SSH_MAX_IN];
    UINT32 tx_pending_len;
    UINT32 tx_pending_off;
    UINT8  hashbuf[SSH_MAX_IN];
    UINT8  mac_in[SSH_MAX_PACKET + 128];
    UINT8  rx_pkt[SSH_MAX_PACKET + 64];
    char   exec_out[SSH_MAX_OUT_CHUNK];

    UINT32 client_channel;
    UINT32 remote_window;
    UINT32 remote_max_packet;

    /* Shell line buffer. */
    char   line[SSH_MAX_CMD];
    UINT32 line_len;
} ssh_server_t;

/* Initialize a server instance. Returns 0 on success, -1 on bad input
 * (null config/ops/sha256/rng, missing host seed). */
int ssh_server_init(ssh_server_t *s, const ssh_server_cfg_t *cfg,
                    const ssh_server_ops_t *ops);

/* Feed received transport bytes. Returns 0 on success, -1 on protocol
 * error (the server also queues a disconnect/close in that case). */
int ssh_server_feed(ssh_server_t *s, const UINT8 *data, UINT32 len);

/* Drain queued output bytes into `out` (at most `cap`). Returns the
 * number of bytes copied; call repeatedly until it returns 0. */
UINT32 ssh_server_drain(ssh_server_t *s, UINT8 *out, UINT32 cap);

/* True when the session has closed and the caller can stop. */
int ssh_server_finished(const ssh_server_t *s);

#ifdef __cplusplus
}
#endif

#endif /* NOVUS_SSH_SERVER_H */
