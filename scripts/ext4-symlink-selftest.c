/* Host-side check for ext4 symbolic links.
 *
 * Formats a small ext4 volume with our own formatter and drives
 * ext4_symlink()/ext4_readlink() directly:
 *   - a short target (<= 60 bytes) is stored inline as a fast symlink:
 *     i_block holds the bytes, i_blocks is zero and the inode is not marked
 *     as an extent tree;
 *   - a long target takes the slow path with an extent-mapped data block;
 *   - readlink returns the exact target for both forms;
 *   - the directory entry is findable through ext4_lookup, and duplicate,
 *     empty or over-255-byte targets are refused without creating a name.
 *
 * Build/run: scripts/ext4-symlink-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8  *g_img;
static UINT64  g_sectors;
static UINT64  g_block_size;
static blkdev_t g_dev;
static UINT64  g_now = 1700002000ull;
static UINT32  g_checks;
static UINT32  g_fails;

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }
void panic(const char *s) { fprintf(stderr, "panic: %s\n", s); exit(2); }
void *kmalloc(UINT64 size) {
  void *p = calloc(1, (size_t)size);
  if (p == NULL) exit(2);
  return p;
}
void kfree(void *p) { free(p); }
UINT64 rtc_unix(void) { return g_now; }
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

static int img_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) return -1;
  memcpy(buf, g_img + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int img_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) return -1;
  memcpy(g_img + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return img_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return img_write(dev->ctx, sector, count, buf);
}

static void check(const char *what, int ok) {
  g_checks++;
  if (!ok) {
    g_fails++;
    fprintf(stderr, "FAIL %s\n", what);
  }
}

int main(void) {
  ext4_fs_t fs;
  UINT64 bytes = 8ull * 1024ull * 1024ull;
  UINT32 root_ino, file_ino, fast_ino, slow_ino;
  char long_target[101];
  char over[257];
  char buf[300];
  ext4_inode_t in;
  UINT32 i;

  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) return 1;
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "symlink";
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
  g_block_size = fs.block_size;
  root_ino = fs.root_ino;

  file_ino = ext4_creat(&fs, root_ino, "a.txt");
  check("creat a.txt", file_ino != 0u);
  check("write a.txt", ext4_write(&fs, file_ino, 0u, "abc", 3u) == 3);

  /* Fast symlink: target fits in i_block and is not stored in a data block. */
  check("fast symlink short -> a.txt",
        ext4_symlink(&fs, root_ino, "short", "a.txt") == 0);
  fast_ino = ext4_lookup(&fs, root_ino, "short");
  check("short lookup finds a distinct inode", fast_ino != 0u && fast_ino != file_ino);
  if (fast_ino != 0u) {
    check("fast inode reads", ext4_inode_read(&fs, fast_ino, &in) == 0);
    check("fast mode is S_IFLNK", (in.mode & 0xF000u) == 0xA000u);
    check("fast size is 5", in.size == 5u);
    check("fast uses no data blocks", in.blocks == 0u);
    check("fast is not an extent tree",
          (in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
    check("fast i_block holds target bytes", memcmp(in.i_block, "a.txt", 5u) == 0);
    memset(buf, 0, sizeof(buf));
    check("readlink fast returns 5", ext4_readlink(&fs, fast_ino, buf, sizeof(buf)) == 5);
    check("readlink fast target matches", strcmp(buf, "a.txt") == 0);
  }

  /* Slow symlink: 100-byte target goes through ext4_write()/extents. */
  for (i = 0u; i < 100u; i++) long_target[i] = (char)('a' + (i % 26u));
  long_target[100] = '\0';
  check("slow symlink long -> 100-byte target",
        ext4_symlink(&fs, root_ino, "long", long_target) == 0);
  slow_ino = ext4_lookup(&fs, root_ino, "long");
  check("long lookup finds an inode", slow_ino != 0u && slow_ino != fast_ino);
  if (slow_ino != 0u) {
    check("slow inode reads", ext4_inode_read(&fs, slow_ino, &in) == 0);
    check("slow mode is S_IFLNK", (in.mode & 0xF000u) == 0xA000u);
    check("slow size is 100", in.size == 100u);
    check("slow allocated data", in.blocks != 0u);
    check("slow uses an extent tree", (in.flags & EXT4_INODE_FLAG_EXTENTS) != 0u);
    memset(buf, 0, sizeof(buf));
    check("readlink slow returns 100",
          ext4_readlink(&fs, slow_ino, buf, sizeof(buf)) == 100);
    check("readlink slow target matches", strcmp(buf, long_target) == 0);
    memset(buf, 0, sizeof(buf));
    check("slow link data readable via ext4_read",
          ext4_read(&fs, slow_ino, 0u, buf, 100u) == 100 &&
          memcmp(buf, long_target, 100u) == 0);
    /* Cap truncates but reports the copied count. */
    memset(buf, 0, sizeof(buf));
    check("readlink slow respects cap",
          ext4_readlink(&fs, slow_ino, buf, 10u) == 10 &&
          memcmp(buf, long_target, 10u) == 0);
  }

  /* Refusals. */
  check("duplicate name refused",
        ext4_symlink(&fs, root_ino, "short", "other") != 0);
  check("empty target refused", ext4_symlink(&fs, root_ino, "empty", "") != 0);
  memset(over, 'z', 256u);
  over[256] = '\0';
  check("256-byte target refused",
        ext4_symlink(&fs, root_ino, "toobig", over) != 0);
  check("readlink on a regular file refused",
        fast_ino != 0u && ext4_readlink(&fs, file_ino, buf, sizeof(buf)) < 0);
  check("readlink on missing inode refused",
        ext4_readlink(&fs, 99999u, buf, sizeof(buf)) < 0);
  check("short still resolves after refusals",
        ext4_lookup(&fs, root_ino, "short") == fast_ino);

  if (g_fails != 0u) {
    fprintf(stderr, "ext4-symlink: %u/%u checks failed\n", g_fails, g_checks);
    return 1;
  }
  printf("ext4-symlink: %u checks passed\n", g_checks);
  return 0;
}
