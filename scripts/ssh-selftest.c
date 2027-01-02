/*
 * Host harness for the built-in Novus OS SSH-2 server transport.
 *
 * It runs the exact freestanding engine from security/ssh/ssh_server.c on
 * 127.0.0.1 and lets a standard OpenSSH client connect, authenticate with
 * an Ed25519 key, and run exec/shell commands. This is an integration
 * test harness, not a shipped OS daemon.
 *
 * Build (MSYS2/MinGW):
 *   gcc -DNOVUS_HOSTED_BUILD=1 ... scripts/ssh-selftest.c \
 *       security/ssh/ssh_server.c security/tls/x25519.c \
 *       security/tls/aes.c build/rust-host/x86_64-pc-windows-gnu/release/libnovuslib_rs.a \
 *       -lws2_32 -o build/ssh-selftest.exe
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define close_sock closesocket
#define SHUT_WR_ SD_SEND
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
typedef int sock_t;
#define close_sock close
#define SHUT_WR_ SHUT_WR
#define SOCKET_ERROR (-1)
#define INVALID_SOCKET (-1)
#endif

#include "../security/ssh/ssh_server.h"

/* Rust FFI symbols from libnovuslib_rs.a / novuslib_rs.lib. */
extern void novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out);

void novus_rs_panic_hook(const UINT8 *msg, UINT64 len) {
    (void)len;
    fprintf(stderr, "rust panic in host harness: %s\n", (const char *)msg);
    exit(2);
}

/* core's prebuilt panic machinery references the personality routine even
 * with panic=abort; the freestanding kernel provides its own stub. */
void rust_eh_personality(void) {}

static void sha256_cb(const UINT8 *data, UINT64 len, UINT8 out[32]) {
    novus_rs_sha256(data, len, out);
}

typedef struct {
    UINT8 state[32];
    UINT32 counter;
} rng_ctx_t;

static rng_ctx_t g_rng;

static void rng_cb(void *ctx, UINT8 *out, UINT32 len) {
    rng_ctx_t *r = (rng_ctx_t *)ctx;
    UINT8 block[32];
    UINT32 off = 0;
    while (off < len) {
        UINT8 in[36];
        UINT32 n = len - off;
        memcpy(in, r->state, 32u);
        in[32] = (UINT8)(r->counter >> 24);
        in[33] = (UINT8)(r->counter >> 16);
        in[34] = (UINT8)(r->counter >> 8);
        in[35] = (UINT8)r->counter;
        novus_rs_sha256(in, 36u, block);
        memcpy(r->state, block, 32u);
        r->counter++;
        if (n > 32u) n = 32u;
        memcpy(out + off, block, n);
        off += n;
    }
}

static UINT32 rd32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Parse the second base64 field of an OpenSSH .pub line and extract the
 * raw 32-byte ssh-ed25519 key. */
static int load_openssh_pub(const char *path, UINT8 out[32]) {
    FILE *f = fopen(path, "rb");
    char line[2048];
    char b64[1024];
    size_t i, blen = 0;
    UINT8 blob[768];
    size_t olen = 0;
    int acc = 0, bits = 0;
    size_t pos = 0;

    if (!f) return -1;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    /* Skip the first whitespace-delimited token (key type). */
    while (line[pos] && line[pos] != ' ' && line[pos] != '\t' && line[pos] != '\n')
        pos++;
    while (line[pos] == ' ' || line[pos] == '\t') pos++;
    while (line[pos] && line[pos] != ' ' && line[pos] != '\t' &&
           line[pos] != '\r' && line[pos] != '\n' && blen + 1u < sizeof(b64)) {
        b64[blen++] = line[pos++];
    }
    for (i = 0; i < blen; i++) {
        int v;
        if (b64[i] == '=') break;
        v = b64val((unsigned char)b64[i]);
        if (v < 0) continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (olen < sizeof(blob)) blob[olen++] = (UINT8)(acc >> bits);
        }
    }
    if (olen < 4 + 11 + 4 + 32) return -1;
    {
        UINT32 l1 = rd32(blob);
        UINT32 l2;
        if (l1 != 11u || memcmp(blob + 4, "ssh-ed25519", 11u) != 0) return -1;
        if (4u + l1 + 4u > olen) return -1;
        l2 = rd32(blob + 4u + l1);
        if (l2 != 32u || 4u + l1 + 4u + 32u > olen) return -1;
        memcpy(out, blob + 4u + l1 + 4u, 32u);
    }
    return 0;
}

static int exec_cb(void *ctx, const char *cmd, UINT32 cmd_len,
                   char *out, UINT32 cap, UINT32 *out_len,
                   UINT32 *exit_code) {
    char line[SSH_MAX_CMD + 1];
    UINT32 len = cmd_len;
    (void)ctx;
    if (len > SSH_MAX_CMD) len = SSH_MAX_CMD;
    memcpy(line, cmd, len);
    line[len] = '\0';
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t'))
        line[--len] = '\0';
    *out_len = 0;
    *exit_code = 0;
    if (len == 0) return 0;
    if (strcmp(line, "uname") == 0 || strcmp(line, "uname -a") == 0) {
        snprintf(out, cap, "Novus OS 1.0 x86_64\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strcmp(line, "whoami") == 0) {
        snprintf(out, cap, "novus\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strcmp(line, "id") == 0) {
        snprintf(out, cap, "uid=1000(novus) gid=1000(novus)\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strcmp(line, "pwd") == 0) {
        snprintf(out, cap, "/home/novus\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strcmp(line, "help") == 0) {
        snprintf(out, cap,
                 "NovusSSH built-in commands: echo uname whoami id pwd help exit\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strncmp(line, "echo ", 5u) == 0) {
        snprintf(out, cap, "%s\n", line + 5);
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    if (strcmp(line, "echo") == 0) {
        snprintf(out, cap, "\n");
        *out_len = (UINT32)strlen(out);
        return 0;
    }
    snprintf(out, cap, "sh: %s: command not found\n", line);
    *out_len = (UINT32)strlen(out);
    *exit_code = 127;
    return 0;
}

static int send_all(sock_t fd, const UINT8 *p, UINT32 n) {
    UINT32 off = 0;
    while (off < n) {
        int rc = send(fd, (const char *)p + off, (int)(n - off), 0);
        if (rc <= 0) return -1;
        off += (UINT32)rc;
    }
    return 0;
}

static int serve_conn(sock_t fd, const ssh_server_cfg_t *cfg) {
    static ssh_server_t srv;
    ssh_server_ops_t ops;
    UINT8 out[4096];

    memset(&ops, 0, sizeof(ops));
    ops.ctx = &g_rng;
    ops.sha256 = sha256_cb;
    ops.rng = rng_cb;
    ops.exec = exec_cb;
    if (ssh_server_init(&srv, cfg, &ops) != 0) return -1;

    /* Send the server identification immediately. */
    for (;;) {
        UINT32 n = ssh_server_drain(&srv, out, sizeof(out));
        if (n == 0) break;
        if (send_all(fd, out, n) != 0) return -1;
    }
    while (!ssh_server_finished(&srv)) {
        UINT8 in[4096];
        int rc = recv(fd, (char *)in, sizeof(in), 0);
        if (rc <= 0) break;
        if (ssh_server_feed(&srv, in, (UINT32)rc) != 0) {
            /* Flush any queued disconnect and stop. */
            for (;;) {
                UINT32 n = ssh_server_drain(&srv, out, sizeof(out));
                if (n == 0) break;
                (void)send_all(fd, out, n);
            }
            break;
        }
        for (;;) {
            UINT32 n = ssh_server_drain(&srv, out, sizeof(out));
            if (n == 0) break;
            if (send_all(fd, out, n) != 0) return -1;
        }
    }
    {
        /* Flush final bytes and let the OpenSSH client close its side
         * after processing exit-status / CHANNEL_CLOSE. Calling shutdown
         * before the client sends its own disconnect makes OpenSSH print
         * a spurious "Connection closed by remote host" warning. */
        UINT8 tmp[512];
#ifdef _WIN32
        DWORD tv = 1500;
#else
        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 500000;
#endif
        for (;;) {
            UINT32 n = ssh_server_drain(&srv, out, sizeof(out));
            if (n == 0) break;
            (void)send_all(fd, out, n);
        }
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
        for (;;) {
            int rc = recv(fd, (char *)tmp, sizeof(tmp), 0);
            if (rc <= 0) break;
            (void)ssh_server_feed(&srv, tmp, (UINT32)rc);
            for (;;) {
                UINT32 n = ssh_server_drain(&srv, out, sizeof(out));
                if (n == 0) break;
                if (send_all(fd, out, n) != 0) break;
            }
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    UINT32 port = 0;
    const char *port_file = NULL;
    const char *auth_pub_path = NULL;
    const char *password = NULL;
    const char *user = NULL;
    int max_conns = 1;
    int i;
    ssh_server_cfg_t cfg;
    UINT8 seed_src[32];
    sock_t ls;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#endif
    memset(&cfg, 0, sizeof(cfg));
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (UINT32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--port-file") == 0 && i + 1 < argc)
            port_file = argv[++i];
        else if (strcmp(argv[i], "--auth-pub") == 0 && i + 1 < argc)
            auth_pub_path = argv[++i];
        else if (strcmp(argv[i], "--password") == 0 && i + 1 < argc)
            password = argv[++i];
        else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc)
            user = argv[++i];
        else if (strcmp(argv[i], "--max-conns") == 0 && i + 1 < argc)
            max_conns = atoi(argv[++i]);
    }
    /* Demo host key: deterministic seed derived from a fixed label. The
     * production caller supplies a persisted 32-byte key seed instead. */
    memcpy(seed_src, "Novus OS SSH host key demo seed!", 32u);
    novus_rs_sha256(seed_src, 32u, cfg.host_seed);
    memset(&g_rng, 0, sizeof(g_rng));
    memcpy(g_rng.state, cfg.host_seed, 32u);
    g_rng.counter = 1u;

    if (auth_pub_path != NULL) {
        if (load_openssh_pub(auth_pub_path, cfg.auth_pub) != 0) {
            fprintf(stderr, "bad --auth-pub file\n");
            return 1;
        }
    }
    if (password != NULL) {
        size_t n = strlen(password);
        if (n > SSH_MAX_PASSWORD) n = SSH_MAX_PASSWORD;
        memcpy(cfg.password, password, n);
        cfg.password_len = (UINT32)n;
    }
    if (user != NULL) {
        size_t n = strlen(user);
        if (n > SSH_MAX_USER) n = SSH_MAX_USER;
        memcpy(cfg.username, user, n);
        cfg.username_len = (UINT32)n;
    }

    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == INVALID_SOCKET) return 1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "bind failed\n");
        return 1;
    }
    if (listen(ls, 4) != 0) {
        fprintf(stderr, "listen failed\n");
        return 1;
    }
    if (getsockname(ls, (struct sockaddr *)&addr, &alen) != 0) return 1;
    port = ntohs(addr.sin_port);
    if (port_file != NULL) {
        FILE *pf = fopen(port_file, "wb");
        if (pf) {
            fprintf(pf, "%u\n", port);
            fclose(pf);
        }
    }
    printf("READY 127.0.0.1 %u\n", port);
    fflush(stdout);

    for (i = 0; i < max_conns; i++) {
        sock_t fd = accept(ls, NULL, NULL);
        if (fd == INVALID_SOCKET) break;
        (void)serve_conn(fd, &cfg);
        close_sock(fd);
    }
    close_sock(ls);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
