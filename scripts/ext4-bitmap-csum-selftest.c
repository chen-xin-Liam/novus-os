/**
 * Novus OS - ext4 bitmap checksum test (host).
 *
 * The last of the four metadata checksums the driver stamped and never read
 * back: the block and inode bitmaps. The value lives in the group descriptor
 * (bg_block_bitmap_csum_lo/hi at 0x18/0x38, bg_inode_bitmap_csum_lo/hi at
 * 0x1A/0x3A) and covers blocks_per_group / 8 bytes of the bitmap block.
 *
 * The bitmaps are the authority for what is free - the free counters are only
 * a cache of what the bits say - so a bitmap block that is half one version and
 * half another is not "a bitmap with a few wrong bits": the allocator hands out
 * a block that the real version had already given to a file, and two files then
 * write to one block. The mixture is invisible by inspection (every bit is 0 or
 * 1); only the checksum the volume wrote over it can tell.
 *
 * What the test drives, on a volume the driver formatted and the fixture
 * stamped the way mkfs.ext4 would (scripts/ext4-csum-fixture.h):
 *
 *   1. a fresh checked volume starts with the bitmap checksum fields at zero
 *      and the first allocation stamps them - the reader accepts the stamp,
 *      and the value in the medium's descriptor is the crc32c of the medium's
 *      bitmap (writer and reader agree byte for byte)
 *   2. after a remount the stamped volume still allocates, frees and reads
 *   3. one byte changed in the block bitmap makes allocation, freeing and the
 *      free-space recount refuse, and leaves the bit it was asked to clear
 *      exactly as it was
 *   4. one byte changed in the inode bitmap does the same for inodes
 *   5. a mounted volume whose bitmap is damaged still mounts (the mount path
 *      does not read bitmaps) but a write that needs a new block fails
 *   6. undoing the damage restores all four operations, and the volume still
 *      reads its files back after a remount
 *   7. the descriptor-width rules: a 64-byte descriptor compares all 32 bits, a
 *      32-byte one only the low half (which is all the writer stored); a field
 *      of zero means never stamped, and a volume without the feature has
 *      nothing to check
 *
 * Usage: ext4-bitmap-csum-selftest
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
#define NAME_A    "bitmap.bin"
#define NAME_B    "two.bin"
#define NAME_C    "grow.bin"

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

/* The bitmap block a flex leader's descriptor points at, as it sits on the
 * medium right now. */
static UINT8 *bitmap_of(const ext4_fs_t *fs, UINT32 leader, int inode_bitmap) {
  UINT64 blk = (inode_bitmap != 0) ? fs->groups[leader].inode_bitmap
                                   : fs->groups[leader].block_bitmap;

  if (blk == 0u) {
    return NULL;
  }
  return g_medium + blk * fs->block_size;
}

static UINT32 bitmap_len(const ext4_fs_t *fs, int inode_bitmap) {
  UINT32 len = (inode_bitmap != 0) ? (fs->inodes_per_group / 8u)
                                   : (fs->blocks_per_group / 8u);

  if (len > fs->block_size) {
    len = fs->block_size;
  }
  return len;
}

/* The crc32c the descriptor field is supposed to hold, computed from the
 * medium rather than from anything the driver cached. */
static UINT32 bitmap_crc(const ext4_fs_t *fs, UINT32 leader, int inode_bitmap) {
  UINT8 *p = bitmap_of(fs, leader, inode_bitmap);

  if (p == NULL) {
    return 0u;
  }
  return ext4_crc32c(fs->csum_seed, p, bitmap_len(fs, inode_bitmap));
}

/* The raw 64-byte group descriptor of group 0 inside the volume. */
static UINT8 *desc0(const ext4_fs_t *fs) {
  UINT64 blk = (UINT64)fs->first_data_block + 1u;

  return g_medium + blk * fs->block_size;
}

/* Is the bit for physical block `blk` set in the on-medium bitmap? */
static int block_bit_set(const ext4_fs_t *fs, UINT64 blk) {
  UINT64 base = (UINT64)fs->first_data_block;
  UINT64 i = blk - base;
  UINT8 *p = bitmap_of(fs, 0u, 0);

  if (p == NULL || i >= (UINT64)bitmap_len(fs, 0) * 8u) {
    return -1;
  }
  return ((p[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) ? 1 : 0;
}

static int inode_bit_set(const ext4_fs_t *fs, UINT32 ino) {
  UINT64 first = (UINT64)0 * fs->inodes_per_group + 1u;
  UINT64 i = (UINT64)ino - first;
  UINT8 *p = bitmap_of(fs, 0u, 1);

  if (p == NULL || i >= (UINT64)bitmap_len(fs, 1) * 8u) {
    return -1;
  }
  return ((p[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) ? 1 : 0;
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
  ext4_fs_t    fs2;
  ext4_inode_t in;
  UINT8        blob[512];
  UINT8        rd[512];
  UINT8       *bp;
  UINT8        saved;
  UINT32       ino_a;
  UINT32       ino_b;
  UINT32       ino_c;
  UINT32       tmp_ino = 0u;
  UINT64       phys = 0u;
  UINT64       data_blk = 0u;
  UINT64       tmp_blk = 0u;
  UINT32       free_before;
  UINT32       c;
  UINT32       i;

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
    blob[i] = (UINT8)('A' + (i % 26u));
  }

  /* ---- 1. a fresh checked volume: zero fields, first allocation stamps --
   *
   * ext4_format() writes an unchecksummed volume; the fixture flips the
   * feature bit and stamps the superblock and descriptors, exactly what
   * mkfs.ext4 does at the end of a format. The bitmap fields have never been
   * written, so they read as zero - and a zero field must not be treated as
   * "the bitmap is corrupt". */
  fresh_volume(&fs);
  CHECK(fixture_stamp_volume(g_medium) == 0);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.metadata_csum != 0u);
  CHECK(fs.read_only == 0u);
  CHECK(fs.group_count == 1u);
  CHECK(fs.desc_size == 64u);
  CHECK(fs.groups[0].block_bitmap_csum == 0u);
  CHECK(fs.groups[0].inode_bitmap_csum == 0u);

  ino_a = ext4_creat(&fs, ROOT_INO, NAME_A);
  CHECK(ino_a != 0u);
  CHECK(ext4_write(&fs, ino_a, 0u, blob, sizeof(blob)) == (INT64)sizeof(blob));
  CHECK(ext4_sync(&fs) == 0);
  /* Both bitmaps changed, so both checksums have been stamped. */
  CHECK(fs.groups[0].block_bitmap_csum != 0u);
  CHECK(fs.groups[0].inode_bitmap_csum != 0u);
  /* Writer and reader agree on the covered range: the value the driver holds
   * is the crc32c of the bitmap as it now sits on the medium. */
  CHECK(fs.groups[0].block_bitmap_csum == bitmap_crc(&fs, 0u, 0));
  CHECK(fs.groups[0].inode_bitmap_csum == bitmap_crc(&fs, 0u, 1));
  /* And it landed in the descriptor where mkfs.ext4 puts it. */
  bp = desc0(&fs);
  CHECK(bp != NULL);
  if (bp != NULL) {
    c = fs.groups[0].block_bitmap_csum;
    CHECK(ext4_rd16(bp + 0x18) == (UINT16)(c & 0xFFFFu));
    CHECK(ext4_rd16(bp + 0x38) == (UINT16)(c >> 16));
    c = fs.groups[0].inode_bitmap_csum;
    CHECK(ext4_rd16(bp + 0x1A) == (UINT16)(c & 0xFFFFu));
    CHECK(ext4_rd16(bp + 0x3A) == (UINT16)(c >> 16));
  }
  CHECK(ext4_inode_read(&fs, ino_a, &in) == 0);
  CHECK(ext4_map_block(&fs, ino_a, &in, 0u, &phys) == 1);
  CHECK(phys != 0u);
  data_blk = phys;
  CHECK(block_bit_set(&fs, data_blk) == 1);

  /* ---- 2. the stamped volume survives a remount ----------------------- */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  ino_b = ext4_creat(&fs, ROOT_INO, NAME_B);
  CHECK(ino_b != 0u);
  CHECK(ino_b != ino_a);
  CHECK(ext4_write(&fs, ino_b, 0u, blob, sizeof(blob)) == (INT64)sizeof(blob));
  CHECK(ext4_sync(&fs) == 0);
  /* The reader accepted the stamped values: allocation after a remount went
   * through, and the checksum followed the bitmap it just changed. */
  CHECK(fs.groups[0].block_bitmap_csum == bitmap_crc(&fs, 0u, 0));
  CHECK(fs.groups[0].inode_bitmap_csum == bitmap_crc(&fs, 0u, 1));

  /* ---- 3. a damaged block bitmap is refused --------------------------
   *
   * One byte flipped deep inside the bitmap's free area: the bits still read
   * as an ordinary bitmap, and without the check the allocator would take the
   * first clear one. */
  bp = bitmap_of(&fs, 0u, 0);
  CHECK(bp != NULL);
  if (bp == NULL) {
    fprintf(stderr, "[EXT4-BCSUM] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  saved = bp[300];
  bp[300] = (UINT8)(saved ^ 0xFFu);
  CHECK(ext4_csum_bitmap_ok(&fs, 0u, 0, bp) == 0);
  CHECK(ext4_alloc_block(&fs, &tmp_blk) == -1);
  CHECK(ext4_free_block(&fs, data_blk) == -1);
  /* The refused free did not touch the bit: a checksum stamped over a
   * half-cleared bitmap would make the mixture permanent. */
  CHECK(block_bit_set(&fs, data_blk) == 1);
  free_before = fs.free_blocks;
  CHECK(ext4_recount_free(&fs) == -1);
  CHECK(fs.free_blocks == free_before);
  bp[300] = saved;
  CHECK(ext4_csum_bitmap_ok(&fs, 0u, 0, bp) == 1);
  CHECK(ext4_alloc_block(&fs, &tmp_blk) == 0);
  CHECK(tmp_blk != 0u);
  CHECK(ext4_free_block(&fs, tmp_blk) == 0);

  /* ---- 4. a damaged inode bitmap is refused -------------------------- */
  bp = bitmap_of(&fs, 0u, 1);
  CHECK(bp != NULL);
  if (bp == NULL) {
    fprintf(stderr, "[EXT4-BCSUM] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  saved = bp[100];
  bp[100] = (UINT8)(saved ^ 0xFFu);
  CHECK(ext4_csum_bitmap_ok(&fs, 0u, 1, bp) == 0);
  CHECK(ext4_alloc_inode(&fs, &tmp_ino) == -1);
  CHECK(ext4_free_inode(&fs, ino_b) == -1);
  CHECK(inode_bit_set(&fs, ino_b) == 1);
  bp[100] = saved;
  CHECK(ext4_csum_bitmap_ok(&fs, 0u, 1, bp) == 1);
  CHECK(ext4_alloc_inode(&fs, &tmp_ino) == 0);
  CHECK(ext4_free_inode(&fs, tmp_ino) == 0);

  /* ---- 5. mount does not read bitmaps; the write path does -----------
   *
   * Mounting a volume with a damaged bitmap succeeds (the descriptors are
   * intact), which is the right shape: the damage is reported where it can
   * cause a write, not as "the volume will not open". */
  bp = bitmap_of(&fs, 0u, 0);
  if (bp != NULL) {
    saved = bp[301];
    bp[301] = (UINT8)(saved ^ 0xFFu);
    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    ino_c = ext4_creat(&fs, ROOT_INO, NAME_C);
    CHECK(ino_c != 0u);
    /* The first block of a new file has to be allocated, so the write that
     * needs it is the one that fails. */
    CHECK(ext4_write(&fs, ino_c, 0u, blob, sizeof(blob)) !=
          (INT64)sizeof(blob));
    bp = bitmap_of(&fs, 0u, 0);
    if (bp != NULL) {
      bp[301] = saved;
      CHECK(ext4_write(&fs, ino_c, 0u, blob, sizeof(blob)) ==
            (INT64)sizeof(blob));
    }
  }

  /* ---- 6. damage undone: the volume reads back after a remount ------- */
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, NAME_A) == ino_a);
  CHECK(ext4_lookup(&fs, ROOT_INO, NAME_B) == ino_b);
  CHECK(ext4_read(&fs, ino_a, 0u, rd, (UINT32)sizeof(rd)) ==
        (INT64)sizeof(rd));
  CHECK(memcmp(rd, blob, sizeof(blob)) == 0);

  /* ---- 7. descriptor width, zero stamps, no feature ------------------
   *
   * The rules that decide what a stored value means, checked directly so the
   * 32-byte path (which this formatter never makes) is covered too. */
  fs2 = fs;
  c = bitmap_crc(&fs2, 0u, 0);
  bp = bitmap_of(&fs2, 0u, 0);
  CHECK(bp != NULL);
  if (bp != NULL) {
    /* A volume without the feature: nothing to check. */
    fs2.metadata_csum = 0u;
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 1);
    fs2.metadata_csum = 1u;
    /* Never stamped: no claim, the bitmap is accepted as it stands. */
    fs2.groups[0].block_bitmap_csum = 0u;
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 1);
    /* 64-byte descriptor: all 32 bits are compared. */
    fs2.groups[0].block_bitmap_csum = c;
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 1);
    fs2.groups[0].block_bitmap_csum = c ^ 0xFFFF0000u;
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 0);
    /* 32-byte descriptor: only the low half was ever written, so only the low
     * half can be compared - the high half must not be invented into a
     * mismatch. */
    fs2.desc_size = 32u;
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 1);
    fs2.groups[0].block_bitmap_csum = (UINT32)(c & 0xFFFFu);
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 1);
    fs2.groups[0].block_bitmap_csum = (UINT32)((c + 1u) & 0xFFFFu);
    CHECK(ext4_csum_bitmap_ok(&fs2, 0u, 0, bp) == 0);
    /* A group index outside the volume has no descriptor to compare with. */
    fs2.desc_size = 64u;
    CHECK(ext4_csum_bitmap_ok(&fs2, fs2.group_count, 0, bp) == 0);
  }

  ext4_unmount(&fs);

  fprintf(stderr, "[EXT4-BCSUM] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
