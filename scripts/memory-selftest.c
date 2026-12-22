#include <stdio.h>
#include <stdlib.h>

/* pmm.c and kmalloc() take their locks with interrupts off, and `cli` is
 * ring-0 only: kernel/irq.h asks the build to supply these macros so this
 * suite can run as a normal process instead of trapping on privileged I/O. */
#define IRQ_SAVE() 0ULL
#define IRQ_RESTORE(flags) ((void)(flags))
#ifndef CONFIG_NOVUS_MEM_INJECT
#define CONFIG_NOVUS_MEM_INJECT 0
#endif
#include "../kernel/meminject.h"
#include "../kernel/pmm.c"
#include "../kernel/mm.h"
#include "../kernel/vm.h"
#define ARENA_BASE 0x7C000ULL
#define ARENA_PAGES 128u
#define VM_ARENA_PAGES (VM_ANON_MAX_LEN / 4096u + 64u)
static UINT8 heap_arena[ARENA_PAGES * 4096u] __attribute__((aligned(4096)));
static UINT8 phys_arena[VM_ARENA_PAGES * 4096u] __attribute__((aligned(4096)));
#undef MM_HEAP_BASE
#define MM_HEAP_BASE ((UINT64)(UINTN)heap_arena)
#undef PHYSMAP_BASE
#define PHYSMAP_BASE ((UINT64)(UINTN)phys_arena - ARENA_BASE)
#define MM_INVALIDATE(address) ((void)(address))
#include "../kernel/mm.c"
#include "../kernel/heap.c"
#define VM_INVALIDATE(address) ((void)(address))
#include "../kernel/vm.c"
#if CONFIG_NOVUS_MEM_INJECT
#include "../kernel/meminject.c"
#endif
#include "../kernel/shared_mem.h"

static shared_mem_t handoff_destination;
#undef SHARED_MEM_PHYS
#define SHARED_MEM_PHYS ((UINT64)(UINTN)&handoff_destination)
#include "../kernel/shared_mem.c"

#define REQUIRE(c) do { \
  if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } \
} while (0)

UINT16 acpi_pm_timer_port(UINT64 mmap, UINT64 size, UINT64 stride) {
  (void)mmap; (void)size; (void)stride;
  return 0;
}

void kputs(const char *text) { fputs(text, stdout); }
void kputs_hex(UINT64 value) { printf("0x%llx", value); }

/* kernel/pmm.c reports the Rust panic through the leveled logger now, so the
 * landing pad below references klog_emit(). This suite has no logger (it runs
 * as an ordinary process and prints with kputs), and without this definition
 * the link died on "undefined reference to klog_emit" while the .c itself
 * still compiled. */
void klog_emit(klog_level_t level, const char *message) {
  (void)level;
  fputs(message, stdout);
}

UINT32 novus_rs_version(void) { return 0x00010000; }

UINT32 novus_rs_bitmap_test(const UINT8 *map, UINT64 bit) {
  return (map[bit >> 3] >> (bit & 7u)) & 1u;
}
void novus_rs_bitmap_set(UINT8 *map, UINT64 bit) {
  map[bit >> 3] |= (UINT8)(1u << (bit & 7u));
}
void novus_rs_bitmap_clear(UINT8 *map, UINT64 bit) {
  map[bit >> 3] &= (UINT8)~(1u << (bit & 7u));
}
INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *map, UINT64 bits,
                                          UINT64 count) {
  UINT64 run = 0, i;
  for (i = 0; i < bits; i++) {
    run = novus_rs_bitmap_test(map, i) ? 0 : run + 1;
    if (run == count) return (INT64)(i + 1 - count);
  }
  return -1;
}

static void check_handoff(void) {
  shared_mem_t *boot;
  shared_mem_t expected;

  shared_mem_bootstage_init(1);
  boot = shared_mem_get();
  REQUIRE(boot != &handoff_destination);
  shared_mem_bootstage_set_cpu("test", "test CPU", 2, 0x90000000, 0xA0000000);
  boot->live_root_base = 0x9C309000;
  boot->live_root_size = 8192u * 1024u;
  boot->wpkg_img_base = 0x98000000;
  boot->wpkg_img_size = 3685166;
  boot->app_img_base = 0x97000000;
  boot->app_img_size = 4096;
  boot->boot_mode = SHM_BOOT_MODE_INSTALL;
  memcpy(&expected, boot, sizeof(expected));
  memset(&handoff_destination, 0xA5, sizeof(handoff_destination));
  shared_mem_kernel_init();
  REQUIRE(shared_mem_get() == &handoff_destination);
  REQUIRE(shared_mem_verify());
  REQUIRE(memcmp(shared_mem_get(), &expected, sizeof(expected)) == 0);

  shared_mem_bootstage_init(1);
  shared_mem_kernel_init();
  REQUIRE(shared_mem_verify());
  REQUIRE(shared_mem_get()->live_root_base == 0);
  REQUIRE(shared_mem_get()->app_img_base == 0);
  puts("[TEST] boot handoff, firmware overwrite and absent payloads PASS");
}

static void check_fragmented_heap(void) {
  EFI_MEMORY_DESCRIPTOR desc = {0};
  UINT8 *buffer;
  void *physical[ARENA_PAGES];
  UINT64 before, fragmented, first;
  UINT32 i, n = 0;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  heap_init();
  before = pmm_free_count();
  while (n < ARENA_PAGES && (physical[n] = pmm_alloc_page()) != NULL) n++;
  REQUIRE(n > 8);
  for (i = 0; i < n; i += 2) pmm_free_page(physical[i]);
  fragmented = pmm_free_count();
  REQUIRE(pmm_alloc_contig(2) == NULL);
  buffer = kmalloc(3u * 4096u);
  REQUIRE(buffer != NULL);
  first = virt_to_phys(buffer);
  REQUIRE(first == (UINT64)(UINTN)physical[0]);
  REQUIRE(virt_to_phys(buffer + 4096) == (UINT64)(UINTN)physical[2]);
  REQUIRE(virt_to_phys(buffer + 8192) == (UINT64)(UINTN)physical[4]);
  for (i = 0; i < 3u * 4096u; i++) REQUIRE(buffer[i] == 0);
  memset(buffer, 0xCC, 3u * 4096u);
  kfree(buffer);
  REQUIRE(pmm_free_count() == fragmented);
  REQUIRE(kmalloc((fragmented + 1) * 4096) == NULL);
  REQUIRE(pmm_free_count() == fragmented);
  for (i = 0; i < MM_HEAP_SIZE / MM_PAGE_SIZE; i++)
    REQUIRE(g_heap_pt[i / 512].e[i % 512] == 0);
  for (i = 1; i < n; i += 2) pmm_free_page(physical[i]);
  REQUIRE(pmm_free_count() == before);
  REQUIRE(kmalloc(~0ULL) == NULL);
  REQUIRE(kmalloc((ARENA_PAGES + 1ULL) * 4096u) == NULL);
  /* Section 2.7.3 item 0203: a zero-byte request is defined and consistent
   * - it returns NULL and consumes no pages or heap record. */
  REQUIRE(kmalloc(0) == NULL);
  REQUIRE(pmm_free_count() == before);
  REQUIRE(pmm_double_free_count() == 0);
  /* The block released above is still quarantined: heap.c keeps the last
   * HEAP_TOMB_MAX released ranges out of the first-fit search so a stale
   * pointer cannot silently alias a fresh block. Age it out, then the bottom
   * of the window is available again. */
  {
    void *flush[HEAP_TOMB_MAX];
    UINT32 k;

    for (k = 0; k < HEAP_TOMB_MAX; k++) {
      flush[k] = kmalloc(MM_PAGE_SIZE);
      REQUIRE(flush[k] != NULL);
    }
    for (k = 0; k < HEAP_TOMB_MAX; k++) {
      kfree(flush[k]);
    }
  }
  buffer = kmalloc(4096);
  /* The heap keeps a quarantine of recently released ranges, so the first
   * free page is not necessarily the arena's first page any more. Check the
   * invariants that actually matter: page alignment, inside the arena and
   * zeroed contents. */
  REQUIRE(buffer >= heap_arena && buffer < heap_arena + ARENA_PAGES * 4096u);
  REQUIRE(((UINTN)buffer & 4095u) == 0u);
  REQUIRE(buffer[0] == 0);
  kfree(buffer);
  puts("[TEST] fragmented linear heap, guard pages and exhaustion PASS");
}

/* Walk the heap window's live PTEs: every non-zero entry must be present,
 * writable and point at a page in this test's physical arena, and no frame
 * may appear twice. virt_to_phys() must agree with the raw PTE. */
static void check_pte_integrity(void) {
  EFI_MEMORY_DESCRIPTOR desc = {0};
  void *blocks[4];
  UINT64 seen[4], base, phys;
  UINT32 i, j, mapped = 0;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  heap_init();
  base = pmm_free_count();
  for (i = 0; i < 4u; i++) {
    blocks[i] = kmalloc(4096);
    REQUIRE(blocks[i] != NULL);
    phys = virt_to_phys(blocks[i]);
    REQUIRE(phys >= ARENA_BASE && phys < ARENA_BASE + ARENA_PAGES * 4096u);
    seen[i] = phys;
  }
  REQUIRE(pmm_free_count() == base - 4u);
  for (i = 0; i < MM_HEAP_SIZE / MM_PAGE_SIZE; i++) {
    UINT64 e = g_heap_pt[i / 512].e[i % 512];

    if (e == 0u) continue;
    REQUIRE((e & 1u) != 0u); /* present */
    REQUIRE((e & 2u) != 0u); /* writable */
    phys = e & 0x000FFFFFFFFFF000ULL;
    REQUIRE(phys >= ARENA_BASE && phys < ARENA_BASE + ARENA_PAGES * 4096u);
    for (j = 0; j < mapped; j++) REQUIRE(seen[j] != phys);
    if (mapped < 4u) seen[mapped] = phys;
    mapped++;
  }
  REQUIRE(mapped == 4u);
  for (i = 0; i < 4u; i++) kfree(blocks[i]);
  REQUIRE(pmm_free_count() == base);
  puts("[TEST] virtual-to-physical mapping and PTE integrity PASS");
}

/* kfree() must scrub the frame while it is still mapped: a stale physical
 * alias may not observe the previous owner's bytes after release. */
static void check_free_scrub(void) {
  EFI_MEMORY_DESCRIPTOR desc = {0};
  UINT8 *block;
  UINT32 i;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  heap_init();
  block = kmalloc(4096);
  REQUIRE(block != NULL);
  memset(block, 0x5Au, 4096);
  REQUIRE(block[0] == 0x5Au && block[4095] == 0x5Au);
  kfree(block);
  for (i = 0; i < 4096u; i++) REQUIRE(block[i] == 0u);
  puts("[TEST] free scrubs released pages PASS");
}

#if CONFIG_NOVUS_MEM_INJECT
/* One-shot allocation failure must return NULL and leave the allocator
 * usable; a flipped heap-magic byte must be refused as a foreign pointer
 * instead of being trusted as a live record. */
static void check_injection(void) {
  EFI_MEMORY_DESCRIPTOR desc = {0};
  void *block, *again;
  UINT64 before_free, before_foreign;
  UINT32 i;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  heap_init();
  before_free = pmm_free_count();
  mem_inject_reset();
  mem_inject_fail_alloc_at(1u);
  REQUIRE(kmalloc(4096) == NULL);
  REQUIRE(mem_inject_alloc_calls() == 1u);
  REQUIRE(pmm_free_count() == before_free); /* no frame was consumed */
  again = kmalloc(4096);
  REQUIRE(again != NULL); /* one-shot: the next call works */
  kfree(again);
  REQUIRE(pmm_free_count() == before_free);

  block = kmalloc(4096);
  REQUIRE(block != NULL);
  for (i = 0; i < HEAP_MAX_ALLOCS; i++) {
    if (g_heap_recs[i].magic == HEAP_MAGIC && g_heap_recs[i].ptr == block) {
      break;
    }
  }
  REQUIRE(i < HEAP_MAX_ALLOCS);
  before_foreign = heap_foreign_free_count();
  mem_inject_flip((void *)&g_heap_recs[i].magic);
  kfree(block);
  REQUIRE(heap_foreign_free_count() == before_foreign + 1u);
  g_heap_recs[i].magic = HEAP_MAGIC; /* restore so the block is released */
  kfree(block);
  REQUIRE(pmm_free_count() == before_free);
  puts("[TEST] allocation-failure injection and metadata flip detection PASS");
}
#endif

/* Run the real VM/PMM code against a RAM-backed direct map and an empty
 * kernel PML4. Only the privileged TLB instruction is replaced. */
static void check_anon_mappings(void) {
  EFI_MEMORY_DESCRIPTOR desc = {0};
  vm_space_t sp, copy;
  UINT64 baseline, before, base, phys[3], free_pages, peer;
  INT64 result;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = VM_ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  memset(phys_arena, 0xA5, sizeof(phys_arena));
  g_kernel_cr3 = (UINT64)(UINTN)pmm_alloc_page();
  REQUIRE(g_kernel_cr3 != 0u);
  memset(phys_to_virt(g_kernel_cr3), 0, 4096u);
  baseline = pmm_free_count();
  REQUIRE(vm_space_create(&sp) == 0);
  base = VM_ANON_BASE;
#if CONFIG_NOVUS_ASLR
  REQUIRE(sp.anon_offset < VM_ANON_MAX_LEN && (sp.anon_offset & 4095u) == 0u);
  /* A fixed legal offset ensures the max-length mapping spans nine PTs. */
  sp.anon_offset = 4096u;
  base += sp.anon_offset;
#endif
  before = pmm_free_count();
  REQUIRE(vm_anon_map(&sp, 0u, 1u) == -1);
  REQUIRE(vm_anon_map(&sp, VM_ANON_MAX_LEN + 1u, 1u) == -1);
  REQUIRE(vm_anon_map(&sp, ~0ULL, 1u) == -1);
  REQUIRE(vm_anon_map(&sp, 4096u, 4u) == -1);
  REQUIRE(vm_anon_map(&sp, 4096u, 5u) == -1);
  REQUIRE(vm_anon_map(&sp, 4096u, 7u) == -1);
  REQUIRE(vm_user_map(&sp, base, ARENA_BASE,
                      VM_PROT_USER | VM_PROT_ANON | VM_PROT_EXEC) == -1);
  REQUIRE(vm_user_map(&sp, base, ARENA_BASE,
                      VM_PROT_USER | VM_PROT_ANON | VM_PROT_SHARED) == -1);
  REQUIRE(pmm_free_count() == before && vm_translate(&sp, base) == 0u);

  /* Exhaust PMM after installing the first data leaf: rollback must also
   * restore all three newly created tables, not just return data pages. */
  free_pages = before - 4u;
  void *held = pmm_alloc_contig((UINT32)free_pages);
  REQUIRE(held != NULL && pmm_free_count() == 4u);
  REQUIRE(vm_anon_map(&sp, 8192u, 3u) == -1);
  REQUIRE(pmm_free_count() == 4u && vm_space_pages(&sp) == 1u);
  REQUIRE(vm_translate(&sp, base) == 0u);
  pmm_free_contig(held, (UINT32)free_pages);
  REQUIRE(pmm_free_count() == before);

  result = vm_anon_map(&sp, 8193u, 3u);
  REQUIRE(result == (INT64)base);
  for (UINT32 i = 0; i < 3u; i++) {
    UINT64 va = base + i * 4096u;
    UINT8 *bytes;

    phys[i] = vm_translate(&sp, va);
    REQUIRE(phys[i] != 0u && vm_translate(&sp, va + 4095u) == phys[i] + 4095u);
    REQUIRE(vm_user_access(&sp, va, 0) && vm_user_access(&sp, va, 1));
    REQUIRE((*anon_leaf(&sp, va) & PTE_NX) != 0u);
    bytes = phys_to_virt(phys[i]);
    for (UINT32 j = 0; j < 4096u; j++) REQUIRE(bytes[j] == 0u);
    bytes[0] = (UINT8)(i + 1u);
  }
  REQUIRE(vm_translate(&sp, base + 3u * 4096u) == 0u);
  REQUIRE(vm_space_clone(&copy, &sp) == 0);
  peer = vm_translate(&copy, base);
  REQUIRE(peer != 0u && peer != phys[0]);
  REQUIRE(*(UINT8 *)phys_to_virt(peer) == 1u);
  *(UINT8 *)phys_to_virt(peer) = 9u;
  REQUIRE(*(UINT8 *)phys_to_virt(phys[0]) == 1u);
  REQUIRE(vm_space_free(&copy) != 0u);

  free_pages = pmm_free_count();
  REQUIRE(vm_anon_unmap(&sp, base + 4096u, 1u) == 0);
  REQUIRE(pmm_free_count() == free_pages + 1u);
  REQUIRE(vm_translate(&sp, base + 4096u) == 0u);
  REQUIRE(!vm_user_access(&sp, base + 4096u, 0));
  free_pages = pmm_free_count();
  REQUIRE(vm_anon_unmap(&sp, base, 8193u) == -1);
  REQUIRE(vm_anon_unmap(&sp, base + 1u, 4096u) == -1);
  REQUIRE(vm_anon_unmap(&sp, base, 0u) == -1);
  REQUIRE(vm_anon_unmap(&sp, base, ~0ULL) == -1);
  REQUIRE(vm_anon_unmap(&sp, ~4095ULL, 8192u) == -1);
  REQUIRE(vm_anon_unmap(&sp, VM_ANON_BASE - 4096u, 8192u) == -1);
  REQUIRE(vm_anon_unmap(&sp, VM_ANON_BASE + VM_ANON_WINDOW - 4096u, 4097u) == -1);
  REQUIRE(pmm_free_count() == free_pages);
  REQUIRE(vm_translate(&sp, base) == phys[0]);
  REQUIRE(vm_translate(&sp, base + 8192u) == phys[2]);
  REQUIRE(*(UINT8 *)phys_to_virt(phys[0]) == 1u);
  REQUIRE(*(UINT8 *)phys_to_virt(phys[2]) == 3u);

  REQUIRE(vm_anon_map(&sp, 1u, 1u) == (INT64)(base + 4096u));
  REQUIRE(vm_user_access(&sp, base + 4096u, 0));
  REQUIRE(!vm_user_access(&sp, base + 4096u, 1));
  REQUIRE((*anon_leaf(&sp, base + 4096u) & PTE_NX) != 0u);
  REQUIRE(*(UINT8 *)phys_to_virt(vm_translate(&sp, base + 4096u)) == 0u);
  free_pages = pmm_free_count();
  REQUIRE(vm_anon_unmap(&sp, base, 8193u) == 0);
  REQUIRE(pmm_free_count() == free_pages + 3u);

  REQUIRE(vm_anon_map(&sp, VM_ANON_MAX_LEN, 1u) == (INT64)base);
  REQUIRE(vm_translate(&sp, base + VM_ANON_MAX_LEN - 1u) != 0u);
  REQUIRE(vm_translate(&sp, base + VM_ANON_MAX_LEN) == 0u);
  free_pages = pmm_free_count();
  REQUIRE(vm_anon_map(&sp, 1u, 1u) == -1);
  REQUIRE(pmm_free_count() == free_pages);
  REQUIRE(vm_anon_unmap(&sp, base, VM_ANON_MAX_LEN) == 0);
  REQUIRE(pmm_free_count() == free_pages + VM_ANON_MAX_LEN / 4096u);
  REQUIRE(vm_space_free(&sp) != 0u && pmm_free_count() == baseline);
  REQUIRE(pmm_double_free_count() == 0u);
  pmm_free_page((void *)(UINTN)g_kernel_cr3);
  g_kernel_cr3 = 0;
  puts("[TEST] anonymous mmap/munmap: zeroing, private clone, NX, bounds and partial release PASS");
  puts("[TEST] anonymous mmap: exhaustion rolls back leaves and new tables PASS");
}

/* Time-compressed soak: a bounded live set is allocated, written, checked
 * and released many times, with the free-frame count sampled along the
 * way. A leak or a drift in the allocator shows up as a non-flat curve or
 * a final count different from the start. */
static void check_soak(void) {
  enum { CYCLES = 200000u, EVERY = 20000u };
  EFI_MEMORY_DESCRIPTOR desc = {0};
  UINT64 base, sample, min_free, max_free;
  UINT32 cycle;

  desc.Type = EfiConventionalMemory;
  desc.PhysicalStart = ARENA_BASE;
  desc.Pages = ARENA_PAGES;
  pmm_init((UINT64)(UINTN)&desc, sizeof(desc), sizeof(desc));
  heap_init();
  base = pmm_free_count();
  min_free = max_free = base;
  for (cycle = 0u; cycle < CYCLES; cycle++) {
    UINT64 pages = (UINT64)(cycle & 3u) + 1u;
    UINT8 pattern = (UINT8)(cycle & 0xFFu);
    UINT8 *p = kmalloc(pages * 4096u);

    REQUIRE(p != NULL);
    memset(p, pattern, pages * 4096u);
    REQUIRE(p[0] == pattern && p[pages * 4096u - 1u] == pattern);
    kfree(p);
    if ((cycle + 1u) % EVERY == 0u) {
      sample = pmm_free_count();
      if (sample < min_free) min_free = sample;
      if (sample > max_free) max_free = sample;
      printf("[SOAK] %u: free=%llu\n", cycle + 1u,
             (unsigned long long)sample);
    }
  }
  REQUIRE(pmm_free_count() == base);
  REQUIRE(min_free == base && max_free == base);
  printf("[TEST] compressed soak %u cycles, free curve flat at %llu\n",
         CYCLES, (unsigned long long)base);
}

int main(void) {
  check_handoff();
  check_fragmented_heap();
  check_pte_integrity();
  check_free_scrub();
#if CONFIG_NOVUS_MEM_INJECT
  check_injection();
#endif
  check_soak();
  check_anon_mappings();
  return 0;
}
