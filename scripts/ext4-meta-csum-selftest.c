/**
 * Novus OS - ext4 superblock and group descriptor checksum test (host).
 *
 * metadata_csum is on by default in mkfs.ext4 and this driver has written the
 * superblock and descriptor crc32c for a while - but nothing ever read them
 * back. The mount path took s_first_data_block, s_log_block_size and
 * s_desc_size straight out of the 1024-byte superblock, and took the block
 * bitmap, the inode bitmap and the inode table straight out of each 32- or
 * 64-byte group descriptor. Both are small enough to be cut by a write that
 * is interrupted between sectors, and a mixture of two versions still parses:
 * every field is a plausible number, just one from each version.
 *
 * Trusting that mixture means allocating through a descriptor whose bitmap
 * pointer belongs to a different group - blocks that bitmap had already given
 * away get handed out a second time - and reading the inode table from
 * wherever the other half says. The volume wrote a crc32c over both exactly
 * so this state could be recognised. The test drives it:
 *
 *   1. a checked volume mounts, takes writes, and remounts cleanly
 *      (the driver keeps both checksums in step when it writes)
 *   2. a torn group descriptor is refused at mount
 *   3. a torn superblock is refused at mount
 *   4. a volume that claims metadata_csum but has unstamped descriptors is
 *      refused - the two checks are independent
 *   5. a volume without the feature still mounts with a mangled descriptor,
 *      which is the old behaviour pinned down rather than changed
 *
 * The volume is formatted by the driver itself, so no mkfs is needed: the
 * fixture stamps the checksums mkfs.ext4 would have left behind (see
 * scripts/ext4-csum-fixture.h).
 *
 * Usage: ext4-meta-csum-selftest
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u
#define NAME      "kept.txt"

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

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

/* Byte address of group `g`'s descriptor in the medium, NULL when the volume
 * has no such group. */
static UINT8 *desc_of(UINT32 g) {
  const UINT8 *sb = g_medium + FIX_SB_OFF;
  UINT32       bs = 1024u << ext4_rd32(sb + 0x18);
  UINT32       first = ext4_rd32(sb + 0x14);
  UINT32       dsz = ext4_rd16(sb + 0xFE);
  UINT32       groups = fixture_groups(sb);
  UINT64       at;

  if (dsz == 0u) {
    dsz = 32u;
  }
  if (g >= groups) {
    return NULL;
  }
  at = ((UINT64)first + 1u) * bs + (UINT64)g * dsz;
  if (at + dsz > g_sectors * 512u) {
    return NULL;
  }
  return g_medium + at;
}

/* Fresh volume formatted by the driver, not mounted. */
static void fresh_volume(ext4_fs_t *fs) {
  memset(g_medium, 0, (size_t)VOL_BYTES);
  memset(fs, 0, sizeof(*fs));
  if (ext4_format(fs, &g_dev, VOL_BYTES) != 0) {
    fprintf(stderr, "format failed\n");
    exit(2);
  }
}

/* A listing that only counts names, used to confirm the file survived. */
static UINT32 g_nnames;
static int    g_seen;

static void name_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  g_nnames++;
  if (strcmp(name, NAME) == 0) {
    g_seen = 1;
  }
}

int main(void) {
  ext4_fs_t fs;
  UINT8    *d;
  UINT8     saved;
  UINT32    ino;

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

  /* ---- 1. a checked volume: mount, write, remount ------------------- */
  fresh_volume(&fs);
  CHECK(fixture_stamp_volume(g_medium) == 0);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum != 0u);
  CHECK(fs.read_only == 0u);

  /* A write path that forgot to restamp either checksum would surface as a
   * refused remount below, so the file has to go through the real path. */
  ino = ext4_creat(&fs, ROOT_INO, NAME);
  CHECK(ino != 0u);
  CHECK(ext4_write(&fs, ino, 0u, "checksum stays in step", 22u) == 22);
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum != 0u);
  g_nnames = 0u;
  g_seen = 0;
  CHECK(ext4_readdir(&fs, ROOT_INO, name_cb, NULL) == 0);
  CHECK(g_seen == 1);
  CHECK(g_nnames > 0u);

  /* ---- 2. a torn group descriptor is refused ------------------------
   *
   * bg_flags (offset 0x12) is not read by the mount path, so the only reason
   * this volume can be turned away is the checksum over the descriptor. */
  d = desc_of(0u);
  CHECK(d != NULL);
  if (d == NULL) {
    fprintf(stderr, "[EXT4-CSUM] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  saved = d[0x13];
  d[0x13] = (UINT8)(saved ^ 0x5Au);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) != 0);

  /* ---- 3. the verdict is not sticky --------------------------------- */
  d[0x13] = saved;
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  ext4_unmount(&fs);

  /* ---- 4. a torn superblock is refused ------------------------------
   *
   * s_state (0x3A) is covered by the checksum but not consulted by mount,
   * so again the checksum is the only thing that can object. */
  saved = g_medium[FIX_SB_OFF + 0x3A];
  g_medium[FIX_SB_OFF + 0x3A] = (UINT8)(saved ^ 0x01u);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) != 0);
  g_medium[FIX_SB_OFF + 0x3A] = saved;
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  ext4_unmount(&fs);

  /* ---- 5. a claim with unstamped descriptors is refused -------------
   *
   * This is a half-converted volume: the feature bit and the superblock
   * checksum agree, the descriptors were never stamped. Reading them would
   * mean trusting 64 bytes nothing vouches for, which is the state the
   * descriptor check exists to catch. */
  fresh_volume(&fs);
  fixture_enable_metadata_csum(g_medium);
  fixture_stamp_sb(g_medium);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) != 0);

  /* ---- 6. no feature, no claim: the old behaviour -------------------
   *
   * An ext2/ext3 volume carries no checksum on either block, and one byte
   * changed in a descriptor is data this driver has always read as is. That
   * stays true: the check only fires on a volume that said it had one. */
  fresh_volume(&fs);
  d = desc_of(0u);
  CHECK(d != NULL);
  if (d != NULL) {
    saved = d[0x13];
    d[0x13] = (UINT8)(saved ^ 0x5Au);
  }
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum == 0u);
  ext4_unmount(&fs);

  fprintf(stderr, "[EXT4-CSUM] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
