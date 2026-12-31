/**
 * Novus OS - NUC executable loader (M4).
 *
 * Implements docs/NUC 可执行二进制格式规范 V1.0.md sections 9-10: check
 * the header, map every segment at the address the compiler chose, apply
 * relocations, build a user stack, and hand the entry point to the
 * scheduler as a ring-3 task.
 *
 * The image arrives in reserved pages published by the boot stage: the
 * kernel cannot read the ESP itself after ExitBootServices. NUC has no
 * signature (unlike NKM) - it is a user program, confined by its page
 * table rather than by a key.
 */

#ifndef NOVUS_NUC_H
#define NOVUS_NUC_H

#include "uefi.h"
#include "vm.h"

/* Load `img` as a NUC program named `name` and make it runnable. Returns 0
 * on success, or one of the negative NOVUS_E* codes from the spec. */
int nuc_load(const void *img, UINT64 size, const char *name);

/* Load a program that loops on the yield syscall, for the scheduler to
 * fall back on when every real task has exited. */
int nuc_create_idle(void);

/* The kernel's init task: it collects the children whose parent died, so
 * an orphan is reparented to a task that actually waits for it. */
int nuc_create_init(void);

/* The work-queue worker: it drains the kernel work queue from task
 * context, which is where work that may block belongs. */
int nuc_create_worker(void);

/* Prepare an image in a fresh address space without starting a task.
 * The caller owns the space on success and gets the entry point and the
 * initial stack pointer. This is the half of the loader an exec needs. */
int nuc_prepare(const void *img, UINT64 size, const char *name,
                vm_space_t *sp, UINT64 *entry, UINT64 *rsp);

/* The same, for an image that is already in memory. */
int nuc_exec_image(const UINT8 *img, UINT64 size, const char *name,
                   vm_space_t *sp, UINT64 *entry, UINT64 *rsp);

/* A user task that never yields (`jmp $`). It exists to prove the timer
 * preempts: nothing in its code gives up the CPU, so if it is ever seen
 * being switched away from, the tick did it. */
int nuc_create_spin(void);

/* Start a task whose entry point is a page mapped without EXEC. It must
 * die on #PF with the instruction-fetch bit set; if it ever prints its
 * exit code as 0 the NX bit is not doing anything. */
int nuc_nx_probe(void);

/* Build a minimal .nuc in kernel memory - one text segment, `mov eax,142;
 * ret` - and load it. Exercises header checks, segment mapping, the user
 * stack, the trampoline and the exit syscall without needing a file on
 * the medium, so M4 is verifiable on any image. */
int nuc_selftest(void);

/* Wrap a flat segment blob in a one-segment NUC image (text at 0x400000,
 * readable/writable/executable, NUC_STACK_MIN of stack) and start it as a
 * ring-3 task. `entry` is the byte offset of the first instruction inside
 * the blob. Used by M6 for hand-assembled clients that have no compiler. */
int nuc_spawn_blob(const char *name, const UINT8 *blob, UINT32 size,
                   UINT32 entry, UINT32 bss);

/* Wrap a flat blob in a one-segment NUC image inside `out` and report the
 * image length. This is the byte-for-byte image nuc_spawn_blob hands the
 * loader; the system-application seeder writes exactly these bytes to
 * /Novus/bin so the file on the medium and the embedded copy are the same
 * program, not two variants. */
int nuc_pack_blob(const UINT8 *blob, UINT32 size, UINT8 *out, UINT32 cap,
                  UINT32 *out_size, UINT32 bss);

#endif /* NOVUS_NUC_H */
