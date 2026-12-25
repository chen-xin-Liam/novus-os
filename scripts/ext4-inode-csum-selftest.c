/**
 * Novus OS - ext4 inode and extent block checksum test (host).
 *
 * The driver has stamped two more crc32c values for a while and never read
 * either back:
 *
 *   - the inode checksum at 0x7C (low half) and 0x82 (high half, when
 *     i_extra_isize reaches it), covering i_generation and the whole record;
 *   - the extent tree node checksum four bytes past the node's declared
 *     capacity (12 + eh_max * 12).
 *
 * Both records are written whole and both are what the block map runs on. A
 * write cut in half leaves i_size from before and i_block from after (or some
 * runs of an old leaf beside runs of a new one), and the mixture parses: every
 * number is plausible, so the reader maps blocks the file never owned and
 * reports a size the blocks do not cover. The volume wrote the checksums
 * exactly so this state could be recognised.
 *
 * What the test drives, on a volume the driver formatted and the fixture
 * stamped the way mkfs.ext4 would (see scripts/ext4-csum-fixture.h):
 *
 *   1. a file fragmented into five runs promotes its tree to depth 1 and
 *      reads back, mapping and data both
 *   2. one byte changed inside the inode is refused
 *   3. the inode's own checksum field changed is refused
 *   4. one byte changed inside the leaf block is refused by the mapper
 *   5. the leaf's checksum tail changed is refused
 *   6. a leaf whose tail is zero (never stamped) is accepted - the writer's
 *      no-op has to stay a no-op on the read side too
 *   7. a volume without the feature reads a mangled inode as it always did
 *      (the old behaviour pinned down rather than changed)
 *
 * Usage: ext4-inode-csum-selftest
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
#define NAME      "frag.bin"
#define RUNS      5u /* one more than fits the inode's own node */
#define GAP       100u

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

/* Byte address of an inode's raw record on the medium, NULL when the inode
 * number has no inode table block. */
static UINT8 *inode_of(const ext4_fs_t *fs, UINT32 ino) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT32 index = (ino - 1u) % fs->inodes_per_group;
  UINT64 off = (UINT64)index * fs->inode_size;
  UINT32 within = (UINT32)(off % fs->block_size);

  if (blk == 0u) {
    return NULL;
  }
  return g_medium + blk * fs->block_size + within;
}

static void fresh_volume(ext4_fs_t *fs) {
  memset(g_medium, 0, (size_t)VOL_BYTES);
  memset(fs, 0, sizeof(*fs));
  if (ext4_format(fs, &g_dev, VOL_BYTES) != 0) {
    fprintf(stderr, "format failed\n");
    exit(2);
  }
}

int main(void) {
  ext4_fs_t    fs;
  ext4_inode_t in;
  ext4_inode_t tmp;
  UINT8        blob[512];
  UINT8        rd[512];
  UINT8       *ip;
  UINT8       *lp;
  UINT8        saved;
  UINT32       ino;
  UINT32       bs;
  UINT32       i;
  UINT64       phys = 0;
  UINT64       leaf;
  UINT32       max;
  UINT32       tail;
  UINT32       saved_t;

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
  for (i = 0u; i < sizeof(blob); i++) {
    blob[i] = (UINT8)('a' + (i % 26u));
  }

  /* ---- 1. a checked volume, a fragmented file -----------------------
   *
   * Five single-block writes at 100-block spacing cannot merge into one run,
   * so the fifth extent no longer fits the inode's own node and the tree is
   * promoted to depth 1 - the only shape that has a separate leaf block to
   * checksum. */
  fresh_volume(&fs);
  CHECK(fixture_stamp_volume(g_medium) == 0);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum != 0u);
  CHECK(fs.read_only == 0u);
  bs = fs.block_size;
  CHECK(fs.inode_size >= 0x80u);

  ino = ext4_creat(&fs, ROOT_INO, NAME);
  CHECK(ino != 0u);
  for (i = 0u; i < RUNS; i++) {
    UINT64 off = (UINT64)i * GAP * bs;

    CHECK(ext4_write(&fs, ino, off, blob, sizeof(blob)) ==
          (INT64)sizeof(blob));
  }
  CHECK(ext4_sync(&fs) == 0);

  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  CHECK(ext4_rd16(in.i_block) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(in.i_block + 6u) == 1u); /* depth 1: the leaf is a block */
  leaf = ((UINT64)ext4_rd16(in.i_block + 20u) << 32) |
         ext4_rd32(in.i_block + 16u);
  CHECK(leaf != 0u);
  CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);
  CHECK(phys != 0u);
  CHECK(ext4_map_block(&fs, ino, &in, (RUNS - 1u) * GAP, &phys) == 1);
  CHECK(ext4_read(&fs, ino, (UINT64)(RUNS - 1u) * GAP * bs, rd,
                  (UINT32)sizeof(rd)) == (INT64)sizeof(rd));
  CHECK(memcmp(rd, blob, sizeof(blob)) == 0);

  /* A normal inode write must not reset existing owner IDs. */
  ip = inode_of(&fs, ino);
  CHECK(ip != NULL);
  if (ip != NULL) {
    ext4_wr16(ip + 0x02, 1001);
    ext4_wr16(ip + 0x18, 1002);
    ext4_csum_inode(&fs, ino, ip);
    CHECK(ext4_inode_write(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(ip + 0x02) == 1001 && ext4_rd16(ip + 0x18) == 1002);
  }

  /* ---- 2. a byte changed inside the inode is refused ----------------
   *
   * i_ctime (0x0C) is covered by the checksum and never read by the driver,
   * so the only thing that can object is the checksum itself. */
  ip = inode_of(&fs, ino);
  CHECK(ip != NULL);
  if (ip == NULL) {
    fprintf(stderr, "[EXT4-ICSUM] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  saved = ip[0x0C];
  ip[0x0C] = (UINT8)(saved ^ 0x5Au);
  CHECK(ext4_inode_read(&fs, ino, &tmp) != 0);
  ip[0x0C] = saved;
  CHECK(ext4_inode_read(&fs, ino, &tmp) == 0);

  /* ---- 3. the checksum field itself changed is refused -------------- */
  saved = ip[0x7C];
  ip[0x7C] = (UINT8)(saved ^ 0x01u);
  CHECK(ext4_inode_read(&fs, ino, &tmp) != 0);
  ip[0x7C] = saved;
  CHECK(ext4_inode_read(&fs, ino, &tmp) == 0);

  /* ---- 4. a byte changed inside the leaf is refused -----------------
   *
   * The flipped byte belongs to the last run's start block, so a reader
   * without the check would still answer the first run - which is exactly the
   * problem: the mixture looks usable. */
  lp = g_medium + leaf * bs;
  CHECK(ext4_rd16(lp) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(lp + 2u) == RUNS); /* five runs in the leaf */
  saved = lp[12u + 4u * 12u + 9u];
  lp[12u + 4u * 12u + 9u] = (UINT8)(saved ^ 0x5Au);
  CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) < 0);
  lp[12u + 4u * 12u + 9u] = saved;
  CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);

  /* ---- 5. the tail changed is refused, a zero tail is not ----------- */
  max = ext4_rd16(lp + 4u);
  tail = 12u + max * 12u;
  CHECK(tail + 4u <= bs);
  if (tail + 4u <= bs) {
    saved_t = ext4_rd32(lp + tail);
    ext4_wr32(lp + tail, (UINT32)(saved_t ^ 0xA5A5A5A5u));
    if ((saved_t ^ 0xA5A5A5A5u) != 0u) {
      CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) < 0);
    }
    ext4_wr32(lp + tail, saved_t);
    CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);
    /* Never stamped: the writer would not have written anything here. */
    ext4_wr32(lp + tail, 0u);
    CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);
    ext4_wr32(lp + tail, saved_t);
    CHECK(ext4_map_block(&fs, ino, &in, 0u, &phys) == 1);
  }

  /* ---- 6. the volume still reads back after every flip was undone --- */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  CHECK(ext4_read(&fs, ino, 0u, rd, (UINT32)sizeof(rd)) == (INT64)sizeof(rd));
  CHECK(memcmp(rd, blob, sizeof(blob)) == 0);
  ext4_unmount(&fs);

  /* ---- 7. no feature, no claim: the old behaviour -------------------
   *
   * An ext2/ext3 volume carries no inode checksum, and one byte changed in a
   * record is data this driver has always read as is. */
  fresh_volume(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum == 0u);
  ino = ext4_creat(&fs, ROOT_INO, NAME);
  CHECK(ino != 0u);
  CHECK(ext4_write(&fs, ino, 0u, blob, sizeof(blob)) == (INT64)sizeof(blob));
  CHECK(ext4_sync(&fs) == 0);
  ip = inode_of(&fs, ino);
  CHECK(ip != NULL);
  if (ip != NULL) {
    saved = ip[0x0C];
    ip[0x0C] = (UINT8)(saved ^ 0x5Au);
    CHECK(ext4_inode_read(&fs, ino, &tmp) == 0);
    ip[0x0C] = saved;
  }
  ext4_unmount(&fs);

  fprintf(stderr, "[EXT4-ICSUM] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
