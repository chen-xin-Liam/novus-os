/**
 * Novus OS - application identity and resources (UID table).
 *
 * The table is static and the lock is the same one the heap uses: the
 * allocation happens while a program is being created, which can be
 * interrupted by the tick that also starts other programs.
 */

#include "kernel.h"
#include "sched.h"
#include "uid.h"
#include "irq.h"
#include "perm.h"

static uid_res_t g_uids[UID_MAX];
static volatile int g_uid_lock;
static UINT32      g_uid_live;

static void uid_lock(UINT64 *flags) {
  *flags = irq_save();
  while (__sync_lock_test_and_set(&g_uid_lock, 1) != 0) {
    /* the other holder is a task on the other CPU */
  }
}

static void uid_unlock(UINT64 flags) {
  __sync_lock_release(&g_uid_lock);
  irq_restore(flags);
}

void uid_init(void) {
  memset(g_uids, 0, sizeof(g_uids));
  g_uid_live = 0u;
  kputs("[UID] identity table ready (64 slots)\n");
}

UINT32 uid_caps_for(const char *name) {
  UINT32 caps = UID_CAP_FS | UID_CAP_MEM;

  if (name == 0) {
    return caps;
  }
  /* The installer writes disks: it needs its own capability on top of the
   * file system one, so no other application can ask for it. */
  if (name[0] == 's' && name[1] == 'e' && name[2] == 't' && name[3] == 'u' &&
      name[4] == 'p' && name[5] == '\0') {
    return caps | UID_CAP_INSTALL | UID_CAP_POWER;
  }
  /* The compositor owns the surfaces and the vsync. */
  if (name[0] == 'd' && name[1] == 'w' && name[2] == 'm' && name[3] == '\0') {
    return caps | UID_CAP_GPU | UID_CAP_POWER;
  }
  /* The session manager owns the login. */
  if (name[0] == 's' && name[1] == 'e' && name[2] == 's' && name[3] == 's' &&
      name[4] == 'i' && name[5] == 'o' && name[6] == 'n' && name[7] == '\0') {
    /* The login window offers shutdown and reboot. */
    return caps | UID_CAP_SESSION | UID_CAP_POWER;
  }
  /* The first-boot guide runs *instead of* the session manager (there is no
   * account to log into yet), so it needs the session capability to create
   * one. Without it svc.c refuses SYS_SESSION before the request reaches
   * session_handle and the wizard can only report a generic failure.
   * Its time-zone page reads and writes SYS_TZ, which is UID_CAP_TIME; it has
   * no use for the kernel log, the process list or raw console input, so the
   * diagnostics capability it used to hold is gone. */
  if (name[0] == 'o' && name[1] == 'o' && name[2] == 'b' && name[3] == 'e' &&
      name[4] == '\0') {
    return caps | UID_CAP_SESSION | UID_CAP_TIME;
  }
  /* Settings owns the update page and the time zone. Without UPDATE every
   * button there is refused after the service migration; without TIME its
   * zone stepper and the clock card read a refusal, which the page used to
   * format as a zone of its own. */
  if (name[0] == 's' && name[1] == 'e' && name[2] == 't' && name[3] == 't' &&
      name[4] == 'i' && name[5] == 'n' && name[6] == 'g' && name[7] == 's' &&
      name[8] == '\0') {
    return caps | UID_CAP_UPDATE | UID_CAP_TIME;
  }
  /* The shell owns the diagnostics: kernel log, process list and raw console
   * input. Those three are capability-gated so no other app can read another
   * task's keystrokes or the kernel's trap frames. The time zone is a
   * separate bit again, so `date` needs both. */
  if (name[0] == 'n' && name[1] == 's' && name[2] == 'h' && name[3] == '\0') {
    /* SESSION: the text console shell is the login surface on a text-only
     * system (server edition / no-desktop boot). On the graphical desktop
     * session_handle still refuses every non-manager caller, so the cap
     * only unlocks the console path. */
    return caps | UID_CAP_GPU | UID_CAP_DIAG | UID_CAP_TIME | UID_CAP_SESSION | UID_CAP_PERM;
  }
  /* The JPEG viewer decodes into its own vmem objects: the pixel buffer and
   * the decoder scratch both come from SYS_VMEM_ALLOC / SYS_VMEM_MAP, and
   * svc.c serves those only to a UID holding the graphics capability (see
   * svc_cap_for_op). Without this branch the window opened and then every
   * allocation was refused with -1, so the viewer showed "Image memory
   * unavailable" for every file and could never display a picture at all. */
  if (name[0] == 'i' && name[1] == 'm' && name[2] == 'g' && name[3] == 'v' &&
      name[4] == 'i' && name[5] == 'e' && name[6] == 'w' && name[7] == '\0') {
    return caps | UID_CAP_GPU;
  }
  /* The update daemon talks to the network. */
  if (name[0] == 'n' && name[1] == 'o' && name[2] == 'v' && name[3] == 'u' &&
      name[4] == 's' && name[5] == 'd' && name[6] == '\0') {
    return caps | UID_CAP_UPDATE | UID_CAP_NET;
  }
  /* The browser is the desktop's window onto the network: SYS_HTTPS is its
   * only transport, and without NET every address it is asked for was refused
   * by the service layer before the request was even built - the page could
   * only render "connection failed", for http and https alike, on every
   * machine. SYS_HTTPS is still capability-checked per call; this only says
   * which program is allowed to make that call at all. */
  if (name[0] == 'b' && name[1] == 'r' && name[2] == 'o' && name[3] == 'w' &&
      name[4] == 's' && name[5] == 'e' && name[6] == 'r' && name[7] == '\0') {
    /* NET for SYS_HTTPS, and TIME so a cookie's expiry is converted from the
     * local clock with the real zone instead of a refusal. */
    return caps | UID_CAP_NET | UID_CAP_TIME;
  }
  /* The permission dialog polls pending prompts and records the user's
   * decision; only it and the shell (for `perm` management) hold PERM. */
  if (name[0] == 'p' && name[1] == 'e' && name[2] == 'r' && name[3] == 'm' &&
      name[4] == 'd' && name[5] == 'l' && name[6] == 'g' && name[7] == '\0') {
    return caps | UID_CAP_PERM;
  }
  /* A Win32 compatibility image may only reach its own gate. */
  if (name[0] == 'w' && name[1] == 'i' && name[2] == 'n' && name[3] == '3' &&
      name[4] == '2') {
    return UID_CAP_WIN32;
  }
  return caps;
}

uid_t uid_alloc(const char *name, UINT32 caps, UINT32 mem_pages_max) {
  UINT64 flags;
  UINT32 i;
  uid_t uid = UID_KERNEL;

  if (mem_pages_max < UID_MEM_PAGES_MIN) {
    mem_pages_max = UID_MEM_PAGES_MIN;
  }
  uid_lock(&flags);
  for (i = 1u; i < UID_MAX; i++) {
    if (g_uids[i].in_use == 0u) {
      memset(&g_uids[i], 0, sizeof(g_uids[i]));
      g_uids[i].in_use = 1u;
      g_uids[i].caps = caps;
      g_uids[i].mem_pages_max = mem_pages_max;
      g_uids[i].fds_max = UID_FDS_MAX_DEFAULT;
      g_uids[i].ports_max = UID_PORTS_MAX_DEFAULT;
      g_uids[i].vmem_max = UID_VMEM_MAX_DEFAULT;
      if (name != 0) {
        UINT32 n = 0u;
        while (name[n] != '\0' && n + 1u < sizeof(g_uids[i].name)) {
          g_uids[i].name[n] = name[n];
          n++;
        }
        g_uids[i].name[n] = '\0';
      }
      uid = (uid_t)i;
      g_uid_live++;
      break;
    }
  }
  uid_unlock(flags);
  if (uid == UID_KERNEL) {
    kputs("[UID] ERROR: identity table full, program not started\n");
  }
  return uid;
}

void uid_release(uid_t uid) {
  UINT64 flags;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return;
  }
  perm_uid_released(uid);
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u) {
    memset(&g_uids[uid], 0, sizeof(g_uids[uid]));
    if (g_uid_live > 0u) {
      g_uid_live--;
    }
  }
  uid_unlock(flags);
}

void uid_bind_pid(uid_t uid, UINT64 pid) {
  UINT64 flags;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return;
  }
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u) {
    g_uids[uid].pid = pid;
  }
  uid_unlock(flags);
}

uid_t uid_of_pid(UINT64 pid) {
  UINT64 flags;
  UINT32 i;
  uid_t uid = UID_KERNEL;

  if (pid == 0u) {
    return UID_KERNEL;
  }
  uid_lock(&flags);
  for (i = 1u; i < UID_MAX; i++) {
    if (g_uids[i].in_use != 0u && g_uids[i].pid == pid) {
      uid = (uid_t)i;
      break;
    }
  }
  uid_unlock(flags);
  return uid;
}

uid_t uid_current(void) {
  task_t *t = sched_current();

  return (t != 0) ? uid_of_pid(t->pid) : UID_KERNEL;
}

int uid_has(uid_t uid, UINT32 cap) {
  if (uid == UID_KERNEL) {
    return 1; /* the kernel may do anything with itself */
  }
  if (uid >= UID_MAX || g_uids[uid].in_use == 0u) {
    return 0;
  }
  return (g_uids[uid].caps & cap) != 0u;
}

int uid_charge_mem(uid_t uid, UINT32 pages) {
  UINT64 flags;
  int    ok = 0;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return 1; /* the kernel is not limited by an application budget */
  }
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u &&
      g_uids[uid].mem_pages_used + pages <= g_uids[uid].mem_pages_max) {
    g_uids[uid].mem_pages_used += pages;
    ok = 1;
  }
  uid_unlock(flags);
  if (ok == 0) {
    kputs("[UID] WARN memory budget exhausted for ");
    kputs(g_uids[uid].name);
    kputs("\n");
  }
  return ok;
}

void uid_release_mem(uid_t uid, UINT32 pages) {
  UINT64 flags;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return;
  }
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u) {
    g_uids[uid].mem_pages_used =
        (g_uids[uid].mem_pages_used > pages)
            ? (g_uids[uid].mem_pages_used - pages)
            : 0u;
  }
  uid_unlock(flags);
}

int uid_charge_vmem(uid_t uid) {
  UINT64 flags;
  int    ok = 0;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return 1;
  }
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u && g_uids[uid].vmem_used < g_uids[uid].vmem_max) {
    g_uids[uid].vmem_used++;
    ok = 1;
  }
  uid_unlock(flags);
  return ok;
}

void uid_release_vmem(uid_t uid) {
  UINT64 flags;

  if (uid == UID_KERNEL || uid >= UID_MAX) {
    return;
  }
  uid_lock(&flags);
  if (g_uids[uid].in_use != 0u && g_uids[uid].vmem_used > 0u) {
    g_uids[uid].vmem_used--;
  }
  uid_unlock(flags);
}

const uid_res_t *uid_get(uid_t uid) {
  if (uid >= UID_MAX || g_uids[uid].in_use == 0u) {
    return 0;
  }
  return &g_uids[uid];
}

UINT32 uid_count(void) {
  return g_uid_live;
}

void uid_dump(void) {
  UINT32 i;

  for (i = 1u; i < UID_MAX; i++) {
    if (g_uids[i].in_use == 0u) {
      continue;
    }
    kputs("[UID] ");
    kputs_hex((UINT64)i);
    kputs(" ");
    kputs(g_uids[i].name);
    kputs(" caps=");
    kputs_hex((UINT64)g_uids[i].caps);
    kputs(" mem=");
    kputs_hex((UINT64)g_uids[i].mem_pages_used);
    kputs("/");
    kputs_hex((UINT64)g_uids[i].mem_pages_max);
    kputs(" vmem=");
    kputs_hex((UINT64)g_uids[i].vmem_used);
    kputs("\n");
  }
}
