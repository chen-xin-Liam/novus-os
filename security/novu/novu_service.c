/**
 * Novus OS - update service state machine + journal (see novu_service.h).
 */
#include "novu_service.h"
#include "novu_index.h"
#include "novu_queue.h"
#include "novu_verify.h"
#include "heap.h"
#include "kernel.h"
#include "net.h"
#include "net_http.h"
#include "vfs.h"
#include "vfs_mount.h"

static novu_service_t g_svc;

/* A CHECK has to end in an answer, and the answer can only come from a real
 * source. Two of them exist: packages staged in /updates (the local
 * channel) and an update server named in /etc/novu-server (host[:port]).
 * The scan itself reads files and drives TCP, so it cannot run in the timer
 * tick that raises the request - it runs from the first syscall entry after
 * the press, the same split the deferred shutdown uses. */
#define NOVU_SERVER_CONF "/etc/novu-server"
#define NOVU_LOCAL_DIR   "/updates"
#define NOVU_JOURNAL_PATH "/.novusfs/service-journal"
/* Same ceiling the install path uses for an in-memory package. */
#define NOVU_SVC_PACKAGE_MAX (1024u * 1024u)
/* The OS version a package must target (novu_apply.c keeps the same value). */
#define NOVU_SVC_OS_VERSION 1u

static UINT8  g_work_wanted; /* a CHECK was pressed and has not run yet */
static UINT8  g_dirty;       /* the in-memory state has not reached disk */

/* B-41: the CHECKING arm. Set when a check is requested, consumed by the
 * first sampling tick (which stamps the deadline), cleared as soon as the
 * state machine leaves CHECKING. Without it a machine with no network sat
 * in "检查中" for ever: request_check() is the only writer of that state and
 * the transport layer is the only thing that could leave it, so a probe that
 * never started (no DHCP lease) left the panel claiming work in progress. */
static UINT8  g_check_armed;
static UINT32 g_check_deadline;

#if NOVUS_HTTPS_E2E_PROBE
/* One-shot kernel-side HTTPS end-to-end probe (gated by the E2E make flag).
 * Driven by the scheduler tick after DHCP binds and the cabundle is loaded,
 * so a real updatesrv over QEMU user-net can be joint-debugged from the
 * serial log. The probe performs no writes: it only fetches the update index
 * and reports the result. */
static UINT8 g_e2e_buf[NET_HTTP_MAX];
static int  g_e2e_done;
static UINT32 g_e2e_tries;
#define NOVU_E2E_MAX_TRIES 3u
static UINT32 put_dec(char *b, UINT32 cap, UINT32 pos, UINT32 v); /* defined below */

/* Returns 1 on success (probe is finished), 0 on a transient failure that
 * should be retried after the TCP session frees up. */
static int novu_e2e_probe(void) {
    int n = https_get(NET_IP(10, 0, 2, 2), 8443, "10.0.2.2", "/v1/updates",
                      0, g_e2e_buf, sizeof(g_e2e_buf));
    if (n > 0) {
        char msg[64];
        UINT32 pos = 0;
        const char *p = "[E2E] OK len=";
        while (*p != 0 && pos < sizeof(msg) - 1) msg[pos++] = *p++;
        pos = put_dec(msg, sizeof(msg), pos, (UINT32)n);
        msg[pos] = 0;
        kputs(msg);
        kputs("\n");
        {
            UINT32 i = 0, lp = 0;
            char line[128];
            while (i < (UINT32)n && lp < sizeof(line) - 1u &&
                   g_e2e_buf[i] != '\r' && g_e2e_buf[i] != '\n') {
                line[lp++] = (char)g_e2e_buf[i++];
            }
            line[lp] = 0;
            kputs(line);
            kputs("\n");
        }
    } else {
        kputs("[E2E] FAIL: https_get returned ");
        {
            char msg[16];
            UINT32 pos = 0;
            const char *p = "[E2E] FAIL: https_get returned ";
            while (*p != 0 && pos < sizeof(msg) - 1) msg[pos++] = *p++;
            pos = put_dec(msg, sizeof(msg), pos, (UINT32)(-n));
            msg[pos] = 0;
            kputs(msg);
            kputs("\n");
        }
        return 0;
    }
    g_e2e_done = 1;
    return 1;
}
#endif

void novu_service_init(UINT32 now) {
    __builtin_memset(&g_svc, 0, sizeof(g_svc));
    g_svc.state = NOVU_SVC_IDLE;
    g_svc.last_tick = now;
    g_work_wanted = 0;
    g_dirty = 0;
}

void novu_service_tick(UINT32 now) {
    if (now - g_svc.last_tick < NOVU_TICK_INTERVAL) {
        return;
    }
    g_svc.last_tick = now;

#if NOVUS_HTTPS_E2E_PROBE
    /* Kernel-side end-to-end probe. The kernel TCP stack has ONE session,
     * shared with the NCSI connectivity check. If the HTTPS probe starts
     * while NCSI is still in DNS/TCP/HTTP, the two jobs overwrite each
     * other's receive buffer and the certificate message arrives corrupt.
     * Wait for NCSI to latch a terminal verdict AND for the session to be
     * free, then run (with a bounded retry for transient failures). */
    if (!g_e2e_done && net_dhcp_state() == NET_DHCP_BOUND &&
        net_http_ready() && g_e2e_tries < NOVU_E2E_MAX_TRIES) {
        int ncsi = net_ncsi_status();
        int ncsi_done = (ncsi == NET_NCSI_OK ||
                         ncsi == NET_NCSI_FAIL_LINK ||
                         ncsi == NET_NCSI_FAIL_DNS ||
                         ncsi == NET_NCSI_FAIL_TCP ||
                         ncsi == NET_NCSI_FAIL_HTTP ||
                         ncsi == NET_NCSI_FAIL_TIMEOUT);
        int phase = net_tcp_phase();
        if (ncsi_done && (phase == NET_TCP_IDLE || phase == NET_TCP_CLOSED ||
                          phase == NET_TCP_FAIL)) {
            g_e2e_tries++;
            kputs("[E2E] link up, cabundle ready: starting HTTPS probe\n");
            (void)novu_e2e_probe();
        }
    }
#endif

    /* A real poll (local scan / HTTPS index refresh) is enqueued by the
     * transport layer; the state machine itself only bounds the rate. */
    if (g_svc.state == NOVU_SVC_IDLE) {
        /* idle: nothing to do this sample */
    } else if (g_svc.state == NOVU_SVC_CHECKING) {
        /* B-41: bound the wait. Armed on the first sample after the request,
         * then failed if nothing in the transport reported back in time. */
        if (!g_check_armed) {
            g_check_armed = 1;
            g_check_deadline = now + NOVU_CHECK_TIMEOUT;
        } else if (now >= g_check_deadline) {
            g_check_armed = 0;
            g_work_wanted = 0; /* the scan never got a task context */
            /* ERROR, not IDLE: "0 updates queued" would tell the user the
             * system is up to date, which a check that never ran cannot
             * know. The press is retryable from ERROR (see
             * novu_service_request_check). */
            g_svc.retry = NOVU_MAX_RETRY;
            g_svc.state = NOVU_SVC_ERROR;
            g_dirty = 1;
            kputs("[NOVU] check timed out, no answer from the update transport\n");
        }
    } else if (g_svc.state == NOVU_SVC_INSTALL) {
        if (g_svc.progress < 1000u) {
            g_svc.progress += 100u;
        }
        if (g_svc.progress >= 1000u) {
            g_svc.state = NOVU_SVC_IDLE;
            g_dirty = 1;
        }
    }
}

void novu_service_request_check(void) {
    /* B-41: a press has to be able to retry after a failure. Refusing
     * outside IDLE meant that once the service had reached ERROR the button
     * on the update page was dead until the machine rebooted. */
    if (g_svc.state == NOVU_SVC_IDLE || g_svc.state == NOVU_SVC_ERROR) {
        g_svc.state = NOVU_SVC_CHECKING;
        g_svc.progress = 0;
        g_svc.retry = 0;
        g_check_armed = 0;
        g_work_wanted = 1;
        g_dirty = 1;
        kputs("[NOVU] check requested\n");
    }
}

/* ---- the work the check actually does -------------------------------- */

static UINT32 svc_u32(const char *p) {
    UINT32 v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10u + (UINT32)(*p - '0'); p++; }
    return v;
}

static int svc_hex8(const char *p, UINT8 *out) {
    UINT32 i;
    for (i = 0; i < 8u; i++) {
        UINT8 hi, lo;
        char a = p[i * 2u], b = p[i * 2u + 1u];
        if (a >= '0' && a <= '9') hi = (UINT8)(a - '0');
        else if (a >= 'a' && a <= 'f') hi = (UINT8)(a - 'a' + 10);
        else if (a >= 'A' && a <= 'F') hi = (UINT8)(a - 'A' + 10);
        else return -1;
        if (b >= '0' && b <= '9') lo = (UINT8)(b - '0');
        else if (b >= 'a' && b <= 'f') lo = (UINT8)(b - 'a' + 10);
        else if (b >= 'A' && b <= 'F') lo = (UINT8)(b - 'A' + 10);
        else return -1;
        out[i] = (UINT8)((hi << 4) | lo);
    }
    return 0;
}

/* One verified package becomes one index record. Verification is the same
 * call the install path makes, so a package that lands here is installable
 * - the check never queues something that would fail later. */
static int svc_add_package(const char *path) {
    vfs_fs_t *fs = vfs_root();
    novus_update_header_t h;
    novus_index_record_t rec;
    UINT32 ino, name_at = 0, i;
    UINT64 size;
    UINT16 mode;
    UINT8 *pkg;
    int rc = -1;

    if (fs == 0 || path == 0) return -1;
    for (i = 0; path[i] != 0; i++) {
        if (path[i] == '/') name_at = i + 1u;
    }
    ino = vfs_lookup_path(fs, path);
    if (ino == 0 || fs->stat(fs, ino, &size, &mode) != 0 ||
        mode != VFS_MODE_FILE || size < sizeof(h) ||
        size > NOVU_SVC_PACKAGE_MAX) {
        return -1;
    }
    pkg = kmalloc(size);
    if (pkg == NULL) return -1;
    if (fs->read(fs, ino, 0, pkg, (UINT32)size) == (INT64)size &&
        novu_verify(pkg, size, novu_update_root_pubkey(), NOVU_SVC_OS_VERSION,
                    &h) == 0) {
        __builtin_memset(&rec, 0, sizeof(rec));
        __builtin_memcpy(rec.uuid, h.patch_uuid_bin, sizeof(rec.uuid));
        rec.type = h.file_type;
        rec.level = h.update_level;
        rec.state = 0u; /* detected */
        rec.after_ver = h.ver_major;
        rec.before_ver = h.target_os_ver;
        for (i = 0; i < sizeof(rec.name) - 1u && path[name_at + i] != 0; i++) {
            rec.name[i] = path[name_at + i];
        }
        if (novu_index_add(&rec) >= 0) {
            /* The priority queue is what "defer" and "ignore" address: both
             * syscalls (trap.c) look the package up by uuid and return without
             * a word when it is absent. Nothing ever added to it, so on a real
             * machine every "later" and every "skip this one" was a no-op that
             * the panel still reported as accepted. Adding the verified package
             * here is what gives those two operations an entry to act on; the
             * call de-duplicates by uuid, so a repeated CHECK does not grow the
             * table. */
            (void)novu_queue_add(&h, path, rec.name);
            rc = 0;
        }
    }
    kfree(pkg);
    return rc;
}

typedef struct {
    UINT32 found;
    UINT32 verified;
} svc_scan_t;

static void svc_scan_cb(void *arg, UINT32 ino, const char *name) {
    svc_scan_t *s = (svc_scan_t *)arg;
    char path[VFS_PATH_MAX];
    UINT32 i = 0, n = 0;

    (void)ino;
    if (name == 0) return;
    while (name[n] != 0 && n < VFS_NAME_MAX) n++;
    if (n < 6u || name[n - 5u] != '.' ||
        (name[n - 4u] | 0x20) != 'n' || (name[n - 3u] | 0x20) != 'o' ||
        (name[n - 2u] | 0x20) != 'v' || (name[n - 1u] | 0x20) != 'u') {
        return; /* not a package */
    }
    while (NOVU_LOCAL_DIR[i] != 0 && i + 1u < sizeof(path)) {
        path[i] = NOVU_LOCAL_DIR[i];
        i++;
    }
    if (i + 1u >= sizeof(path)) return;
    path[i++] = '/';
    for (n = 0; name[n] != 0 && i + 1u < sizeof(path); n++) {
        path[i++] = name[n];
    }
    path[i] = 0;
    s->found++;
    if (svc_add_package(path) == 0) s->verified++;
}

/* Local channel: everything staged in /updates. Returns the number of
 * packages that verified, or -1 when the directory does not exist (so the
 * caller can tell "nothing staged" from "nothing to look at"). */
static INT32 svc_scan_local(void) {
    vfs_fs_t *fs = vfs_root();
    svc_scan_t scan;
    UINT32 ino;
    UINT16 mode;

    if (fs == 0) return -1;
    ino = vfs_lookup_path(fs, NOVU_LOCAL_DIR);
    if (ino == 0 || fs->stat(fs, ino, NULL, &mode) != 0 ||
        mode != VFS_MODE_DIR) {
        return -1;
    }
    __builtin_memset(&scan, 0, sizeof(scan));
    if (fs->readdir(fs, ino, svc_scan_cb, &scan) != 0) return -1;
    kputs("[NOVU] local scan: ");
    kputs_hex((UINT64)scan.found);
    kputs(" package(s), ");
    kputs_hex((UINT64)scan.verified);
    kputs(" verified\n");
    return (INT32)scan.verified;
}

/* Minimal reader for the update server's JSON table: one record per
 * "uuid"/"name"/"level" triple, which is the whole of what the index needs
 * from a listing. Anything unparseable is skipped, not guessed. */
static UINT32 svc_parse_index(const char *body, UINT32 len) {
    const char *p = body;
    const char *end = body + len;
    UINT32 added = 0;

    while (p < end) {
        const char *u = p;
        const char *q;
        novus_index_record_t rec;
        UINT8 uuid[8];

        while (u + 7 < end && __builtin_memcmp(u, "\"uuid\"", 6) != 0) u++;
        if (u + 7 >= end) break;
        q = u + 6;
        while (q < end && *q != '"') q++;
        if (q + 1 >= end) break;
        q++; /* opening quote of the value */
        if (q + 16 > end || svc_hex8(q, uuid) != 0) { p = q; continue; }
        __builtin_memset(&rec, 0, sizeof(rec));
        __builtin_memcpy(rec.uuid, uuid, sizeof(rec.uuid));
        rec.state = 0u;
        /* name and level follow in the same object */
        {
            const char *r = q + 16;
            while (r + 7 < end && __builtin_memcmp(r, "\"name\"", 6) != 0) {
                if (*r == '}') break;
                r++;
            }
            if (r + 7 < end && __builtin_memcmp(r, "\"name\"", 6) == 0) {
                UINT32 i = 0;
                const char *v = r + 6;
                while (v < end && *v != '"') v++;
                if (v < end) {
                    v++;
                    while (v < end && *v != '"' && i + 1u < sizeof(rec.name)) {
                        rec.name[i++] = *v++;
                    }
                }
            }
            r = q + 16;
            while (r + 8 < end && __builtin_memcmp(r, "\"level\"", 7) != 0) {
                if (*r == '}') break;
                r++;
            }
            if (r + 8 < end && __builtin_memcmp(r, "\"level\"", 7) == 0) {
                const char *v = r + 7;
                while (v < end && (*v == ' ' || *v == ':')) v++;
                rec.level = (UINT8)svc_u32(v);
            }
        }
        if (novu_index_add(&rec) >= 0) added++;
        p = q + 1;
    }
    return added;
}

/* Remote channel: /etc/novu-server holds host[:port]. Without that file
 * there is no server to ask, which is a configuration state, not a failure
 * of the check. */
static INT32 svc_fetch_index(void) {
    vfs_fs_t *fs = vfs_root();
    static UINT8 buf[NET_HTTP_MAX];
    char conf[64];
    char host[64];
    char path[64];
    UINT32 ino, i = 0, n = 0;
    UINT64 size;
    UINT16 mode;
    UINT16 port = 443u;
    UINT32 ip = 0;
    int rc;

    if (fs == 0) return -1;
    ino = vfs_lookup_path(fs, NOVU_SERVER_CONF);
    if (ino == 0 || fs->stat(fs, ino, &size, &mode) != 0 ||
        mode != VFS_MODE_FILE || size == 0u || size >= sizeof(conf)) {
        return -1;
    }
    if (fs->read(fs, ino, 0, conf, (UINT32)size) != (INT64)size) return -1;
    conf[size] = 0;
    while (n < sizeof(host) - 1u && conf[i] != 0 && conf[i] != ':' &&
           conf[i] != '\n' && conf[i] != '\r') {
        host[n++] = conf[i++];
    }
    host[n] = 0;
    if (n == 0u) return -1;
    if (conf[i] == ':') {
        i++;
        { UINT32 v = svc_u32(conf + i); if (v != 0u && v < 65536u) port = (UINT16)v; }
    }
    if (net_http_ready() == 0 || net_dhcp_state() != NET_DHCP_BOUND) {
        kputs("[NOVU] no network or no cabundle: remote check skipped\n");
        return -1;
    }
    /* IPv4 literal only, same rule as SYS_HTTPS: name resolution would need
     * a blocking DNS wait here. */
    {
        UINT32 part = 0, dots = 0;
        int ok = 1;
        for (i = 0; host[i] != 0; i++) {
            char c = host[i];
            if (c >= '0' && c <= '9') {
                part = part * 10u + (UINT32)(c - '0');
                if (part > 255u) { ok = 0; break; }
            } else if (c == '.') {
                ip |= part << (8u * dots);
                part = 0;
                dots++;
            } else { ok = 0; break; }
        }
        if (!ok || dots != 3u) {
            kputs("[NOVU] update server is not an IPv4 literal; skipped\n");
            return -1;
        }
        ip |= part << 24;
    }
    {
        UINT32 k = 0;
        const char *p = "/v1/updates";
        while (p[k] != 0 && k + 1u < sizeof(path)) { path[k] = p[k]; k++; }
        path[k] = 0;
    }
    rc = https_get(ip, port, host, path, 0u, buf, sizeof(buf));
    if (rc <= 0) {
        kputs("[NOVU] remote index fetch failed\n");
        return -1;
    }
    {
        UINT32 added = svc_parse_index((const char *)buf, (UINT32)rc);
        kputs("[NOVU] remote index: ");
        kputs_hex((UINT64)added);
        kputs(" record(s)\n");
        return (INT32)added;
    }
}

void novu_service_work(void) {
    if (g_work_wanted != 0u) {
        g_work_wanted = 0;
        if (g_svc.state == NOVU_SVC_CHECKING) {
            INT32 local = svc_scan_local();
            INT32 remote = -1;
            UINT8 answered = 0;

            if (net_http_ready() && net_dhcp_state() == NET_DHCP_BOUND) {
                remote = svc_fetch_index();
            }
            /* "answered" means a source was actually consulted, even if it
             * held nothing: /updates existed, or the server replied. Neither
             * one present means the machine has nowhere to ask - that is the
             * error the panel should show, not a silent timeout. */
            if (local >= 0 || remote >= 0) answered = 1;
            g_check_armed = 0;
            if (answered) {
                g_svc.state = NOVU_SVC_IDLE;
                g_svc.retry = 0;
                kputs("[NOVU] check done: ");
                kputs_hex((UINT64)novu_index_count());
                kputs(" update(s) known\n");
            } else {
                g_svc.retry = NOVU_MAX_RETRY;
                g_svc.state = NOVU_SVC_ERROR;
                kputs("[NOVU] check failed: no update source "
                      "(/updates missing, no server configured)\n");
            }
            g_dirty = 1;
        }
    }
    novu_service_persist();
}

void novu_service_persist(void) {
    vfs_fs_t *fs;
    char buf[128];
    INT32 n;

    if (g_dirty == 0u) return;
    fs = vfs_root();
    if (fs == 0 || !fs->persistent || fs->readonly) return;
    n = novu_service_journal_serialize(buf, sizeof(buf));
    if (n > 0 && vfs_write_file(fs, NOVU_JOURNAL_PATH, buf, (UINT32)n) == 0) {
        g_dirty = 0;
    }
}

void novu_service_restore(void) {
    vfs_fs_t *fs = vfs_root();
    char buf[128];
    UINT32 ino;
    UINT64 size;
    UINT16 mode;

    if (fs == 0) return;
    ino = vfs_lookup_path(fs, NOVU_JOURNAL_PATH);
    if (ino == 0) return;
    if (fs->stat(fs, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE ||
        size == 0u || size >= sizeof(buf)) {
        return;
    }
    if (vfs_read_file(fs, NOVU_JOURNAL_PATH, buf, (UINT32)size) != 0) return;
    if (novu_service_journal_parse(buf, (UINT32)size) == 0) {
        /* A machine that died mid-check must not come back claiming work is
         * in progress: no worker is running after a reboot. */
        if (g_svc.state == NOVU_SVC_CHECKING ||
            g_svc.state == NOVU_SVC_DOWNLOAD ||
            g_svc.state == NOVU_SVC_VERIFY ||
            g_svc.state == NOVU_SVC_INSTALL) {
            g_svc.state = NOVU_SVC_ERROR;
        }
        kputs("[NOVU] service journal restored\n");
    }
}

void novu_service_begin(const UINT8 *uuid, UINT8 level) {
    __builtin_memcpy(g_svc.uuid, uuid, 8);
    g_svc.level = level;
    g_svc.retry = 0;
    g_svc.step = 0;
    g_svc.progress = 0;
    g_check_armed = 0;
    g_svc.state = NOVU_SVC_DOWNLOAD;
}

void novu_service_set_state(UINT8 state) {
    g_svc.state = state;
    g_svc.progress = 0;
    g_check_armed = 0;
}

void novu_service_advance(UINT32 progress) {
    if (progress > 1000u) progress = 1000u;
    g_svc.progress = progress;
    if (progress >= 1000u && g_svc.state == NOVU_SVC_INSTALL) {
        g_svc.state = NOVU_SVC_IDLE;
    }
}

void novu_service_fail(void) {
    g_check_armed = 0;
    g_svc.retry++;
    if (g_svc.retry >= NOVU_MAX_RETRY) {
        g_svc.state = NOVU_SVC_ERROR;
    } else {
        g_svc.state = NOVU_SVC_IDLE;
    }
}

const novu_service_t *novu_service_get(void) {
    return &g_svc;
}

static char hexd(UINT8 x) {
    return (char)(x < 10 ? ('0' + x) : ('a' + (x - 10)));
}
static UINT8 hexval(char c) {
    if (c >= '0' && c <= '9') return (UINT8)(c - '0');
    if (c >= 'a' && c <= 'f') return (UINT8)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (UINT8)(c - 'A' + 10);
    return 0;
}
static UINT32 put_dec(char *b, UINT32 cap, UINT32 pos, UINT32 v) {
    char t[12];
    int k = 0;
    if (v == 0) { if (pos < cap) b[pos++] = '0'; return pos; }
    while (v > 0) { t[k++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (k > 0) { if (pos >= cap) break; b[pos++] = t[--k]; }
    return pos;
}
static UINT32 parse_dec(const char **pp) {
    UINT32 v = 0;
    while (**pp >= '0' && **pp <= '9') { v = v * 10u + (UINT32)(**pp - '0'); (*pp)++; }
    return v;
}

INT32 novu_service_journal_serialize(char *buf, UINT32 cap) {
    UINT32 pos = 0;
    UINT32 i;
    if (buf == (char *)0 || cap < 32) return 0;
    pos = put_dec(buf, cap, pos, g_svc.state);
    if (pos < cap) buf[pos++] = ' ';
    pos = put_dec(buf, cap, pos, g_svc.retry);
    if (pos < cap) buf[pos++] = ' ';
    for (i = 0; i < 8; i++) {
        if (pos + 1 >= cap) return 0;
        buf[pos++] = hexd((UINT8)(g_svc.uuid[i] >> 4));
        buf[pos++] = hexd((UINT8)(g_svc.uuid[i] & 0x0F));
    }
    if (pos < cap) buf[pos++] = ' ';
    pos = put_dec(buf, cap, pos, g_svc.level);
    if (pos < cap) buf[pos++] = ' ';
    pos = put_dec(buf, cap, pos, g_svc.step);
    if (pos < cap) buf[pos++] = ' ';
    pos = put_dec(buf, cap, pos, g_svc.progress);
    if (pos < cap) buf[pos++] = ' ';
    pos = put_dec(buf, cap, pos, g_svc.last_tick);
    if (pos < cap) buf[pos++] = '\n';
    if (pos < cap) buf[pos] = 0;
    return (INT32)pos;
}

INT32 novu_service_journal_parse(const char *buf, UINT32 len) {
    const char *p = buf;
    const char *end = buf + len;
    UINT32 i;
    __builtin_memset(&g_svc, 0, sizeof(g_svc));
    g_svc.state = (UINT8)parse_dec(&p);
    if (p < end && *p == ' ') p++;
    g_svc.retry = (UINT8)parse_dec(&p);
    if (p < end && *p == ' ') p++;
    for (i = 0; i < 8; i++) {
        if (p + 1 >= end) return -1;
        g_svc.uuid[i] = (UINT8)((hexval(p[0]) << 4) | hexval(p[1]));
        p += 2;
    }
    if (p < end && *p == ' ') p++;
    g_svc.level = (UINT8)parse_dec(&p);
    if (p < end && *p == ' ') p++;
    g_svc.step = parse_dec(&p);
    if (p < end && *p == ' ') p++;
    g_svc.progress = parse_dec(&p);
    if (p < end && *p == ' ') p++;
    g_svc.last_tick = parse_dec(&p);
    return 0;
}
