/**
 * Novus OS - ext4 block-mapped inode self test (host).
 *
 * ext2/ext3 volumes, and inodes written before a volume was upgraded to
 * extents, keep their blocks in a classic block map: direct pointers in
 * i_block plus single/double/triple indirect blocks. This driver reads and
 * frees extent trees only, so an inode like that must not be treated as
 * "nothing to walk": the unlink path used to zero i_block and report success,
 * which dropped the name and left every data block - and every indirect block
 * above them - marked used for good. The bitmap is the authority here.
 *
 * The file is built by creating a real file and then rewriting its inode into
 * the block-map shape, so the test needs no external tools.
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

/* Turn `ino` into a block-mapped inode that owns `blk` as its first direct
 * block, the way a volume without the extents feature stores it. */
static int make_block_mapped(ext4_fs_t *fs, UINT32 ino, UINT64 blk,
                             UINT32 blocks) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  memset(in.i_block, 0, sizeof(in.i_block));
  put_le32(in.i_block, (UINT32)blk);
  in.blocks = blocks;
  in.size = blocks * 512u;
  in.flags &= ~EXT4_INODE_FLAG_EXTENTS;
  return ext4_inode_write(fs, ino, &in);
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

  /* A block-mapped file: the read path cannot map it either, but the point of
   * the test is what delete does to the bitmap. */
  {
    UINT64 blk = 0;
    UINT32 ino;
    UINT32 free_before;
    UINT32 inodes0;

    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    ino = ext4_creat(&fs, fs.root_ino, "bm.txt");
    CHECK(ino != 0u);
    CHECK(make_block_mapped(&fs, ino, blk, 8u) == 0);
    inodes0 = fs.free_inodes;

    {
      ext4_inode_t in;
      UINT64       phys = 0;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
      CHECK(in.blocks == 8u);
      /* The read path only walks extent trees, so the file is unreadable. */
      CHECK(ext4_map_block(&fs, &in, 0u, &phys) == -1);
    }

    /* "Nothing to walk" must not be read as "nothing to free". */
    CHECK(ext4_inode_can_free(&fs, ino) == 0);

    free_before = fs.free_blocks;
    CHECK(ext4_unlink(&fs, fs.root_ino, "bm.txt") == -1);
    CHECK(fs.free_blocks == free_before);
    CHECK(fs.free_inodes == inodes0);
    /* The name is still there, so the file is still reachable (and later
     * tools can still see what the driver cannot free). */
    CHECK(ext4_lookup(&fs, fs.root_ino, "bm.txt") == ino);

    /* Truncate on its own refuses too, and leaves the pointer alone. */
    CHECK(ext4_inode_truncate(&fs, ino) == -1);
    {
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 8u);
      CHECK(in.size == 4096u);
      CHECK((UINT64)(in.i_block[0] | (in.i_block[1] << 8) |
                     (in.i_block[2] << 16) | ((UINT32)in.i_block[3] << 24)) ==
            blk);
    }
    CHECK(fs.free_blocks == free_before);

    /* The block is still owned: freeing it by hand is accepted, which is the
     * bitmap saying the delete did not leak it. Once the pointer is gone the
     * file has nothing left to lose, so the same name deletes cleanly. */
    CHECK(ext4_free_block(&fs, blk) == 0);
    CHECK(fs.free_blocks == free_before + 1u);
    CHECK(make_block_mapped(&fs, ino, 0u, 0u) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "bm.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "bm.txt") == 0u);
    CHECK(fs.free_inodes == inodes0 + 1u);
  }

  /* An empty inode with no extent header owns nothing, so it still deletes. */
  {
    UINT32 ino;
    UINT32 inodes0 = fs.free_inodes;

    ino = ext4_creat(&fs, fs.root_ino, "empty.txt");
    CHECK(ino != 0u);
    CHECK(make_block_mapped(&fs, ino, 0u, 0u) == 0);
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "empty.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "empty.txt") == 0u);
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
