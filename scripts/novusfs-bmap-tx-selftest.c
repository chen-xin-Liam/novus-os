/* Host-side check: the bitmap cache must not publish a transaction's
 * allocation before the transaction commits.
 *
 * fs/novusfs/balloc.c caches exactly one bitmap block image. Inside a
 * transaction an edited image is deliberately left dirty so that
 * novusfs_bmap_commit() can fold it into the commit - the allocation and the
 * inode that names the block have to become durable together. The eviction
 * path used to ignore that: as soon as a second bitmap block was needed it
 * wrote the dirty image home, so a failed commit left the bitmap claiming a
 * block no inode referenced (a leak at best, and a block handed out twice
 * when the free record was the one staged).
 *
 * The shipped formatter only ever emits a single bitmap block, but
 * super_valid() accepts any count that fits the geometry, so a volume with
 * more than one is mountable today and the eviction path is reachable. This
 * test builds such a superblock by hand (a 40000-block volume whose data
 * suffix needs two bitmap blocks), fills the first bitmap block so the next
 * allocation has to come from the second, and then asks for another block
 * while the first transaction is still open.
 *
 * The device stubs use a heap buffer because the volume is 160 MiB - far past
 * what a static array should do to the test binary.
 */
#include "../kernel/errno.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"

#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define BITMAP_BITS ((UINT64)NOVUSFS_BLOCK_SIZE * 8u)
#define TOTAL_BLOCKS 40000u
#define BMAP_BLOCKS 2u

static UINT8 *medium;
static UINT64 medium_blocks;
static novusfs_fs_t fs;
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
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

static int range_ok(UINT64 sector, UINTN count) {
  UINT64 first = sector / SEC;
  UINT64 span = ((UINT64)count + SEC - 1u) / SEC;

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  return first + span <= medium_blocks;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (!range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium + (sector / SEC) * NOVUSFS_BLOCK_SIZE,
         (size_t)((((UINT64)count + SEC - 1u) / SEC) * NOVUSFS_BLOCK_SIZE));
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (!range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium + (sector / SEC) * NOVUSFS_BLOCK_SIZE, buf,
         (size_t)((((UINT64)count + SEC - 1u) / SEC) * NOVUSFS_BLOCK_SIZE));
  return 0;
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *buf++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;

    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  UINT32 h = 2166136261u;
  UINT64 i;

  for (i = 0; i < len; i++) {
    h = (h ^ data[i]) * 16777619u;
  }
  memset(out, 0, 32);
  memcpy(out, &h, 4);
}

static blkdev_t dev;

/* Write the two superblock copies of a volume that needs BMAP_BLOCKS bitmap
 * blocks. Geometry mirrors novusfs_format(): fixed regions back to back, no
 * reserved Merkle region (valid: only merkle_blocks=0 would be unusual, and
 * mount skips the tree when the flag is clear). */
static int craft_super(void) {
  novusfs_super_t sb;
  UINT64 block;

  memset(&sb, 0, sizeof(sb));
  sb.magic = NOVUSFS_MAGIC;
  sb.version = NOVUSFS_VERSION;
  sb.block_size = NOVUSFS_BLOCK_SIZE;
  sb.total_blocks = TOTAL_BLOCKS;
  sb.inode_count = 64u;
  sb.inode_tbl_blocks = (64u + NOVUSFS_INODES_PER_BLOCK - 1u) /
                        NOVUSFS_INODES_PER_BLOCK;
  sb.wal_start = (UINT64)NOVUSFS_SB_BACKUP + 1u;
  sb.wal_blocks = NOVUSFS_WAL_BLOCKS;
  sb.merkle_start = sb.wal_start + sb.wal_blocks;
  sb.merkle_blocks = 0;
  sb.free_bmap_start = sb.merkle_start + sb.merkle_blocks;
  sb.free_bmap_blocks = BMAP_BLOCKS;
  sb.inode_tbl_start = sb.free_bmap_start + sb.free_bmap_blocks;
  sb.root_inode = 0;
  sb.sb_version = 1;
  sb.checksum = novus_rs_crc32(0, (const UINT8 *)&sb,
                               sizeof(sb) - sizeof(sb.checksum));

  for (block = 0; block < 2u; block++) {
    if (block == 0u) {
      /* primary */
    }
    memcpy(medium + block * NOVUSFS_BLOCK_SIZE, &sb, sizeof(sb));
  }
  return 0;
}

int main(void) {
  UINT64 b1, b2, txid;
  UINT64 bmap0, bmap1;
  UINT8 *snapshot;
  UINT8 *ones;
  UINT64 data_start;

  medium_blocks = TOTAL_BLOCKS;
  medium = (UINT8 *)calloc((size_t)medium_blocks, NOVUSFS_BLOCK_SIZE);
  if (medium == NULL) {
    return 2;
  }
  craft_super();

  memset(&fs, 0, sizeof(fs));
  dev.name = "bmaptx";
  dev.sector_count = TOTAL_BLOCKS * SEC;
  dev.block_size = BLKDEV_SECTOR_SIZE;

  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(fs.sb.free_bmap_blocks == BMAP_BLOCKS);
  CHECK(fs.data_blocks > BITMAP_BITS); /* needs the second bitmap block */
  printf("[BMAP] volume %llu blocks, data %llu blocks, bitmap %llu blocks\n",
         (unsigned long long)fs.sb.total_blocks,
         (unsigned long long)fs.data_blocks,
         (unsigned long long)fs.sb.free_bmap_blocks);
  data_start = fs.data_start;
  bmap0 = fs.sb.free_bmap_start;
  bmap1 = bmap0 + 1u;

  /* First bitmap block full: the next allocation must come from the second,
   * which is what forces the cache to switch images. */
  ones = (UINT8 *)malloc(NOVUSFS_BLOCK_SIZE);
  CHECK(ones != NULL);
  memset(ones, 0xFF, NOVUSFS_BLOCK_SIZE);
  CHECK(novusfs_write_block(&fs, bmap0, ones) == 0);
  free(ones);
  novusfs_bmap_invalidate(&fs);

  /* ---- the transaction ---- */
  txid = novusfs_wal_begin(&fs);
  CHECK(txid != 0u);

  b1 = novusfs_balloc_alloc(&fs);
  CHECK(b1 >= data_start + BITMAP_BITS);
  CHECK(b1 < data_start + fs.data_blocks);
  CHECK(novusfs_balloc_is_used(&fs, b1) == 1);

  snapshot = (UINT8 *)malloc(NOVUSFS_BLOCK_SIZE);
  CHECK(snapshot != NULL);
  memcpy(snapshot, medium + bmap1 * NOVUSFS_BLOCK_SIZE, NOVUSFS_BLOCK_SIZE);

  /* Second allocation: the first bitmap block is full, so the scan needs the
   * second one - the block this transaction is holding dirty. It must not be
   * written home for that. */
  b2 = novusfs_balloc_alloc(&fs);
  CHECK(b2 == 0u);
  CHECK(memcmp(snapshot, medium + bmap1 * NOVUSFS_BLOCK_SIZE,
               NOVUSFS_BLOCK_SIZE) == 0);

  /* Nothing above touched the medium; the commit is what makes it durable. */
  CHECK(novusfs_wal_commit(&fs, txid) == 0);
  CHECK(memcmp(snapshot, medium + bmap1 * NOVUSFS_BLOCK_SIZE,
               NOVUSFS_BLOCK_SIZE) != 0);
  CHECK(novusfs_balloc_is_used(&fs, b1) == 1);

  /* The allocation survives a remount, and the block is not handed out twice. */
  novusfs_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_is_used(&fs, b1) == 1);
  CHECK(novusfs_balloc_alloc(&fs) != b1);

  free(snapshot);
  printf("[BMAP] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
