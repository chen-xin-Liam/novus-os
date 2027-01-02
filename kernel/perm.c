/**
 * Novus OS - unified application permission prompts (file/network/camera).
 *
 * The policy table, session state and pending prompt queue live here. No
 * allocation: every array is static and bounded, so the gate can run inside
 * a service call (including while other tasks are yielding).
 */

#include "kernel.h"
#include "perm.h"
#include "uid.h"
#include "apps.h"
#include "sched.h"
#include "svc.h"
#include "nvus_paths.h"
#include "../fs/vfs.h"

typedef struct {
  UINT32 used;
  uid_t  uid;
  char   app[PERM_APP_MAX];
  UINT8  state[PERM_KIND_COUNT];
} perm_slot_t;

typedef struct {
  UINT32 used;
  UINT32 id;
  uid_t  uid;
  UINT32 perm;
  UINT32 state;
  char   app[PERM_APP_MAX];
  char   reason[PERM_REASON_MAX];
} perm_prompt_t;

static perm_slot_t   g_slots[UID_MAX];
static perm_prompt_t g_prompts[PERM_PROMPT_MAX];
static perm_policy_file_t g_policy;
static UINT32        g_next_prompt_id = 1u;

/* ---- small bounded string helpers ------------------------------------- */

static UINT32 perm_len(const char *s) {
  UINT32 n = 0u;
  if (s == 0) return 0u;
  while (s[n] != '\0') n++;
  return n;
}

static void perm_copy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0u;

  if (dst == 0 || cap == 0u) return;
  if (src != 0) {
    while (src[i] != '\0' && i + 1u < cap) {
      dst[i] = src[i];
      i++;
    }
  }
  while (i < cap) {
    dst[i] = '\0';
    i++;
  }
}

static int perm_eq(const char *a, const char *b) {
  UINT32 i = 0u;

  if (a == 0 || b == 0) return 0;
  while (a[i] != '\0' || b[i] != '\0') {
    if (a[i] != b[i]) return 0;
    i++;
  }
  return 1;
}

static int perm_state_persisted(UINT8 s) {
  return s == PERM_STATE_GRANTED_ALWAYS || s == PERM_STATE_DENIED_ALWAYS;
}

static UINT32 perm_bit_at(UINT32 index) { return 1u << index; }

/* ---- persistent policy ------------------------------------------------ */

static void policy_reset(void) {
  memset(&g_policy, 0, sizeof(g_policy));
  g_policy.magic = PERM_POLICY_MAGIC;
  g_policy.version = (UINT16)PERM_POLICY_VERSION;
  g_policy.count = 0u;
}

static void policy_load(void) {
  vfs_fs_t *root;
  perm_policy_file_t tmp;
  UINT32 i;
  UINT32 j;

  policy_reset();
  if (vfs_root_persistent() == 0) return;
  root = vfs_root();
  if (root == 0) return;
  if (vfs_read_file(root, NVUS_PERM_FILE, &tmp, (UINT32)sizeof(tmp)) != 0) {
    return;
  }
  if (tmp.magic != PERM_POLICY_MAGIC ||
      tmp.version != (UINT16)PERM_POLICY_VERSION ||
      tmp.count > PERM_POLICY_MAX_APPS) {
    return;
  }
  /* Validate the whole file before trusting any row: a half-valid policy
   * must fall back to "ask" rather than silently granting a permission. */
  for (i = 0u; i < tmp.count; i++) {
    const perm_policy_entry_t *e = &tmp.entries[i];
    UINT32 n = 0u;

    while (n < PERM_APP_MAX && e->app[n] != '\0') n++;
    if (n == 0u || n >= PERM_APP_MAX) return;
    for (j = 0u; j < PERM_KIND_COUNT; j++) {
      UINT8 s = e->state[j];
      if (s != PERM_STATE_ASK && !perm_state_persisted(s)) return;
    }
    for (j = 0u; j < n; j++) {
      if ((UINT8)e->app[j] < 0x20u) return;
    }
  }
  g_policy.magic = PERM_POLICY_MAGIC;
  g_policy.version = (UINT16)PERM_POLICY_VERSION;
  g_policy.count = tmp.count;
  for (i = 0u; i < tmp.count; i++) {
    g_policy.entries[i] = tmp.entries[i];
  }
}

static void policy_save(void) {
  vfs_fs_t *root;

  if (vfs_root_persistent() == 0) return;
  root = vfs_root();
  if (root == 0) return;
  (void)vfs_mkdir_path(root, NVUS_PERM_DIR);
  (void)vfs_write_file(root, NVUS_PERM_FILE, &g_policy,
                       (UINT32)sizeof(g_policy));
}

static perm_policy_entry_t *policy_find(const char *app) {
  UINT32 i;

  if (app == 0 || app[0] == '\0') return 0;
  for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
    if (g_policy.entries[i].app[0] != '\0' &&
        perm_eq(g_policy.entries[i].app, app)) {
      return &g_policy.entries[i];
    }
  }
  return 0;
}

static perm_policy_entry_t *policy_add(const char *app) {
  UINT32 i;
  perm_policy_entry_t *e = policy_find(app);

  if (e != 0) return e;
  for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
    if (g_policy.entries[i].app[0] == '\0') {
      memset(&g_policy.entries[i], 0, sizeof(g_policy.entries[i]));
      perm_copy(g_policy.entries[i].app, PERM_APP_MAX, app);
      return &g_policy.entries[i];
    }
  }
  return 0;
}

static void policy_set(const char *app, UINT32 index, UINT8 state) {
  perm_policy_entry_t *e;

  if (app == 0 || app[0] == '\0' || index >= PERM_KIND_COUNT) return;
  e = policy_add(app);
  if (e == 0) return;
  e->state[index] = state;
  if (policy_find(app) != 0) {
    /* Keep count meaningful for diagnostics; list walks by name. */
    UINT32 n = 0u;
    UINT32 i;
    for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
      if (g_policy.entries[i].app[0] != '\0') n++;
    }
    g_policy.count = (UINT16)n;
  }
  policy_save();
}

/* ---- per-UID session slots -------------------------------------------- */

void perm_uid_released(UINT32 uid) {
  if (uid == 0u || uid >= UID_MAX) return;
  memset(&g_slots[uid], 0, sizeof(g_slots[uid]));
}

static perm_slot_t *slot_sync(uid_t uid, const char *app) {
  perm_slot_t *s;
  UINT32 i;

  if (uid == 0u || uid >= UID_MAX) return 0;
  s = &g_slots[uid];
  if (s->used != 0u && s->uid == uid && perm_eq(s->app, app)) {
    return s;
  }
  memset(s, 0, sizeof(*s));
  s->used = 1u;
  s->uid = uid;
  perm_copy(s->app, PERM_APP_MAX, app);
  for (i = 0u; i < PERM_KIND_COUNT; i++) {
    perm_policy_entry_t *e = policy_find(app);
    UINT8 st = PERM_STATE_ASK;
    if (e != 0 && perm_state_persisted(e->state[i])) {
      st = e->state[i];
    }
    s->state[i] = st;
  }
  return s;
}

static void slot_reset_states(perm_slot_t *s) {
  UINT32 i;
  for (i = 0u; i < PERM_KIND_COUNT; i++) s->state[i] = PERM_STATE_ASK;
}

/* ---- init / names ------------------------------------------------------ */

void perm_init(void) {
  memset(g_slots, 0, sizeof(g_slots));
  memset(g_prompts, 0, sizeof(g_prompts));
  g_next_prompt_id = 1u;
  policy_load();
}

const char *perm_kind_name(UINT32 bit) {
  if (bit == PERM_FILE) return "file";
  if (bit == PERM_NET) return "network";
  if (bit == PERM_CAMERA) return "camera";
  return "unknown";
}

int perm_trusted_name(const char *name) {
  /* Core components that must keep working without a modal sheet: the
   * compositor, login/installer/first-boot, updater, text shell, and the
   * permission dialog itself. User-facing applications (browser, file
   * manager, editors, image viewer, ...) are deliberately not trusted. */
  static const char *const k_trusted[] = {
      "permdlg", "dwm", "session", "setup", "oobe", "novusd", "nsh", "taskbar"
  };
  UINT32 i;

  if (name == 0) return 0;
  for (i = 0u; i < sizeof(k_trusted) / sizeof(k_trusted[0]); i++) {
    if (perm_eq(name, k_trusted[i])) return 1;
  }
  return 0;
}

UINT32 perm_bit_for_op(UINT32 op) {
  switch (op) {
    case SYS_OPEN:
    case SYS_READ:
    case SYS_FWRITE:
    case SYS_CLOSE:
    case SYS_STAT:
    case SYS_OPENDIR:
    case SYS_READDIR:
    case SYS_MKDIR:
    case SYS_UNLINK:
    case SYS_RENAME:
    case SYS_LINK:
    case SYS_OPENAT:
    case SYS_PREAD:
    case SYS_PWRITE:
    case SYS_FSYNC:
    case SYS_READV:
    case SYS_WRITEV:
    case SYS_FTRUNCATE:
    case SYS_RMDIR:
    case SYS_IOCTL:
    case SYS_FSTAT:
    case SYS_TRUNCATE:
    case SYS_DUP:
    case SYS_DUP2:
    case SYS_FCNTL:
    case SYS_LSEEK:
    case SYS_MOUNT:
    case SYS_UMOUNT:
    case SYS_MOUNTS:
    case SYS_STATFS:
      return PERM_FILE;
    case SYS_HTTPS:
    case SYS_NETPROTO:
    case SYS_FTPD:
    case SYS_SMBD:
      return PERM_NET;
    default:
      return 0u;
  }
}

/* ---- status / requests ------------------------------------------------ */

int perm_status(uid_t uid, const char *app, user_perm_status_t *out) {
  perm_slot_t *s;
  UINT32 i;

  if (out == 0) return -1;
  memset(out, 0, sizeof(*out));
  if (uid == 0u) {
    out->allowed = PERM_ALL;
    out->trusted = 1u;
    for (i = 0u; i < PERM_KIND_COUNT; i++) {
      out->state[i] = PERM_STATE_GRANTED_ALWAYS;
    }
    return 0;
  }
  if (uid >= UID_MAX) return -1;
  s = slot_sync(uid, app != 0 ? app : "unknown");
  if (s == 0) return -1;
  out->trusted = (UINT32)(perm_trusted_name(s->app) ? 1u : 0u);
  for (i = 0u; i < PERM_KIND_COUNT; i++) {
    out->state[i] = s->state[i];
    if (s->state[i] == PERM_STATE_GRANTED_ONCE ||
        s->state[i] == PERM_STATE_GRANTED_ALWAYS) {
      out->allowed |= perm_bit_at(i);
    }
  }
  return 0;
}

static perm_prompt_t *prompt_find(UINT32 id) {
  UINT32 i;
  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    if (g_prompts[i].used != 0u && g_prompts[i].id == id) {
      return &g_prompts[i];
    }
  }
  return 0;
}

static perm_prompt_t *prompt_alloc(void) {
  UINT32 i;
  perm_prompt_t *slot = 0;

  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    if (g_prompts[i].used == 0u ||
        g_prompts[i].state != PERM_PROMPT_PENDING) {
      slot = &g_prompts[i];
      break;
    }
  }
  if (slot == 0) slot = &g_prompts[0];
  memset(slot, 0, sizeof(*slot));
  slot->used = 1u;
  slot->id = g_next_prompt_id++;
  if (g_next_prompt_id == 0u) g_next_prompt_id = 1u;
  if (slot->id == 0u) slot->id = g_next_prompt_id++;
  return slot;
}

int perm_request(uid_t uid, const char *app, UINT32 mask, const char *reason,
                 UINT32 *prompt_id) {
  perm_slot_t *s;
  UINT32 i;
  UINT32 need = 0u;
  UINT32 denied_always = 0u;
  perm_prompt_t *p;

  if (prompt_id != 0) *prompt_id = 0u;
  if (mask == 0u || (mask & ~PERM_ALL) != 0u || app == 0) {
    return PERM_REQ_INVALID;
  }
  if (uid == 0u) return PERM_REQ_OK;
  s = slot_sync(uid, app);
  if (s == 0) return PERM_REQ_INVALID;
  for (i = 0u; i < PERM_KIND_COUNT; i++) {
    UINT32 bit = perm_bit_at(i);
    if ((mask & bit) == 0u) continue;
    if (s->state[i] == PERM_STATE_GRANTED_ONCE ||
        s->state[i] == PERM_STATE_GRANTED_ALWAYS) {
      continue;
    }
    if (s->state[i] == PERM_STATE_DENIED_ALWAYS) {
      denied_always |= bit;
    } else {
      need |= bit;
    }
  }
  if (denied_always == 0u && need == 0u) return PERM_REQ_OK;
  if (denied_always != 0u) return PERM_REQ_DENIED;

  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    p = &g_prompts[i];
    if (p->used != 0u && p->state == PERM_PROMPT_PENDING &&
        p->uid == uid && p->perm == need) {
      if (prompt_id != 0) *prompt_id = p->id;
      return PERM_REQ_PENDING_OLD;
    }
  }
  p = prompt_alloc();
  p->uid = uid;
  p->perm = need;
  p->state = PERM_PROMPT_PENDING;
  perm_copy(p->app, PERM_APP_MAX, app);
  perm_copy(p->reason, PERM_REASON_MAX, reason);
  if (prompt_id != 0) *prompt_id = p->id;
  return PERM_REQ_PENDING;
}

int perm_prompt_poll(user_perm_prompt_t *out) {
  UINT32 i;

  if (out == 0) return 0;
  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    perm_prompt_t *p = &g_prompts[i];
    if (p->used != 0u && p->state == PERM_PROMPT_PENDING) {
      memset(out, 0, sizeof(*out));
      out->id = p->id;
      out->uid = p->uid;
      out->perm = p->perm;
      out->state = p->state;
      perm_copy(out->app, PERM_APP_MAX, p->app);
      perm_copy(out->reason, PERM_REASON_MAX, p->reason);
      return 1;
    }
  }
  return 0;
}

int perm_prompt_state(UINT32 id) {
  perm_prompt_t *p = prompt_find(id);
  if (p == 0) return -1;
  return (int)p->state;
}

int perm_prompt_cancel(UINT32 id) {
  perm_prompt_t *p = prompt_find(id);
  if (p == 0 || p->state != PERM_PROMPT_PENDING) return -1;
  p->state = PERM_PROMPT_CANCELLED;
  return 0;
}

int perm_decide(UINT32 id, UINT32 decision) {
  perm_prompt_t *p = prompt_find(id);
  perm_slot_t *s;
  UINT8 new_state;
  UINT32 i;

  if (p == 0 || p->state != PERM_PROMPT_PENDING) return -1;
  if (decision > PERM_DECISION_DENY_ALWAYS) return -2;
  if (decision == PERM_DECISION_ALLOW_ONCE) {
    new_state = PERM_STATE_GRANTED_ONCE;
  } else if (decision == PERM_DECISION_ALLOW_ALWAYS) {
    new_state = PERM_STATE_GRANTED_ALWAYS;
  } else if (decision == PERM_DECISION_DENY_ONCE) {
    new_state = PERM_STATE_DENIED_ONCE;
  } else {
    new_state = PERM_STATE_DENIED_ALWAYS;
  }
  if (p->uid != 0u && p->uid < UID_MAX) {
    s = slot_sync(p->uid, p->app);
    if (s != 0) {
      for (i = 0u; i < PERM_KIND_COUNT; i++) {
        if ((p->perm & perm_bit_at(i)) != 0u) s->state[i] = new_state;
      }
    }
  }
  if (perm_state_persisted(new_state)) {
    for (i = 0u; i < PERM_KIND_COUNT; i++) {
      if ((p->perm & perm_bit_at(i)) != 0u) {
        policy_set(p->app, i, new_state);
      }
    }
  }
  p->state = (decision == PERM_DECISION_ALLOW_ONCE ||
              decision == PERM_DECISION_ALLOW_ALWAYS)
                 ? PERM_PROMPT_ALLOWED
                 : PERM_PROMPT_DENIED;
  return 0;
}

int perm_list_policy(UINT32 index, user_perm_entry_t *out) {
  UINT32 i;
  UINT32 seen = 0u;

  if (out == 0) return -1;
  for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
    perm_policy_entry_t *e = &g_policy.entries[i];
    if (e->app[0] == '\0') continue;
    if (seen == index) {
      memset(out, 0, sizeof(*out));
      perm_copy(out->app, PERM_APP_MAX, e->app);
      out->state[0] = e->state[0];
      out->state[1] = e->state[1];
      out->state[2] = e->state[2];
      return 1;
    }
    seen++;
  }
  return 0;
}

int perm_revoke(const char *app) {
  UINT32 i;
  UINT32 removed = 0u;
  int all = (app == 0 || app[0] == '\0' || (app[0] == '*' && app[1] == '\0'));

  if (!all && perm_len(app) >= PERM_APP_MAX) return -1;
  for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
    perm_policy_entry_t *e = &g_policy.entries[i];
    if (e->app[0] == '\0') continue;
    if (all || perm_eq(e->app, app)) {
      memset(e, 0, sizeof(*e));
      removed++;
    }
  }
  for (i = 0u; i < UID_MAX; i++) {
    perm_slot_t *s = &g_slots[i];
    if (s->used == 0u) continue;
    if (all || perm_eq(s->app, app)) slot_reset_states(s);
  }
  for (i = 0u; i < PERM_PROMPT_MAX; i++) {
    perm_prompt_t *p = &g_prompts[i];
    if (p->used != 0u && p->state == PERM_PROMPT_PENDING &&
        (all || perm_eq(p->app, app))) {
      p->state = PERM_PROMPT_CANCELLED;
    }
  }
  g_policy.count = 0u;
  for (i = 0u; i < PERM_POLICY_MAX_APPS; i++) {
    if (g_policy.entries[i].app[0] != '\0') g_policy.count++;
  }
  policy_save();
  return (int)removed;
}

/* ---- dialog launch and automatic gate ---------------------------------- */

void perm_kick_dialog(void) {
  if (apps_count() == 0u) return;
  (void)apps_defer_launch("permdlg");
}

static const char *default_reason(UINT32 bit) {
  if (bit == PERM_FILE) return "Access your files and app data";
  if (bit == PERM_NET) return "Connect to the network";
  if (bit == PERM_CAMERA) return "Use the camera";
  return "Requested permission";
}

int perm_gate(uid_t uid, const char *app, UINT32 bit) {
  perm_slot_t *s;
  UINT32 id = 0u;
  UINT64 start;
  UINT64 next_kick;
  int rc;
  int st;
  UINT32 i;

  if (uid == 0u) return 0;
  if (bit == 0u || (bit & ~PERM_ALL) != 0u || app == 0) return -1;
  if (perm_trusted_name(app)) return 0;
  if (apps_count() == 0u) return -1;
  s = slot_sync(uid, app);
  if (s == 0) return -1;
  for (i = 0u; i < PERM_KIND_COUNT; i++) {
    if ((bit & perm_bit_at(i)) == 0u) continue;
    if (s->state[i] == PERM_STATE_GRANTED_ONCE ||
        s->state[i] == PERM_STATE_GRANTED_ALWAYS) {
      return 0;
    }
    if (s->state[i] == PERM_STATE_DENIED_ALWAYS) return -1;
  }
  rc = perm_request(uid, app, bit, default_reason(bit), &id);
  if (rc == PERM_REQ_OK) return 0;
  if (rc == PERM_REQ_DENIED || rc == PERM_REQ_INVALID) return -1;
  perm_kick_dialog();
  start = sched_ticks();
  next_kick = 200u;
  for (;;) {
    UINT64 elapsed;
    st = perm_prompt_state(id);
    if (st == PERM_PROMPT_ALLOWED) return 0;
    if (st == PERM_PROMPT_DENIED || st == PERM_PROMPT_CANCELLED) return -1;
    if (st < 0) return -1;
    elapsed = sched_ticks() - start;
    if (elapsed >= PERM_GATE_WAIT_TICKS) {
      (void)perm_prompt_cancel(id);
      return -1;
    }
    if (elapsed >= next_kick) {
      /* The short-lived dialog may have exited just before this request
       * was queued: re-raise it until the prompt is answered or expires. */
      perm_kick_dialog();
      next_kick = elapsed + 200u;
    }
    sched_yield();
  }
}
