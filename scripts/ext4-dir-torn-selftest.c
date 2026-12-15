/**
 * Novus OS - ext4 torn directory block test (host).
 *
 * A directory block carries a 12-byte metadata_csum tail: the crc32c of the
 * inode number, the generation and the block's own bytes. It exists for the
 * one failure a RAM image can never show: a power cut in the middle of a
 * multi-sector write, which leaves the first sectors new and the last ones
 * old. The record chain laid over that mixture is whatever the two halves
 * happen to say - a name whose bytes stop halfway into the previous name, a
 * rec_len that has nothing to do with its neighbours.
 *
 * The reader used to trust all of it, so a half name came back as a real file
 * and a name that was really there could drop out of the listing. The test
 * drives the three states a block can be in:
 *
 *   whole      tail verifies, names are read                        -> listed
 *   torn       a byte of a name changed, tail not refreshed          -> refused
 *   stale      an older but self-consistent block written back      -> listed
 *
 * "stale" matters as much as "torn": a whole older block is a legitimate
 * state (the newer write simply never reached the medium) and refusing it
 * would turn every power cut into an unreadable directory.
 *
 * The volume is built by the driver itself, so the test needs no mkfs: the
 * second mount turns the metadata_csum bit on the way mkfs.ext4 does, and the
 * driver then re-checksums the metadata it writes (ext4_sync() stores the
 * group descriptors and the superblock). A volume without the feature is run
 * as well - there is no tail to check there, so the mixture reads back as
 * data, which is the old behaviour pinned down rather than quietly changed.
 *
 * Usage: ext4-dir-torn-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "blkdev.h"
#include "ext4.h"
#include "ext4_int.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u
#define TARGET    "torn_target.txt"
#define LATER     "later.txt"

static UINT8 *g_medium;
static UINT64 g_sectors;
static blkdev_t g_dev;
static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void panic(const char *s) { fprintf(stderr, "panic: %s\n", s); exit(2); }

void *kmalloc(UINT64 size) {
  void *p = calloc(1, (size_t)size);

  if (p == NULL) {
    fprintf(stderr, "oom\n");
    exit(2);
  }
  return p;
}
void kfree(void *p) { free(p); }
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

static int med_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_medium + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int med_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_medium + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return med_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return med_write(dev->ctx, sector, count, buf);
}

/* ---- what a listing delivered ------------------------------------------ */

#define MAXNAMES 64
static char   g_names[MAXNAMES][32];
static UINT32 g_nnames;

static void name_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  if (g_nnames < MAXNAMES) {
    UINT32 i = 0u;

    while (name[i] != '\0' && i + 1u < sizeof(g_names[0])) {
      g_names[g_nnames][i] = name[i];
      i++;
    }
    g_names[g_nnames][i] = '\0';
    g_nnames++;
  }
}

static int listed(const char *name) {
  UINT32 i;

  for (i = 0u; i < g_nnames; i++) {
    if (strcmp(g_names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

/* One listing, captured. Returns ext4_readdir()'s own verdict. */
static int list_root(ext4_fs_t *fs) {
  g_nnames = 0u;
  memset(g_names, 0, sizeof(g_names));
  return ext4_readdir(fs, ROOT_INO, name_cb, NULL);
}

/* Byte offset of `needle` inside the volume, -1 when absent. */
static long find_bytes(const char *needle) {
  size_t n = strlen(needle);
  UINT64 i;

  for (i = 0u; i + n <= g_sectors * 512u; i++) {
    if (memcmp(g_medium + i, needle, n) == 0) {
      return (long)i;
    }
  }
  return -1;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT32    ino;
  UINT32    blocksz;
  long      at;
  UINT8     orig;
  UINT64    blkno;
  UINT8    *blk_copy;
  int       detect = 1;
  int       ok;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  if (g_medium == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "med";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = med_read;
  g_dev.write = med_write;

  /* ---- a formatted volume ------------------------------------------- */
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &g_dev, VOL_BYTES) == 0);
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.read_only == 0u);

  if (detect != 0) {
    /* metadata_csum on, the way mkfs.ext4 has shipped it for a decade. The
     * formatter lays down a v2 volume, so the feature bit goes into the
     * superblock on the medium (s_feature_ro_compat at 0x64, superblock at
     * 1024). From the next mount on, the driver re-checksums every piece of
     * metadata it writes and stamps a tail on every directory block. */
    UINT32 ro;

    ext4_unmount(&fs);
    ro = (UINT32)g_medium[1024 + 0x64] |
         ((UINT32)g_medium[1024 + 0x65] << 8) |
         ((UINT32)g_medium[1024 + 0x66] << 16) |
         ((UINT32)g_medium[1024 + 0x67] << 24);
    ro |= EXT4_RO_COMPAT_METADATA_CSUM;
    g_medium[1024 + 0x64] = (UINT8)(ro & 0xFFu);
    g_medium[1024 + 0x65] = (UINT8)((ro >> 8) & 0xFFu);
    g_medium[1024 + 0x66] = (UINT8)((ro >> 16) & 0xFFu);
    g_medium[1024 + 0x67] = (UINT8)((ro >> 24) & 0xFFu);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
  }
  CHECK((fs.metadata_csum != 0u) == (UINT8)detect);
  blocksz = fs.block_size;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u\n",
          (unsigned)blocksz, (unsigned)fs.metadata_csum);

  /* ---- 1. a whole block lists every name -----------------------------
   *
   * The name goes in through the driver, so the block it lands in carries a
   * tail computed by dir_write() and this is the "everything is fine" state
   * the other cases are measured against. */
  ino = ext4_creat(&fs, ROOT_INO, TARGET);
  CHECK(ino != 0u);
  CHECK(ext4_write(&fs, ino, 0u, "hello torn write", 16u) == 16);
  CHECK(ext4_sync(&fs) == 0);
  ok = (list_root(&fs) == 0);
  CHECK(ok);
  CHECK(listed(TARGET));

  at = find_bytes(TARGET);
  CHECK(at >= 0);
  if (at < 0) {
    fprintf(stderr, "[EXT4-TORN] %u checks, %u failures\n", checks, failures);
    return 1;
  }

  /* ---- 2. torn: a name that stopped halfway --------------------------
   *
   * Only the name byte changes and the tail is left exactly as the writer
   * left it, which is what a block caught mid-write looks like: new bytes in
   * front, old checksum behind. */
  orig = g_medium[at];
  g_medium[at] = (UINT8)(orig ^ 0x20u);
  ok = (list_root(&fs) == 0);
  if (detect != 0) {
    /* The block is not trusted: the listing fails, and nothing read out of
     * the mixture is offered as a file. */
    CHECK(!ok);
    CHECK(g_nnames == 0u);
    CHECK(!listed("Torn_target.txt"));
  } else {
    /* No tail on this volume: the mixture is data, and the listing carries
     * the half name. That is the old behaviour, kept for ext2/ext3. */
    CHECK(ok);
    CHECK(listed("Torn_target.txt"));
  }

  /* ---- 3. the verdict is not sticky ---------------------------------- */
  g_medium[at] = orig;
  ok = (list_root(&fs) == 0);
  CHECK(ok);
  CHECK(listed(TARGET));

  /* ---- 4. whole but stale: an older block written back ---------------
   *
   * A power cut can also leave the medium one write behind: the block is
   * self-consistent, just not the newest version. Refusing that would make
   * every cut cost the directory, so it has to read - and it has to read as
   * the older content. */
  blkno = (UINT64)at / blocksz;
  blk_copy = (UINT8 *)malloc(blocksz);
  CHECK(blk_copy != NULL);
  if (blk_copy == NULL) {
    fprintf(stderr, "[EXT4-TORN] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  memcpy(blk_copy, g_medium + blkno * blocksz, blocksz);

  ino = ext4_creat(&fs, ROOT_INO, LATER);
  CHECK(ino != 0u);
  CHECK(ext4_sync(&fs) == 0);
  ok = (list_root(&fs) == 0);
  CHECK(ok);
  CHECK(listed(LATER));

  memcpy(g_medium + blkno * blocksz, blk_copy, blocksz); /* older version */
  free(blk_copy);
  ok = (list_root(&fs) == 0);
  CHECK(ok);
  CHECK(listed(TARGET));
  CHECK(!listed(LATER));

  fprintf(stderr, "[EXT4-TORN] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}