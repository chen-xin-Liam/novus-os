/**
 * Novus OS - user crash capture, crash log records and query ABI.
 *
 * A fatal user exception or an unhandled crash signal (SIGSEGV/SIGBUS/
 * SIGILL/SIGFPE/SIGABRT/SIGTRAP/SIGQUIT) is captured into a fixed ring
 * before the task is retired. The ring entry holds the full user trap-frame
 * register set plus the task identity, and is exposed to user space through
 * SYS_CRASH so the crash dialog and the nsh `crash` command can present the
 * same record that gets written to /Novus/logs/crash.
 *
 * The capture path only copies bytes and enqueues a work item; it never
 * touches a filesystem from exception/trap context. The work queue later
 * formats the log, writes crash-NNNNNN.log + latest.log and asks the shell
 * to open the friendly crash dialog.
 */

#ifndef NOVUS_CRASH_H
#define NOVUS_CRASH_H

#include "uefi.h"
#include "idt.h"
#include "sched.h"

#define CRASH_RECORD_MAGIC   0x4E435243u /* "NCRC" little-endian */
#define CRASH_RECORD_VERSION 1u
#define CRASH_RING_MAX       8u
#define CRASH_KEEP_FILES     8u
#define CRASH_NAME_MAX       16u
#define CRASH_PATH_MAX       48u
#define CRASH_LOG_CAP        2048u
#define CRASH_LOG_DIR        "/Novus/logs/crash"
#define CRASH_LATEST_PATH    "/Novus/logs/crash/latest.log"

/* Record kinds. */
#define CRASH_KIND_EXCEPTION 1u
#define CRASH_KIND_SIGNAL    2u

/* log_state values. */
#define CRASH_LOG_PENDING 0u
#define CRASH_LOG_WRITTEN 1u
#define CRASH_LOG_FAILED  2u

/* SYS_CRASH operations (a = op, b = user buffer, c = length, d = index). */
#define CRASH_OP_STATS 0u
#define CRASH_OP_LAST  1u
#define CRASH_OP_GET   2u
#define CRASH_OP_FAULT 3u

/* Fixed ABI record copied by SYS_CRASH. Layout is mirrored in
 * apps/src/crashfmt.rs and _Static_assert'ed below. */
typedef struct {
  UINT64 seq;
  UINT64 uptime_ms;
  UINT64 pid;
  UINT64 tid;
  UINT64 ppid;
  UINT64 errcode;
  UINT64 cr2;
  UINT64 rip;
  UINT64 rsp;
  UINT64 rflags;
  UINT64 rax;
  UINT64 rbx;
  UINT64 rcx;
  UINT64 rdx;
  UINT64 rsi;
  UINT64 rdi;
  UINT64 rbp;
  UINT64 r8;
  UINT64 r9;
  UINT64 r10;
  UINT64 r11;
  UINT64 r12;
  UINT64 r13;
  UINT64 r14;
  UINT64 r15;
  UINT32 magic;
  UINT16 version;
  UINT16 kind;
  UINT32 signal;
  UINT32 vector;
  UINT32 uid;
  UINT32 log_state;
  UINT32 log_bytes;
  UINT32 reserved;
  char   name[CRASH_NAME_MAX];
  char   log_path[CRASH_PATH_MAX];
} crash_record_t;

_Static_assert(sizeof(crash_record_t) == 296u, "crash_record_t ABI");

typedef struct {
  UINT32 version;
  UINT32 count;
  UINT32 ring_count;
  UINT32 log_ok_count;
  UINT64 last_seq;
  UINT32 last_signal;
  UINT32 last_pid;
  UINT32 last_log_state;
  UINT32 reserved;
  UINT64 last_log_bytes;
  UINT64 dropped;
} crash_stats_t;

_Static_assert(sizeof(crash_stats_t) == 56u, "crash_stats_t ABI");

/* The user-visible fault descriptor returned by CRASH_OP_FAULT. Mirrors the
 * fields of signal_fault_t in signal.h. */
typedef struct {
  UINT64 valid;
  UINT64 signo;
  UINT64 vector;
  UINT64 errcode;
  UINT64 cr2;
  UINT64 rip;
} crash_fault_t;

_Static_assert(sizeof(crash_fault_t) == 48u, "crash_fault_t ABI");

void crash_init(void);

/* Capture from the user trap path. Safe in exception context: copies the
 * frame, appends to the ring and queues a work item, no disk I/O. */
void crash_capture_exception(const task_t *t, const trap_frame_t *f,
                             UINT32 sig, UINT32 vector, UINT64 errcode,
                             UINT64 cr2, int have_cr2);
void crash_capture_signal(const task_t *t, const trap_frame_t *f, UINT32 sig);

/* Query API used by SYS_CRASH and the host self test. `index` counts from
 * newest (0 = latest). Returns 0 on success, -1 when absent. */
int crash_last(crash_record_t *out);
int crash_get(UINT32 index_from_newest, crash_record_t *out);
void crash_stats(crash_stats_t *out);

/* Pending-log handoff between crash.c and crash_store.c. */
int  crash_take_pending(crash_record_t *out);
void crash_mark_log(UINT64 seq, UINT32 state, UINT32 bytes);
int  crash_has_pending(void);

/* Called once a second from the tick worker (and after a captured crash) to
 * make sure a dropped work-queue push is retried. */
void crash_service(void);

/* Pure formatting helpers (tested by scripts/crash-selftest). */
int  crash_format_path(UINT64 seq, char *buf, UINT32 cap);
UINT32 crash_format_log(const crash_record_t *rec, char *buf, UINT32 cap);
const char *crash_signal_name(UINT32 sig);
const char *crash_vector_name(UINT32 vector);
int  crash_is_crash_signal(UINT32 sig);

/* Implemented by kernel/crash_store.c (work-queue callback helper). */
void crash_store_flush(void);

#endif /* NOVUS_CRASH_H */
