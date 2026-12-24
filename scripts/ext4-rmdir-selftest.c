/**
 * Novus OS - ext4 rmdir self test (host).
 *
 * `rmdir` on this back end used to look at the directory's link count, see the
 * two every empty directory carries ("." and the parent's ".."), take it for a
 * second hard link and only drop the name: the inode and its block stayed
 * marked used with nothing pointing at them, so every mkdir/rmdir pair shrank
 * the volume by one block and one inode for good. The back end also had no
 * emptiness test of its own, so a path that reached it without the VFS guard
 * removed the name of a directory that still held files and orphaned the whole
 * subtree.
 *
 * The test formats a real volume in memory, so the bitmap is the authority:
 * every release is checked against fs.free_blocks and fs.free_inodes.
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

/* The link count of a directory as the inode records it. */
static UINT32 links_of(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0u;
  }
  return in.links;
}

int main(void) {
  ext4_fs_t fs;
  UINT64    bytes = 8u * 1024u * 1024u;
  UINT32    blocks0, inodes0;
  UINT32    root_links0;
  UINT32    i;

  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) {
    return 2;
  }

  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "rmdir";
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

  blocks0 = fs.free_blocks;
  inodes0 = fs.free_inodes;
  root_links0 = links_of(&fs, fs.root_ino);

  /* ---- an empty directory: the name, the inode and the block all go ---- */
  {
    UINT32 d = ext4_mkdir(&fs, fs.root_ino, "d");

    CHECK(d != 0u);
    CHECK(ext4_lookup(&fs, fs.root_ino, "d") == d);
    CHECK(fs.free_blocks == blocks0 - 1u); /* one block for ".", ".." */
    CHECK(fs.free_inodes == inodes0 - 1u);
    CHECK(links_of(&fs, d) == 2u);              /* itself, and the parent's ".." */
    CHECK(links_of(&fs, fs.root_ino) == root_links0 + 1u); /* the new ".." */

    CHECK(ext4_unlink(&fs, fs.root_ino, "d") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "d") == 0u);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    CHECK(links_of(&fs, fs.root_ino) == root_links0);
  }

  /* ---- a directory that still holds something is not removable ------- */
  {
    UINT32 a = ext4_mkdir(&fs, fs.root_ino, "a");
    UINT32 b;
    UINT32 f;
    UINT8  payload[2000];

    CHECK(a != 0u);
    b = ext4_mkdir(&fs, a, "b");
    CHECK(b != 0u);
    memset(payload, 0x5A, sizeof(payload));
    f = ext4_creat(&fs, b, "f.txt");
    CHECK(f != 0u);
    CHECK(ext4_write(&fs, f, 0, payload, sizeof(payload)) ==
          (INT64)sizeof(payload));

    /* Every level refuses while something is below it, and nothing moves. */
    CHECK(ext4_unlink(&fs, fs.root_ino, "a") != 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "a") == a);
    CHECK(ext4_unlink(&fs, a, "b") != 0);
    CHECK(ext4_lookup(&fs, a, "b") == b);
    CHECK(ext4_lookup(&fs, b, "f.txt") == f); /* the subtree survived intact */
    CHECK(links_of(&fs, a) == 3u); /* "a", "b"'s "..", and the root's entry */

    /* Drain it from the bottom: each rmdir gives its block and inode back,
     * and the parent's link count follows the ".." that leaves with it. */
    CHECK(ext4_unlink(&fs, b, "f.txt") == 0);
    CHECK(ext4_unlink(&fs, a, "b") == 0);
    CHECK(links_of(&fs, a) == 2u);
    CHECK(ext4_unlink(&fs, fs.root_ino, "a") == 0);
    CHECK(links_of(&fs, fs.root_ino) == root_links0);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  /* ---- a stale link count is refused instead of half-released -------- */
  {
    UINT32 e = ext4_mkdir(&fs, fs.root_ino, "e");
    ext4_inode_t in;

    CHECK(e != 0u);
    CHECK(ext4_inode_read(&fs, e, &in) == 0);
    in.links = 3u; /* what a directory looks like if a child vanished */
    CHECK(ext4_inode_write(&fs, e, &in) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "e") != 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "e") == e);
    CHECK(ext4_inode_read(&fs, e, &in) == 0);
    in.links = 2u;
    CHECK(ext4_inode_write(&fs, e, &in) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "e") == 0);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  /* ---- the same pair twenty times: the volume must not shrink -------- */
  {
    char name[8];

    for (i = 0; i < 20u; i++) {
      name[0] = 'x';
      name[1] = (char)('a' + i);
      name[2] = '\0';
      CHECK(ext4_mkdir(&fs, fs.root_ino, name) != 0u);
      CHECK(ext4_unlink(&fs, fs.root_ino, name) == 0);
    }
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    CHECK(links_of(&fs, fs.root_ino) == root_links0);
  }

  printf("ext4 rmdir selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
