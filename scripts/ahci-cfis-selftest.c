/**
 * Novus OS - AHCI command FIS construction (host build).
 *
 * The bytes of a host-to-device register FIS are the entire command as far as
 * the drive is concerned: the controller copies them into the command list and
 * the drive executes exactly what it reads. Getting one nibble wrong is not a
 * rejected command - it is a command for a different sector that completes
 * normally, which is why this is worth pinning down on the host instead of
 * trusting the driver's own reading of the ATA register map.
 *
 * The bug this suite was written for: the device register (FIS byte 7) was
 * always filled with the fixed LBA bit and nothing else. A 28-bit command has
 * no other place to put LBA[27:24], so every access at or above LBA 0x1000000
 * (4 GiB on a 512-byte-sector drive) silently addressed LBA & 0xFFFFFF, and
 * the upper feature/count bytes were filled with the same address bits even
 * though those registers mean something else for a non-EXT command.
 */
#include <stdio.h>
#include <stdlib.h>

/* The driver brackets every command sequence with interrupts off. A host
 * process cannot execute cli/sti, and the sequence is what this suite is not
 * testing, so the pair becomes a no-op here. */
#define IRQ_SAVE() 0ULL
#define IRQ_RESTORE(flags) ((void)(flags))

#include "../kernel/ahci.c"

/* The probe path (ahci_init) links against the PCI, MM and PMM layers; the
 * FIS builder does not touch any of them. Stubs keep the translation unit
 * linkable without dragging those layers in. */
void *pmm_alloc_contig(UINT32 count) { (void)count; return NULL; }
void pmm_free_contig(void *first, UINT32 count) {
  (void)first;
  (void)count;
}
int pci_scan(pci_dev_t *out, int max) {
  (void)out;
  (void)max;
  return 0;
}
void pci_enable_device(const pci_dev_t *d) { (void)d; }
void *mm_map_phys(UINT64 phys, UINT64 size, UINT32 flags) {
  (void)phys;
  (void)size;
  (void)flags;
  return NULL;
}
int blkdev_register(blkdev_t *dev) {
  (void)dev;
  return -1;
}
int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  (void)dev;
  (void)sector;
  (void)count;
  (void)buf;
  return -1;
}

static UINT32 checks;

#define CHECK(condition) do {                                                 \
  checks++;                                                                   \
  if (!(condition)) {                                                         \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition);              \
    exit(1);                                                                  \
  }                                                                           \
} while (0)

/* A FIS buffer prefilled with a byte no field should keep, so a byte the
 * builder forgets to clear shows up as a failure instead of a stale pass. */
static void fill(UINT8 *fis) {
  UINT32 i;

  for (i = 0; i < 16u; i++) {
    fis[i] = 0xAAu;
  }
}

/* The header every command shares: H2D register FIS, the C bit, the command
 * byte, the fixed LBA bit in the device register, and the sector count in the
 * low two count bytes. `device` is the whole device byte after the LBA bits
 * have been folded in, which is what the two command forms differ in. */
static void check_common(const UINT8 *fis, UINT8 command, UINT16 count,
                         UINT8 device) {
  CHECK(fis[0] == 0x27u);          /* register FIS, host to device */
  CHECK(fis[1] == 0x80u);          /* C bit: this is a command, not a reply */
  CHECK(fis[2] == command);
  CHECK(fis[3] == 0x00u);          /* features: unused by every command here */
  CHECK(fis[7] == device);
  CHECK(fis[11] == 0x00u);         /* features (exp) */
  CHECK(fis[12] == (UINT8)count);
  CHECK(fis[13] == (UINT8)(count >> 8));
  CHECK(fis[14] == 0x00u);         /* ICC */
  CHECK(fis[15] == 0x00u);         /* control */
}

static void check_lba24(const UINT8 *fis, UINT64 lba) {
  CHECK(fis[4] == (UINT8)lba);
  CHECK(fis[5] == (UINT8)(lba >> 8));
  CHECK(fis[6] == (UINT8)(lba >> 16));
}

int main(void) {
  UINT8 fis[16];
  UINT8 cfis[64];

  /* --- 28-bit form --------------------------------------------------- */

  /* LBA well below 8 GiB: only the low 24 bits exist, and the device register
   * must carry the fixed LBA bit alone. This is the case the old code got
   * right, kept so a fix cannot break it. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_READ_DMA, 0x0000000000ABCDEFULL, 0x0008u, 0);
  check_common(fis, AHCI_CMD_READ_DMA, 0x0008u, 0x40u);
  check_lba24(fis, 0xABCDEFULL);
  CHECK(fis[8] == 0x00u); /* high feature byte: unused for this command */
  CHECK(fis[9] == 0x00u); /* high count byte */
  CHECK(fis[10] == 0x00u);

  /* LBA 0x01000000 - the first sector 24 address bits cannot name. The top
   * nibble goes in device bits 3:0; dropping it addresses LBA 0 instead, a
   * different sector on the same drive with no error reported. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_READ_DMA, 0x0000000001000000ULL, 1, 0);
  check_common(fis, AHCI_CMD_READ_DMA, 1, 0x41u);
  check_lba24(fis, 0x000000ULL);

  /* All four nibble bits at once, at the top of the 28-bit range. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_WRITE_DMA, 0x000000000FEDCBA9ULL, 0x100u, 0);
  check_common(fis, AHCI_CMD_WRITE_DMA, 0x100u, 0x4Fu);
  check_lba24(fis, 0xEDCBA9ULL);

  /* The nibble must not disturb the rest of the address or the count. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_READ_DMA, 0x0000000001234567ULL, 0x0102u, 0);
  check_common(fis, AHCI_CMD_READ_DMA, 0x0102u, 0x41u);
  check_lba24(fis, 0x234567ULL);

  /* IDENTIFY is a 28-bit command with LBA zero; the device register keeps
   * the fixed bit only. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_IDENTIFY, 0, 1, 0);
  check_common(fis, AHCI_CMD_IDENTIFY, 1, 0x40u);
  check_lba24(fis, 0);

  /* A 28-bit drive never sees LBA 0x10000000 and up: the caller refuses those
   * before this point, so the builder is not asked to encode them. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_READ_DMA, 0x000000000FFFFFFFULL, 1, 0);
  check_common(fis, AHCI_CMD_READ_DMA, 1, 0x4Fu);
  check_lba24(fis, 0xFFFFFFULL);

  /* --- 48-bit form --------------------------------------------------- */

  /* The top 24 bits move to bytes 8-10 and the device register keeps only the
   * fixed LBA bit: an EXT command has all 48 bits without touching it. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_READ_DMA_EXT, 0x123456789ABCULL, 0x0200u, 1);
  check_common(fis, AHCI_CMD_READ_DMA_EXT, 0x0200u, 0x40u);
  check_lba24(fis, 0x789ABCULL);
  CHECK(fis[8] == 0x56u);
  CHECK(fis[9] == 0x34u);
  CHECK(fis[10] == 0x12u);

  /* Same address in both forms must land on the same LBA: 28-bit names it
   * through the device nibble, 48-bit through bytes 8-10. */
  {
    UINT8 lo[16];
    UINT8 hi[16];

    fill(lo);
    fill(hi);
    ahci_build_cfis(lo, AHCI_CMD_READ_DMA, 0x05ABCDEFULL, 1, 0);
    ahci_build_cfis(hi, AHCI_CMD_READ_DMA_EXT, 0x05ABCDEFULL, 1, 1);
    CHECK((UINT64)lo[4] == (UINT64)hi[4]);
    CHECK((UINT64)lo[5] == (UINT64)hi[5]);
    CHECK((UINT64)lo[6] == (UINT64)hi[6]);
    CHECK((lo[7] & 0x0Fu) == 0x05u);
    CHECK((hi[7] & 0x0Fu) == 0x00u);
    CHECK(hi[8] == 0x05u);
    CHECK(hi[9] == 0x00u);
    CHECK(hi[10] == 0x00u);
  }

  /* A small LBA in the EXT form still fills bytes 8-10 with zeros. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_WRITE_DMA_EXT, 0x00000000000000FFULL, 1, 1);
  check_common(fis, AHCI_CMD_WRITE_DMA_EXT, 1, 0x40u);
  check_lba24(fis, 0xFFULL);
  CHECK(fis[8] == 0x00u);
  CHECK(fis[9] == 0x00u);
  CHECK(fis[10] == 0x00u);

  /* FLUSH CACHE EXT and STANDBY IMMEDIATE carry no address and no count.
   * ahci_issue() calls the builder with lba 0, count 0 for both. */
  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_FLUSH_EXT, 0, 0, 1);
  check_common(fis, AHCI_CMD_FLUSH_EXT, 0, 0x40u);
  check_lba24(fis, 0);

  fill(fis);
  ahci_build_cfis(fis, AHCI_CMD_STANDBY_IMM, 0, 0, 0);
  check_common(fis, AHCI_CMD_STANDBY_IMM, 0, 0x40u);
  check_lba24(fis, 0);

  /* --- the FIS lives in a table whose tail must stay untouched -------- */

  /* The builder is handed p->table->cfis, a 64-byte FIS field inside the
   * 128-byte command table; it must not scribble past it. */
  {
    UINT32 i;

    for (i = 0; i < 64u; i++) {
      cfis[i] = 0x5Au;
    }
    ahci_build_cfis(cfis, AHCI_CMD_READ_DMA_EXT, 0x1234ULL, 2, 1);
    for (i = 16u; i < 64u; i++) {
      CHECK(cfis[i] == 0x5Au);
    }
  }

  /* --- port signature classification --------------------------------- */

  /* The probe used to hand every trained link to IDENTIFY DEVICE. A q35 guest
   * with -drive if=ide has the optical drive on port 1 as an ATAPI device,
   * which aborts 0xEC (tfd error 0x04 ABRT) every boot: the log said
   * "cmd 0xEC failed" about a device that was never a disk. PxSIG decides, so
   * pin the table and, in particular, that nothing but 0x101 is ATA. */
  CHECK(ahci_sig_kind(AHCI_SIG_ATA) == AHCI_SIGK_ATA);
  CHECK(ahci_sig_kind(AHCI_SIG_ATAPI) == AHCI_SIGK_ATAPI);
  CHECK(ahci_sig_kind(AHCI_SIG_SEMB) == AHCI_SIGK_SEMB);
  CHECK(ahci_sig_kind(AHCI_SIG_PM) == AHCI_SIGK_PM);
  /* An empty port reads a floating bus, not a signature. */
  CHECK(ahci_sig_kind(0xFFFFFFFFu) == AHCI_SIGK_ODD);
  CHECK(ahci_sig_kind(0x00000000u) == AHCI_SIGK_ODD);
  /* ATA signature one bit away from the ATA value (LBA bit cleared) is not an
   * ATA disk either: the whole word is compared, not a masked subset. */
  CHECK(ahci_sig_kind(AHCI_SIG_ATA & ~1u) == AHCI_SIGK_ODD);

  printf("[AHCI-TEST] %u checks passed\n", (unsigned)checks);
  return 0;
}
