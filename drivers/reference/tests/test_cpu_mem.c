/**
 * Host unit tests for the Novus reference CPU and memory drivers.
 *
 * Synthetic ACPI tables (RSDP -> XSDT -> MADT) exercise the real parser, a
 * simulated local APIC validates the INIT/SIPI sequence, and the buddy
 * allocator is checked against a firmware-like memory map.
 */

#include <stdio.h>
#include <string.h>
#include "acpi_madt.h"
#include "smp_ap.h"
#include "pmm_buddy.h"

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

/* ------------------------------------------------------- synthetic ACPI */

#define ACPI_BUF_SIZE 1024u
#define RSDP_OFF 64u
#define XSDT_OFF 192u
#define MADT_OFF 320u

static UINT8 g_acpi[ACPI_BUF_SIZE];

static VOID put8(UINT32 off, UINT8 v) { g_acpi[off] = v; }

static VOID put16(UINT32 off, UINT16 v) {
  g_acpi[off]      = (UINT8)(v & 0xFFu);
  g_acpi[off + 1u] = (UINT8)(v >> 8);
}

static VOID put32(UINT32 off, UINT32 v) {
  put16(off, (UINT16)(v & 0xFFFFu));
  put16(off + 2u, (UINT16)(v >> 16));
}

static VOID put64(UINT32 off, UINT64 v) {
  put32(off, (UINT32)(v & 0xFFFFFFFFu));
  put32(off + 4u, (UINT32)(v >> 32));
}

static VOID put_sig(UINT32 off, const char *sig) {
  UINT32 i;
  for (i = 0; i < 4u; ++i)
    g_acpi[off + i] = (UINT8)sig[i];
}

static VOID checksum(UINT32 off, UINT32 len) {
  UINT32 sum = 0;
  UINT32 i;
  for (i = 0; i < len; ++i)
    sum += g_acpi[off + i];
  g_acpi[off + (len == 20u ? 8u : 9u)] = (UINT8)(0x100u - (sum & 0xFFu));
}

static UINT8 acpi_read(UINT64 addr, VOID *ctx) {
  (VOID) ctx;
  if (addr >= ACPI_BUF_SIZE)
    return 0u;
  return g_acpi[addr];
}

static VOID build_acpi(void) {
  UINT32 entries = 8u + 8u + 16u + 12u + 10u + 12u;
  memset(g_acpi, 0, sizeof(g_acpi));

  put_sig(RSDP_OFF, "RSD PTR ");
  put16(RSDP_OFF + 15u, 2u);  /* revision 2 */
  put32(RSDP_OFF + 17u, 0u);  /* RSDT address (unused, XSDT is used) */
  put32(RSDP_OFF + 21u, 36u); /* length */
  put64(RSDP_OFF + 25u, XSDT_OFF);
  checksum(RSDP_OFF, 20u);

  put_sig(XSDT_OFF, "XSDT");
  put32(XSDT_OFF + 4u, 36u + 8u);
  put8(XSDT_OFF + 8u, 1u);
  put64(XSDT_OFF + 36u, MADT_OFF);
  checksum(XSDT_OFF, 36u + 8u);

  put_sig(MADT_OFF, "APIC");
  put32(MADT_OFF + 4u, 44u + entries);
  put8(MADT_OFF + 8u, 1u);
  put32(MADT_OFF + 36u, 0xFEE00000u); /* local APIC address */
  put32(MADT_OFF + 40u, 1u);          /* PCAT compatible */

  {
    UINT32 e = MADT_OFF + 44u;
    put8(e, 0u);
    put8(e + 1u, 8u);
    put8(e + 2u, 0u);
    put8(e + 3u, 0u);
    put8(e + 4u, 0x03u);
    e += 8u;

    put8(e, 0u);
    put8(e + 1u, 8u);
    put8(e + 2u, 1u);
    put8(e + 3u, 2u);
    put8(e + 4u, 0x03u);
    e += 8u;

    put8(e, 9u);
    put8(e + 1u, 16u);
    put32(e + 4u, 4u);   /* x2APIC id */
    put8(e + 8u, 0x01u); /* enabled */
    put16(e + 10u, 3u);  /* ACPI processor id */
    e += 16u;

    put8(e, 1u);
    put8(e + 1u, 12u);
    put8(e + 2u, 0u);
    put32(e + 4u, 0xFEC00000u);
    put32(e + 8u, 0u);
    e += 12u;

    put8(e, 2u);
    put8(e + 1u, 10u);
    put8(e + 2u, 3u);
    e += 10u;

    put8(e, 5u);
    put8(e + 1u, 12u);
    put64(e + 4u, 0xFEE00000ULL);
    e += 12u;
  }
  checksum(MADT_OFF, 44u + entries);
}

static int test_madt(void) {
  ref_madt_info_t info;
  build_acpi();
  CHECK(ref_acpi_madt_parse(&info, acpi_read, NULL, RSDP_OFF) == REF_OK);
  CHECK(info.cpu_count == 3u);
  CHECK(info.cpus[0].apic_id == 0u && info.cpus[1].apic_id == 2u);
  CHECK(info.cpus[2].x2apic && info.cpus[2].apic_id == 4u);
  CHECK(info.ioapic_count == 1u);
  CHECK(info.ioapics[0].address == 0xFEC00000u);
  CHECK(info.irq_overrides == 1u);
  CHECK(info.lapic_base == 0xFEE00000u);
  printf("cpu.acpi-madt: PASS\n");
  return 0;
}

/* ------------------------------------------------------------ fake LAPIC */

#define FAKE_LAPIC_BASE 0x2000u
#define FAKE_TRAMPOLINE 0x3000u
#define FAKE_READY 0x3100u

typedef struct {
  UINT32 icr_lo;
  UINT32 icr_hi;
  UINT32 init_count;
  UINT32 sipi_count;
  UINT32 online;
  UINT32 online_bit; /* bit the woken AP publishes */
  UINT32 trampoline;
} fake_lapic_t;

static fake_lapic_t g_lapic;

static UINT32 lapic_mmio_read(UINT64 addr, VOID *ctx) {
  (VOID) ctx;
  if (addr == FAKE_READY)
    return g_lapic.online;
  if (addr == FAKE_LAPIC_BASE + REF_LAPIC_ICR_LO)
    return g_lapic.icr_lo;
  if (addr == FAKE_LAPIC_BASE + REF_LAPIC_ICR_HI)
    return g_lapic.icr_hi;
  if (addr == FAKE_TRAMPOLINE)
    return g_lapic.trampoline;
  return 0u;
}

static VOID lapic_mmio_write(UINT64 addr, UINT32 value, VOID *ctx) {
  (VOID) ctx;
  if (addr == FAKE_LAPIC_BASE + REF_LAPIC_ICR_LO) {
    g_lapic.icr_lo = value & ~REF_LAPIC_BUSY;
    if ((value & 0x700u) == REF_LAPIC_DELIV_INIT)
      g_lapic.init_count++;
    if ((value & 0x700u) == REF_LAPIC_DELIV_SIPI) {
      g_lapic.sipi_count++;
      /* The AP answers by publishing its readiness bit. */
      g_lapic.online |= g_lapic.online_bit;
    }
    return;
  }
  if (addr == FAKE_LAPIC_BASE + REF_LAPIC_ICR_HI) {
    g_lapic.icr_hi = value;
    return;
  }
  if (addr == FAKE_READY) {
    g_lapic.online = value;
    return;
  }
  if (addr == FAKE_TRAMPOLINE)
    g_lapic.trampoline = value;
}

static VOID no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

static int test_smp(void) {
  ref_io_t     io = {0};
  ref_smp_ap_t smp;
  UINT32       ids[3] = {0u, 2u, 4u};

  memset(&g_lapic, 0, sizeof(g_lapic));
  io.mmio_read32  = lapic_mmio_read;
  io.mmio_write32 = lapic_mmio_write;
  io.delay_us     = no_delay;

  ref_smp_init(&smp, &io, FAKE_LAPIC_BASE, FAKE_TRAMPOLINE, FAKE_READY);
  CHECK(ref_smp_prepare(&smp, ids, 3u, 0x40000u) == REF_OK);
  CHECK(smp.sipi_vector == (UINT8)(FAKE_TRAMPOLINE >> 12));
  CHECK(g_lapic.trampoline == 0x0000FFF0u);
  CHECK(smp.ap_stacks[1] == 0x40000u + 2u * REF_SMP_STACK_SIZE);

  g_lapic.online_bit = 1u << 1u;
  CHECK(ref_smp_start_cpu(&smp, 1u) == REF_OK);
  CHECK(g_lapic.init_count == 1u);
  CHECK(g_lapic.sipi_count == 2u);
  CHECK(g_lapic.icr_hi == (2u & 0xFFu) << 24);
  CHECK(ref_smp_start_cpu(&smp, 0u) == REF_ERR_INVAL); /* BSP */
  CHECK(ref_smp_wait_online(&smp, 1000u) == REF_OK);
  printf("cpu.smp-ap: PASS\n");
  return 0;
}

/* --------------------------------------------------------------- buddy PMM */

static int test_pmm(void) {
  ref_pmm_t     pmm;
  ref_pmm_map_t map = {0};
  static UINT8  meta[128];
  static UINT64 links[128];
  UINT64        a = 0, b = 0, c = 0;
  UINT64        before;

  map.count           = 2u;
  map.ranges[0].base  = 0x100000ULL;
  map.ranges[0].pages = 64u; /* 256 KiB usable */
  map.ranges[0].type  = REF_PMM_EFI_CONVENTIONAL;
  map.ranges[1].base  = 0x0ULL;
  map.ranges[1].pages = 4u; /* firmware area, not usable */
  map.ranges[1].type  = REF_PMM_EFI_RESERVED;

  CHECK(ref_pmm_init(&pmm, 0x100000ULL, 64u, meta, links, &map) == REF_OK);
  before = ref_pmm_free_pages(&pmm);
  CHECK(before == 64u);

  CHECK(ref_pmm_alloc(&pmm, 0u, &a) == REF_OK);
  CHECK(a == 0x100000ULL);
  CHECK(ref_pmm_alloc(&pmm, 2u, &b) == REF_OK);
  CHECK((b % (4u * REF_PMM_PAGE_SIZE)) == 0u);
  CHECK(ref_pmm_free_pages(&pmm) == before - 1u - 4u);

  CHECK(ref_pmm_free(&pmm, a, 0u) == REF_OK);
  CHECK(ref_pmm_free(&pmm, b, 2u) == REF_OK);
  CHECK(ref_pmm_free_pages(&pmm) == before);

  /* A request larger than the largest free block must fail cleanly. */
  CHECK(ref_pmm_alloc(&pmm, 6u, &c) == REF_ERR_NOMEM);
  /* Doubling frees coalesce back into one block. */
  CHECK(ref_pmm_alloc(&pmm, 5u, &c) == REF_OK);
  CHECK(ref_pmm_free(&pmm, c, 5u) == REF_OK);
  CHECK(ref_pmm_free_pages(&pmm) == before);
  printf("memory.pmm-buddy: PASS\n");
  return 0;
}

int main(void) {
  if (test_madt() || test_smp() || test_pmm())
    return 1;
  printf("cpu-memory: all reference tests passed\n");
  return 0;
}
