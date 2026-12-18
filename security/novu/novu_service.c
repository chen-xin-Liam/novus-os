/**
 * Novus OS - update service state machine + journal (see novu_service.h).
 */
#include "novu_service.h"
#include "novu_index.h"
#include "novu_queue.h"
#include "novu_verify.h"
#include "novu_apply.h"
#include "../../lib/novuslib_rs.h"
#include "heap.h"
#include "kernel.h"
#include "net.h"
#include "net_http.h"
#include "vfs.h"
#include "vfs_mount.h"

static novu_service_t g_svc;

#ifndef NOVU_REPO_HOST
#define NOVU_REPO_HOST "repo.novus-os.ryzn.pro"
#endif
#ifndef NOVU_REPO_PORT
#define NOVU_REPO_PORT NET_HTTP_PORT_TLS
#endif
#define NOVU_REPO_DIR "/os/stable"
#define NOVU_REPO_URL "https://" NOVU_REPO_HOST NOVU_REPO_DIR "/pkg/"
#define NOVU_LOCAL_DIR "/updates"
#define NOVU_JOURNAL_PATH "/.novusfs/service-journal"
#define NOVU_HTTP_HEADERS 4096u
#define NOVU_REMOTE_MAX 32u

typedef struct {
    novus_index_record_t rec;
    UINT32 size;
    UINT8 sha256[32];
} remote_pkg_t;

static remote_pkg_t g_remote[NOVU_REMOTE_MAX];
static UINT32 g_remote_count;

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
    g_remote_count = 0;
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
        size > NOVU_PACKAGE_MAX) {
        return -1;
    }
    pkg = kmalloc(size);
    if (pkg == NULL) return -1;
    if (fs->read(fs, ino, 0, pkg, (UINT32)size) == (INT64)size &&
        novu_verify(pkg, size, novu_update_root_pubkey(), NOVU_OS_VERSION,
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

/* Require an exact length-delimited, uncompressed response. */
static int response_body(UINT8 *buf, UINT32 len, UINT8 **body, UINT32 *size) {
    UINT32 at = 0, expected = 0;
    int have_length = 0;
    if (len < 17 || memcmp(buf, "HTTP/1.", 7) ||
        (buf[7] != '0' && buf[7] != '1') || memcmp(buf + 8, " 200 ", 5)) return -1;
    while (at + 1 < len && at < NOVU_HTTP_HEADERS &&
           (buf[at] != 13 || buf[at + 1] != 10)) at++;
    at += 2;
    while (at + 1 < len && at < NOVU_HTTP_HEADERS) {
        UINT32 end = at, colon, i;
        if (buf[at] == 13 && buf[at + 1] == 10) {
            at += 2;
            if (!have_length || expected != len - at) return -1;
            *body = buf + at;
            *size = expected;
            return 0;
        }
        while (end + 1 < len && end < NOVU_HTTP_HEADERS &&
               (buf[end] != 13 || buf[end + 1] != 10)) end++;
        if (end + 1 >= len || end >= NOVU_HTTP_HEADERS) return -1;
        for (colon = at; colon < end && buf[colon] != ':'; colon++) {
            UINT8 c = buf[colon];
            if (c >= 'A' && c <= 'Z') buf[colon] = (UINT8)(c + 'a' - 'A');
        }
        if (colon == at || colon == end || buf[at] <= ' ' || buf[colon - 1] <= ' ') return -1;
        i = colon + 1;
        while (i < end && (buf[i] == ' ' || buf[i] == 9)) i++;
        if (colon - at == 14 && !memcmp(buf + at, "content-length", 14)) {
            if (have_length || i == end) return -1;
            for (; i < end; i++) {
                if (buf[i] < '0' || buf[i] > '9' || expected > NOVU_PACKAGE_MAX / 10u)
                    return -1;
                expected = expected * 10u + buf[i] - '0';
            }
            have_length = 1;
        } else if ((colon - at == 17 && !memcmp(buf + at, "transfer-encoding", 17)) ||
                   (colon - at == 16 && !memcmp(buf + at, "content-encoding", 16))) {
            return -1;
        }
        at = end + 2;
    }
    return -1;
}

static void json_space(const char **p, const char *end) {
    while (*p < end && (**p == ' ' || **p == 9 || **p == 10 || **p == 13)) ++*p;
}

static int json_take(const char **p, const char *end, char token) {
    json_space(p, end);
    if (*p == end || **p != token) return 0;
    ++*p;
    return 1;
}

static int json_text(const char **p, const char *end, char *out, UINT32 cap) {
    UINT32 i = 0;
    if (!json_take(p, end, 34)) return 0;
    while (*p < end && **p != 34) {
        if ((UINT8)**p < 32 || (UINT8)**p >= 127 || **p == 92 || i + 1 >= cap) return 0;
        out[i++] = *(*p)++;
    }
    out[i] = 0;
    return *p < end && *(*p)++ == 34;
}

static int json_num(const char **p, const char *end, UINT64 *out) {
    UINT64 v = 0;
    json_space(p, end);
    if (*p == end || **p < '0' || **p > '9') return 0;
    if (**p == '0' && end - *p > 1 && (*p)[1] >= '0' && (*p)[1] <= '9') return 0;
    while (*p < end && **p >= '0' && **p <= '9') {
        UINT32 d = (UINT32)(*(*p)++ - '0');
        if (v > (~(UINT64)0 - d) / 10u) return 0;
        v = v * 10u + d;
    }
    *out = v;
    return 1;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static UINT32 svc_len(const char *s) {
    UINT32 len = 0;
    while (s[len]) len++;
    return len;
}

static int svc_cmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (UINT8)*a - (UINT8)*b;
}

static int json_hex(const char *s, UINT8 *out, UINT32 size) {
    if (svc_len(s) != 2u * size) return 0;
    for (UINT32 i = 0; i < size; i++) {
        int hi = hex_value(*s++), lo = hex_value(*s++);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (UINT8)((hi << 4) | lo);
    }
    return 1;
}

static const char *const remote_suffix[] = {".novu", ".npth", ".apth", ".hotpth"};

static int remote_record(const char **p, const char *end, remote_pkg_t *pkg) {
    static const char *const fields[] = {
        "uuid", "name", "type", "level", "size", "sha256", "url", "published_at"
    };
    char key[24], text[160], url[160] = {0};
    UINT32 seen = 0;
    UINT64 n;
    UINT8 uuid[8];
    *pkg = (remote_pkg_t){0};
    if (!json_take(p, end, '{')) return 0;
    do {
        UINT32 field;
        if (!json_text(p, end, key, sizeof(key)) || !json_take(p, end, ':')) return 0;
        for (field = 0; field < 8 && svc_cmp(key, fields[field]); field++) {}
        if (field == 8 || (seen & (1u << field))) return 0;
        seen |= 1u << field;
        switch (field) {
        case 0:
            if (!json_text(p, end, text, sizeof(text)) || !json_hex(text, pkg->rec.uuid, 8)) return 0;
            break;
        case 1:
            if (!json_text(p, end, pkg->rec.name, sizeof(pkg->rec.name))) return 0;
            break;
        case 5:
            if (!json_text(p, end, text, sizeof(text)) || !json_hex(text, pkg->sha256, 32)) return 0;
            break;
        case 6:
            if (!json_text(p, end, url, sizeof(url))) return 0;
            break;
        default:
            if (!json_num(p, end, &n)) return 0;
            if (field == 2) {
                if (n > NOVU_TYPE_HOT_PATCH) return 0;
                pkg->rec.type = (UINT8)n;
            } else if (field == 3) {
                if (n > UPDATE_LVL_DEV) return 0;
                pkg->rec.level = (UINT8)n;
            } else if (field == 4) {
                if (n < sizeof(novus_update_header_t) + NOVUS_ED25519_SIG_LEN || n > NOVU_PACKAGE_MAX)
                    return 0;
                pkg->size = (UINT32)n;
            }
            break;
        }
    } while (json_take(p, end, ','));
    if (seen != 255 || !json_take(p, end, '}')) return 0;
    if (svc_len(pkg->rec.name) != 16 + svc_len(remote_suffix[pkg->rec.type]) ||
        svc_cmp(pkg->rec.name + 16, remote_suffix[pkg->rec.type])) return 0;
    memcpy(text, pkg->rec.name, 16);
    text[16] = 0;
    return json_hex(text, uuid, 8) && !memcmp(uuid, pkg->rec.uuid, 8) &&
           svc_len(url) >= sizeof(NOVU_REPO_URL) - 1 &&
           !memcmp(url, NOVU_REPO_URL, sizeof(NOVU_REPO_URL) - 1) &&
           !svc_cmp(url + sizeof(NOVU_REPO_URL) - 1, pkg->rec.name);
}

static int remote_table(const UINT8 *body, UINT32 len, remote_pkg_t *out, UINT32 *count) {
    const char *p = (const char *)body, *end = p + len;
    UINT32 seen = 0, n = 0;
    char key[24];
    if (!json_take(&p, end, '{')) return -1;
    do {
        UINT32 field;
        UINT64 v;
        if (!json_text(&p, end, key, sizeof(key)) || !json_take(&p, end, ':')) return -1;
        if (!svc_cmp(key, "version")) field = 1;
        else if (!svc_cmp(key, "generated_at")) field = 2;
        else if (!svc_cmp(key, "updates")) field = 4;
        else return -1;
        if (seen & field) return -1;
        seen |= field;
        if (field != 4) {
            if (!json_num(&p, end, &v) || (field == 1 && v != 1)) return -1;
            continue;
        }
        if (!json_take(&p, end, '[')) return -1;
        if (json_take(&p, end, ']')) continue;
        do {
            if (n == NOVU_REMOTE_MAX || !remote_record(&p, end, &out[n])) return -1;
            for (UINT32 i = 0; i < n; i++)
                if (!memcmp(out[i].rec.uuid, out[n].rec.uuid, 8)) return -1;
            n++;
        } while (json_take(&p, end, ','));
        if (!json_take(&p, end, ']')) return -1;
    } while (json_take(&p, end, ','));
    if (!json_take(&p, end, '}')) return -1;
    json_space(&p, end);
    if (seen != 7 || p != end) return -1;
    *count = n;
    return 0;
}

static UINT32 remote_resolve(void) {
    UINT32 ip;
    UINT64 now, start, kick = 0;
    int phase = net_tcp_phase();
    UINT32 ncsi = (UINT32)net_ncsi_status();
    if (!net_http_ready() || net_cfg()->ip == 0u ||
        phase == NET_TCP_WAIT || phase == NET_TCP_OPEN ||
        (ncsi >= NET_NCSI_DNS && ncsi <= NET_NCSI_HTTP) || net_dns_status() == 1)
        return 0;
    if (net_host_addr(NOVU_REPO_HOST, &ip)) return ip;
    if (net_dns_resolve(NOVU_REPO_HOST) != 0) return 0;
    start = cpu_uptime_us();
    while (net_dns_status() == 1) {
        now = cpu_uptime_us();
        if (now - start >= 5000000u) return 0;
        net_tick();
        if (net_dns_status() == 1 && now >= kick) {
            (void)net_dns_kick();
            kick = now + 250000u;
        }
    }
    return net_dns_status() == 2 ? net_dns_addr() : 0;
}

static INT32 svc_fetch_index(void) {
    static UINT8 buf[NET_HTTP_MAX];
    static remote_pkg_t fresh[NOVU_REMOTE_MAX];
    UINT8 *body;
    UINT32 ip = remote_resolve(), len, count;
    int rc;
    if (!ip) return -1;
    rc = https_get(ip, NOVU_REPO_PORT, NOVU_REPO_HOST, NOVU_REPO_DIR "/latest.json",
                   0, buf, sizeof(buf));
    if (rc <= 0 || response_body(buf, (UINT32)rc, &body, &len) != 0 ||
        remote_table(body, len, fresh, &count) != 0) return -1;
    for (UINT32 i = 0; i < g_remote_count; i++) novu_index_remove(g_remote[i].rec.uuid);
    g_remote_count = count;
    memcpy(g_remote, fresh, count * sizeof(fresh[0]));
    for (UINT32 i = 0; i < count; i++) {
        if (novu_apply_active_uuid(g_remote[i].rec.uuid)) g_remote[i].rec.state = 3;
        g_remote[i].rec.reserved[0] = (UINT8)novu_release_key_ready();
        (void)novu_index_add(&g_remote[i].rec);
    }
    kputs("[NOVU] stable index loaded\n");
    return (INT32)count;
}

INT32 novu_service_install_remote(const UINT8 uuid[8]) {
    remote_pkg_t *entry = NULL;
    UINT32 ip, len, cap, prefix = sizeof(NOVU_REPO_DIR "/pkg/") - 1;
    UINT8 *resp, *pkg, hash[32];
    char path[sizeof(NOVU_REPO_DIR "/pkg/") + sizeof(g_remote[0].rec.name)];
    novus_update_header_t header;
    INT32 rc;

    if (!novu_apply_ready() || !novu_release_key_ready()) return NOVU_APPLY_EDENY;
    if (g_svc.state != NOVU_SVC_IDLE && g_svc.state != NOVU_SVC_ERROR) return NOVU_APPLY_EDENY;
    for (UINT32 i = 0; i < g_remote_count; i++)
        if (!memcmp(g_remote[i].rec.uuid, uuid, 8)) { entry = &g_remote[i]; break; }
    if (!entry) return NOVU_APPLY_EMISMATCH;
    if (novu_apply_active_uuid(uuid)) return 0;
    cap = entry->size + NOVU_HTTP_HEADERS + 1;
    resp = kmalloc(cap);
    if (!resp) return NOVU_APPLY_EFULL;
    novu_service_begin(uuid, entry->rec.level);
    memcpy(path, NOVU_REPO_DIR "/pkg/", prefix);
    memcpy(path + prefix, entry->rec.name, svc_len(entry->rec.name) + 1);
    ip = remote_resolve();
    rc = ip ? https_get(ip, NOVU_REPO_PORT, NOVU_REPO_HOST, path, 0, resp, cap) : -1;
    if (rc <= 0 || response_body(resp, (UINT32)rc, &pkg, &len) != 0 || len != entry->size) {
        rc = NOVU_APPLY_EIO;
        goto done;
    }
    novu_service_set_state(NOVU_SVC_VERIFY);
    novus_rs_sha256(pkg, len, hash);
    if (memcmp(hash, entry->sha256, 32) ||
        novu_verify(pkg, len, novu_update_root_pubkey(), NOVU_OS_VERSION, &header) != 0 ||
        memcmp(header.patch_uuid_bin, uuid, 8) || header.remote_support != 1 ||
        header.file_type != entry->rec.type || header.update_level != entry->rec.level) {
        rc = NOVU_APPLY_EVERIFY;
        goto done;
    }
    novu_service_set_state(NOVU_SVC_INSTALL);
    rc = novu_apply_buffer(pkg, len);
    if (rc == 0) {
        entry->rec.state = 3;
        (void)novu_index_set_state(uuid, 3);
        kputs("[NOVU] stable package installed\n");
    }
done:
    kfree(resp);
    novu_service_set_state(rc == 0 ? NOVU_SVC_IDLE : NOVU_SVC_ERROR);
    return rc;
}

void novu_service_work(void) {
    if (g_work_wanted != 0u) {
        g_work_wanted = 0;
        if (g_svc.state == NOVU_SVC_CHECKING) {
            INT32 local = svc_scan_local();
            INT32 remote = svc_fetch_index();
            UINT8 answered = 0;

            /* An empty local directory cannot disguise a failed online check. */
            if (local > 0 || remote >= 0) answered = 1;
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
                kputs("[NOVU] stable index unavailable\n");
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
