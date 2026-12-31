/**
 * Novus OS - built-in applications (M8).
 *
 * The three system applications are Rust programs (apps/), compiled to
 * flat NUC blobs and embedded in the kernel image at build time. Nothing
 * has to be read from a medium after ExitBootServices, so they are always
 * there - the "built-in" part of README 19.1's M8.
 *
 * The shell and the sysinfo service both start them through this table,
 * which keeps the blob list in one place: a name, a pointer and a size.
 */

#ifndef NOVUS_APPS_H
#define NOVUS_APPS_H

#include "uefi.h"

#define APPS_MAX 12 /* built-in images: table entries plus room for one demo */
#define APPS_EAUTH (-101)

/* Number of embedded applications. */
UINT32 apps_count(void);

/* Name of application `i` ("fileman", "taskman", "settings"), used as the
 * task name so the task manager can show it and a second launch can be
 * refused. NULL when `i` is out of range. */
const char *apps_name(UINT32 i);

/* Blob bytes, for the file manager's /apps listing. apps_bss() is the
 * app's .bss size: the flat blob stops at the last PROGBITS byte, and the
 * NUC loader maps NUC_SEG_BSS from fresh zero pages. */
UINT32      apps_size(UINT32 i);
const UINT8 *apps_data(UINT32 i);
UINT32      apps_bss(UINT32 i);

/* Start application `i` as a ring-3 task. Returns 0 on success, a negative
 * NOVUS_E* code otherwise, or APPS_ERUNNING when a task with that name is
 * already alive - a desktop where every click on "Files" starts a new copy
 * of the file manager is not a desktop. */
#define APPS_ERUNNING (-100)
int apps_launch(UINT32 i);

/* Look an application up by name; returns -1 when there is none. */
int apps_find(const char *name);

/* Start by name. The shell and the session manager use this so adding an
 * application cannot silently shift what a table index means. */
int apps_launch_name(const char *name);

/* Start a system service by name without requiring a logged-in session.
 * Used for the Mini-DWM compositor, which must be up for the desktop to
 * composite. Same return codes as apps_launch(), minus the auth gate. */
int apps_launch_service(const char *name);

/* Deferred launch. Loading an image reads the file system and builds page
 * tables, which must never happen inside the timer tick that carries the
 * click. The request is parked here and serviced from a context where
 * blocking work is legal. Requests queue up to APPS_DEFER_SLOTS deep, so two
 * clicks that land in the same tick both start. */
int apps_defer_launch(const char *name);

/* Perform every parked launch, in request order. Returns 0 when nothing was
 * pending, otherwise the code from the last apps_launch_name(). */
int apps_service_deferred(void);

/* ---- Win32 compatibility images (M9) ---------------------------------- */
/* Kept as a second table so the NUC indices above (and everything the
 * sysinfo /apps listing publishes) stay unchanged. */

UINT32       apps_win32_count(void);
const char  *apps_win32_name(UINT32 i);
UINT32       apps_win32_size(UINT32 i);

/* Look a compatibility image up by name; -1 when there is none. */
int apps_win32_find(const char *name);

/* Load and start image `i` as a TASK_ABI_WIN32 process. Same return codes
 * as apps_launch(), plus the PE_E* codes from kernel/pe.h. */
int apps_win32_launch(UINT32 i);

/* ---- PE32 images on the WOW32 executor (M13) ------------------------- */
/* A third table so neither the NUC indices above nor the PE32+ table move. */
UINT32       apps_wow32_count(void);
const char  *apps_wow32_name(UINT32 i);
UINT32       apps_wow32_size(UINT32 i);
int          apps_wow32_find(const char *name);
int          apps_wow32_launch(UINT32 i);

#endif /* NOVUS_APPS_H */
