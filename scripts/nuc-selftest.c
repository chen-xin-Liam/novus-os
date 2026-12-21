#include <stdio.h>
#include <stdlib.h>
#include "kernel.h"
#include "nuc.h"
#include "vm.h"
#include "sched.h"
#include "pmm.h"
#include "mm.h"

#define PAGE 4096u
#define MAX_PAGES 1100u
#define TEXT 0x400000ull
#define DATA 0x500000ull
#define STACK_TOP 0xA0000000ull
#define TRAMPOLINE 0x90000000ull
#define SEG1 48u
#define SEG2 80u
#define SYM 112u
#define REL 136u
#define PAYLOAD 152u
#define IMAGE_LEN (PAYLOAD + 2u * PAGE)

static UINT8 frames[MAX_PAGES][2u * PAGE] __attribute__((aligned(4096)));
static UINT8 live[MAX_PAGES];
static struct { UINT64 va, phys; UINT32 prot; } mappings[MAX_PAGES];
static UINT8 image[IMAGE_LEN];
static UINT32 allocated, mapped, calls, alloc_limit, map_limit;
static UINT32 checks, failures, cases;
static UINT64 entry, rsp;
static int fail_sched;
static task_t task;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

void *pmm_alloc_page(void) {
  UINT32 i;
  if (calls++ >= alloc_limit) {
    return NULL;
  }
  for (i = 0; i < MAX_PAGES; i++) {
    if (!live[i]) {
      live[i] = 1;
      allocated++;
      return (void *)(UINTN)((i + 1ull) * 2u * PAGE);
    }
  }
  return NULL;
}

void pmm_free_page(void *phys) {
  UINT64 index = (UINT64)(UINTN)phys / (2u * PAGE) - 1u;
  CHECK(index < MAX_PAGES && live[index]);
  if (index < MAX_PAGES && live[index]) {
    live[index] = 0;
    allocated--;
  }
}

void *phys_to_virt(UINT64 phys) {
  UINT64 index = phys / (2u * PAGE) - 1u;
  if (index >= MAX_PAGES) {
    fprintf(stderr, "bad physical address\n");
    exit(2);
  }
  return frames[index] + phys % (2u * PAGE);
}

int vm_space_create(vm_space_t *sp) {
  memset(sp, 0, sizeof(*sp));
  return 0;
}

int vm_user_map(vm_space_t *sp, UINT64 va, UINT64 phys, UINT32 prot) {
  UINT32 i;
  (void)sp;
  if (mapped >= map_limit || mapped >= MAX_PAGES ||
      va >= 0x0000800000000000ull) {
    return -1;
  }
  for (i = 0; i < mapped; i++) {
    if (mappings[i].va == va) {
      /* Model the real mapper's replacement of an existing leaf. */
      mappings[i].phys = phys;
      mappings[i].prot = prot;
      return 0;
    }
  }
  mappings[mapped].va = va;
  mappings[mapped].phys = phys;
  mappings[mapped].prot = prot;
  mapped++;
  return 0;
}

/* What the loader asked for at `va`: the NX probe is defined by the *absence*
 * of VM_PROT_EXEC on the page it starts on, so the test has to be able to see
 * the protection bits, not just that a mapping exists. */
static UINT32 prot_at(UINT64 va) {
  UINT32 i;

  for (i = 0; i < mapped; i++) {
    if (mappings[i].va == va) {
      return mappings[i].prot;
    }
  }
  return 0u;
}

UINT64 vm_translate(vm_space_t *sp, UINT64 va) {
  UINT32 i;
  (void)sp;
  for (i = 0; i < mapped; i++) {
    if ((va & ~0xFFFull) == mappings[i].va) {
      return mappings[i].phys + (va & 0xFFFull);
    }
  }
  return 0;
}

UINT32 vm_space_free(vm_space_t *sp) {
  UINT32 i, count = mapped;
  (void)sp;
  for (i = 0; i < mapped; i++) {
    pmm_free_page((void *)(UINTN)mappings[i].phys);
  }
  mapped = 0;
  return count;
}

task_t *sched_create_user(const char *name, const vm_space_t *sp,
                          UINT64 ip, UINT64 stack) {
  (void)name;
  (void)sp;
  if (fail_sched) {
    return NULL;
  }
  entry = ip;
  rsp = stack;
  return &task;
}

/* nuc.c now starts programs through the unified entry point. Keep the
 * same observable behavior for the loader test. */
task_t *prog_spawn_user(const char *name, const vm_space_t *sp,
                        UINT64 ip, UINT64 stack, UINT8 abi,
                        UINT32 caps, UINT32 mem_pages) {
  (void)abi;
  (void)caps;
  (void)mem_pages;
  return sched_create_user(name, sp, ip, stack);
}

task_t *prog_create_kernel(const char *name, const vm_space_t *sp,
                           UINT64 ip, UINT64 stack) {
  return sched_create_user(name, sp, ip, stack);
}

static void put(UINT32 at, UINT64 value, UINT32 width) {
  UINT32 i;
  for (i = 0; i < width; i++) {
    image[at + i] = (UINT8)(value >> (i * 8u));
  }
}

static UINT64 read_user(UINT64 addr, UINT32 width) {
  UINT64 result = 0;
  UINT32 i;
  for (i = 0; i < width; i++) {
    UINT64 phys = vm_translate(NULL, addr + i);
    CHECK(phys != 0);
    if (phys != 0) {
      result |= (UINT64)*(UINT8 *)phys_to_virt(phys) << (i * 8u);
    }
  }
  return result;
}

static void fixture(void) {
  UINT32 i;
  if (mapped) {
    vm_space_free(NULL);
  }
  CHECK(allocated == 0);
  memset(live, 0, sizeof(live));
  allocated = mapped = calls = 0;
  alloc_limit = map_limit = MAX_PAGES;
  fail_sched = 0;
  entry = rsp = 0;
  memset(image, 0, sizeof(image));
  for (i = 0; i < MAX_PAGES; i++) {
    memset(frames[i] + PAGE, 0xA5, PAGE);
  }
  memcpy(image, "NUC!", 4);
  put(4, 0x100u, 2);
  put(6, 5u, 2);
  put(12, 2u, 2);
  put(14, 1u, 2);
  put(16, PAYLOAD, 4);
  put(20, REL, 4);
  put(24, 65537u, 4);
  put(28, 1u, 4);
  put(SEG1 + 4u, PAYLOAD, 4);
  put(SEG1 + 8u, TEXT, 8);
  put(SEG1 + 16u, 2u * PAGE, 8);
  put(SEG1 + 24u, 0xDu, 4);
  put(SEG2, 2u, 4);
  put(SEG2 + 8u, DATA, 8);
  put(SEG2 + 16u, PAGE, 8);
  put(SEG2 + 24u, 0xBu, 4);
  put(SYM + 6u, 1u, 2);
  put(SYM + 8u, 24u, 8);
  put(REL, TEXT + 4094u, 8);
  put(REL + 8u, 1u, 4);
  cases++;
}

static int load(void) {
  return nuc_load(image, sizeof(image), "host-test");
}

static void reject(void) {
  CHECK(load() != 0);
  CHECK(entry == 0 && mapped == 0 && allocated == 0);
}

int main(void) {
  UINT32 off, type, i, j;
  for (type = 1u; type <= 2u; type++) {
    for (off = 4093u; off <= 4097u; off++) {
      UINT64 expected = DATA + 24u;
      fixture();
      put(REL, TEXT + off, 8);
      put(REL + 8u, type, 4);
      if (type == 2u) {
        expected -= TEXT + off + 4u;
      }
      CHECK(load() == 0);
      CHECK(read_user(TEXT + off, 4u) == (UINT32)expected);
      CHECK(read_user(DATA, 8u) == 0);
      CHECK(entry == TEXT && rsp == STACK_TOP - 8u);
      CHECK(read_user(rsp, 8u) == TRAMPOLINE);
      CHECK(vm_translate(NULL, STACK_TOP - 17u * PAGE) != 0);
      for (i = 0; i < mapped; i++) {
        UINT8 *gap = (UINT8 *)phys_to_virt(mappings[i].phys) + PAGE;
        for (j = 0; j < PAGE; j++) {
          if (gap[j] != 0xA5) {
            CHECK(gap[j] == 0xA5);
            break;
          }
        }
      }
    }
  }
  fixture(); put(SEG2 + 8u, TEXT + PAGE, 8); reject();
  fixture(); put(SEG2 + 8u, TRAMPOLINE, 8); reject();
  fixture(); put(SEG2 + 8u, STACK_TOP - 17u * PAGE, 8); reject();
  fixture(); put(SEG2 + 8u, 0x0000800000000000ull, 8); reject();
  fixture(); put(SEG2 + 16u, ~0ull, 8); reject();
  fixture(); put(SEG1 + 16u, ~0ull, 8); reject();
  fixture(); put(SEG1 + 4u, IMAGE_LEN - 1u, 4); reject();
  fixture(); put(8u, 2u * PAGE, 4); reject();
  fixture(); put(REL, TEXT + 2u * PAGE - 3u, 8); reject();
  fixture(); put(SYM + 8u, PAGE + 1u, 8); reject();
  fixture(); put(SYM + 5u, 2u, 1); reject();
  fixture(); put(SEG2 + 8u, 0x100000000ull, 8); reject();
  fixture(); put(SEG2 + 8u, 0x100000000ull, 8); put(REL + 8u, 2u, 4); reject();
  fixture(); put(REL + 8u, 3u, 4); reject();
  fixture(); alloc_limit = 2u; reject();
  fixture(); map_limit = 2u; reject();
  fixture(); fail_sched = 1; reject();

  /* The two built-in probes and the flag that decides how their faults are
   * reported. `nxprobe` is loaded in order to fault: its start page must not
   * be executable, and the task it creates must carry expect_fault so the
   * trap handler reports "NX enforced" instead of "task terminated" on every
   * boot. An ordinary load must never carry the flag - a loader that set it
   * for everybody would hide real crashes, which is worse than the noisy log
   * this replaced. */
  fixture();
  memset(&task, 0, sizeof(task));
  CHECK(nuc_selftest() == 0);
  CHECK((prot_at(TRAMPOLINE) & VM_PROT_EXEC) != 0u);
  CHECK(task.expect_fault == 0u);
  fixture();
  memset(&task, 0, sizeof(task));
  CHECK(nuc_nx_probe() == 0);
  CHECK((prot_at(TRAMPOLINE) & VM_PROT_EXEC) == 0u);
  CHECK((prot_at(TRAMPOLINE) & (VM_PROT_WRITE | VM_PROT_USER)) ==
        (VM_PROT_WRITE | VM_PROT_USER));
  CHECK(task.expect_fault == 1u);
  printf("[NUC-TEST] %u cases, %u checks, %u failures\n", cases, checks, failures);
  return failures != 0;
}
