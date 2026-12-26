/**
 * Novus OS - ext4 unlink/rmdir whose truncate fails AFTER the inode clear (host).
 *
 * ext4_inode_truncate() clears the inode first and releases the blocks
 * afterwards; the inode write is the commit point. When the clear lands but
 * the block release is refused (here the block-bitmap write fails), truncate
 * still returns -1. ext4_unlink() used to treat every -1 as "the inode clear
 * was refused" and wrote the parent-directory snapshot back: the name came
 * back pointing at an inode whose size, block count and i_block had already
 * been zeroed. The caller saw -1 and believed the file was intact, while the
 * volume held a zero-length name with its three blocks (or a directory's
 * only block) stranded in the bitmap. A retry then freed the inode and left
 * the leaked blocks charged for good.
 *
 * Contract tested here: once the inode on the medium is the cleared one, the
 * unlink must NOT restore the name. It releases the inode bit, reports -1 for
 * the incomplete block release, and the parent accounting (link count and
 * group used_dirs for a directory) stays decremented to match the deleted
 * name. The only damage left is the block the bitmap refused (a leak, never a
 * double claim). A healthy unlink afterwards still releases everything it
 * takes.
 *
 * Fault injection refuses exactly one full write of the block-bitmap block
 * and disarms itself, so the first ext4_free_block() inside truncate fails
 * and the remaining blocks are released normally.
 *
 * Usage: ext4-unlink-release-fail-selftest [--nocsum]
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

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static UINT64 g_fail_sector;
static UINT32 g_fail_bs;
static UINT32 g_armed;
static UINT32 g_injected;

static char g_log[512];
static UINT32 g_log_len;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) {
  if (s == NULL) {
    return;
  }
  while (*s != '\0' && g_log_len + 1u < (UINT32)sizeof(g_log)) {
    g_log[g_log_len++] = *s++;
  }
  g_log[g_log_len] = '\0';
}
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
  if (g_armed != 0u && sector == g_fail_sector &&
      (UINT64)count * 512u == (UINT64)g_fail_bs) {
    /* The device refused the block-bitmap write and said so. Disarm so the
     * next free through the same bitmap lands. */
    g_armed = 0u;
    g_injected++;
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

/* ------------------------------------------------------------------ */

static void log_clear(void) {
  g_log[0] = '\0';
  g_log_len = 0u;
}

static UINT32 links_of(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0u;
  }
  return in.links;
}

/* Fail the next full write of group 0's block-bitmap block. */
static void arm_bitmap_fault(ext4_fs_t *fs) {
  UINT32 bs = (UINT32)fs->block_size;

  g_fail_sector = fs->groups[0].block_bitmap * (UINT64)(bs / 512u);
  g_fail_bs = bs;
  g_armed = 1u;
  g_injected = 0u;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  ext4_inode_t in;
  UINT32    bs;
  UINT32    free_base, inodes_base, dirs_base, root_links;
  UINT32    free_after1;
  UINT32    f, d, i;
  UINT8    *buf;
  int       rc;
  int       detect = 1;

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
  CHECK(bs >= 1024u && bs <= 4096u);
  free_base = fs.free_blocks;
  inodes_base = fs.free_inodes;
  dirs_base = fs.groups[0].used_dirs;
  root_links = links_of(&fs, ROOT_INO);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, free %u/%u, "
                  "root links %u, used_dirs %u, block bitmap %llu\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base,
          (unsigned)inodes_base, (unsigned)root_links, (unsigned)dirs_base,
          (unsigned long long)fs.groups[0].block_bitmap);

  buf = (UINT8 *)calloc(1, (size_t)bs * 3u);
  if (buf == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  for (i = 0u; i < bs * 3u; i++) {
    buf[i] = (UINT8)((i * 37u + 11u) & 0xFFu);
  }

  /* ---- case 1: unlink a 3-block file, inode clear lands, one free fails -- */
  f = ext4_creat(&fs, ROOT_INO, "f1");
  CHECK(f != 0u);
  CHECK(ext4_write(&fs, f, 0, buf, bs * 3u) == (INT64)(bs * 3u));
  CHECK(fs.free_blocks == free_base - 3u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  log_clear();
  arm_bitmap_fault(&fs);
  rc = ext4_unlink(&fs, ROOT_INO, "f1");
  fprintf(stderr, "case 1: unlink rc %d, injected %u, lookup %u, free %u/%u, "
                  "log '%s'\n",
          rc, (unsigned)g_injected,
          (unsigned)ext4_lookup(&fs, ROOT_INO, "f1"),
          (unsigned)fs.free_blocks, (unsigned)fs.free_inodes, g_log);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(strstr(g_log, "truncate failed after inode clear") != NULL);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == 0u);
  CHECK(fs.free_inodes == inodes_base);
  /* Two of the three blocks went back; the refused one leaked (never handed
   * out twice). */
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(ext4_inode_read(&fs, f, &in) == 0);
  CHECK(in.size == 0u && in.blocks == 0u);

  /* The deleted name and the inode release survive a remount; the leak is
   * all that is left. */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == 0u);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(ext4_inode_read(&fs, f, &in) == 0);
  CHECK(in.size == 0u && in.blocks == 0u);
  free_after1 = fs.free_blocks;

  /* ---- case 2: rmdir an empty directory, inode clear lands, free fails --- */
  d = ext4_mkdir(&fs, ROOT_INO, "d1");
  CHECK(d != 0u);
  CHECK(fs.free_blocks == free_after1 - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);
  log_clear();
  arm_bitmap_fault(&fs);
  rc = ext4_unlink(&fs, ROOT_INO, "d1");
  fprintf(stderr, "case 2: rmdir rc %d, injected %u, lookup %u, free %u/%u, "
                  "links %u, used_dirs %u, log '%s'\n",
          rc, (unsigned)g_injected,
          (unsigned)ext4_lookup(&fs, ROOT_INO, "d1"),
          (unsigned)fs.free_blocks, (unsigned)fs.free_inodes,
          (unsigned)links_of(&fs, ROOT_INO), (unsigned)fs.groups[0].used_dirs,
          g_log);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(strstr(g_log, "truncate failed after inode clear") != NULL);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.free_blocks == free_after1 - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.free_blocks == free_after1 - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  /* ---- case 3: a healthy create/unlink still balances --------------------- */
  f = ext4_creat(&fs, ROOT_INO, "f2");
  CHECK(f != 0u);
  CHECK(ext4_write(&fs, f, 0, buf, bs) == (INT64)bs);
  CHECK(fs.free_blocks == free_after1 - 2u);
  rc = ext4_unlink(&fs, ROOT_INO, "f2");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f2") == 0u);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.free_blocks == free_after1 - 1u);

  free(buf);
  fprintf(stderr, "[EXT4-UNLINK-RELEASE] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
