/**
 * Novus OS - the one place a program becomes a task.
 *
 * Loading an image and starting it used to be spread over the NUC loader,
 * the PE32 loader and the Win32 loader, each of them creating a task on
 * its own. Every one of them now comes through prog_spawn_user(), which
 * also hands out the program's identity: a UID, the capability set that
 * belongs to that program and a memory budget.
 *
 * The point is not bookkeeping. The service layer checks the capability
 * before it runs a request, so "the installer can write disks" is a fact
 * the kernel knows instead of a number the installer happens to know.
 */

#ifndef NOVUS_PROG_H
#define NOVUS_PROG_H

#include "uefi.h"
#include "sched.h"

/* Start a program.
 *
 * `space` is the address space the program runs in; it is copied into the
 * task, which then owns it. `abi` is TASK_ABI_*: it decides which
 * compatibility gate the program is held to. The capabilities and the
 * memory budget are derived from the program's name and can be overridden
 * with `caps`/`mem_pages` (pass 0 to use the defaults).
 *
 * Returns the task, or NULL when the identity table is full or the task
 * could not be created. On failure the UID is given back. */
task_t *prog_spawn_user(const char *name, const vm_space_t *space,
                        UINT64 entry, UINT64 user_rsp, UINT8 abi,
                        UINT32 caps, UINT32 mem_pages);

/* Start a kernel helper (the idle/spin/probe trampolines): a task with no
 * application identity. It may use the transport, but it owns no service
 * capability of its own. */
task_t *prog_create_kernel(const char *name, const vm_space_t *space,
                           UINT64 entry, UINT64 user_rsp);

/* The UID of a task, or UID_KERNEL (0) when the task has none. */
UINT32 prog_uid_of(const task_t *t);

#endif /* NOVUS_PROG_H */
