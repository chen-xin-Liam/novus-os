/**
 * Novus OS - the one place a program becomes a task.
 */

#include "kernel.h"
#include "prog.h"
#include "sched.h"
#include "uid.h"

task_t *prog_spawn_user(const char *name, const vm_space_t *space,
                        UINT64 entry, UINT64 user_rsp, UINT8 abi,
                        UINT32 caps, UINT32 mem_pages) {
  task_t *t;
  uid_t   uid;

  if (caps == 0u) {
    caps = uid_caps_for(name);
  }
  if (mem_pages == 0u) {
    mem_pages = UID_MEM_PAGES_DEFAULT;
  }
  /* The kernel's own programs (pid 0, the shell) keep UID 0: they are the
   * kernel, they are not an application, and they may do everything. */
  uid = uid_alloc(name, caps, mem_pages);
  if (uid == UID_KERNEL) {
    return 0;
  }
  t = sched_create_user_ex(name, space, entry, user_rsp, abi);
  if (t == 0) {
    uid_release(uid);
    return 0;
  }
  t->uid = (UINT32)uid;
  uid_bind_pid(uid, t->pid);
  kputs("[PROG] started ");
  kputs(name);
  kputs(" uid=");
  kputs_hex((UINT64)uid);
  kputs(" pid=");
  kputs_hex(t->pid);
  kputs("\n");
  return t;
}

task_t *prog_create_kernel(const char *name, const vm_space_t *space,
                           UINT64 entry, UINT64 user_rsp) {
  task_t *t = sched_create_user_ex(name, space, entry, user_rsp, TASK_ABI_NUC);

  if (t != 0) {
    t->uid = UID_KERNEL;
  }
  return t;
}

UINT32 prog_uid_of(const task_t *t) {
  if (t == 0) {
    return UID_KERNEL;
  }
  return t->uid;
}
