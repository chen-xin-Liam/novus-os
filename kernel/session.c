#include "session.h"
#include "kernel.h"
#include "boot_menu.h"
#include "terms.h"
#include "sched.h"
#include "apps.h"
#include "nuc.h"
#include "shared_mem.h"
#include "../fs/vfs.h"
#include "novus/block.h"
#include "nvus_paths.h"
#include "../lib/novuslib_rs.h"
#include <stddef.h>

#define SESSION_MAGIC 0x5553564Eu
#define SESSION_VERSION 1u
#define SESSION_HASH_ROUNDS 1024u
#define SESSION_LOCK_TICKS 3000u
#define SESSION_MAX_FAILURES 5u

typedef struct __attribute__((packed)) {
  UINT32 magic;
  UINT32 version;
  char username[SESSION_NAME_MAX + 1u];
  UINT8 salt[16];
  UINT8 digest[32];
} session_record_t;

static session_record_t g_record;
static UINTN g_record_ready;
static UINTN g_logged_in;
static UINTN g_live;
static UINTN g_failures;
static UINT64 g_lock_until;
static UINT64 g_salt_counter;
static int text_equal(const char *a, const char *b);

static void desktop_start(void) {
#if CONFIG_NOVUS_SERVER
  /* Text-only edition: logging in drops straight to the console shell;
   * there is no desktop to launch (the only built-in app is nsh). */
  return;
#else
  UINT32 i;
  shared_mem_t *shm = shared_mem_get();
  for (i = 0; i < 3u; i++) {
    if (apps_launch(i) != 0) {
      kputs("[SESSION] desktop app launch failed\n");
    }
  }
  /* The Win32 samples are not auto-started: they live in /exe and are opened
   * from the shell like any other program, so a stock desktop boots the same
   * three shell apps every time. */
  if (shm->app_img_base != 0 && shm->app_img_size != 0 &&
      nuc_load((const void *)(UINTN)shm->app_img_base, shm->app_img_size, "demo") != 0) {
    kputs("[SESSION] staged app refused\n");
  }
#endif
}

static int desktop_app(const char *name) {
  return text_equal(name, "fileman") || text_equal(name, "taskman") ||
      text_equal(name, "settings") || text_equal(name, "netman") ||
      text_equal(name, "devmgmt") || text_equal(name, "demo") ||
      text_equal(name, "hello.exe") || text_equal(name, "tlsdemo.exe") ||
      text_equal(name, "msgdemo.exe") || text_equal(name, "fileio.exe") ||
      text_equal(name, "cpp98test.exe");
}

static void desktop_stop(void) {
#if CONFIG_NOVUS_SERVER
  return;
#else
  UINT32 i;
  for (i = 0; i < sched_task_count(); i++) {
    sched_info_t task;
    if (sched_task_info(i, &task) == 0 && task.state != TASK_EXITED &&
        desktop_app(task.name)) {
      (void)sched_kill(task.pid);
    }
  }
#endif
}

static int text_equal(const char *a, const char *b) {
  UINTN i = 0;
  while (a[i] != '\0' && a[i] == b[i]) i++;
  return a[i] == b[i];
}

static void derive(const UINT8 salt[16], const char *username,
                   const char *password, UINT8 out[32]) {
  UINT8 first[16 + SESSION_NAME_MAX + SESSION_PASS_MAX + 2u];
  UINTN n = 0;
  UINT32 i;
  /* Bind the initial digest to both the salt and username, then repeatedly
   * hash the prior digest with that same salt for the configured rounds.
   * Setup and login must use the same stored salt to derive matching digests. */
  memcpy(first + n, salt, 16); n += 16;
  while (*username != '\0') first[n++] = (UINT8)*username++;
  first[n++] = 0;
  while (*password != '\0') first[n++] = (UINT8)*password++;
  novus_rs_sha256(first, n, out);
  for (i = 0; i < SESSION_HASH_ROUNDS; i++) {
    UINT8 round[48];
    memcpy(round, out, 32);
    memcpy(round + 32, salt, 16);
    novus_rs_sha256(round, sizeof(round), out);
  }
  memset(first, 0, sizeof(first));
}

static void make_salt(UINT64 pid, UINT8 salt[16]) {
  UINT64 tsc;
  UINT32 lo;
  UINT32 hi;
  UINT8 seed[32];
  UINT8 digest[32];
  /* Mix the local clock, caller, counter, and scheduler ticks into a
   * 16-byte salt derived from SHA-256. These inputs add variation but do
   * not provide a hardware-backed entropy guarantee. */
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  tsc = ((UINT64)hi << 32) | lo;
  memset(seed, 0, sizeof(seed));
  memcpy(seed, &tsc, sizeof(tsc));
  memcpy(seed + 8, &pid, sizeof(pid));
  memcpy(seed + 16, &g_salt_counter, sizeof(g_salt_counter));
  {
    UINT64 ticks = sched_ticks();
    memcpy(seed + 24, &ticks, sizeof(ticks));
  }
  g_salt_counter++;
  novus_rs_sha256(seed, sizeof(seed), digest);
  memcpy(salt, digest, 16);
  memset(seed, 0, sizeof(seed));
  memset(digest, 0, sizeof(digest));
}

static int load_record(void) {
  vfs_fs_t *fs = vfs_root();
  if (fs == NULL) return -1;
  if (vfs_lookup_path(fs, NVUS_USERS_DB_FILE) == 0) return 0;
  if (vfs_read_file(fs, NVUS_USERS_DB_FILE, &g_record, sizeof(g_record)) != 0 ||
      g_record.magic != SESSION_MAGIC || g_record.version != SESSION_VERSION ||
      g_record.username[0] == '\0') return -1;
  g_record_ready = 1;
  return 1;
}

void session_init(void) {
  g_record_ready = 0;
  g_logged_in = 0;
  g_live = 0;
  g_failures = 0;
  g_lock_until = 0;

  /* Live medium: the root is an image in reserved pages, so an account
   * could not be stored across boots even if one were asked for. Mark the
   * session live and logged in now; the desktop itself is started later by
   * session_start_desktop() unless the boot menu chose the shell. */
  if (!vfs_root_persistent()) {
    g_live = 1;
    g_logged_in = 1;
    kputs("[SESSION] live session: no account required\n");
    return;
  }

  if (load_record() < 0) kputs("[SESSION] account record unavailable or invalid\n");
  else kputs(g_record_ready ? "[SESSION] account loaded; login required\n"
                            : "[SESSION] first boot; account setup required\n");
}

int session_logged_in(void) { return g_logged_in != 0; }

int session_live(void) { return g_live != 0; }

int session_ready(void) { return g_record_ready != 0; }

/* Start the desktop environment. Split out of session_init() so the boot
 * menu can decide between the desktop and a bare shell before anything is
 * launched. Safe to call once the session is live (or, on an installed
 * system, after the user has logged in). */
void session_start_desktop(void) {
  if (g_live || g_logged_in) {
    desktop_start();
  }
}

static int write_record(void) {
  vfs_fs_t *fs = vfs_root();

  if (fs == NULL) {
    return -24;
  }
  /* The account file lives in a directory the formatter seeds. A system
   * partition written by an older image may not have it, and a write into a
   * missing directory fails with no explanation, so create the path first:
   * the wizard then works on either layout. */
  {
    /* -30 name too long, -31 the backing fs has no mkdir, -32 mkdir itself
     * refused. They fail for entirely different reasons (a corrupted tree
     * versus a read-only root), and the wizard shows the number. */
    int mrc = vfs_mkdir_path(fs, "/ProgramData/Security");

    if (mrc != 0) {
      switch (mrc) {
      case -2: return -30;
      case -3: return -31;
      case -4: return -32;
      default: return -33;
      }
    }
  }
  {
    /* One code per step, so the wizard can name the branch that refused
     * instead of reporting "see the log" - and the log is not always
     * reachable: the serial sink gives up after its cycle budget and a
     * graphical boot reaches the wizard long after that. */
    int wrc = vfs_write_file(fs, NVUS_USERS_DB_FILE, &g_record,
                             sizeof(g_record));

    if (wrc != 0) {
      switch (wrc) {
      case -2: return -29; /* the parent directory did not resolve */
      case -3: return -28; /* the file could not be created */
      case -4: return -27; /* the write came back short */
      default: return -27;
      }
    }
  }
  return 0;
}

/* A user name is any printable UTF-8 text that is not a path component
 * separator. The old ASCII-only rule made a Chinese or accented name
 * impossible even though the whole UI can render it. */
static int username_valid(const session_req_t *req) {
  UINTN i;
  if (req->name_len == 0 || req->name_len > SESSION_NAME_MAX ||
      req->username[req->name_len] != '\0') return 0;
  for (i = 0; i < req->name_len; i++) {
    UINT8 c = (UINT8)req->username[i];
    if (c < 0x20u || c == 0x7Fu || c == '/') return 0;
  }
  return 1;
}

static int password_valid(const session_req_t *req) {
  UINTN i;
  if (req->pass_len < 4 || req->pass_len > SESSION_PASS_MAX ||
      req->password[req->pass_len] != '\0') return 0;
  for (i = 0; i < req->pass_len; i++) if ((UINT8)req->password[i] < 0x20u) return 0;
  return 1;
}

int session_handle(session_req_t *req, UINT64 caller_pid) {
  UINT8 digest[32];
  task_t *manager;
  if (req == NULL) return -1;
  if (req->op == SESSION_OP_STATUS) return g_record_ready ? 1 : 0;
  if (req->op == SESSION_OP_STATE) {
    return (g_live ? 1 : 0) | (g_logged_in ? 2 : 0) | (g_record_ready ? 4 : 0);
  }
  if (req->op == SESSION_OP_ACCEPT_TERMS) {
    /* The text console shell presents the Terms of Use when creating the
     * first account (the sysinfo IPC service is not built in text-only
     * editions). Only the console shell itself may record acceptance. */
    task_t *shell = g_console_session ? sched_find_name("nsh") : NULL;
    if (shell == NULL || shell->pid != caller_pid) {
      return -5;
    }
    terms_accept();
    return 0;
  }
  if (req->op == SESSION_OP_WHOAMI) {
    const char *name = g_live ? "root"
                      : (g_record_ready ? g_record.username : "");
    UINTN n = 0u;
    while (name[n] != '\0' && n < SESSION_NAME_MAX) {
      req->username[n] = name[n];
      n++;
    }
    req->username[n] = '\0';
    req->name_len = (UINT8)n;
    return (int)n;
  }
  /* Mutating session operations are accepted only from the named session
   * manager task; STATUS is intentionally handled before this gate.
   * That leaves status reads available without granting state changes.
   * First boot is the one exception: the desktop does not exist yet, so
   * `oobe` runs in its place and must be allowed to create the account.
   * It may only do SETUP -- login/logout stay with the session task so an
   * ordinary app cannot flip the logged-in flag. */
  manager = sched_find_name("session");
  if (manager == NULL || manager->pid != caller_pid) {
    task_t *oobe = sched_find_name("oobe");
    /* The text console shell is the only login surface on a text-only
     * system (server edition / no-desktop boot): it may log in, log out
     * and create the first account, the same rights oobe has. */
    task_t *shell = g_console_session ? sched_find_name("nsh") : NULL;
    int shell_ok = (shell != NULL && shell->pid == caller_pid &&
                    (req->op == SESSION_OP_SETUP || req->op == SESSION_OP_LOGIN ||
                     req->op == SESSION_OP_LOGOUT));
    if ((oobe == NULL || oobe->pid != caller_pid ||
         req->op != SESSION_OP_SETUP) && !shell_ok) return -5;
  }
  if (req->op == SESSION_OP_LOGOUT) {
    g_logged_in = 0;
    g_failures = 0;
    desktop_stop();
    kputs("[SESSION] user logged out\n");
    return 0;
  }
  if (!username_valid(req)) {
    kputs("[SESSION] refused: the name is not acceptable\n");
    return -21;
  }
  if (!password_valid(req)) {
    kputs("[SESSION] refused: the password is not acceptable\n");
    return -22;
  }
  if (req->op == SESSION_OP_SETUP) {
    if (g_record_ready) return -2;
    if (!vfs_root_persistent()) return -4;
    /* First-boot account creation requires accepting the Terms of Use. */
    if (!terms_accepted()) {
      kputs("[SESSION] refused: terms not accepted\n");
      return -35;
    }
    memset(&g_record, 0, sizeof(g_record));
    g_record.magic = SESSION_MAGIC;
    g_record.version = SESSION_VERSION;
    memcpy(g_record.username, req->username, req->name_len + 1u);
    make_salt(caller_pid, g_record.salt);
    derive(g_record.salt, req->username, req->password, g_record.digest);
    {
      int wrc = write_record();
      if (wrc != 0) {
        memset(&g_record, 0, sizeof(g_record));
        return wrc;
      }
    }
    g_record_ready = 1;
    g_logged_in = 1;
    g_failures = 0;
    desktop_start();
    kputs("[SESSION] account created; password stored as salted hash\n");
    return 0;
  }
  if (req->op != SESSION_OP_LOGIN || !g_record_ready) return -2;
  if (sched_ticks() < g_lock_until) return -3;
  if (!text_equal(req->username, g_record.username)) {
    /* Which half failed is the difference between "the account file came back
     * with a different name" and "the password does not derive the same
     * digest"; the count only, never the text itself. */
    UINTN stored = 0;
    while (g_record.username[stored] != '\0' && stored < SESSION_NAME_MAX) stored++;
    kputs("[SESSION] login rejected: name typed=");
    kputs_dec(req->name_len);
    kputs(" stored=");
    kputs_dec(stored);
    kputs("\n");
    goto failed;
  }
  derive(g_record.salt, req->username, req->password, digest);
  {
    /* Accumulate every byte difference before branching, avoiding an
     * early-exit comparison of the stored and freshly derived digests.
     * The mismatch decision is made only after the full digest is examined. */
    UINT8 diff = 0;
    UINTN i;
    for (i = 0; i < sizeof(digest); i++) diff |= digest[i] ^ g_record.digest[i];
    if (diff != 0) {
      kputs("[SESSION] login rejected: digest, pass_len=");
      kputs_dec(req->pass_len);
      kputs("\n");
      goto failed;
    }
  }
  memset(digest, 0, sizeof(digest));
  g_logged_in = 1;
  g_failures = 0;
  g_lock_until = 0;
  desktop_start();
  kputs("[SESSION] login accepted\n");
  return 0;
failed:
  memset(digest, 0, sizeof(digest));
  g_failures++;
  kputs("[SESSION] login rejected\n");
  if (g_failures >= SESSION_MAX_FAILURES) {
    g_lock_until = sched_ticks() + SESSION_LOCK_TICKS;
    g_failures = 0;
    kputs("[SESSION] too many attempts; locked for 30 seconds\n");
  }
  return -1;
}

int session_power_allowed(UINT64 caller_pid) {
  task_t *manager = sched_find_name("session");
  return g_logged_in || (manager != NULL && manager->pid == caller_pid);
}
