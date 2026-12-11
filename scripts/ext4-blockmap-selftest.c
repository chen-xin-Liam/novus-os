/**
 * Novus OS - ext4 block-mapped inode self test (host).
 *
 * ext2/ext3 volumes, and inodes written before a volume was upgraded to
 * extents, keep their blocks in a classic block map: twelve direct pointers in
 * i_block plus single/double/triple indirect blocks. This driver's read path
 * walks extent trees only, so a map like that is unreadable here - but delete
 * still has to give every block back. Two shapes used to go wrong: treating
 * "no extent header" as "nothing to walk" dropped the name and left every
 * block (and every indirect block above them) marked used for good, and
 * refusing the map outright left the file undeletable.
 *
 * The fixtures are built by allocating real blocks, filling the indirect
 * pointer blocks by hand and rewriting the inode into the block-map shape, so
 * the test needs no external tools. The bitmap is the authority throughout:
 * every assertion about a release is checked against fs.free_blocks.
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "blkdev.h"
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

blkdev_t *ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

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

static UINT32 g_seen;
static void list_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  (void)name;
  g_seen++;
}

static void put_le32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

/* Rewrite `ino` into a block-mapped inode: `map` is the 60-byte i_block image
 * the caller prepared, `blocks` the i_blocks field (512-byte units). */
static int set_block_map(ext4_fs_t *fs, UINT32 ino, const UINT8 *map,
                         UINT32 blocks, UINT64 size) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  memcpy(in.i_block, map, sizeof(in.i_block));
  in.blocks = blocks;
  in.size = size;
  in.flags &= ~EXT4_INODE_FLAG_EXTENTS;
  return ext4_inode_write(fs, ino, &in);
}

/* Write one pointer block: `ptrs[i]` is the i-th block number, zero for a
 * hole. The whole block is rewritten, so the fixture owns every byte. */
static UINT8 g_ibuf[EXT4_BLOCK_MAX];

static int put_ptr_block(ext4_fs_t *fs, UINT64 blk, const UINT64 *ptrs,
                         UINT32 n) {
  UINT32 i;

  memset(g_ibuf, 0, sizeof(g_ibuf));
  for (i = 0; i < n; i++) {
    put_le32(g_ibuf + i * 4u, (UINT32)ptrs[i]);
  }
  return ext4_blk_write(fs, blk, g_ibuf);
}

static UINT32 sectors_per_block(const ext4_fs_t *fs) {
  /* A block occupies whole 512-byte sectors even when the formatter picks a
   * block size that is not a power of two (this one uses 1000-byte blocks for
   * tiny volumes), so round up. */
  return (fs->block_size + 511u) / 512u;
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
  g_dev.name = "blockmap";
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

  /* A full four-level map: two direct blocks, a single indirect tree with two
   * data blocks, a double indirect tree with two, and a triple indirect tree
   * with one. That is the deepest shape ext2 ever writes, and it makes the
   * release walk hold three pointer blocks at once. */
  {
    UINT8  map[60];
    UINT64 direct[2];
    UINT64 single, single_d[2];
    UINT64 dbl, dbl_mid, dbl_d[2];
    UINT64 trp, trp_b, trp_c, trp_d;
    UINT64 owners[13];
    UINT32 n = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;
    UINT32 spb = 0;

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    spb = sectors_per_block(&fs);

    CHECK(ext4_alloc_block(&fs, &direct[0]) == 0);
    owners[n++] = direct[0];
    CHECK(ext4_alloc_block(&fs, &direct[1]) == 0);
    owners[n++] = direct[1];

    CHECK(ext4_alloc_block(&fs, &single) == 0);
    owners[n++] = single;
    for (i = 0; i < 2u; i++) {
      CHECK(ext4_alloc_block(&fs, &single_d[i]) == 0);
      owners[n++] = single_d[i];
    }
    CHECK(put_ptr_block(&fs, single, single_d, 2u) == 0);

    CHECK(ext4_alloc_block(&fs, &dbl) == 0);
    owners[n++] = dbl;
    CHECK(ext4_alloc_block(&fs, &dbl_mid) == 0);
    owners[n++] = dbl_mid;
    for (i = 0; i < 2u; i++) {
      CHECK(ext4_alloc_block(&fs, &dbl_d[i]) == 0);
      owners[n++] = dbl_d[i];
    }
    CHECK(put_ptr_block(&fs, dbl_mid, dbl_d, 2u) == 0);
    {
      UINT64 mid[1];

      mid[0] = dbl_mid;
      CHECK(put_ptr_block(&fs, dbl, mid, 1u) == 0);
    }

    CHECK(ext4_alloc_block(&fs, &trp) == 0);
    owners[n++] = trp;
    CHECK(ext4_alloc_block(&fs, &trp_b) == 0);
    owners[n++] = trp_b;
    CHECK(ext4_alloc_block(&fs, &trp_c) == 0);
    owners[n++] = trp_c;
    CHECK(ext4_alloc_block(&fs, &trp_d) == 0);
    owners[n++] = trp_d;
    {
      UINT64 one[1];

      put_le32(map + 0u, (UINT32)direct[0]);
      put_le32(map + 4u, (UINT32)direct[1]);
      put_le32(map + 12u * 4u, (UINT32)single);
      put_le32(map + 13u * 4u, (UINT32)dbl);
      put_le32(map + 14u * 4u, (UINT32)trp);
      one[0] = trp_c;
      put_ptr_block(&fs, trp_b, one, 1u);
      one[0] = trp_d;
      put_ptr_block(&fs, trp_c, one, 1u);
      one[0] = trp_b;
      put_ptr_block(&fs, trp, one, 1u);
    }

    ino = ext4_creat(&fs, fs.root_ino, "bm.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, n * spb, 4096u) == 0);
    CHECK(n == 13u);
    CHECK(fs.free_blocks + n == blocks0);

    {
      ext4_inode_t in;
      UINT64       phys = 0;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
      CHECK(in.blocks == n * spb);
      /* The read path only walks extent trees, so the file is unreadable -
       * that is a documented gap, not something delete may use as an excuse. */
      CHECK(ext4_map_block(&fs, &in, 0u, &phys) == -1);
    }

    /* The map is walkable, so the name may go and every block comes back. */
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "bm.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "bm.txt") == 0u);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    /* Nothing was freed twice: every block the fixture owned is allocatable
     * again, and freeing any of them by hand is now a second release. */
    for (i = 0; i < n; i++) {
      CHECK(ext4_free_block(&fs, owners[i]) == -1);
    }
    CHECK(fs.free_blocks == blocks0);
  }

  /* A pointer outside the volume is corrupt: refuse before clearing any bit,
   * and leave the name so the file is still visible to a repair tool. */
  {
    UINT8  map[60];
    UINT64 blk = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;
    UINT32 spb = sectors_per_block(&fs);

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    put_le32(map, (UINT32)blk);
    /* A second pointer that cannot exist on this volume. */
    put_le32(map + 4u, (UINT32)(fs.blocks_count + 16u));
    ino = ext4_creat(&fs, fs.root_ino, "bad.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 2u * spb, 2048u) == 0);

    CHECK(ext4_inode_can_free(&fs, ino) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "bad.txt") == -1);
    CHECK(ext4_lookup(&fs, fs.root_ino, "bad.txt") == ino);
    CHECK(fs.free_blocks == blocks0 - 1u);
    /* The refused unlink freed no inode either: only creat took one. */
    CHECK(fs.free_inodes == inodes0 - 1u);
    CHECK(ext4_inode_truncate(&fs, ino) == -1);
    {
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 2u * spb);
      CHECK(in.size == 2048u);
    }
    CHECK(fs.free_blocks == blocks0 - 1u);
  }

  /* A map that names the same block twice names more blocks than i_blocks
   * claims; freeing both copies would hand the block to two owners. */
  {
    UINT8  map[60];
    UINT64 blk = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 spb = sectors_per_block(&fs);

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    put_le32(map, (UINT32)blk);
    put_le32(map + 4u, (UINT32)blk);

    ino = ext4_creat(&fs, fs.root_ino, "dup.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 1u * spb, 1024u) == 0);

    CHECK(ext4_inode_can_free(&fs, ino) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "dup.txt") == -1);
    CHECK(ext4_lookup(&fs, fs.root_ino, "dup.txt") == ino);
    CHECK(fs.free_blocks == blocks0 - 1u);
  }

  /* The refused files above still own one block each; drop the pointers so the
   * cleanup below leaves the volume as it found it, and check that a map with
   * nothing in it deletes without touching the bitmap. */
  {
    UINT8  map[60];
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    ino = ext4_creat(&fs, fs.root_ino, "empty.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 0u, 0u) == 0);
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "empty.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "empty.txt") == 0u);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  /* Regression guard: a normal extent file still returns every block. */
  {
    UINT32 blocks0 = fs.free_blocks;
    UINT32 inodes0 = fs.free_inodes;
    UINT32 ino;

    for (i = 0; i < sizeof(pattern); i++) {
      pattern[i] = (UINT8)(i * 5u + 1u);
    }
    ino = ext4_creat(&fs, fs.root_ino, "ok.txt");
    CHECK(ino != 0u);
    CHECK(ext4_write(&fs, ino, 0u, pattern, sizeof(pattern)) ==
          (int)sizeof(pattern));
    CHECK(fs.free_blocks < blocks0);
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "ok.txt") == 0);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  CHECK(ext4_readdir(&fs, fs.root_ino, list_cb, NULL) == 0);
  CHECK(g_seen >= 2u);
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  free(g_img);

  printf("ext4 blockmap selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
