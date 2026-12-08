#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 256u
static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 reads, writes, allocated, checks, failures, cases;
static UINT32 alloc_limit;
static int bad_read;
static blkdev_t dev = {
  .name = "super-test", .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
  .block_size = BLKDEV_SECTOR_SIZE,
};

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

/* super.c now syncs and invalidates the staged allocation bitmap at unmount
 * and format; this case only looks at superblock parsing and geometry. */
int novusfs_bmap_sync(novusfs_fs_t *fs) { (void)fs; return 0; }
void novusfs_bmap_invalidate(novusfs_fs_t *fs) { (void)fs; }
void *kmalloc(UINT64 size) {
  void *p;
  if (allocated >= alloc_limit) {
    return NULL;
  }
  p = malloc((size_t)size);
  if (p != NULL) {
    allocated++;
  }
  return p;
}
void kfree(void *p) {
  if (p != NULL) {
    CHECK(allocated != 0u);
    allocated--;
    free(p);
  }
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;
  reads++;
  if (d != &dev || count != NOVUSFS_SECTORS_PER_BLOCK ||
      sector % NOVUSFS_SECTORS_PER_BLOCK != 0 || block >= BLOCKS ||
      (bad_read >= 0 && block == (UINT64)bad_read)) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;
  writes++;
  if (d != &dev || count != NOVUSFS_SECTORS_PER_BLOCK ||
      sector % NOVUSFS_SECTORS_PER_BLOCK != 0 || block >= BLOCKS) {
    return -1;
  }
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;
  while (len-- != 0) {
    UINT32 bit;
    crc ^= *buf++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

/* Match the formatter's conservative reservation formula. */
UINT64 novusfs_merkle_reserve(UINT64 blocks) {
  UINT64 fixed = NOVUSFS_SB_BACKUP + 1u + NOVUSFS_WAL_BLOCKS;
  if (blocks <= fixed) {
    return 0;
  }
  return (2u * (blocks - fixed) + 40u + 63u) / 64u;
}

static novusfs_super_t valid(UINT32 version) {
  novusfs_super_t sb;
  memset(&sb, 0, sizeof(sb));
  sb.magic = NOVUSFS_MAGIC;
  sb.version = NOVUSFS_VERSION;
  sb.block_size = NOVUSFS_BLOCK_SIZE;
  sb.total_blocks = BLOCKS;
  sb.wal_start = 2u;
  sb.wal_blocks = NOVUSFS_WAL_BLOCKS;
  sb.merkle_start = sb.wal_start + sb.wal_blocks;
  sb.merkle_blocks = 8u;
  sb.free_bmap_start = sb.merkle_start + sb.merkle_blocks;
  sb.free_bmap_blocks = 1u;
  sb.inode_tbl_start = sb.free_bmap_start + sb.free_bmap_blocks;
  sb.inode_tbl_blocks = NOVUSFS_INODE_TBL_BLOCKS;
  sb.inode_count = NOVUSFS_MAX_INODES;
  sb.root_inode = 1u;
  sb.sb_version = version;
  return sb;
}

static void store(UINT32 block, novusfs_super_t sb) {
  sb.checksum = novus_rs_crc32(0, (const UINT8 *)&sb,
                               sizeof(sb) - sizeof(sb.checksum));
  memcpy(medium[block], &sb, sizeof(sb));
}

static void fixture(void) {
  novusfs_unmount(&fs);
  CHECK(allocated == 0u);
  memset(medium, 0, sizeof(medium));
  dev.sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK;
  alloc_limit = 5u;   /* scratch, blkbuf, walbuf, crcbuf, bmapbuf */
  reads = writes = 0;
  bad_read = -1;
  cases++;
}

static void mount_expect(UINT32 version) {
  CHECK(novusfs_super_read(&fs, &dev) == 0);
  CHECK(fs.mounted && fs.sb.sb_version == version);
  CHECK(fs.wal_bytes == NOVUSFS_WAL_BLOCKS * NOVUSFS_BLOCK_SIZE);
  CHECK(fs.data_start == fs.sb.inode_tbl_start + fs.sb.inode_tbl_blocks);
  CHECK(fs.data_blocks == fs.sb.total_blocks - fs.data_start);
  CHECK(reads == 2u);
}

static void reject(novusfs_super_t bad) {
  fixture();
  store(0u, bad);
  store(1u, bad);
  CHECK(novusfs_super_read(&fs, &dev) != 0);
  CHECK(!fs.mounted && allocated == 0u);
}

int main(void) {
  novusfs_super_t sb, other;
  UINT8 block[NOVUSFS_BLOCK_SIZE];
  UINT32 i;
  fixture(); store(0u, valid(4u)); store(1u, valid(5u)); mount_expect(5u);
  fixture(); store(0u, valid(5u)); store(1u, valid(4u)); mount_expect(5u);
  fixture(); store(0u, valid(0xFFFFFFFFu)); store(1u, valid(0u)); mount_expect(0u);
  fixture(); store(0u, valid(0u)); store(1u, valid(0xFFFFFFFFu)); mount_expect(0u);
  fixture(); store(0u, valid(7u)); store(1u, valid(7u)); mount_expect(7u);
  fixture(); store(0u, valid(0u)); store(1u, valid(0x80000000u)); mount_expect(0u);
  fixture(); store(0u, valid(1u)); store(1u, valid(2u));
  medium[1u][0] ^= 1u; mount_expect(1u);
  fixture(); store(0u, valid(2u)); store(1u, valid(1u));
  medium[0u][0] ^= 1u; mount_expect(1u);
  fixture(); store(0u, valid(2u)); store(1u, valid(1u));
  bad_read = 0; mount_expect(1u);
  fixture(); store(0u, valid(1u)); store(1u, valid(2u));
  bad_read = 1; mount_expect(1u);
  fixture(); sb = valid(9u); sb.wal_blocks = 0; store(0u, sb);
  store(1u, valid(8u)); mount_expect(8u);
  sb = valid(1u); sb.total_blocks = BLOCKS + 1u; reject(sb);
  sb = valid(1u); sb.total_blocks = ~0ull; reject(sb);
  sb = valid(1u); sb.wal_blocks = 0; reject(sb);
  sb = valid(1u); sb.wal_start = 1u; reject(sb);
  sb = valid(1u); sb.merkle_blocks = ~0ull; reject(sb);
  sb = valid(1u); sb.free_bmap_start--; reject(sb);
  sb = valid(1u); sb.free_bmap_blocks = 0; reject(sb);
  sb = valid(1u); sb.inode_tbl_start++; reject(sb);
  sb = valid(1u); sb.inode_tbl_blocks = 1u; reject(sb);
  sb = valid(1u); sb.inode_count = 0; reject(sb);
  sb = valid(1u); sb.root_inode = sb.inode_count; reject(sb);
  sb = valid(1u); sb.inode_tbl_blocks = BLOCKS; reject(sb);
  sb = valid(1u); sb.wal_write_ptr = NOVUSFS_WAL_BLOCKS * NOVUSFS_BLOCK_SIZE; reject(sb);
  sb = valid(1u); sb.wal_tail_ptr = 3u; reject(sb);
  fixture(); store(0u, valid(3u)); store(1u, valid(4u));
  dev.sector_count = 1ull << 55u; mount_expect(4u);
  for (i = 0; i < 4u; i++) {
    fixture(); store(0u, valid(2u)); alloc_limit = i;
    CHECK(novusfs_super_read(&fs, &dev) != 0);
    CHECK(!fs.mounted && allocated == 0u);
  }
  fixture(); fs.dev = &dev;
  CHECK(novusfs_read_block(&fs, 1ull << 61u, block) != 0 && reads == 0u);
  CHECK(novusfs_write_block(&fs, 1ull << 61u, block) != 0 && writes == 0u);
  fixture(); CHECK(novusfs_format_layout(&fs, &dev) == 0);
  other = fs.sb;
  novusfs_unmount(&fs);
  mount_expect(other.sb_version);
  CHECK(memcmp(&fs.sb, &other, sizeof(other)) == 0);
  novusfs_unmount(&fs);
  CHECK(allocated == 0u);
  printf("[SUPER-TEST] %u cases, %u checks, %u failures\n", cases, checks, failures);
  return failures != 0;
}
