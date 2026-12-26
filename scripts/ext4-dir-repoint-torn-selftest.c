/**
 * Novus OS - ext4 rename across parents of a torn directory block (host).
 *
 * Moving a directory to another parent rewrites its ".." record in block 0.
 * dir_repoint_dotdot() read that block and stamped it back with a fresh
 * metadata_csum tail without first checking the old one. A block left half
 * old and half new by a power cut - a record chain that is whatever the two
 * halves happen to say - was therefore accepted, edited and given a valid
 * checksum, turning the damage permanent, and the rename reported success.
 *
 * The contract here: before a cross-parent rename changes any name, the
 * child's first block must verify and carry a ".." record. On a metadata_csum
 * volume a torn block refuses the rename with the volume byte-for-byte
 * untouched (both names, link counts, free count and the torn bytes); once
 * the block is whole again the same rename succeeds and ".." follows the new
 * parent. A volume without metadata_csum has no tail to check, so its old
 * behaviour is pinned down explicitly.
 *
 * Usage: ext4-dir-repoint-torn-selftest [--nocsum]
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
#define SRC_NAME  "src"
#define DST_NAME  "dst"
#define NEW_NAME  "moved"

static UINT8   *g_medium;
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

static void read_list_cb(void *arg, UINT32 ino, const char *name) {
  (void)ino;
  (void)name;
  *(UINT32 *)arg += 1u;
}

int main(int argc, char **argv) {
  static UINT8 orig[4096];
  static UINT8 corrupted[4096];
  static UINT8 cur[4096];
  ext4_fs_t fs;
  ext4_inode_t root_before, dst_before, src_before;
  ext4_inode_t root_after, dst_after, src_after;
  UINT32 src_ino, dst_ino;
  UINT64 src_phys = 0;
  UINT32 bs;
  UINT32 free_before;
  UINT32 seen;
  UINT32 got;
  int    rc;
  int    detect = 1;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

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

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &g_dev, VOL_BYTES) == 0);
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  if (detect != 0) {
    ext4_unmount(&fs);
    CHECK(fixture_stamp_volume(g_medium) == 0);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
  }
  CHECK((fs.metadata_csum != 0u) == (UINT8)detect);
  bs = (UINT32)fs.block_size;
  CHECK(bs <= 4096u);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum);

  src_ino = ext4_mkdir(&fs, ROOT_INO, SRC_NAME);
  dst_ino = ext4_mkdir(&fs, ROOT_INO, DST_NAME);
  CHECK(src_ino != 0u);
  CHECK(dst_ino != 0u);
  if (src_ino == 0u || dst_ino == 0u) {
    fprintf(stderr, "[EXT4-DOTDOT] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  CHECK(ext4_inode_read(&fs, ROOT_INO, &root_before) == 0);
  CHECK(ext4_inode_read(&fs, dst_ino, &dst_before) == 0);
  CHECK(ext4_inode_read(&fs, src_ino, &src_before) == 0);
  CHECK(ext4_map_block(&fs, src_ino, &src_before, 0, &src_phys) == 1);
  CHECK(ext4_lookup(&fs, src_ino, "..") == ROOT_INO);
  free_before = fs.free_blocks;

  memcpy(orig, g_medium + src_phys * bs, bs);
  memcpy(corrupted, orig, bs);
  /* Flip a byte of the "." name. The record chain stays walkable and ".."
   * still sits at offset 12, so only the checksum knows the block is torn. */
  corrupted[8] ^= 0x20u;
  memcpy(g_medium + src_phys * bs, corrupted, bs);

  seen = 0u;
  rc = ext4_readdir(&fs, src_ino, read_list_cb, &seen);
  CHECK(rc == (detect != 0 ? -1 : 0));

  rc = ext4_rename(&fs, ROOT_INO, SRC_NAME, dst_ino, NEW_NAME);
  fprintf(stderr, "rename over torn child block: rc %d (metadata_csum %u)\n",
          rc, (unsigned)fs.metadata_csum);
  if (detect != 0) {
    CHECK(rc == -1);
    /* The rename refused before touching any name, and the torn block was not
     * rewritten or re-checksummed. */
    memcpy(cur, g_medium + src_phys * bs, bs);
    CHECK(memcmp(cur, corrupted, bs) == 0);
    seen = 0u;
    CHECK(ext4_readdir(&fs, src_ino, read_list_cb, &seen) == -1);
    CHECK(ext4_lookup(&fs, ROOT_INO, SRC_NAME) == src_ino);
    CHECK(ext4_lookup(&fs, dst_ino, NEW_NAME) == 0u);
    CHECK(fs.free_blocks == free_before);
    CHECK(ext4_inode_read(&fs, ROOT_INO, &root_after) == 0);
    CHECK(ext4_inode_read(&fs, dst_ino, &dst_after) == 0);
    CHECK(ext4_inode_read(&fs, src_ino, &src_after) == 0);
    CHECK(root_after.links == root_before.links);
    CHECK(dst_after.links == dst_before.links);
    CHECK(src_after.links == src_before.links);
    CHECK(root_after.size == root_before.size);
    CHECK(src_after.size == src_before.size);
    CHECK(src_after.blocks == src_before.blocks);

    /* Make the block whole again: the same rename now succeeds and ".."
     * follows the new parent. */
    memcpy(g_medium + src_phys * bs, orig, bs);
    CHECK(ext4_rename(&fs, ROOT_INO, SRC_NAME, dst_ino, NEW_NAME) == 0);
  } else {
    /* No tail on the volume: the block is data, so the old behaviour stands
     * and the rename goes through. */
    CHECK(rc == 0);
  }
  CHECK(ext4_lookup(&fs, ROOT_INO, SRC_NAME) == 0u);
  CHECK(ext4_lookup(&fs, dst_ino, NEW_NAME) == src_ino);
  CHECK(ext4_lookup(&fs, src_ino, "..") == dst_ino);
  CHECK(ext4_inode_read(&fs, ROOT_INO, &root_after) == 0);
  CHECK(ext4_inode_read(&fs, dst_ino, &dst_after) == 0);
  CHECK(root_after.links == root_before.links - 1u);
  CHECK(dst_after.links == dst_before.links + 1u);

  /* Remount to prove the volume is coherent on disk, not just in memory. */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  got = ext4_lookup(&fs, dst_ino, NEW_NAME);
  CHECK(got == src_ino);
  CHECK(ext4_lookup(&fs, src_ino, "..") == dst_ino);

  fprintf(stderr, "[EXT4-DOTDOT] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
