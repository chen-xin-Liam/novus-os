/**
 * Novus OS - ext4 metadata writes that fail part way (host).
 *
 * Every other failure test in this tree models a device that either takes a
 * write whole or loses it whole: `ext4-write-fail-selftest` checks that the
 * sector is untouched and `ext4-durable-selftest` checks what a cache flush
 * makes survive a power cut. A real flash device can do a third thing - accept
 * the request, put part of it on the medium and then report the failure - and
 * that shape is the one that leaves metadata nobody can use:
 *
 *   - a bitmap block half rewritten has halves from two versions. Its crc32c
 *     lives in the group descriptor, which the failed edit never updated, so
 *     every later alloc and free in the group answers "bitmap checksum
 *     mismatch" and refuses. Nothing rewrites the block - the next edit reads
 *     it, sees the mismatch and gives up before writing - so the group is lost
 *     for good, remount included. On the 8 MiB system volume there is one
 *     group: the volume would never allocate a block or an inode again.
 *   - an inode table block holds up to 16 inodes (4096 / 256), so a write of
 *     one inode is a read-modify-write of the whole block. An inode record is
 *     256 bytes and divides the 512-byte sector, so on a sector-granular
 *     device the record either lands whole or not at all - and a write that
 *     lands it and then reports failure leaves the volume changed although the
 *     caller was told nothing happened. Every caller reads -1 as "the file is
 *     as it was", so a size or block map that did move shows up as the file
 *     having changed under a failure that said it had not.
 *
 * The fix each case holds the driver to is the same: the pre-edit image is
 * still in memory, so the block is written back whole. That is exact, not a
 * guess - the edit differed in one bit (or one inode), so "the prefix that
 * landed, then the rest of the old image" is the old block byte for byte, and
 * the checksum the descriptor already holds accepts it again.
 *
 * The device below tears a write at a chosen sector boundary: the first
 * `keep` sectors land, the rest of the request is dropped and -1 is returned.
 * The next write of that same block is the repair, and is counted separately
 * so a passing check cannot be an artefact of the tear never happening.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

/* Fault model. g_arm_state: 0 idle, 1 the next write to g_arm_sector tears,
 * 2 the next write to it is the repair (counted, then allowed through). */
static UINT64 g_arm_sector;
static UINTN  g_arm_keep;
static UINT32 g_arm_state;
static UINT32 g_torn;
static UINT32 g_repaired;
static UINT32 g_repair_extra; /* more than one write after the tear */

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
  if (g_arm_state != 0u && sector == g_arm_sector) {
    if (g_arm_state == 1u) {
      UINTN keep = g_arm_keep;

      if (keep > count) {
        keep = count;
      }
      if (keep != 0u) {
        memcpy(g_medium + sector * 512u, buf, (size_t)keep * 512u);
      }
      g_arm_state = 2u;
      g_torn++;
      return -1;
    }
    /* The repair: full write, and it has to be there for the test to pass. */
    memcpy(g_medium + sector * 512u, buf, (size_t)count * 512u);
    g_arm_state = 0u;
    g_repaired++;
    return 0;
  }
  if (g_arm_state == 2u && sector == g_arm_sector) {
    g_repair_extra++;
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

/* ------------------------------------------------------------------ */

static UINTN block_sectors(const ext4_fs_t *fs) {
  return (UINTN)(fs->block_size / BLKDEV_SECTOR_SIZE);
}

/* Tear the next write of `blk` after its first `keep` sectors. */
static void arm(ext4_fs_t *fs, UINT64 blk, UINTN keep) {
  UINTN spb = block_sectors(fs);

  g_arm_sector = blk * (UINT64)spb;
  g_arm_keep = (keep > spb) ? spb : keep;
  g_arm_state = 1u;
  g_torn = 0u;
  g_repaired = 0u;
  g_repair_extra = 0u;
}

static int block_equals(ext4_fs_t *fs, UINT64 blk, const UINT8 *want) {
  static UINT8 now[EXT4_BLOCK_MAX];

  if (ext4_blk_read(fs, blk, now) != 0) {
    return 0;
  }
  return memcmp(now, want, fs->block_size) == 0;
}

static void fill(UINT8 *p, UINT32 len, UINT8 seed) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    p[i] = (UINT8)(((i * 37u) ^ ((i >> 8) * 11u) ^ seed) & 0xFFu);
  }
}

/* One torn metadata write, then the group has to be usable again. */
static void case_block_bitmap(void) {
  static UINT8 pre[EXT4_BLOCK_MAX];
  ext4_fs_t fs;
  UINT64 bmp, blk = 0u;
  UINT32 free0;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  bmp = fs.groups[0].block_bitmap;
  CHECK(ext4_blk_read(&fs, bmp, pre) == 0);
  free0 = fs.free_blocks;

  /* The allocation that hits the torn write fails, and says so. */
  arm(&fs, bmp, block_sectors(&fs) / 2u);
  CHECK(ext4_alloc_block(&fs, &blk) == -1);
  CHECK(g_torn == 1u);
  /* The block on the medium is byte for byte the one the checksum covers. */
  CHECK(g_repaired == 1u);
  CHECK(block_equals(&fs, bmp, pre));
  CHECK(fs.free_blocks == free0);

  /* Same mount, same group: the next allocation works. */
  CHECK(ext4_alloc_block(&fs, &blk) == 0);
  CHECK(blk != 0u);
  CHECK(fs.free_blocks == free0 - 1u);
  CHECK(ext4_free_block(&fs, blk) == 0);
  CHECK(fs.free_blocks == free0);

  /* One sector is enough to tear a block. */
  arm(&fs, bmp, 1u);
  CHECK(ext4_alloc_block(&fs, &blk) == -1);
  CHECK(g_torn == 1u && g_repaired == 1u);
  CHECK(block_equals(&fs, bmp, pre));
  CHECK(ext4_alloc_block(&fs, &blk) == 0);
  CHECK(ext4_free_block(&fs, blk) == 0);
  CHECK(fs.free_blocks == free0);
  printf("block bitmap: torn, repaired, group still usable\n");

  /* The free path has the same hole. */
  CHECK(ext4_alloc_block(&fs, &blk) == 0);
  CHECK(ext4_blk_read(&fs, bmp, pre) == 0);
  arm(&fs, bmp, (block_sectors(&fs) > 2u) ? 2u : 1u);
  CHECK(ext4_free_block(&fs, blk) == -1);
  CHECK(g_torn == 1u && g_repaired == 1u);
  CHECK(block_equals(&fs, bmp, pre));
  CHECK(fs.free_blocks == free0 - 1u);
  CHECK(ext4_free_block(&fs, blk) == 0);
  CHECK(fs.free_blocks == free0);
  printf("block bitmap: torn free, repaired, block still accounted\n");
  ext4_unmount(&fs);
}

static void case_inode_bitmap(void) {
  static UINT8 pre[EXT4_BLOCK_MAX];
  ext4_fs_t fs;
  UINT64 bmp;
  UINT32 ino = 0u;
  UINT32 free0;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  bmp = fs.groups[0].inode_bitmap;
  CHECK(ext4_blk_read(&fs, bmp, pre) == 0);
  free0 = fs.free_inodes;

  arm(&fs, bmp, 1u);
  CHECK(ext4_alloc_inode(&fs, &ino) == -1);
  CHECK(g_torn == 1u && g_repaired == 1u);
  CHECK(block_equals(&fs, bmp, pre));
  CHECK(fs.free_inodes == free0);

  CHECK(ext4_alloc_inode(&fs, &ino) == 0);
  CHECK(ino != 0u);
  CHECK(fs.free_inodes == free0 - 1u);

  CHECK(ext4_blk_read(&fs, bmp, pre) == 0);
  arm(&fs, bmp, 1u);
  CHECK(ext4_free_inode(&fs, ino) == -1);
  CHECK(g_torn == 1u && g_repaired == 1u);
  CHECK(block_equals(&fs, bmp, pre));
  CHECK(fs.free_inodes == free0 - 1u);
  CHECK(ext4_free_inode(&fs, ino) == 0);
  CHECK(fs.free_inodes == free0);
  printf("inode bitmap: torn, repaired, group still usable\n");
  ext4_unmount(&fs);
}

/* Three files whose inodes share one table block; a torn write while updating
 * the middle one must leave the volume as the failure claimed it was - the
 * record readable with its old contents, and the two neighbours untouched. */
static void case_inode_table(void) {
  static UINT8 buf[4096];
  static UINT8 back[4096];
  ext4_fs_t fs;
  UINT32 bs, a, b, c;
  UINT64 tbl;
  UINT32 within, keep;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  bs = (UINT32)fs.block_size;

  a = ext4_creat(&fs, ROOT_INO, "pa");
  b = ext4_creat(&fs, ROOT_INO, "pb");
  c = ext4_creat(&fs, ROOT_INO, "pc");
  CHECK(a != 0u && b != 0u && c != 0u);
  tbl = ext4_inode_block(&fs, b);
  CHECK(ext4_inode_block(&fs, a) == tbl);
  CHECK(ext4_inode_block(&fs, c) == tbl);

  fill(buf, bs, 0x11u);
  CHECK(ext4_write(&fs, a, 0u, buf, bs) == (INT64)bs);
  fill(buf, bs, 0x22u);
  CHECK(ext4_write(&fs, b, 0u, buf, bs) == (INT64)bs);
  fill(buf, bs, 0x33u);
  CHECK(ext4_write(&fs, c, 0u, buf, bs) == (INT64)bs);

  /* Appending a block to `b` has to rewrite its inode. Tear that write inside
   * b's own record: the landed prefix carries the whole record (a 256-byte
   * record is sector aligned) and drops the rest of the block, so the medium
   * ends up with b's new size and block map while the caller is told the write
   * failed. */
  within = ((b - 1u) % fs.inodes_per_group) * fs.inode_size;
  within %= bs;
  keep = within / 512u + 1u;
  fill(buf, bs, 0x44u);
  arm(&fs, tbl, keep);
  CHECK(ext4_write(&fs, b, bs, buf, bs) == -1);
  CHECK(g_torn == 1u && g_repaired == 1u);

  /* "The write failed" has to mean "b did not change": same size, same data. */
  {
    UINT64 size = 0u;

    CHECK(ext4_stat(&fs, b, &size, NULL) == 0);
    CHECK(size == (UINT64)bs);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, b, 0u, back, bs) == (INT64)bs);
    fill(buf, bs, 0x22u);
    CHECK(memcmp(back, buf, bs) == 0);
  }
  /* The neighbours were never touched, and still read as written. */
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, a, 0u, back, bs) == (INT64)bs);
  fill(buf, bs, 0x11u);
  CHECK(memcmp(back, buf, bs) == 0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, c, 0u, back, bs) == (INT64)bs);
  fill(buf, bs, 0x33u);
  CHECK(memcmp(back, buf, bs) == 0);

  /* A later write to `b` goes through normally. */
  fill(buf, bs, 0x55u);
  CHECK(ext4_write(&fs, b, bs, buf, bs) == (INT64)bs);
  CHECK(ext4_sync(&fs) == 0);
  printf("inode table: torn record repaired (keep=%u of %u sectors)\n",
         (unsigned)keep, (unsigned)block_sectors(&fs));
  ext4_unmount(&fs);
}

/* Everything above has to survive a remount: the volume the driver leaves
 * behind is one its own mount and allocator accept. */
static void case_remount(void) {
  static UINT8 buf[4096];
  static UINT8 back[4096];
  ext4_fs_t fs;
  UINT32 bs, a, c;
  UINT32 free0;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  bs = (UINT32)fs.block_size;
  CHECK(ext4_lookup(&fs, ROOT_INO, "pa") != 0u);
  a = ext4_lookup(&fs, ROOT_INO, "pa");
  c = ext4_lookup(&fs, ROOT_INO, "pc");
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, a, 0u, back, bs) == (INT64)bs);
  fill(buf, bs, 0x11u);
  CHECK(memcmp(back, buf, bs) == 0);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, c, 0u, back, bs) == (INT64)bs);
  fill(buf, bs, 0x33u);
  CHECK(memcmp(back, buf, bs) == 0);

  CHECK(ext4_creat(&fs, ROOT_INO, "after.txt") != 0u);
  free0 = fs.free_blocks;
  fill(buf, bs, 0x77u);
  CHECK(ext4_write(&fs, ext4_lookup(&fs, ROOT_INO, "after.txt"), 0u, buf, bs) ==
        (INT64)bs);
  CHECK(fs.free_blocks == free0 - 1u);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ext4_lookup(&fs, ROOT_INO, "after.txt"), 0u, back, bs) ==
        (INT64)bs);
  CHECK(memcmp(back, buf, bs) == 0);
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "after.txt") != 0u);
  printf("remount: volume consistent, new file landed\n");
  ext4_unmount(&fs);
}

/* Harness self-check: the tear really leaves a prefix and drops the rest. */
static UINT8 g_scratch[512];

static void case_tear_model(void) {
  UINT8 now[512];

  memset(g_scratch, 0x5A, sizeof(g_scratch));
  g_arm_sector = (g_sectors / 512u) * 8u; /* inside the volume, far away */
  g_arm_keep = 0u;
  g_arm_state = 1u;
  g_torn = 0u;
  g_repaired = 0u;
  CHECK(blkdev_write(&g_dev, g_arm_sector, 8u, g_scratch) == -1);
  CHECK(g_torn == 1u);
  CHECK(blkdev_read(&g_dev, g_arm_sector, 8u, now) == 0);
  /* keep == 0: nothing of the request landed. */
  CHECK(now[0] != 0x5Au);

  g_arm_keep = 3u;
  g_arm_state = 1u;
  CHECK(blkdev_write(&g_dev, g_arm_sector, 8u, g_scratch) == -1);
  CHECK(blkdev_read(&g_dev, g_arm_sector, 8u, now) == 0);
  CHECK(now[0] == 0x5Au && now[3 * 512] != 0x5Au);
  printf("harness: tear keeps %u of 8 sectors\n", (unsigned)g_arm_keep);
}

int main(void) {
  ext4_fs_t fs;

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  if (g_medium == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "partial";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = med_read;
  g_dev.write = med_write;

  case_tear_model();

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &g_dev, VOL_BYTES) == 0);
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  /* metadata_csum is what makes a torn bitmap detectable at all, and a real
     mkfs.ext4 volume has it on: flip it and stamp it the way mkfs would. */
  ext4_unmount(&fs);
  CHECK(fixture_stamp_volume(g_medium) == 0);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum != 0u);

  /* A baseline file makes the driver store both bitmap checksums into the
   * group descriptor; before that a zero csum means "never stamped". */
  {
    static UINT8 one[4096];
    UINT32 ino = ext4_creat(&fs, ROOT_INO, "base");

    CHECK(ino != 0u);
    fill(one, (UINT32)fs.block_size, 0x99u);
    CHECK(ext4_write(&fs, ino, 0u, one, (UINT32)fs.block_size) ==
          (INT64)fs.block_size);
    CHECK(ext4_sync(&fs) == 0);
  }
  ext4_unmount(&fs);

  case_block_bitmap();
  case_inode_bitmap();
  case_inode_table();
  case_remount();

  /* No block was ever written twice by accident after a repair. */
  CHECK(g_repair_extra == 0u);

  fprintf(stderr, "[EXT4-PARTIAL-META] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}
