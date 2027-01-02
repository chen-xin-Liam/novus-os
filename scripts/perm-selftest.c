/* Host-side regression for the unified runtime permission subsystem.
 *
 * Compiles the real kernel/perm.c against tiny stubs (VFS, apps, scheduler)
 * and checks:
 *   - prompt/status/entry ABI sizes and permission/op mapping;
 *   - request -> poll -> decide for allow-once / always / deny-once / deny-always;
 *   - multi-bit requests and already-granted bits;
 *   - policy persistence across simulated reboots, whole-file validation and
 *     fallback to "ask" on any corruption, non-persistent roots never write;
 *   - prompt reuse, cancellation, queue limit eviction and pending isolation;
 *   - the automatic service gate: trusted bypass, no-GUI refusal, dialog kick,
 *     periodic re-kick, allow/deny decisions and 30 s timeout cancellation;
 *   - list / revoke / UID release session cleanup.
 *
 * Build/run: scripts/perm-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "perm.h"
#ifdef SYS_OPEN
#undef SYS_OPEN
#endif
#include "svc.h"
#include "nvus_paths.h"
#include "vfs.h"

static vfs_fs_t g_fake_fs;
static UINT8    g_file[8192];
static UINT32   g_file_len;
static int      g_present;
static int      g_persistent = 1;
static int      g_write_fail;
static UINT32   g_writes;
static UINT32   g_mkdirs;

static UINT64   g_ticks;
static UINT32   g_yields;
static UINT32   g_apps_count = 1;
static UINT32   g_launches;
static char     g_last_launch[32];
static int      g_auto_decision = -1;
static UINT32   g_auto_delay;
static UINT32   g_yield_decisions;
static UINT32   g_seen_prompt_id;

static UINT32 checks;
static UINT32 failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

vfs_fs_t *vfs_root(void) { return &g_fake_fs; }
int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_PERM_FILE) != 0) {
    return -1;
  }
  if (!g_present || len != sizeof(perm_policy_file_t) || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_PERM_FILE) != 0) {
    return -1;
  }
  if (g_write_fail || len != sizeof(perm_policy_file_t) ||
      len > sizeof(g_file)) {
    return -1;
  }
  memcpy(g_file, buf, len);
  g_file_len = len;
  g_present = 1;
  g_writes++;
  return 0;
}

int vfs_mkdir_path(vfs_fs_t *fs, const char *path) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_PERM_DIR) != 0) {
    return -1;
  }
  g_mkdirs++;
  return 0;
}

UINT32 apps_count(void) { return g_apps_count; }

int apps_defer_launch(const char *name) {
  UINT32 i = 0u;
  if (name == NULL) return -1;
  while (name[i] != '\0' && i + 1u < sizeof(g_last_launch)) {
    g_last_launch[i] = name[i];
    i++;
  }
  g_last_launch[i] = '\0';
  g_launches++;
  return 0;
}

UINT64 sched_ticks(void) { return g_ticks; }

void sched_yield(void) {
  user_perm_prompt_t p;
  g_yields++;
  g_ticks += 10u;
  if (perm_prompt_poll(&p) == 1) {
    g_seen_prompt_id = p.id;
    if (g_auto_decision >= 0) {
      if (g_auto_delay == 0u) {
        (void)perm_decide(p.id, (UINT32)g_auto_decision);
        g_auto_decision = -1;
        g_yield_decisions++;
      } else {
        g_auto_delay--;
      }
    }
  }
}

static void reset_runtime(void) {
  g_writes = 0;
  g_mkdirs = 0;
  g_write_fail = 0;
  g_ticks = 0;
  g_yields = 0;
  g_apps_count = 1;
  g_launches = 0;
  g_last_launch[0] = '\0';
  g_auto_decision = -1;
  g_auto_delay = 0;
  g_yield_decisions = 0;
  g_seen_prompt_id = 0;
}

static void clear_medium(int persistent) {
  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  memset(g_file, 0, sizeof(g_file));
  g_file_len = 0;
  g_present = 0;
  g_persistent = persistent;
}

static void fresh(int persistent) {
  clear_medium(persistent);
  reset_runtime();
  perm_init();
}

static void reboot(void) {
  reset_runtime();
  perm_init();
}

static UINT32 pending_count(void) {
  UINT32 n = 0u;
  user_perm_prompt_t p;
  while (perm_prompt_poll(&p) == 1) {
    n++;
    (void)perm_decide(p.id, PERM_DECISION_DENY_ONCE);
  }
  return n;
}

static void test_abi_and_mapping(void) {
  CHECK(sizeof(user_perm_prompt_t) == 96u);
  CHECK(sizeof(user_perm_status_t) == 16u);
  CHECK(sizeof(user_perm_entry_t) == 20u);
  CHECK(sizeof(perm_policy_file_t) == 1288u);
  CHECK(strcmp(perm_kind_name(PERM_FILE), "file") == 0);
  CHECK(strcmp(perm_kind_name(PERM_NET), "network") == 0);
  CHECK(strcmp(perm_kind_name(PERM_CAMERA), "camera") == 0);
  CHECK(strcmp(perm_kind_name(0u), "unknown") == 0);
  CHECK(strcmp(perm_kind_name(0x80u), "unknown") == 0);

  CHECK(perm_bit_for_op(SYS_OPEN) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_READ) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_FWRITE) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_OPENDIR) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_RMDIR) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_MKDIR) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_TRUNCATE) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_STATFS) == PERM_FILE);
  CHECK(perm_bit_for_op(SYS_HTTPS) == PERM_NET);
  CHECK(perm_bit_for_op(SYS_NETPROTO) == PERM_NET);
  CHECK(perm_bit_for_op(SYS_FTPD) == PERM_NET);
  CHECK(perm_bit_for_op(SYS_SMBD) == PERM_NET);
  CHECK(perm_bit_for_op(SYS_PERM) == 0u);
  CHECK(perm_bit_for_op(SYS_GETPID) == 0u);
  CHECK(SYS_PERM == 90u);

  CHECK(perm_trusted_name("permdlg") == 1);
  CHECK(perm_trusted_name("dwm") == 1);
  CHECK(perm_trusted_name("session") == 1);
  CHECK(perm_trusted_name("setup") == 1);
  CHECK(perm_trusted_name("oobe") == 1);
  CHECK(perm_trusted_name("novusd") == 1);
  CHECK(perm_trusted_name("nsh") == 1);
  CHECK(perm_trusted_name("taskbar") == 1);
  CHECK(perm_trusted_name("browser") == 0);
  CHECK(perm_trusted_name("fileman") == 0);
  CHECK(perm_trusted_name(NULL) == 0);
}

static void test_status_and_fresh(void) {
  user_perm_status_t st;
  UINT32 id = 77u;

  fresh(1);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.allowed == 0u);
  CHECK(st.trusted == 0u);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(st.state[1] == PERM_STATE_ASK);
  CHECK(st.state[2] == PERM_STATE_ASK);
  CHECK(st.state[3] == 0u);

  CHECK(perm_status(11u, "dwm", &st) == 0);
  CHECK(st.trusted == 1u);
  CHECK(st.allowed == 0u);

  CHECK(perm_status(0u, "kernel", &st) == 0);
  CHECK(st.allowed == PERM_ALL);
  CHECK(st.trusted == 1u);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(st.state[2] == PERM_STATE_GRANTED_ALWAYS);

  CHECK(perm_status((uid_t)UID_MAX, "browser", &st) == -1);
  CHECK(perm_status(10u, "browser", NULL) == -1);

  CHECK(perm_request(10u, NULL, PERM_FILE, "x", &id) == PERM_REQ_INVALID);
  CHECK(id == 0u);
  CHECK(perm_request(10u, "browser", 0u, "x", &id) == PERM_REQ_INVALID);
  CHECK(perm_request(10u, "browser", 0x08u, "x", &id) == PERM_REQ_INVALID);
  CHECK(perm_request((uid_t)UID_MAX, "browser", PERM_FILE, "x", &id) ==
        PERM_REQ_INVALID);
  CHECK(perm_request(0u, "kernel", PERM_FILE, "x", &id) == PERM_REQ_OK);
  CHECK(id == 0u);
  CHECK(perm_request(10u, "browser", PERM_FILE, "ok", NULL) ==
        PERM_REQ_PENDING);
  CHECK(perm_prompt_state(1u) == (int)PERM_PROMPT_PENDING);
}

static void test_request_decide_and_policy(void) {
  user_perm_status_t st;
  user_perm_entry_t e;
  user_perm_prompt_t p;
  UINT32 id = 0u;
  UINT32 id2 = 0u;
  perm_policy_file_t pf;

  fresh(1);
  CHECK(perm_request(10u, "browser", PERM_FILE, "read project files", &id) ==
        PERM_REQ_PENDING);
  CHECK(id != 0u);
  memset(&p, 0xAA, sizeof(p));
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id);
  CHECK(p.uid == 10u);
  CHECK(p.perm == PERM_FILE);
  CHECK(p.state == PERM_PROMPT_PENDING);
  CHECK(strcmp(p.app, "browser") == 0);
  CHECK(strcmp(p.reason, "read project files") == 0);

  /* Same uid + mask while pending reuses the prompt. */
  CHECK(perm_request(10u, "browser", PERM_FILE, "again", &id2) ==
        PERM_REQ_PENDING_OLD);
  CHECK(id2 == id);

  CHECK(perm_decide(999u, PERM_DECISION_ALLOW_ONCE) == -1);
  CHECK(perm_decide(id, 9u) == -2);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_prompt_state(id) == (int)PERM_PROMPT_ALLOWED);
  CHECK(perm_prompt_poll(&p) == 0);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ONCE) == -1);

  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.allowed == PERM_FILE);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ONCE);
  CHECK(st.state[1] == PERM_STATE_ASK);
  CHECK(perm_list_policy(0u, &e) == 0);
  CHECK(g_writes == 0u);

  /* Session grant satisfies a repeated request without a prompt. */
  CHECK(perm_request(10u, "browser", PERM_FILE, "again", &id) == PERM_REQ_OK);
  CHECK(id == 0u);

  /* Always allow persists and survives a reboot. */
  CHECK(perm_request(10u, "browser", PERM_NET, "connect", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(g_writes >= 1u);
  CHECK(g_present == 1);
  CHECK(g_file_len == sizeof(perm_policy_file_t));
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "browser") == 0);
  CHECK(e.state[0] == PERM_STATE_ASK);
  CHECK(e.state[1] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(e.state[2] == PERM_STATE_ASK);
  CHECK(perm_list_policy(1u, &e) == 0);
  CHECK(perm_list_policy(0u, NULL) == -1);
  memcpy(&pf, g_file, sizeof(pf));
  CHECK(pf.magic == PERM_POLICY_MAGIC);
  CHECK(pf.version == PERM_POLICY_VERSION);
  CHECK(pf.count == 1u);

  reboot();
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(st.state[1] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(st.allowed == PERM_NET);
  CHECK(perm_request(10u, "browser", PERM_NET, "", &id) == PERM_REQ_OK);

  /* Denied once is not remembered and asks again next time. */
  CHECK(perm_request(10u, "browser", PERM_FILE, "open", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ONCE) == 0);
  CHECK(perm_prompt_state(id) == (int)PERM_PROMPT_DENIED);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_DENIED_ONCE);
  CHECK(st.allowed == PERM_NET);
  CHECK(perm_request(10u, "browser", PERM_FILE, "open", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ALWAYS) == 0);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_DENIED_ALWAYS);
  CHECK(perm_request(10u, "browser", PERM_FILE, "open", &id) == PERM_REQ_DENIED);
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(e.state[0] == PERM_STATE_DENIED_ALWAYS);

  reboot();
  CHECK(perm_request(10u, "browser", PERM_FILE, "open", &id) == PERM_REQ_DENIED);
  CHECK(perm_request(10u, "browser", PERM_NET, "open", &id) == PERM_REQ_OK);
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(e.state[0] == PERM_STATE_DENIED_ALWAYS);
  CHECK(e.state[1] == PERM_STATE_GRANTED_ALWAYS);
}

static void test_multibit(void) {
  user_perm_status_t st;
  user_perm_prompt_t p;
  user_perm_entry_t e;
  UINT32 id = 0u;

  fresh(1);
  CHECK(perm_request(20u, "multi", PERM_FILE | PERM_NET | PERM_CAMERA,
                     "all", &id) == PERM_REQ_PENDING);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.perm == PERM_ALL);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ONCE) == 0);
  CHECK(perm_status(20u, "multi", &st) == 0);
  CHECK(st.allowed == 0u);
  CHECK(st.state[0] == PERM_STATE_DENIED_ONCE);
  CHECK(st.state[1] == PERM_STATE_DENIED_ONCE);
  CHECK(st.state[2] == PERM_STATE_DENIED_ONCE);

  CHECK(perm_request(20u, "multi", PERM_FILE | PERM_NET, "again", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.perm == (PERM_FILE | PERM_NET));
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_status(20u, "multi", &st) == 0);
  CHECK(st.allowed == (PERM_FILE | PERM_NET));
  CHECK(st.state[2] == PERM_STATE_DENIED_ONCE);
  CHECK(perm_request(20u, "multi", PERM_CAMERA, "cam", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ALWAYS) == 0);

  /* Mixed: one bit already granted, only the missing bit is prompted and
   * only the "always" decision is written to the policy entry. */
  CHECK(perm_request(21u, "mix", PERM_FILE, "f", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_request(21u, "mix", PERM_FILE | PERM_NET, "n", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.perm == PERM_NET);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(perm_status(21u, "mix", &st) == 0);
  CHECK(st.allowed == (PERM_FILE | PERM_NET));
  CHECK(st.state[0] == PERM_STATE_GRANTED_ONCE);
  CHECK(st.state[1] == PERM_STATE_GRANTED_ALWAYS);
  /* Policy entries appear in first-persisted order: "multi" was created by
   * its always-deny camera choice, then "mix" by its always-allow network. */
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "multi") == 0);
  CHECK(e.state[0] == PERM_STATE_ASK);
  CHECK(e.state[1] == PERM_STATE_ASK);
  CHECK(e.state[2] == PERM_STATE_DENIED_ALWAYS);
  CHECK(perm_list_policy(1u, &e) == 1);
  CHECK(strcmp(e.app, "mix") == 0);
  CHECK(e.state[0] == PERM_STATE_ASK);
  CHECK(e.state[1] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(e.state[2] == PERM_STATE_ASK);
  CHECK(perm_list_policy(2u, &e) == 0);
}

static void seed_two_entries(void) {
  UINT32 id = 0u;
  fresh(1);
  CHECK(perm_request(1u, "appA", PERM_FILE, "a", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(perm_request(2u, "appB", PERM_NET, "b", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ALWAYS) == 0);
  CHECK(g_present == 1);
}

static void expect_policy_fallback(const char *what) {
  user_perm_entry_t e;
  user_perm_status_t st;
  UINT32 id = 0u;
  (void)what;
  reboot();
  CHECK(perm_list_policy(0u, &e) == 0);
  CHECK(perm_status(1u, "appA", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(perm_status(2u, "appB", &st) == 0);
  CHECK(st.state[1] == PERM_STATE_ASK);
  CHECK(perm_request(1u, "appA", PERM_FILE, "a", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ONCE) == 0);
}

static void test_policy_validation(void) {
  perm_policy_file_t pf;

  seed_two_entries();

  /* Baseline file loads both entries. */
  {
    user_perm_entry_t e;
    perm_init();
    CHECK(perm_list_policy(0u, &e) == 1);
    CHECK(strcmp(e.app, "appA") == 0);
    CHECK(perm_list_policy(1u, &e) == 1);
    CHECK(strcmp(e.app, "appB") == 0);
  }

  /* Bad magic. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.magic = 0x12345678u;
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("magic");

  /* Bad version. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.version = 2u;
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("version");

  /* Count beyond capacity. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.count = (UINT16)(PERM_POLICY_MAX_APPS + 1u);
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("count");

  /* Non-persisted state in the second entry invalidates the whole file. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.entries[1].state[1] = PERM_STATE_GRANTED_ONCE;
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("state");

  /* Unknown state value. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.entries[0].state[0] = 9u;
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("state9");

  /* Name without a terminating NUL. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  memset(pf.entries[0].app, 'a', sizeof(pf.entries[0].app));
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("nonul");

  /* Empty name. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.entries[0].app[0] = '\0';
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("emptyname");

  /* Control character in the name. */
  seed_two_entries();
  memcpy(&pf, g_file, sizeof(pf));
  pf.entries[0].app[1] = 0x07;
  memcpy(g_file, &pf, sizeof(pf));
  expect_policy_fallback("ctrl");

  /* Truncated/absent file. */
  seed_two_entries();
  g_present = 0;
  expect_policy_fallback("absent");
}

static void test_nonpersistent_root(void) {
  user_perm_status_t st;
  user_perm_entry_t e;
  UINT32 id = 0u;

  fresh(0);
  CHECK(perm_request(10u, "browser", PERM_FILE, "f", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(g_writes == 0u);
  CHECK(g_mkdirs == 0u);
  CHECK(g_present == 0);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "browser") == 0);

  reboot();
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(perm_list_policy(0u, &e) == 0);
}

static void test_prompts_queue(void) {
  user_perm_prompt_t p;
  UINT32 id1 = 0u;
  UINT32 id2 = 0u;
  UINT32 id3 = 0u;
  UINT32 ids[8];
  UINT32 i;

  fresh(1);
  CHECK(perm_request(1u, "a", PERM_FILE, "a", &id1) == PERM_REQ_PENDING);
  CHECK(perm_request(2u, "b", PERM_NET, "b", &id2) == PERM_REQ_PENDING);
  CHECK(perm_request(3u, "c", PERM_CAMERA, "c", &id3) == PERM_REQ_PENDING);
  CHECK(id1 != id2 && id2 != id3 && id1 != id3);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id1);
  CHECK(perm_decide(id1, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id2);
  CHECK(perm_decide(id2, PERM_DECISION_DENY_ONCE) == 0);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id3);
  CHECK(perm_prompt_cancel(id3) == 0);
  CHECK(perm_prompt_state(id3) == (int)PERM_PROMPT_CANCELLED);
  CHECK(perm_prompt_cancel(id3) == -1);
  CHECK(perm_decide(id3, PERM_DECISION_ALLOW_ONCE) == -1);
  CHECK(perm_prompt_poll(&p) == 0);

  /* A new request after cancellation gets a fresh id. */
  CHECK(perm_request(3u, "c", PERM_CAMERA, "c", &id1) == PERM_REQ_PENDING);
  CHECK(id1 > id3);
  CHECK(perm_decide(id1, PERM_DECISION_DENY_ONCE) == 0);

  /* Same uid, different mask while pending: independent prompt. */
  CHECK(perm_request(50u, "app", PERM_FILE, "f", &id1) == PERM_REQ_PENDING);
  CHECK(perm_request(50u, "app", PERM_NET, "n", &id2) == PERM_REQ_PENDING);
  CHECK(id1 != id2);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id1 && p.perm == PERM_FILE);
  CHECK(perm_decide(id1, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id2 && p.perm == PERM_NET);
  CHECK(perm_decide(id2, PERM_DECISION_DENY_ONCE) == 0);

  /* Queue holds 8 pending prompts; a 9th evicts the oldest slot. */
  fresh(1);
  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    char name[4];
    name[0] = 'p';
    name[1] = (char)('0' + i);
    name[2] = '\0';
    CHECK(perm_request((uid_t)(i + 1u), name, PERM_FILE, "r", &ids[i]) ==
          PERM_REQ_PENDING);
  }
  CHECK(perm_request(60u, "overflow", PERM_FILE, "r", &id1) ==
        PERM_REQ_PENDING);
  CHECK(perm_prompt_state(ids[0]) == -1);
  CHECK(perm_prompt_state(id1) == (int)PERM_PROMPT_PENDING);
  CHECK(pending_count() == 8u);
}

static void test_gate(void) {
  user_perm_status_t st;
  user_perm_entry_t e;
  user_perm_prompt_t p;

  fresh(1);
  CHECK(perm_gate(10u, "dwm", PERM_FILE) == 0);
  CHECK(perm_gate(0u, "anything", PERM_CAMERA) == 0);
  CHECK(g_launches == 0u);
  CHECK(perm_prompt_poll(&p) == 0);
  CHECK(perm_gate(10u, "browser", 0u) == -1);
  CHECK(perm_gate(10u, "browser", 0x08u) == -1);
  CHECK(perm_gate(10u, NULL, PERM_FILE) == -1);

  /* No GUI build/apps -> refuse instead of waiting forever. */
  fresh(1);
  g_apps_count = 0u;
  CHECK(perm_gate(10u, "browser", PERM_FILE) == -1);
  CHECK(g_launches == 0u);
  CHECK(perm_prompt_poll(&p) == 0);
  g_apps_count = 1u;

  /* Allow once: dialog kicked, service resumed, later calls pass silently. */
  fresh(1);
  g_auto_decision = (int)PERM_DECISION_ALLOW_ONCE;
  CHECK(perm_gate(10u, "browser", PERM_FILE) == 0);
  CHECK(g_launches == 1u);
  CHECK(strcmp(g_last_launch, "permdlg") == 0);
  CHECK(g_yield_decisions == 1u);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ONCE);
  CHECK(st.allowed == PERM_FILE);
  CHECK(g_launches == 1u);
  CHECK(perm_gate(10u, "browser", PERM_FILE) == 0);
  CHECK(g_launches == 1u);
  CHECK(g_yields == 1u);

  /* Deny once refuses this call; the next call asks again. */
  g_auto_decision = (int)PERM_DECISION_DENY_ONCE;
  CHECK(perm_gate(10u, "browser", PERM_NET) == -1);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[1] == PERM_STATE_DENIED_ONCE);
  CHECK(g_launches == 2u);
  CHECK(perm_prompt_poll(&p) == 0);
  g_auto_decision = (int)PERM_DECISION_ALLOW_ALWAYS;
  CHECK(perm_gate(10u, "browser", PERM_NET) == 0);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[1] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(g_launches == 3u);

  /* Always deny refuses immediately without a new dialog. */
  g_auto_decision = (int)PERM_DECISION_DENY_ALWAYS;
  CHECK(perm_gate(10u, "browser", PERM_CAMERA) == -1);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[2] == PERM_STATE_DENIED_ALWAYS);
  CHECK(g_launches == 4u);
  {
    UINT32 y = g_yields;
    CHECK(perm_gate(10u, "browser", PERM_CAMERA) == -1);
    CHECK(g_launches == 4u);
    CHECK(g_yields == y);
  }
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(e.state[1] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(e.state[2] == PERM_STATE_DENIED_ALWAYS);

  /* Timeout: no answer cancels the prompt and refuses after 30 s of ticks.
   * The dialog is re-kicked every 200 ticks while waiting. */
  fresh(1);
  g_auto_decision = -1;
  CHECK(perm_gate(12u, "browser", PERM_FILE) == -1);
  CHECK(g_yields >= 300u);
  CHECK(g_launches >= 2u);
  CHECK(perm_prompt_state(g_seen_prompt_id) == (int)PERM_PROMPT_CANCELLED);
  CHECK(perm_prompt_poll(&p) == 0);
  CHECK(perm_status(12u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);

  /* Slow but valid answer: re-kick happened, then the grant is accepted. */
  fresh(1);
  g_auto_delay = 25u;
  g_auto_decision = (int)PERM_DECISION_ALLOW_ONCE;
  CHECK(perm_gate(13u, "fileman", PERM_FILE) == 0);
  CHECK(g_launches >= 2u);
  CHECK(perm_status(13u, "fileman", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ONCE);
}

static void test_list_revoke_release(void) {
  user_perm_status_t st;
  user_perm_entry_t e;
  user_perm_prompt_t p;
  UINT32 id = 0u;
  UINT32 id2 = 0u;

  fresh(1);
  /* FileManager editor: always allow file, always deny network. */
  CHECK(perm_request(30u, "editor", PERM_FILE, "f", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(perm_request(30u, "editor", PERM_NET, "n", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_DENY_ALWAYS) == 0);
  CHECK(perm_request(31u, "browser", PERM_CAMERA, "c", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);

  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "editor") == 0);
  CHECK(e.state[0] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(e.state[1] == PERM_STATE_DENIED_ALWAYS);
  CHECK(e.state[2] == PERM_STATE_ASK);
  CHECK(perm_list_policy(1u, &e) == 1);
  CHECK(strcmp(e.app, "browser") == 0);
  CHECK(e.state[2] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(perm_list_policy(2u, &e) == 0);

  /* Pending prompt for "editor" is cancelled by revoke. */
  CHECK(perm_request(32u, "editor", PERM_CAMERA, "c", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_revoke("editor") == 1);
  CHECK(perm_prompt_state(id) == (int)PERM_PROMPT_CANCELLED);
  CHECK(perm_prompt_poll(&p) == 0);
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "browser") == 0);
  CHECK(perm_list_policy(1u, &e) == 0);
  CHECK(perm_status(30u, "editor", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(st.state[1] == PERM_STATE_ASK);
  CHECK(st.state[2] == PERM_STATE_ASK);
  CHECK(st.allowed == 0u);
  CHECK(perm_status(31u, "browser", &st) == 0);
  CHECK(st.state[2] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(perm_revoke("nosuch") == 0);
  CHECK(perm_revoke("0123456789abcdef") == -1);

  /* A live prompt for another app survives a targeted revoke. */
  CHECK(perm_request(33u, "viewer", PERM_FILE, "v", &id) == PERM_REQ_PENDING);
  CHECK(perm_revoke("browser") == 1);
  CHECK(perm_prompt_state(id) == (int)PERM_PROMPT_PENDING);
  CHECK(perm_prompt_poll(&p) == 1);
  CHECK(p.id == id);

  /* Global revoke clears policy, live states and pending prompts. */
  CHECK(perm_request(34u, "other", PERM_NET, "o", &id2) == PERM_REQ_PENDING);
  CHECK(perm_list_policy(0u, &e) == 0);
  CHECK(perm_revoke("*") == 0);
  CHECK(perm_list_policy(0u, &e) == 0);
  CHECK(perm_prompt_state(id) == (int)PERM_PROMPT_CANCELLED);
  CHECK(perm_prompt_state(id2) == (int)PERM_PROMPT_CANCELLED);
  CHECK(perm_prompt_poll(&p) == 0);
  CHECK(perm_status(33u, "viewer", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(perm_revoke(NULL) == 0);
  CHECK(perm_revoke("") == 0);

  /* Revoking a live session-only grant still resets the slot. */
  fresh(1);
  CHECK(perm_request(35u, "solo", PERM_FILE, "s", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_status(35u, "solo", &st) == 0);
  CHECK(st.allowed == PERM_FILE);
  CHECK(perm_revoke("solo") == 0);
  CHECK(perm_status(35u, "solo", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);

  /* Releasing a UID forgets its session decisions. */
  fresh(1);
  CHECK(perm_request(40u, "viewer", PERM_FILE, "v", &id) == PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ONCE) == 0);
  CHECK(perm_status(40u, "viewer", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ONCE);
  perm_uid_released(40u);
  CHECK(perm_status(40u, "viewer", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
  CHECK(st.allowed == 0u);
  perm_uid_released(0u);
  perm_uid_released((uid_t)UID_MAX);
  CHECK(perm_status(0u, "kernel", &st) == 0);
  CHECK(st.allowed == PERM_ALL);
}

static void test_policy_save_failure(void) {
  user_perm_status_t st;
  user_perm_entry_t e;
  UINT32 id = 0u;

  fresh(1);
  g_write_fail = 1;
  CHECK(perm_request(10u, "browser", PERM_FILE, "f", &id) ==
        PERM_REQ_PENDING);
  CHECK(perm_decide(id, PERM_DECISION_ALLOW_ALWAYS) == 0);
  CHECK(g_present == 0);
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_GRANTED_ALWAYS);
  CHECK(perm_list_policy(0u, &e) == 1);
  CHECK(strcmp(e.app, "browser") == 0);
  /* Reboot without a file falls back to asking. */
  g_write_fail = 0;
  reboot();
  CHECK(perm_status(10u, "browser", &st) == 0);
  CHECK(st.state[0] == PERM_STATE_ASK);
}

int main(void) {
  test_abi_and_mapping();
  test_status_and_fresh();
  test_request_decide_and_policy();
  test_multibit();
  test_policy_validation();
  test_nonpersistent_root();
  test_prompts_queue();
  test_gate();
  test_list_revoke_release();
  test_policy_save_failure();
  if (failures != 0u) {
    fprintf(stderr, "perm-selftest: %u/%u checks failed\n", failures, checks);
    return 1;
  }
  printf("perm-selftest: %u checks passed\n", checks);
  return 0;
}
