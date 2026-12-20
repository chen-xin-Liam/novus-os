/* Host-side check for the GPT reader's entry-array checksum.
 *
 * The header carries two checksums: one over the 92-byte header itself and
 * one over the partition entry array (UEFI 2.x, "PartitionEntryArrayCRC32").
 * gpt_read() only verified the first. Everything gpt_read() publishes -
 * partition ranges, type GUIDs - comes out of the array, so a table whose
 * header was intact and whose entries were not went straight through: a
 * flipped byte in an *unused* slot became a partition with a random range,
 * a flipped byte in a used slot moved that partition somewhere else, and
 * neither produced an error. The installer's "a damaged table must never be
 * overwritten" gate (kernel/install.c, arch/x86_64/boot/stage3.c) reads the
 * same function, so the gate could not see this damage either.
 *
 * The reader now folds the entry bytes into a CRC as it reads them, compares
 * it with the header's field, refuses the table (GPT_E_DAMAGED, count 0) on a
 * mismatch, and refuses a header whose array does not fit on the device
 * instead of returning the partitions that happened to fit.
 *
 * Both geometries are checked: a 512-byte disk (four entries per block) and a
 * 4Kn disk (thirty-two per block, array entries counted in 4096-byte blocks).
 */
#include <stdio.h>
#include <string.h>
#include "gpt.h"

#define SECTORS 16384u            /* 8 MiB of medium, enough for both shapes */
#define MEDIUM  (SECTORS * 512u)
#define SPB_4KN 8u                /* 4096 / 512 */

static UINT8 medium[MEDIUM];
static UINT32 checks;
static UINT32 failures;
static UINT32 bad_calls;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { printf("%s", s); }

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;
  UINT64 i;
  UINT32 bit;

  for (i = 0; i < len; i++) {
    crc ^= buf[i];
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

/* ---- the device ---------------------------------------------------- */

static blkdev_t *cur;
static UINT32 cur_block; /* real logical block size of the device */

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 at = sector * 512u;
  UINT64 len = (UINT64)count * 512u;

  (void)d;
  if (sector >= SECTORS || len > MEDIUM || at + len > MEDIUM) {
    bad_calls++;
    return -1;
  }
  memcpy(buf, medium + at, (size_t)len);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 at = sector * 512u;
  UINT64 len = (UINT64)count * 512u;

  (void)d;
  if (sector >= SECTORS || len > MEDIUM || at + len > MEDIUM) {
    bad_calls++;
    return -1;
  }
  memcpy(medium + at, buf, (size_t)len);
  return 0;
}

static void make_dev(blkdev_t *d, UINT64 sectors, UINT32 block_size) {
  memset(d, 0, sizeof(*d));
  d->name = "memdisk";
  d->sector_count = sectors;
  d->block_size = block_size;
  cur = d;
  cur_block = block_size;
}

/* Byte offset of entry `slot` inside the medium. */
static UINT64 entry_at(UINT32 block_size, UINT32 slot) {
  /* The primary array starts at LBA 2, one header past the MBR. */
  return (UINT64)2u * block_size + (UINT64)slot * GPT_ENTRY_SIZE;
}

/* ---- helpers ------------------------------------------------------- */

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static UINT32 get32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static void put64(UINT8 *p, UINT64 v) {
  put32(p, (UINT32)v);
  put32(p + 4, (UINT32)(v >> 32));
}

/* Total sectors of the medium, in the device's own block size. */
static UINT64 dev_blocks(const blkdev_t *d) {
  return d->sector_count / (d->block_size / 512u);
}

/* Rewrite the primary header's entry-array LBA and re-stamp its CRC. Used to
 * build a header that claims an array running off the end of the device. */
static void patch_entry_lba(blkdev_t *d, UINT64 lba) {
  UINT8 *hdr = medium + (UINT64)GPT_HEADER_LBA * d->block_size;

  put64(hdr + 72, lba);
  put32(hdr + 16, 0);
  put32(hdr + 16, novus_rs_crc32(0, hdr, 92));
}

static void base_table(blkdev_t *d) {
  gpt_part_spec_t specs[2];

  memset(specs, 0, sizeof(specs));
  memcpy(specs[0].type_guid, "\x28\x73\x2A\xC1\x1F\xF8\xD2\x11"
                             "\xBA\x4B\x00\xA0\xC9\x3E\xC9\x3B", 16);
  specs[0].first_lba = 64;
  specs[0].last_lba = 64 + 1024 - 1;
  specs[0].name[0] = 'E';
  specs[0].name[1] = 'F';
  specs[0].name[2] = 'I';
  memcpy(specs[1].type_guid, "\x46\x53\x56\x4E\x53\x46\x4F\x4E"
                             "\x56\x55\x53\x46\x53\x00\x00\x01", 16);
  specs[1].first_lba = 1088;
  specs[1].last_lba = 1088 + 512 - 1;
  specs[1].name[0] = 'S';
  specs[1].name[1] = 'Y';
  specs[1].name[2] = 'S';
  CHECK(gpt_write(d, specs, 2) == 0);
}

/* ---- tests --------------------------------------------------------- */

static void test_roundtrip_512(void) {
  blkdev_t d;
  gpt_table_t t;
  gpt_part_t esp;
  gpt_part_t sys;

  memset(medium, 0, sizeof(medium));
  make_dev(&d, 2048u, 512u);
  base_table(&d);

  CHECK(gpt_read(&d, &t) == 0);
  CHECK(t.count == 2);
  CHECK(t.sector_count == 2048u);
  CHECK(t.first_usable_lba == 34u);
  CHECK(t.last_usable_lba == 2048u - 1u - 32u - 1u);
  CHECK(gpt_find_esp(&t, &esp) == 0);
  CHECK(esp.first_lba == 64u && esp.last_lba == 1087u);
  CHECK(esp.first_sector == 64u && esp.sector_count == 1024u);
  CHECK(esp.name[0] == 'E' && esp.name[1] == 'F' && esp.name[2] == 'I');
  CHECK(gpt_find_novusfs(&t, &sys) == 0);
  CHECK(sys.first_lba == 1088u && sys.sector_count == 512u);

  /* An untouched disk with the header intact but the entries wiped is what
   * a half-written image looks like: whitespace, not a table. */
  memset(medium + 2u * 512u, 0, 32u * 512u);
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);
}

static void test_entry_flip(void) {
  blkdev_t d;
  gpt_table_t t;
  gpt_part_t esp;

  memset(medium, 0, sizeof(medium));
  make_dev(&d, 2048u, 512u);
  base_table(&d);
  CHECK(gpt_read(&d, &t) == 0);

  /* One byte inside the first partition's first LBA: the header still
   * verifies, the entry does not. It used to come back as a partition
   * starting at 0x140 (320) instead of 64. */
  medium[entry_at(512u, 0u) + 32u] ^= 0x01u;
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);
  CHECK(gpt_find_esp(&t, &esp) != 0);

  /* The same, in the fourth slot, which the writer left unused: a flipped
   * byte there used to publish a phantom partition with a garbage type and
   * whatever range the bytes happened to spell. */
  memset(medium, 0, sizeof(medium));
  base_table(&d);
  medium[entry_at(512u, 4u) + 3u] ^= 0x80u;
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);

  /* A single byte in the last block of the array: the check must cover the
   * whole 16 KiB, not just the entries that carry partitions. */
  memset(medium, 0, sizeof(medium));
  base_table(&d);
  medium[entry_at(512u, 127u) + 100u] ^= 0xFFu;
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);

  /* The stored checksum itself is damaged: the header still verifies (its
   * own CRC covers the field), so only the array check can catch this. */
  memset(medium, 0, sizeof(medium));
  base_table(&d);
  {
    UINT8 *hdr = medium + 512u;
    UINT32 was = get32(hdr + 88);

    put32(hdr + 88, was ^ 0x0000FFFFu);
    put32(hdr + 16, 0);
    put32(hdr + 16, novus_rs_crc32(0, hdr, 92));
  }
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);
}

static void test_array_past_end(void) {
  blkdev_t d;
  gpt_table_t t;

  memset(medium, 0, sizeof(medium));
  make_dev(&d, 2048u, 512u);
  base_table(&d);
  CHECK(gpt_read(&d, &t) == 0);

  /* Header says the array starts at the last block of the disk: 32 blocks
   * cannot fit, and the reader used to return 0 with whatever it managed. */
  patch_entry_lba(&d, dev_blocks(&d) - 1u);
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);

  /* Half of the array on the disk, half off it. */
  memset(medium, 0, sizeof(medium));
  base_table(&d);
  patch_entry_lba(&d, dev_blocks(&d) - 8u);
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);
}

static void test_4kn(void) {
  blkdev_t d;
  gpt_table_t t;
  gpt_part_t esp;

  memset(medium, 0, sizeof(medium));
  make_dev(&d, 512u * SPB_4KN, 4096u);
  base_table(&d);

  /* 512 blocks of 4 KiB: 4 blocks of entries, usable from 6 to 506. */
  CHECK(gpt_read(&d, &t) == 0);
  CHECK(t.count == 2);
  CHECK(t.sector_count == 512u * SPB_4KN);
  CHECK(t.first_usable_lba == 2u + 32u / SPB_4KN);
  CHECK(gpt_find_esp(&t, &esp) == 0);
  /* 64 sectors is block 8; the entry stores blocks, the table reports both. */
  CHECK(esp.first_lba == 8u);
  CHECK(esp.first_sector == 64u);
  CHECK(esp.sector_count == 1024u);

  /* Damage in the second 4KiB block of the array (entries 32..63), which a
   * 512-byte-only check would walk right past on this geometry. */
  medium[entry_at(4096u, 40u) + 7u] ^= 0x20u;
  CHECK(gpt_read(&d, &t) == GPT_E_DAMAGED);
  CHECK(t.count == 0);
}

static void test_blank(void) {
  blkdev_t d;
  gpt_table_t t;

  memset(medium, 0, sizeof(medium));
  make_dev(&d, 2048u, 512u);
  CHECK(gpt_read(&d, &t) == GPT_E_NO_TABLE);
  CHECK(t.count == 0);
}

int main(void) {
  (void)cur;
  (void)cur_block;

  test_roundtrip_512();
  test_entry_flip();
  test_array_past_end();
  test_4kn();
  test_blank();

  printf("gpt: %u checks, %u failures, %u out-of-range device calls\n",
         checks, failures, bad_calls);
  return failures == 0 && bad_calls == 0 ? 0 : 1;
}
