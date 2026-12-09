/**
 * Novus OS - stubs shared by the host regression suites.
 *
 * A handful of kernel objects are pulled in by code that a host test builds,
 * but they are not what the test is about: the console writers, the physical
 * page allocator, the direct map and the stop screen. Each of those lives in
 * a kernel object that drags in interrupt tables, the framebuffer or the
 * ACPI tables, so a host build cannot link the real one.
 *
 * Before this file each suite carried its own copies of a few of them and
 * silently lost the rest: blkdev, display and nuc stopped linking the moment
 * blkdev.c started using ramdisk pages, nd_input.c started reporting keys to
 * the stop screen and memory-selftest.c grew a panic hook. The tests kept
 * "passing" only because nobody ran them.
 *
 * Everything here is weak on purpose. A test that defines its own (the nuc
 * test has a page allocator that hands out known physical addresses) still
 * wins; the weak definition is only there to keep link alive.
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "mm.h"
#include "pmm.h"
#include "bsod.h"

/* Console: the suites run as a normal process, so "console" is stdout. */
__attribute__((weak)) void kputs(const char *s) {
  if (s != NULL) {
    fputs(s, stdout);
  }
}

__attribute__((weak)) void kputs_dec(UINT64 v) {
  printf("%llu", (unsigned long long)v);
}

__attribute__((weak)) void kputs_hex(UINT64 v) {
  printf("%llx", (unsigned long long)v);
}

/* The direct map is the identity on the host: a page handed out by the
 * weak allocator below is already addressable. */
__attribute__((weak)) void *phys_to_virt(UINT64 phys) {
  return (void *)(UINTN)phys;
}

/* Backed by the C heap rather than a physical arena; four KiB and zeroed,
 * which is what a fresh page looks like to the code under test. */
__attribute__((weak)) void *pmm_alloc_page(void) {
  return calloc(1u, 4096u);
}

__attribute__((weak)) void pmm_free_page(void *phys) {
  free(phys);
}

/* The stop screen never runs in a host test. A key report is dropped and a
 * manual stop is reported, then the process exits with a code that the CI
 * script shows as a failure. */
__attribute__((weak)) void bsod_key_hook(UINT8 scancode, int down) {
  (void)scancode;
  (void)down;
}

__attribute__((weak)) void bsod_manual(UINT32 code) {
  fprintf(stderr, "[host] bsod_manual(0x%08lx)\n", (unsigned long)code);
  exit(70);
}
