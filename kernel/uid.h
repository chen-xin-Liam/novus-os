/**
 * Novus OS - application identity and resources (UID table).
 *
 * Every program that becomes a task gets an identity: a UID, a capability
 * set and a resource budget. The kernel hands them out automatically when
 * the program is started, so no application has to ask for anything and no
 * application can reach a service it was not given.
 *
 * UID 0 is the kernel itself (the shell, the compositor and the services
 * that live in ring 0). Every ring-3 program gets a UID from 1 upwards.
 * A UID is released when its task exits and can then be reused.
 *
 * Capabilities are bits, not a list: the service layer checks the bit that
 * belongs to the service before it runs the request. The set is derived from
 * what the program is (see uid_caps_for()).
 */

#ifndef NOVUS_UID_H
#define NOVUS_UID_H

#include "uefi.h"

typedef UINT32 uid_t;

#define UID_KERNEL 0u
#define UID_MAX    64u

/* What a UID may ask the kernel to do. */
#define UID_CAP_FS      (1u << 0)  /* files, directories, mounts        */
#define UID_CAP_MEM     (1u << 1)  /* memory and graphics objects       */
#define UID_CAP_GPU     (1u << 2)  /* surfaces, vsync, 3d               */
#define UID_CAP_POWER   (1u << 3)  /* power off, reboot                 */
#define UID_CAP_SESSION (1u << 4)  /* login, logout, account            */
#define UID_CAP_INSTALL (1u << 5)  /* the installer                     */
#define UID_CAP_UPDATE  (1u << 6)  /* the update service                */
#define UID_CAP_WIN32   (1u << 7)  /* the Win32 compatibility gate      */
#define UID_CAP_NET     (1u << 8)  /* https and the network stack       */
#define UID_CAP_DIAG    (1u << 9)  /* kernel log, process list, console input */
#define UID_CAP_TIME    (1u << 10) /* the clock's zone: a display preference */
#define UID_CAP_PERM    (1u << 11) /* decide/list/revoke runtime permission prompts */
#define UID_CAP_ALL     0xFFFu

/* Default budgets for a normal application. The memory budget counts the
 * kernel pages an application may hold at the same time. */
#define UID_MEM_PAGES_DEFAULT 512u /* 2 MiB of kernel heap             */
#define UID_MEM_PAGES_MIN      16u
#define UID_FDS_MAX_DEFAULT    16u
#define UID_PORTS_MAX_DEFAULT   8u
#define UID_VMEM_MAX_DEFAULT   32u

typedef struct {
  UINT32 in_use;
  UINT32 caps;
  UINT32 mem_pages_max;
  UINT32 mem_pages_used;
  UINT32 fds_max;
  UINT32 ports_max;
  UINT32 vmem_max;
  UINT32 vmem_used;
  UINT64 pid;
  char   name[16];
} uid_res_t;

/* Reset the table. Called once, before the first program starts. */
void uid_init(void);

/* Hand out a UID with its capabilities and budgets. Returns UID_KERNEL (0)
 * when the table is full, which the caller must treat as a failure: UID 0
 * is the kernel and must never be handed to an application. */
uid_t uid_alloc(const char *name, UINT32 caps, UINT32 mem_pages_max);

/* Give a UID back. Its budgets are released with it. */
void uid_release(uid_t uid);

/* The UID of a task, or UID_KERNEL when the pid is unknown. */
uid_t uid_of_pid(UINT64 pid);

/* Record which task a UID belongs to. */
void uid_bind_pid(uid_t uid, UINT64 pid);

/* The UID of the running task. */
uid_t uid_current(void);

/* The capability set a program of this name needs. The installer gets the
 * installer capability, the compositor the graphics one, and so on. */
UINT32 uid_caps_for(const char *name);

/* 1 when the UID carries the capability. */
int uid_has(uid_t uid, UINT32 cap);

/* Charge or release memory pages against a UID's budget. Charging more than
 * the budget allows fails with 0 and leaves the budget untouched. */
int  uid_charge_mem(uid_t uid, UINT32 pages);
void uid_release_mem(uid_t uid, UINT32 pages);

/* Charge a graphics object against the UID's object budget. */
int uid_charge_vmem(uid_t uid);
void uid_release_vmem(uid_t uid);

/* The resource table of a UID, or NULL. */
const uid_res_t *uid_get(uid_t uid);

/* Number of live UIDs (diagnostics). */
UINT32 uid_count(void);

/* One line per live UID: name, caps, memory budget. */
void uid_dump(void);

#endif /* NOVUS_UID_H */
