/**
 * Novus OS - NUC loader (M4).
 *
 * Layout, per the frozen spec: a 48-byte header, seg_count x 32 bytes of
 * segment table, sym_count x 24 of symbols, rel_count x 16 of relocations,
 * then the string table and the segment data. Everything is little-endian.
 *
 * The loader never trusts a field: every table offset is checked against
 * the file size before it is read, and every segment against the file
 * before it is copied. A truncated or hand-edited .nuc is a load failure,
 * not a kernel fault.
 */

#include "kernel.h"
#include "nuc.h"
#include "vm.h"
#include "sched.h"
#include "prog.h"
#include "pmm.h"
#include "mm.h"

#define NUC_HDR_SIZE   48u
#define NUC_SEG_SIZE   32u
#define NUC_SYM_SIZE   24u
#define NUC_REL_SIZE   16u
#define NUC_MAX_SEGS   16u
#define NUC_USER_LIMIT 0x0000800000000000ULL

#define NUC_SEG_TEXT   0u
#define NUC_SEG_BSS    2u

#define NUC_EINVAL     (-1)
#define NUC_ENOMEM     (-2)
#define NUC_ENOTFOUND  (-3)
#define NUC_EIO        (-6)
#define NUC_EOVERFLOW  (-11)

#define NUC_STACK_TOP    0x00000000A0000000ULL /* 2.5 GiB, clear of the image */
#define NUC_TRAMPOLINE   0x0000000090000000ULL /* 2.25 GiB */
#define NUC_STACK_MIN    0x0000000000010000ULL /* 64 KiB */
/* Cap for a stack_size a .nuc asks for. 4 MiB: the built-in apps are Rust
 * images whose frames are large (nsh keeps its scrollback, the Nuomi arena
 * and the interpreter's recursion on the stack), and the interpreter needs
 * room for a few hundred nested calls. A user image still gets exactly what
 * its header asks for, clamped to this. */
#define NUC_STACK_MAX    0x0000000000400000ULL /* 4 MiB */

typedef struct {
  UINT8  magic[4];
  UINT16 abi_version;
  UINT16 compile_flag;
  UINT32 entry_point;
  UINT16 seg_count;
  UINT16 sym_count;
  UINT32 strtab_offset;
  UINT32 rel_offset;
  UINT32 stack_size;
  UINT32 rel_count;
  UINT8  reserved[16];
} __attribute__((packed)) nuc_hdr_t;

typedef struct {
  UINT32 type;
  UINT32 file_offset;
  UINT64 vaddr;
  UINT64 size;
  UINT32 flags;
  UINT32 reserved;
} __attribute__((packed)) nuc_seg_t;

typedef struct {
  UINT32 name_off;
  UINT8  type;
  UINT8  bind;
  UINT16 shndx;
  UINT64 value;
  UINT64 size;
} __attribute__((packed)) nuc_sym_t;

typedef struct {
  UINT64 r_offset;
  UINT32 r_type;
  UINT32 sym_idx;
} __attribute__((packed)) nuc_rel_t;

/* One loaded segment, kept for relocation. */
typedef struct {
  UINT64 vaddr;
  UINT64 size;
} loaded_seg_t;

#define NUC_R_ABS32 1u
#define NUC_R_PC32  2u

/* Segment ranges are validated before any page is mapped. */
static int ranges_overlap(UINT64 a, UINT64 a_end, UINT64 b, UINT64 b_end) {
  return a < b_end && b < a_end;
}

static int seg_contains(const loaded_seg_t *segs, UINT32 nsegs, UINT64 va,
                        UINT64 len) {
  UINT32 i;

  for (i = 0; i < nsegs; i++) {
    if (va >= segs[i].vaddr && len <= segs[i].size &&
        va - segs[i].vaddr <= segs[i].size - len) {
      return 1;
    }
  }
  return 0;
}

/* Physical pages may be scattered. Translate each byte so even a 32-bit
 * relocation crossing a page boundary never writes an adjacent frame. */
static int relocate32(vm_space_t *sp, UINT64 va, UINT32 value) {
  UINT32 i;

  for (i = 0; i < 4u; i++) {
    UINT64 phys = vm_translate(sp, va + i);
    if (phys == 0) {
      return NUC_EINVAL;
    }
    *(UINT8 *)phys_to_virt(phys) = (UINT8)(value >> (8u * i));
  }
  return 0;
}

static UINT16 rd16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}
static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}
static UINT64 rd64(const UINT8 *p) {
  return (UINT64)rd32(p) | ((UINT64)rd32(p + 4) << 32);
}

/* Map `pages` fresh physical pages at `va` and copy `src` (may be NULL)
 * into them. Returns the physical base, or 0. */
static UINT64 map_pages(vm_space_t *sp, UINT64 va, UINT64 pages,
                        const UINT8 *src, UINT64 copy_len, UINT32 prot) {
  UINT64 i;
  UINT64 first_phys = 0;

  for (i = 0; i < pages; i++) {
    UINT64 phys = (UINT64)(UINTN)pmm_alloc_page();
    UINT8 *dst;

    if (phys == 0) {
      return 0;
    }
    if (i == 0) {
      first_phys = phys;
    }
    dst = (UINT8 *)phys_to_virt(phys);
    memset(dst, 0, 4096);
    if (src != NULL) {
      UINT64 off = i * 4096u;
      UINT64 n = (copy_len > off) ? copy_len - off : 0;
      if (n > 4096u) {
        n = 4096u;
      }
      if (n != 0) {
        memcpy(dst, src + off, n);
      }
    }
    if (vm_user_map(sp, va + i * 4096u, phys, prot) != 0) {
      pmm_free_page((void *)(UINTN)phys);
      return 0;
    }
  }
  return first_phys;
}

/* The little stub a returning program lands on: take the return value in
 * RAX, pass it to exit(60). mochi's code generator ends a program with a
 * plain `ret`, which would otherwise jump to whatever the stack held. */
static const UINT8 trampoline_code[] = {
    0x48, 0x89, 0xC7,             /* mov %rax, %rdi */
    0xB8, 0x3C, 0x00, 0x00, 0x00, /* mov $60, %eax  (SYS_EXIT) */
    0x0F, 0x05,                   /* syscall */
    0xF4,                         /* hlt, if syscall ever returns */
};

static int nuc_load_into(const UINT8 *img, UINT64 size, const char *name,
                         const nuc_hdr_t *hdr, loaded_seg_t *segs,
                         vm_space_t *sp, int spawn, UINT64 *out_entry,
                         UINT64 *out_rsp) {
  UINT32 i;
  UINT64 seg_tbl = NUC_HDR_SIZE;
  UINT64 sym_tbl, rel_tbl;
  UINT64 entry;
  UINT64 want = hdr->stack_size;
  UINT64 stack_pages, stack_base, stack_top;

  if (hdr->seg_count == 0u || hdr->seg_count > NUC_MAX_SEGS) {
    return NUC_EINVAL;
  }
  if ((hdr->compile_flag & 0x1u) == 0u) {
    return NUC_EINVAL; /* not a 64-bit image */
  }
  if ((hdr->abi_version >> 8) != 1u) {
    return NUC_EINVAL;
  }
  sym_tbl = seg_tbl + (UINT64)hdr->seg_count * NUC_SEG_SIZE;
  rel_tbl = sym_tbl + (UINT64)hdr->sym_count * NUC_SYM_SIZE;
  if (rel_tbl > size || hdr->rel_offset > size || hdr->strtab_offset > size) {
    return NUC_EOVERFLOW;
  }
  if (hdr->rel_offset < rel_tbl ||
      hdr->strtab_offset < hdr->rel_offset +
                              (UINT64)hdr->rel_count * NUC_REL_SIZE) {
    return NUC_EINVAL;
  }

  if (want < NUC_STACK_MIN) {
    want = NUC_STACK_MIN;
  }
  if (want > NUC_STACK_MAX) {
    want = NUC_STACK_MAX;
  }
  stack_pages = (want + 4095u) / 4096u;
  stack_base = NUC_STACK_TOP - stack_pages * 4096u;

#if CONFIG_NOVUS_ASLR
  /* B-83: optional stack ASLR. Both the overlap check above and the mapping
   * below read the shifted base, so a randomized stack can never land on a
   * segment or on the trampoline page. */
  stack_base -= vm_aslr_offset();
#endif
  stack_top = stack_base + stack_pages * 4096u;

  memset(segs, 0, sizeof(loaded_seg_t) * NUC_MAX_SEGS);

  for (i = 0; i < hdr->seg_count; i++) {
    const UINT8 *e = img + seg_tbl + (UINT64)i * NUC_SEG_SIZE;
    UINT32        type = rd32(e + 0);
    UINT32        foff = rd32(e + 4);
    UINT64        vaddr = rd64(e + 8);
    UINT64        ssize = rd64(e + 16);
    UINT64        pages;
    UINT64        phys;
    UINT64        end;
    UINT32        j;

    if (ssize == 0u || (vaddr & 0xFFFULL) != 0 || type > 3u ||
        vaddr >= NUC_USER_LIMIT || ssize > NUC_USER_LIMIT - vaddr) {
      return NUC_EINVAL;
    }
    pages = (ssize + 4095u) / 4096u;
    end = vaddr + pages * 4096u;
    if (ranges_overlap(vaddr, end, stack_base, NUC_STACK_TOP) ||
        ranges_overlap(vaddr, end, NUC_TRAMPOLINE, NUC_TRAMPOLINE + 4096u)) {
      return NUC_EINVAL;
    }
    for (j = 0; j < i; j++) {
      UINT64 prev_end = segs[j].vaddr +
                       ((segs[j].size + 4095u) / 4096u) * 4096u;
      if (ranges_overlap(vaddr, end, segs[j].vaddr, prev_end)) {
        return NUC_EINVAL;
      }
    }

    if (type == NUC_SEG_BSS) {
      phys = map_pages(sp, vaddr, pages, NULL, 0,
                       VM_PROT_WRITE | VM_PROT_USER);
    } else {
      /* Only .text may be executed; .data and .rodata are mapped NX. */
      UINT32 prot = VM_PROT_WRITE | VM_PROT_USER;
      if (type == NUC_SEG_TEXT) {
        prot |= VM_PROT_EXEC;
      }
      if (foff > size || ssize > size - foff) {
        return NUC_EOVERFLOW;
      }
      phys = map_pages(sp, vaddr, pages, img + foff, ssize, prot);
    }
    if (phys == 0) {
      return NUC_ENOMEM;
    }
    segs[i].vaddr = vaddr;
    segs[i].size = ssize;
  }

  /* Relocations. Only the two types the spec froze are accepted; a
   * symbol is resolved inside the image (NUC has no imports). */
  for (i = 0; i < hdr->rel_count; i++) {
    const UINT8 *e = img + hdr->rel_offset + (UINT64)i * NUC_REL_SIZE;
    UINT64        off = rd64(e + 0);
    UINT32        type = rd32(e + 8);
    UINT32        sym_idx = rd32(e + 12);
    UINT64        value = 0;
    UINT32        patched;

    if (sym_idx >= hdr->sym_count) {
      return NUC_EINVAL;
    }
    {
      const UINT8 *s = img + sym_tbl + (UINT64)sym_idx * NUC_SYM_SIZE;
      UINT16       shndx = rd16(s + 6);
      UINT64       sv = rd64(s + 8);

      if (shndx >= hdr->seg_count || sv > segs[shndx].size || s[5] == 2u) {
        return NUC_EINVAL;
      }
      value = segs[shndx].vaddr + sv;
    }
    if (!seg_contains(segs, hdr->seg_count, off, 4u)) {
      return NUC_EOVERFLOW;
    }
    if (type == NUC_R_ABS32) {
      if (value > 0xFFFFFFFFULL) {
        return NUC_EOVERFLOW;
      }
      patched = (UINT32)value;
    } else if (type == NUC_R_PC32) {
      INT64 disp = (INT64)value - (INT64)off - 4;
      if (disp < -2147483648LL || disp > 2147483647LL) {
        return NUC_EOVERFLOW;
      }
      patched = (UINT32)disp;
    } else {
      return NUC_EINVAL; /* type 3 is reserved, not implemented in V1.0 */
    }
    if (relocate32(sp, off, patched) != 0) {
      return NUC_EINVAL;
    }
  }

  /* User stack: the spec's stack_size, clamped - a .nuc that asks for
   * 8 MiB does not get 2048 pages of a 4 GiB machine. */
  {
    UINT64 phys;
    UINT64 *slot;

    phys = map_pages(sp, stack_base, stack_pages, NULL, 0,
                     VM_PROT_WRITE | VM_PROT_USER);
    if (phys == 0) {
      return NUC_ENOMEM;
    }

    /* Trampoline page, and the return address the task starts with: a
     * program that returns lands here instead of on garbage. */
    {
      UINT64 tphys = map_pages(sp, NUC_TRAMPOLINE, 1u, trampoline_code,
                               sizeof(trampoline_code),
                               VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC);
      if (tphys == 0) {
        return NUC_ENOMEM;
      }
    }
    /* Through the page table, not by adding to phys: map_pages returns
     * the first page of the run and the PMM is not obliged to hand out
     * physically contiguous pages. */
    {
      UINT64 top_phys = vm_translate(sp, stack_top - 8u);
      if (top_phys == 0) {
        return NUC_ENOMEM;
      }
      slot = (UINT64 *)phys_to_virt(top_phys);
      *slot = NUC_TRAMPOLINE;
    }
  }

  entry = 0;
  for (i = 0; i < hdr->seg_count; i++) {
    const UINT8 *e = img + seg_tbl + (UINT64)i * NUC_SEG_SIZE;

    if (rd32(e + 0) == NUC_SEG_TEXT) {
      if (hdr->entry_point >= segs[i].size) {
        return NUC_EINVAL;
      }
      entry = segs[i].vaddr + hdr->entry_point;
      break;
    }
  }
  if (entry == 0) {
    return NUC_EINVAL;
  }

  if (out_entry != NULL) {
    *out_entry = entry;
  }
  if (out_rsp != NULL) {
    *out_rsp = NUC_STACK_TOP - 8u;
  }
  /* An exec replaces the running task's image instead of starting a new
   * one, so the caller asks for the space to be prepared but not for a task
   * to be created. */
  if (!spawn) {
    return 0;
  }

  if (prog_spawn_user(name, sp, entry, NUC_STACK_TOP - 8u, TASK_ABI_NUC,
                      0u, 0u) == NULL) {
    return NUC_ENOMEM;
  }

  kputs("[NUC] ");
  kputs(name);
  kputs(": ");
  kputs_hex((UINT64)hdr->seg_count);
  kputs(" segments, entry ");
  kputs_hex(entry);
  kputs(", stack ");
  kputs_hex(hdr->stack_size);
  kputs(" bytes\n");
  return 0;
}

int nuc_load(const void *img, UINT64 size, const char *name) {
  const nuc_hdr_t *hdr = (const nuc_hdr_t *)img;
  loaded_seg_t     segs[NUC_MAX_SEGS];
  vm_space_t       sp;
  int              rc;

  if (img == 0 || size < NUC_HDR_SIZE) {
    return NUC_EIO;
  }
  if (memcmp(hdr->magic, "NUC!", 4) != 0) {
    return NUC_ENOTFOUND;
  }
  if (vm_space_create(&sp) != 0) {
    return NUC_ENOMEM;
  }
  /* On success the task owns the space; on failure nothing else does. */
  rc = nuc_load_into((const UINT8 *)img, size, name, hdr, segs, &sp, 1, 0, 0);
  if (rc != 0) {
    vm_space_free(&sp);
  }
  return rc;
}

/* Prepare an image in a fresh address space without starting a task.
 *
 * This is the half of the loader an exec needs: the caller gets the space
 * with the segments, the stack and the trampoline already in it, plus the
 * entry point, and decides what to do with them. The space belongs to the
 * caller on success and must be released with vm_space_free() otherwise. */
int nuc_prepare(const void *img, UINT64 size, const char *name,
                vm_space_t *sp, UINT64 *entry, UINT64 *rsp) {
  const nuc_hdr_t *hdr = (const nuc_hdr_t *)img;
  loaded_seg_t     segs[NUC_MAX_SEGS];
  int              rc;

  if (img == 0 || size < NUC_HDR_SIZE || sp == 0) {
    return NUC_EIO;
  }
  if (memcmp(hdr->magic, "NUC!", 4) != 0) {
    return NUC_ENOTFOUND;
  }
  if (vm_space_create(sp) != 0) {
    return NUC_ENOMEM;
  }
  rc = nuc_load_into((const UINT8 *)img, size, name, hdr, segs, sp, 0, entry,
                     rsp);
  if (rc != 0) {
    vm_space_free(sp);
  }
  return rc;
}

/* Prepare an image that is already in memory for an exec. The image is
 * read into a static buffer: a NUC image is at most a few hundred
 * kilobytes, and the buffer only has to live for the length of the call. */
int nuc_exec_image(const UINT8 *img, UINT64 size, const char *name,
                   vm_space_t *sp, UINT64 *entry, UINT64 *rsp) {
  return nuc_prepare(img, size, name, sp, entry, rsp);
}

/* The idle program, in machine code: yield forever.
 *
 *   mov $1, %eax    ; SYS_YIELD
 *   syscall
 *   jmp $          ; back to the mov
 *
 * The jmp is relative to the *next* instruction: it sits at offset 7 and
 * the target is offset 0, so the displacement is 0 - 9 = -9 (0xF7). A
 * displacement of -7 lands two bytes into the mov and executes data.
 */
static const UINT8 idle_code[] = {
    0xB8, 0x01, 0x00, 0x00, 0x00, /* mov $1, %eax */
    0x0F, 0x05,                   /* syscall */
    0xEB, 0xF7,                   /* jmp -9 (back to the mov) */
};

int nuc_create_idle(void) {
  vm_space_t sp;
  UINT64     code_phys;
  UINT64     stack_phys;
  UINT64     pages = NUC_STACK_MIN / 4096u;
  UINT64    *slot;

  if (vm_space_create(&sp) != 0) {
    return NUC_ENOMEM;
  }
  code_phys = map_pages(&sp, NUC_TRAMPOLINE, 1u, idle_code, sizeof(idle_code),
                        VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC);
  if (code_phys == 0) {
    goto fail;
  }
  stack_phys = map_pages(&sp, NUC_STACK_TOP - pages * 4096u, pages, NULL, 0,
                         VM_PROT_WRITE | VM_PROT_USER);
  if (stack_phys == 0) {
    goto fail;
  }
  (void)stack_phys;
  {
    UINT64 top_phys = vm_translate(&sp, NUC_STACK_TOP - 8u);
    if (top_phys == 0) {
      goto fail;
    }
    slot = (UINT64 *)phys_to_virt(top_phys);
    *slot = NUC_TRAMPOLINE;
  }

  /* The task owns the space from here on. */
  if (prog_create_kernel("idle", &sp, NUC_TRAMPOLINE, NUC_STACK_TOP - 8u) ==
      NULL) {
    goto fail;
  }
  return 0;

fail:
  vm_space_free(&sp);
  return NUC_ENOMEM;
}

/* Build a task that runs a hand-assembled loop.
 *
 * The init task and the work-queue worker are both this: a piece of
 * machine code that calls one operation and loops. They are ring-3 tasks
 * like every other program, which is the point - the work the kernel
 * cannot do in interrupt context is done by a task, in task context. */
static int nuc_create_code_task(const char *name, const UINT8 *code,
                                UINT32 size, int tick_worker) {
  task_t *task;
  vm_space_t sp;
  UINT64     pages = NUC_STACK_MIN / 4096u;
  UINT64    *slot;

  if (vm_space_create(&sp) != 0) {
    return NUC_ENOMEM;
  }
  if (map_pages(&sp, NUC_TRAMPOLINE, 1u, code, size,
                VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC) == 0) {
    goto fail;
  }
  if (map_pages(&sp, NUC_STACK_TOP - pages * 4096u, pages, NULL, 0,
                VM_PROT_WRITE | VM_PROT_USER) == 0) {
    goto fail;
  }
  {
    UINT64 top_phys = vm_translate(&sp, NUC_STACK_TOP - 8u);
    if (top_phys == 0) {
      goto fail;
    }
    slot = (UINT64 *)phys_to_virt(top_phys);
    *slot = NUC_TRAMPOLINE;
  }
  task = prog_create_kernel(name, &sp, NUC_TRAMPOLINE, NUC_STACK_TOP - 8u);
  if (task == NULL) {
    goto fail;
  }
  task->tick_worker = tick_worker;
  return 0;

fail:
  vm_space_free(&sp);
  return NUC_ENOMEM;
}

/* The init task, in machine code:
 *
 *   mov $49, %eax    ; SYS_WAITPID
 *   mov $-1, %edi    ; any child
 *   xor %esi, %esi   ; no status pointer
 *   xor %edx, %edx   ; blocking
 *   syscall
 *   mov $38, %eax    ; SYS_SLEEP
 *   mov $10, %edi    ; ten ticks
 *   syscall
 *   jmp $            ; back to the top
 *
 * The init task is the parent every orphan is reparented to. Without it a
 * task whose parent died left its children in a table nobody collected,
 * and the slots they occupied were gone for good. */
static const UINT8 init_code[] = {
    0xB8, 0x31, 0x00, 0x00, 0x00, /* mov $49, %eax  (SYS_WAITPID) */
    0xBF, 0xFF, 0xFF, 0xFF, 0xFF, /* mov $-1, %edi  (any child)      */
    0x31, 0xF6,                   /* xor %esi, %esi (no status)       */
    0x31, 0xD2,                   /* xor %edx, %edx (blocking)        */
    0x0F, 0x05,                   /* syscall                         */
    0xB8, 0x26, 0x00, 0x00, 0x00, /* mov $38, %eax  (SYS_SLEEP)       */
    0xBF, 0x0A, 0x00, 0x00, 0x00, /* mov $10, %edi  (ten ticks)       */
    0x0F, 0x05,                   /* syscall                         */
    0xEB, 0xE2,                   /* jmp -30 (back to the top)        */
};

/* The work-queue worker, in machine code:
 *
 *   mov $59, %eax    ; SYS_WORKRUN - drain the kernel work queue
 *   syscall
 *   mov $38, %eax    ; SYS_SLEEP
 *   mov $1, %edi
 *   syscall
 *   jmp $
 *
 * This is the task that makes the work queue possible: the timer
 * interrupt posts work, and this task runs it, in task context, where
 * blocking is allowed. */
static const UINT8 worker_code[] = {
    0xB8, 0x3B, 0x00, 0x00, 0x00, /* mov $59, %eax  (SYS_WORKRUN) */
    0x0F, 0x05,                   /* syscall                      */
    0xB8, 0x26, 0x00, 0x00, 0x00, /* mov $38, %eax  (SYS_SLEEP)   */
    0xBF, 0x01, 0x00, 0x00, 0x00, /* mov $1, %edi  (one tick)     */
    0x0F, 0x05,                   /* syscall                      */
    0xEB, 0xEB,                   /* jmp -21 (back to the top)    */
};

_Static_assert(sizeof(worker_code) == 21u, "worker back edge must land on WORKRUN");

int nuc_create_init(void) {
  return nuc_create_code_task("init", init_code, sizeof(init_code), 0);
}

int nuc_create_worker(void) {
  return nuc_create_code_task("worker", worker_code, sizeof(worker_code), 1);
}

/* ---- self test ---------------------------------------------------------- */

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void put64(UINT8 *p, UINT64 v) {
  put32(p, (UINT32)v);
  put32(p + 4, (UINT32)(v >> 32));
}

int nuc_pack_blob(const UINT8 *blob, UINT32 size, UINT8 *out, UINT32 cap,
                  UINT32 *out_size, UINT32 bss) {
  UINT32 strtab = NUC_HDR_SIZE + 2u * NUC_SEG_SIZE;
  UINT32 seg_count = 1u;

  if (blob == 0 || size == 0u || out == 0 || cap < strtab ||
      (UINT64)strtab + size > (UINT64)cap) {
    return NUC_EINVAL;
  }
  /* .bss no longer rides in the flat blob (apps/link.ld puts it last so
   * objcopy stops at the last PROGBITS byte): when the app has one, pack a
   * second NUC_SEG_BSS segment and let the loader map it from fresh zero
   * pages. Without a .bss the image stays the single-segment form. */
  if (bss != 0u) {
    seg_count = 2u;
  } else {
    strtab = NUC_HDR_SIZE + NUC_SEG_SIZE;
  }
  memset(out, 0, strtab);
  memcpy(out, "NUC!", 4);
  out[4] = 0x00; /* abi_version 1.0 */
  out[5] = 0x01;
  out[6] = 0x05; /* 64-bit + static */
  put32(out + 8, 0); /* entry: `_start` is the first byte of the text */
  out[12] = seg_count;
  put32(out + 16, strtab);
  put32(out + 20, strtab);
  /* Built-in apps are Rust images with sizeable frames: nsh keeps its
   * scrollback, source buffer and the Nuomi arena on the stack. Give them
   * the loader's ceiling instead of the minimum; a file-loaded .nuc still
   * gets exactly the stack its header asks for. */
  put32(out + 24, NUC_STACK_MAX);
  put32(out + 28, 0);

  put32(out + NUC_HDR_SIZE + 0, NUC_SEG_TEXT);
  put32(out + NUC_HDR_SIZE + 4, strtab);
  put64(out + NUC_HDR_SIZE + 8, 0x400000); /* where mochi links too */
  put64(out + NUC_HDR_SIZE + 16, size);
  put32(out + NUC_HDR_SIZE + 24, 0x0D); /* R + W + X: clients patch data */
  if (bss != 0u) {
    put32(out + NUC_HDR_SIZE + NUC_SEG_SIZE + 0, NUC_SEG_BSS);
    put32(out + NUC_HDR_SIZE + NUC_SEG_SIZE + 4, 0u); /* no file bytes */
    put64(out + NUC_HDR_SIZE + NUC_SEG_SIZE + 8,
          0x400000u + (((UINT64)size + 0xFFFu) & ~0xFFFu));
    put64(out + NUC_HDR_SIZE + NUC_SEG_SIZE + 16, bss);
    put32(out + NUC_HDR_SIZE + NUC_SEG_SIZE + 24, 0x06u); /* R + W */
  }

  memcpy(out + strtab, blob, size);
  if (out_size != 0) {
    *out_size = strtab + size;
  }
  return 0;
}

int nuc_spawn_blob(const char *name, const UINT8 *blob, UINT32 size,
                   UINT32 entry, UINT32 bss) {
  /* Header + two segment entries + the blob. The image is built in a
   * static buffer: the loader copies it into the new address space
   * before returning, so nothing has to outlive this call. 256 KB covers
   * the largest app that can spawn straight from the embedded blob - the
   * bigger ones (nsh, cmd, browser, the interpreter) run from the seeded
   * /Novus/bin copy, which this packing also serves. The size guard below
   * returns NUC_EINVAL rather than truncating. */
  static UINT8 img[NUC_HDR_SIZE + 2u * NUC_SEG_SIZE + 262144u];
  UINT32       total = 0u;

  if (blob == 0 || size == 0u || entry >= size) {
    return NUC_EINVAL;
  }
  if (nuc_pack_blob(blob, size, img, (UINT32)sizeof(img), &total, bss) != 0) {
    return NUC_EINVAL;
  }
  if (entry != 0u) {
    put32(img + 8, entry); /* the caller asked for an interior entry point */
  }
  return nuc_load(img, total, name);
}

int nuc_selftest(void) {
  /* A hand-built program that exercises the whole path: write a string
   * through the syscall gate (which forces the kernel to read user memory
   * through the task's own page tables), then exit 142 - the same value
   * mochi's (+ (* a b) 100) computes. The `ret` lands on the trampoline,
   * which turns RAX into exit(RAX).
   *
   *   mov $2, %eax            ; SYS_WRITE
   *   mov $1, %edi
   *   mov $msg, %rsi          ; movabs, the message lives in .text
   *   mov $len, %edx
   *   syscall
   *   mov $142, %eax
   *   ret
   */
  static const char msg[] = "ring 3 says hello\n";
  static UINT8      img[256];
  UINT32            strtab = NUC_HDR_SIZE + NUC_SEG_SIZE;
  UINT32            code_len = 33;
  UINT32            total = code_len + (UINT32)sizeof(msg) - 1u;
  UINT8            *code = img + strtab;
  UINT32            i;

  for (i = 0; i < sizeof(img); i++) {
    img[i] = 0;
  }
  memcpy(img, "NUC!", 4);
  img[4] = 0x00; /* abi_version 1.0: major in the high byte */
  img[5] = 0x01;
  img[6] = 0x05; /* 64-bit + static */
  img[7] = 0x00;
  put32(img + 8, 0);              /* entry_point: start of .text */
  img[12] = 1;                    /* seg_count */
  img[14] = 0;                    /* sym_count */
  put32(img + 16, strtab);        /* strtab_offset */
  put32(img + 20, strtab);        /* rel_offset */
  put32(img + 24, NUC_STACK_MIN); /* stack_size */
  put32(img + 28, 0);             /* rel_count */

  put32(img + NUC_HDR_SIZE + 0, NUC_SEG_TEXT);
  put32(img + NUC_HDR_SIZE + 4, strtab);   /* data right after the tables */
  put64(img + NUC_HDR_SIZE + 8, 0x400000); /* the address mochi links at */
  put64(img + NUC_HDR_SIZE + 16, total);
  put32(img + NUC_HDR_SIZE + 24, 0x0D); /* R + W + X */

  code[0] = 0xB8; put32(code + 1, 2);   /* mov $SYS_WRITE, %eax */
  code[5] = 0xBF; put32(code + 6, 1);   /* mov $1, %edi */
  code[10] = 0x48; code[11] = 0xBE;     /* movabs $msg, %rsi */
  put64(code + 12, 0x400000u + code_len);
  code[20] = 0xBA; put32(code + 21, (UINT32)sizeof(msg) - 1u);
  code[25] = 0x0F; code[26] = 0x05;     /* syscall */
  code[27] = 0xB8; put32(code + 28, 142); /* mov $142, %eax */
  code[32] = 0xC3;                      /* ret -> trampoline -> exit(142) */
  memcpy(code + code_len, msg, sizeof(msg) - 1u);

  return nuc_load(img, strtab + total, "selftest");
}

int nuc_create_spin(void) {
  /* jmp $ - two bytes, no syscall, no memory access: only the timer can
   * take the CPU away from this one. */
  static const UINT8 spin_code[] = {0xEB, 0xFE};
  vm_space_t         sp;
  UINT64             pages = NUC_STACK_MIN / 4096u;
  UINT64             top_phys;
  UINT64            *slot;

  if (vm_space_create(&sp) != 0) {
    return NUC_ENOMEM;
  }
  if (map_pages(&sp, NUC_TRAMPOLINE, 1u, spin_code, sizeof(spin_code),
                VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC) == 0) {
    goto fail;
  }
  if (map_pages(&sp, NUC_STACK_TOP - pages * 4096u, pages, NULL, 0,
                VM_PROT_WRITE | VM_PROT_USER) == 0) {
    goto fail;
  }
  top_phys = vm_translate(&sp, NUC_STACK_TOP - 8u);
  if (top_phys == 0) {
    goto fail;
  }
  slot = (UINT64 *)phys_to_virt(top_phys);
  *slot = NUC_TRAMPOLINE;

  if (prog_create_kernel("spin", &sp, NUC_TRAMPOLINE, NUC_STACK_TOP - 8u) ==
      NULL) {
    goto fail;
  }
  return 0;

fail:
  vm_space_free(&sp);
  return NUC_ENOMEM;
}

int nuc_nx_probe(void) {
  /* A page of `nop; hlt`, mapped writable and user but not executable.
   * Jumping to it is the one test that distinguishes "NX is on" from
   * "NX is on in the MSR and nowhere else". */
  static const UINT8 probe_code[] = {0x90, 0x90, 0xF4};
  vm_space_t         sp;
  task_t            *probe;
  UINT64             pages = NUC_STACK_MIN / 4096u;
  UINT64             top_phys;
  UINT64            *slot;

  if (vm_space_create(&sp) != 0) {
    return NUC_ENOMEM;
  }
  if (map_pages(&sp, NUC_TRAMPOLINE, 1u, probe_code, sizeof(probe_code),
                VM_PROT_WRITE | VM_PROT_USER) == 0) {
    goto fail; /* no VM_PROT_EXEC on purpose */
  }
  if (map_pages(&sp, NUC_STACK_TOP - pages * 4096u, pages, NULL, 0,
                VM_PROT_WRITE | VM_PROT_USER) == 0) {
    goto fail;
  }
  top_phys = vm_translate(&sp, NUC_STACK_TOP - 8u);
  if (top_phys == 0) {
    goto fail;
  }
  slot = (UINT64 *)phys_to_virt(top_phys);
  *slot = NUC_TRAMPOLINE;

  probe = prog_create_kernel("nxprobe", &sp, NUC_TRAMPOLINE,
                             NUC_STACK_TOP - 8u);
  if (probe == NULL) {
    goto fail;
  }
  /* Dying here is the point of the test. Without this flag the trap handler
   * reports it exactly like a client crash - "[warn] fault in user code: task
   * terminated, kernel continues" - on every single boot, which reads as a
   * defect in an otherwise clean log and spends one of the nine fault
   * reports a real crashing client is allowed. */
  probe->expect_fault = 1u;
  return 0;

fail:
  vm_space_free(&sp);
  return NUC_ENOMEM;
}
