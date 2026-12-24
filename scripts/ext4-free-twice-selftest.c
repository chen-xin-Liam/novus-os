/**
 * Novus OS - ext4 double release self test (host).
 *
 * Formats a volume with our own formatter, mounts it and releases the same
 * block and the same inode twice. The bitmap bit is the authority: the second
 * release has to be refused and the free counters must not move, because paying
 * them twice lets the allocator hand one block to two owners - the shape
 * e2fsck reports as multiply-claimed blocks. The unlink path is then walked on
 * a real file to show that a normal delete still returns every block it took.
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8   *g_img;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { fputs(s, stderr); }
void kputs_hex(UINT64 v) { fprintf(stderr, "%llx", (unsigned long long)v); }
void kputs_dec(UINT64 v) { fprintf(stderr, "%llu", (unsigned long long)v); }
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

static int img_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_img + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int img_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_img + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return img_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return img_write(dev->ctx, sector, count, buf);
}

static void list_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  (void)name;
}

/* Every piece of a group's metadata has to be refused by the free side, and
 * the free count must not move. The formatter marks the whole span used, so the
 * "already clear" guard cannot catch a release: a corrupt extent run or a
 * crafted image that names the superblock, the descriptor table, a bitmap or
 * the inode table passes every range check, the bit gets cleared, the free
 * counters grow, and the next file that grows is handed the inode table (or a
 * bitmap) and writes over it. Walks every group of the mounted volume. */
static void check_meta_refused(ext4_fs_t *fs) {
  UINT32 before = fs->free_blocks;
  UINT64 itb = ((UINT64)fs->inodes_per_group * fs->inode_size +
                fs->block_size - 1u) / fs->block_size;
  UINT32 g;

  CHECK(itb > 0u);
  CHECK(ext4_free_block(fs, fs->first_data_block) == -1); /* superblock */
  for (g = 0; g < fs->group_count; g++) {
    UINT64 base = (UINT64)g * fs->blocks_per_group + fs->first_data_block;
    UINT32 head = (UINT32)(fs->groups[g].block_bitmap - base); /* sb + gdt */
    UINT64 k;

    for (k = 0; k < head; k++) {
      CHECK(ext4_free_block(fs, base + k) == -1);
    }
    CHECK(ext4_free_block(fs, fs->groups[g].block_bitmap) == -1);
    CHECK(ext4_free_block(fs, fs->groups[g].inode_bitmap) == -1);
    for (k = 0; k < itb; k++) {
      CHECK(ext4_free_block(fs, fs->groups[g].inode_table + k) == -1);
    }
  }
  CHECK(fs->free_blocks == before);
}

int main(void) {
  ext4_fs_t fs;
  UINT8     pattern[5000];
  UINT64    bytes = 8u * 1024u * 1024u;
  UINT32    i;

  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "free-twice";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = img_read;
  g_dev.write = img_write;

  if (ext4_format(&fs, &g_dev, bytes) != 0) {
    fprintf(stderr, "FORMAT FAILED\n");
    return 1;
  }
  if (ext4_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "MOUNT FAILED\n");
    return 1;
  }
  CHECK(fs.read_only == 0u);

  /* A block allocated and released once comes back to the free pool; the same
   * release a second time is refused and the pool does not grow. */
  {
    UINT64 blk = 0;
    UINT32 before = fs.free_blocks;

    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    CHECK(fs.free_blocks == before - 1u);
    CHECK(ext4_free_block(&fs, blk) == 0);
    CHECK(fs.free_blocks == before);
    CHECK(ext4_free_block(&fs, blk) == -1);
    CHECK(fs.free_blocks == before);
    /* A block that was never handed out is not freeable either. */
    CHECK(ext4_free_block(&fs, blk) == -1);
  }

  /* The inode numbers have the same edge: the inode bitmap of the last group is
   * longer than the inode table, and an inode number past s_inodes_count owns no
   * inode. Releasing one would grow the free inode pool with numbers no file can
   * ever take. */
  {
    UINT32 before = fs.free_inodes;

    CHECK(ext4_free_inode(&fs, fs.inodes_count + 1u) == -1);
    CHECK(ext4_free_inode(&fs, fs.inodes_count * 4u) == -1);
    CHECK(fs.free_inodes == before);
  }

  /* Inodes 1..10 are reserved (root directory, journal, resize, bad blocks...).
   * Their bits are set on a fresh volume, so the already-clear guard cannot
   * catch a release: a dirent naming one of them has to be refused outright,
   * otherwise the bit is cleared, the free count grows, and the allocator hands
   * inode 2 to the next file - whose record then lands on the root directory. */
  {
    UINT32 before = fs.free_inodes;
    UINT32 ino;

    for (ino = 1u; ino < EXT4_FIRST_INO; ino++) {
      CHECK(ext4_free_inode(&fs, ino) == -1);
    }
    CHECK(fs.free_inodes == before);
    /* The root still answers: its inode is untouched. */
    CHECK(ext4_lookup(&fs, fs.root_ino, "..") == fs.root_ino);
  }

  /* The same for an inode number: two names owning one inode is the other
   * half of the cross-linked damage. */
  {
    UINT32 ino = 0;
    UINT32 before = fs.free_inodes;

    CHECK(ext4_alloc_inode(&fs, &ino) == 0);
    CHECK(fs.free_inodes == before - 1u);
    CHECK(ext4_free_inode(&fs, ino) == 0);
    CHECK(fs.free_inodes == before);
    CHECK(ext4_free_inode(&fs, ino) == -1);
    CHECK(fs.free_inodes == before);
  }

  /* A block number at or past the end of the volume is not a block this volume
   * has. The bitmap of the last group is longer than the group itself (the group
   * is blocks_per_group long, the bitmap describes block_size * 8 bits), so a
   * release of one of those past-the-end bits used to find a bit the formatter
   * had marked "in use" and charge the free pool a block that does not exist:
   * the volume then reports more room than the medium has, and a later
   * allocation can hand that number out. Refuse the number instead, and leave
   * the counters where they were. */
  {
    UINT32 before = fs.free_blocks;

    CHECK(ext4_free_block(&fs, fs.blocks_count) == -1);
    CHECK(ext4_free_block(&fs, fs.blocks_count + 1u) == -1);
    CHECK(ext4_free_block(&fs, fs.blocks_count * 4u) == -1);
    CHECK(ext4_free_block(&fs, (UINT64)1 << 40) == -1);
    CHECK(fs.free_blocks == before);
  }

  /* The group's own metadata is not free space: no block of it may be
   * released, and the free counters must not move. */
  check_meta_refused(&fs);

  /* And the allocator side of the same rule: a metadata bit that went missing
   * (a torn bitmap, a hand-edited image) must not turn the inode table into
   * free space. Clear one of its bits, restamp the bitmap checksum so the
   * allocator trusts the bitmap, and watch which block it hands out. */
  {
    UINT8 *bm = (UINT8 *)calloc(1, (size_t)fs.block_size);
    UINT64 meta = fs.groups[0].inode_table;
    UINT32 idx = (UINT32)(meta - fs.first_data_block);
    UINT64 got = 0;

    CHECK(bm != NULL);
    if (bm != NULL) {
      CHECK(ext4_blk_read(&fs, fs.groups[0].block_bitmap, bm) == 0);
      CHECK((bm[idx / 8u] & (UINT8)(1u << (idx % 8u))) != 0u);
      bm[idx / 8u] &= (UINT8)~(1u << (idx % 8u));
      ext4_csum_bitmap_store(&fs, ext4_flex_leader(&fs, 0u), 0, bm);
      CHECK(ext4_blk_write(&fs, fs.groups[0].block_bitmap, bm) == 0);
      CHECK(ext4_alloc_block(&fs, &got) == 0);
      if (got == meta) {
        fprintf(stderr, "allocator handed out the inode table block %llu\n",
                (unsigned long long)meta);
      }
      CHECK(got != meta);
      CHECK(ext4_free_block(&fs, got) == 0);
      free(bm);
    }
  }

  /* A file that really holds data: creating and deleting it has to give every
   * block back, and the inode with it. */
  {
    UINT32 blocks0 = fs.free_blocks;
    UINT32 inodes0 = fs.free_inodes;
    UINT32 ino;

    for (i = 0; i < sizeof(pattern); i++) {
      pattern[i] = (UINT8)(i * 7u + 3u);
    }
    ino = ext4_creat(&fs, fs.root_ino, "twice.txt");
    CHECK(ino != 0u);
    CHECK(ext4_write(&fs, ino, 0u, pattern, sizeof(pattern)) ==
          (int)sizeof(pattern));
    CHECK(fs.free_blocks < blocks0);
    CHECK(fs.free_inodes == inodes0 - 1u);
    CHECK(ext4_unlink(&fs, fs.root_ino, "twice.txt") == 0);
    if (fs.free_blocks != blocks0) {
      fprintf(stderr, "unlink left %u of %u blocks free\n",
              (unsigned)fs.free_blocks, (unsigned)blocks0);
    }
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    /* The name is gone and a second unlink has nothing to find. */
    CHECK(ext4_lookup(&fs, fs.root_ino, "twice.txt") == 0u);
    CHECK(ext4_unlink(&fs, fs.root_ino, "twice.txt") == -1);
  }

  CHECK(ext4_readdir(&fs, fs.root_ino, list_cb, NULL) == 0);
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  free(g_img);

  /* The same rule on a volume with more than one group. Each group keeps its
   * own superblock copy, descriptor table, bitmaps and inode table at its own
   * base, and the block numbers a corrupt inode names are absolute: a guard
   * that only knew group 0, or that computed the group base without
   * first_data_block, would let a file release group 1's inode table. */
  {
    ext4_fs_t fs2;
    UINT64    bytes2 = 132u * 1024u * 1024u;

    g_sectors = bytes2 / 512u;
    g_img = (UINT8 *)calloc(1, (size_t)bytes2);
    if (g_img == NULL) {
      fprintf(stderr, "oom\n");
      return 2;
    }
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.name = "free-twice-2g";
    g_dev.sector_count = g_sectors;
    g_dev.block_size = 512u;
    g_dev.read = img_read;
    g_dev.write = img_write;

    if (ext4_format(&fs2, &g_dev, bytes2) != 0) {
      fprintf(stderr, "FORMAT FAILED (2 groups)\n");
      return 1;
    }
    if (ext4_mount(&fs2, &g_dev) != 0) {
      fprintf(stderr, "MOUNT FAILED (2 groups)\n");
      return 1;
    }
    CHECK(fs2.group_count >= 2u);
    check_meta_refused(&fs2);
    /* A data block of the last group still frees: the guard rejects the
     * metadata span, not the group. */
    {
      UINT64 blk = 0;
      UINT32 before = fs2.free_blocks;

      CHECK(ext4_alloc_block(&fs2, &blk) == 0);
      CHECK(ext4_free_block(&fs2, blk) == 0);
      CHECK(fs2.free_blocks == before);
    }
    ext4_unmount(&fs2);
    free(g_img);
  }

  printf("ext4 free-twice selftest: %u checks, %u failures\n", checks,
         failures);
  return failures == 0 ? 0 : 1;
}
