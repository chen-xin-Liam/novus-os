/**
 * Novus OS - host shim for the NUC loader test.
 *
 * Every program now becomes a task through prog_spawn_user() /
 * prog_create_kernel() (kernel/prog.h), because the loader also hands out the
 * program's identity: a UID, its capability set and a memory budget. The NUC
 * test builds kernel/nuc.c on its own and has no identity table, so the two
 * entry points are forwarded to the test's sched_create_user() stub, which is
 * what prog_* calls once it has decided on the identity.
 *
 * The identity arguments are dropped on purpose: the NUC image path does not
 * look at them, and dropping them keeps the test about segment loading rather
 * than about the identity table.
 */

#include "kernel.h"
#include "prog.h"
#include "sched.h"

task_t *prog_spawn_user(const char *name, const vm_space_t *space,
                        UINT64 entry, UINT64 user_rsp, UINT8 abi,
                        UINT32 caps, UINT32 mem_pages) {
  (void)abi;
  (void)caps;
  (void)mem_pages;
  return sched_create_user(name, space, entry, user_rsp);
}

task_t *prog_create_kernel(const char *name, const vm_space_t *space,
                           UINT64 entry, UINT64 user_rsp) {
  return sched_create_user(name, space, entry, user_rsp);
}
