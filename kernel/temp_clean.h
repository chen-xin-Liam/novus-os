/**
 * Novus OS - temporary/cache cleanup policy engine.
 *
 * One small kernel module owns the cleanup policy, the persisted config
 * (cleanup.cfg), the boot/periodic triggers and the "clean now" entry point.
 * A single bounded scan walks the enabled roots (/tmp, /temp and the user's
 * cache), deletes regular files, optionally prunes emptied subdirectories,
 * and never touches the handoff slots under /temp when keep_slots is on.
 *
 * The module only needs a root vfs_fs_t for files (through vfs_root()),
 * config storage (vfs_read_file/vfs_write_file) and clock_monotonic_ns().
 * The host selftest supplies a tiny in-memory VFS backend, so the real scan,
 * policy checks and persistence code are exercised without a disk image.
 */

#ifndef NOVUS_TEMP_CLEAN_H
#define NOVUS_TEMP_CLEAN_H

#include "uefi.h"

#define TEMP_CLEAN_CFG_VERSION 1u

#define TEMP_CLEAN_MAX_INTERVAL_MIN 1440u
#define TEMP_CLEAN_MIN_MAX_FILES    1u
#define TEMP_CLEAN_MAX_MAX_FILES    512u

#define TEMP_CLEAN_TRIGGER_NONE     0u
#define TEMP_CLEAN_TRIGGER_BOOT     1u
#define TEMP_CLEAN_TRIGGER_PERIODIC 2u
#define TEMP_CLEAN_TRIGGER_MANUAL   3u

#define TEMP_CLEAN_OK        0
#define TEMP_CLEAN_EINVAL   -1
#define TEMP_CLEAN_EBUSY    -2

/* Policy. Values are validated by temp_clean_apply_cfg(); booleans are 0/1,
 * interval_min is 0..1440 (0 disables the periodic trigger), max_files is
 * 1..512 and max_bytes is the per-run freed-byte budget (0 = unlimited). */
typedef struct {
  UINT8  auto_enabled;       /* master switch for boot + periodic runs */
  UINT8  run_on_boot;
  UINT8  clean_tmp;          /* /tmp */
  UINT8  clean_temp;         /* /temp (slots protected by keep_slots) */
  UINT8  clean_cache;        /* /Users/alice/.cache */
  UINT8  recurse;            /* descend into subdirectories (depth <= 8) */
  UINT8  keep_slots;         /* protect /temp/launch and /temp/novusd */
  UINT8  remove_empty_dirs;  /* prune empty subdirectories after cleanup */
  UINT16 interval_min;
  UINT16 max_files;
  UINT32 max_bytes;
} temp_clean_cfg_t;

/* Last-run and cumulative counters exposed to sysinfo and the UIs. */
typedef struct {
  UINT32 version;            /* increments on every policy change */
  UINT32 runs;               /* total cleanup runs (all triggers) */
  UINT32 last_trigger;       /* TEMP_CLEAN_TRIGGER_* */
  UINT32 last_scanned;       /* regular files inspected */
  UINT32 last_deleted_files;
  UINT32 last_deleted_dirs;
  UINT32 last_skipped;       /* protected / capped / not-empty entries */
  UINT32 last_errors;        /* list or delete failures */
  UINT32 last_limit_hit;     /* 1 when a cap stopped the run early */
  UINT64 last_freed_bytes;
  UINT64 total_freed_bytes;
  UINT32 last_run_uptime_sec;
  UINT32 last_duration_ms;
} temp_clean_status_t;

/* Load persisted policy (or defaults) and reset runtime counters. */
void temp_clean_init(void);

/* Copy of the active policy. */
void temp_clean_get_cfg(temp_clean_cfg_t *out);

/* Validate and install a complete policy. Persists to cleanup.cfg when the
 * root volume survives a reboot; on live media the change is RAM-only.
 * Returns TEMP_CLEAN_OK or TEMP_CLEAN_EINVAL (policy left unchanged). */
int temp_clean_apply_cfg(const temp_clean_cfg_t *cfg);

/* Restore defaults, persist and reset the periodic anchor. */
void temp_clean_reset_defaults(void);

/* 1 when the policy asks for a cleanup during boot. */
int temp_clean_boot_wanted(void);

/* Workqueue callback: runs one boot-triggered cleanup. */
void temp_clean_boot_work(void *arg);

/* Run one cleanup now. `trigger` is TEMP_CLEAN_TRIGGER_*.
 * Returns TEMP_CLEAN_OK or TEMP_CLEAN_EBUSY if another run is in flight. */
int temp_clean_run(UINT32 trigger);

/* Periodic trigger check. `now_ns` is monotonic nanoseconds and exists so
 * the host test can drive time directly; temp_clean_tick() supplies the
 * kernel clock. Returns 1 when a periodic run was launched, 0 otherwise. */
int temp_clean_poll(UINT64 now_ns);
void temp_clean_tick(void);

/* Snapshot of policy version, counters and last-run results. */
void temp_clean_status(temp_clean_status_t *out);

/* Test/diagnostic helper: validate a policy struct without applying it. */
int temp_clean_cfg_valid(const temp_clean_cfg_t *cfg);

#endif /* NOVUS_TEMP_CLEAN_H */
