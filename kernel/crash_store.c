/**
 * Novus OS - crash log persistence and friendly-dialog handoff.
 *
 * Runs only from the kernel work queue (task context, preemption excluded
 * while touching the shared VFS/NovusFS state). Formats each pending
 * crash record into /Novus/logs/crash/crash-NNNNNN.log, updates latest.log,
 * keeps the newest CRASH_KEEP_FILES logs and asks the deferred launcher to
 * bring up the crash dialog application.
 */

#include "kernel.h"
#include "crash.h"
#include "apps.h"
#include "irqctx.h"
#include "sched.h"
#include "session.h"
#include "vfs.h"

static char   g_log[CRASH_LOG_CAP];
static UINT32 g_busy;
static UINT64 g_notified_seq;

static vfs_fs_t *crash_root(void) {
  vfs_fs_t *root = vfs_root();

  if (root == NULL || root->readonly != 0u ||
      root->creat == NULL || root->write == NULL) {
    return NULL;
  }
  return root;
}

static int record_is_crashdlg(const crash_record_t *rec) {
  static const char name[] = "crashdlg";
  UINT32 i;

  for (i = 0u; i < sizeof(name); i++) {
    if (rec->name[i] != name[i]) {
      return 0;
    }
  }
  return 1;
}

void crash_store_flush(void) {
  vfs_fs_t *fs;
  crash_record_t rec;
  UINT32 attempts = 0u;
  int dir_state = 0; /* 0 unknown, 1 ready, -1 failed */
  int notify = 0;
  crash_record_t last;

  if (irqctx_active() ||
      __atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE) != 0u) {
    return;
  }
  sched_preempt_disable();
  fs = crash_root();
  while (attempts++ < CRASH_RING_MAX && crash_take_pending(&rec) != 0) {
    UINT32 len = crash_format_log(&rec, g_log, sizeof(g_log));
    UINT32 bytes = 0u;
    int ok = 0;

    if (fs != NULL && len > 0u) {
      if (dir_state == 0) {
        dir_state = vfs_mkdir_path(fs, CRASH_LOG_DIR) == 0 ? 1 : -1;
      }
      if (dir_state == 1 &&
          vfs_write_file(fs, rec.log_path, g_log, len) == 0) {
        ok = 1;
        bytes = len;
        (void)vfs_write_file(fs, CRASH_LATEST_PATH, g_log, len);
        if (rec.seq > CRASH_KEEP_FILES) {
          char old_path[CRASH_PATH_MAX];
          if (crash_format_path(rec.seq - CRASH_KEEP_FILES, old_path,
                                sizeof(old_path)) > 0) {
            (void)vfs_unlink_path(fs, old_path);
          }
        }
      }
    }
    crash_mark_log(rec.seq, ok ? CRASH_LOG_WRITTEN : CRASH_LOG_FAILED, bytes);
  }
  sched_preempt_enable();

  /* Only surface a record whose log pass has completed; a crash that
   * arrived while this pass was running owns its own queued work item. */
  if (crash_last(&last) == 0 && last.seq != g_notified_seq &&
      last.log_state != CRASH_LOG_PENDING) {
    g_notified_seq = last.seq;
    if (!record_is_crashdlg(&last) &&
        (last.kind == CRASH_KIND_EXCEPTION ||
         crash_is_crash_signal(last.signal)) &&
        session_logged_in()) {
      notify = 1;
    }
  }
#if CONFIG_NOVUS_APPS && CONFIG_NOVUS_WM
  if (notify != 0) {
    (void)apps_defer_launch("crashdlg");
  }
#else
  (void)notify;
#endif
  __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
}
