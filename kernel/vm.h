/**
 * Novus OS - per-process address spaces (M4).
 *
 * mm.c builds the kernel's own hierarchy out of 2 MiB huge pages and
 * never splits them. A NUC program, however, is linked at whatever
 * address its compiler chose (mochi uses 0x400000), and that address is
 * inside the kernel's identity map. So a process needs its own copy of
 * the low-half tables:
 *
 *   - PML4 is copied, so the kernel's physmap entry (PML4[256]) and
 *     everything else stays reachable from ring 0 while the process runs;
 *   - the identity map's PDPT and the four PDs behind it are copied too,
 *     and then a 2 MiB entry is split into 4 KiB pages only where the
 *     process needs a user page. Splitting a shared PD would have given
 *     every other process the same user-accessible bit, which is why the
 *     copy happens first.
 *
 * Result: one process cannot touch another's memory, cannot touch the
 * kernel's identity map (US=0 on every inherited entry), and the kernel
 * keeps all of its own mappings while ring 3 runs.
 *
 * Space accounting: every table page is listed in `pages`, so an exiting
 * process can return exactly what it took (vm_space_free). The pages the
 * process itself owns do not need a list: a 4 KiB leaf with US=1 is by
 * definition a page vm_user_map installed for this process, while every
 * inherited kernel leaf keeps US=0. vm_space_free walks the tree once and
 * returns both kinds, so an exit leaves no page behind.
 */

#ifndef NOVUS_VM_H
#define NOVUS_VM_H

#include "uefi.h"

#define VM_PROT_WRITE 0x2u
#define VM_PROT_USER  0x4u
#define VM_PROT_EXEC  0x8u /* without it the leaf gets NX */
/* A shared vidmem page: the physical page belongs to a vidmem object, not to
 * this address space. vm_space_free() clears the PTE but leaves the page to
 * the object owner, so an app exit cannot pull the buffer out from under the
 * compositor that maps the same handle. */
#define VM_PROT_SHARED 0x10u
#define VM_PROT_ANON   0x20u /* private and non-executable, in the anonymous arena */
#define VM_ANON_MAX_LEN (16u * 1024u * 1024u)
#define VM_ANON_BASE 0x0000200000000000ULL
#define VM_ANON_WINDOW (2u * VM_ANON_MAX_LEN)

/* 6 for the space itself (PML4, PDPT, four PDs) plus one PT per 2 MiB
 * region the loader touches. A NUC image has at most 16 segments, and the
 * stack and trampoline add one region each, so 32 leaves headroom without
 * a per-space allocation. */
#define VM_MAX_TABLE_PAGES 32u

typedef struct {
  UINT64 pml4_phys;
  UINT64 pages[VM_MAX_TABLE_PAGES]; /* table pages to free with the space */
  UINT32 npages;
#if CONFIG_NOVUS_ASLR
  UINT32 anon_offset;
#endif
} vm_space_t;

/* Create an address space: kernel mappings inherited, low-half tables
 * private. Returns 0 on success. */
int vm_space_create(vm_space_t *out);
#if CONFIG_NOVUS_ASLR
UINT32 vm_aslr_offset(void);
#endif
int vm_space_clone(vm_space_t *out, vm_space_t *source);

/* Map one 4 KiB page at `va` in `sp`. Splits a 2 MiB entry if one is in
 * the way. Returns 0 on success. */
int vm_user_map(vm_space_t *sp, UINT64 va, UINT64 phys, UINT32 prot);

/* How many mapping requests were refused because the page was already
 * mapped to a different physical frame. An identical re-map is idempotent
 * and is not counted. */
UINT32 vm_duplicate_map_count(void);

/* Private, zero-filled pages. READ=1 and READ|WRITE=3; lengths round up
 * to pages. The arena holds up to VM_ANON_MAX_LEN bytes. On failure no
 * new mapping remains; unmap checks the entire range before releasing it. */
INT64 vm_anon_map(vm_space_t *sp, UINT64 len, UINT64 prot);
int vm_anon_unmap(vm_space_t *sp, UINT64 addr, UINT64 len);

/* Physical page backing `va`, or 0 when unmapped. */
UINT64 vm_translate(vm_space_t *sp, UINT64 va);

#if CONFIG_NOVUS_SMEP_SMAP
/* Copy an already validated page span. Returns 1 if the caller's active
 * SMAP mapping was used, 0 if it must use the supervisor physmap alias. */
int vm_smap_copy_active(UINT64 cr3, UINT64 va, void *buf, UINT64 len,
                        int to_user);
#endif
int vm_user_access(vm_space_t *sp, UINT64 va, int write);

/* Pages this space owns: its private tables plus the user leaves in them.
 * Used by the task manager to show per-task memory. */
UINT32 vm_space_pages(vm_space_t *sp);

/* Install the address space. Writing CR3 also flushes the TLB. */
void vm_switch_cr3(UINT64 cr3);

/* Return every page the space owns - the user pages reachable through it
 * and the table pages recorded in `pages`. Returns the number of pages
 * given back. The space must not be the one CR3 points at. */
UINT32 vm_space_free(vm_space_t *sp);

#endif /* NOVUS_VM_H */
