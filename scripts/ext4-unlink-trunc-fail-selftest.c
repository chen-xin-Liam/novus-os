/**
 * Novus OS - ext4 unlink/rmdir whose truncate is refused (host).
 *
 * A last-link unlink drops the name first, then calls ext4_inode_truncate()
 * and ext4_free_inode(). ext4_inode_truncate() clears the inode before
 * releasing anything, and that inode-table write can fail. The name had
 * already been folded away, so the failure left a live inode with its data
 * blocks still charged to the bitmap and no name pointing at it at all: an
 * orphan that no lookup could reach and no later unlink could reclaim, while
 * the caller only saw -1. For an empty directory the parent had also lost a
 * link and the group a used_dirs count for a directory that no longer had a
 * name.
 *
 * Contract tested here: when the truncate's inode write is refused, unlink
 * returns -1, the parent block is put back byte for byte from a snapshot (the
 * name and its lookup work again, data still reads back), the parent link
 * count / group used_dirs are restored for a directory, and the counters
 * survive a remount. A retry with the medium healthy then unlinks cleanly.
 *
 * Fault injection keys on the removed inode's inode-table block and only
 * fires on the write whose copy of that inode has i_size_lo == 0 - the clear
 * written by ext4_inode_truncate(). The parent's link update earlier in
 * rmdir leaves the child's slot untouched, so it does not match.
 *
 * Usage: ext4-unlink-trunc-fail-selftest [--nocsum]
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
static UINT32 g_fail_off;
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
      (UINT64)count * 512u == (UINT64)g_fail_bs &&
      ext4_rd32((const UINT8 *)buf + g_fail_off + 4u) == 0u) {
    /* The device refused the inode-table clear and said so. Disarm so the
     * retry after the failed call lands. */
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

/* Fail the next write of the inode-table block holding `ino` that carries a
 * cleared copy of that inode (i_size_lo == 0). */
static void arm_trunc_fault(ext4_fs_t *fs, UINT32 ino) {
  UINT32 bs = (UINT32)fs->block_size;
  UINT32 off = (UINT32)(((ino - 1u) * fs->inode_size) % bs);

  g_fail_sector = ext4_inode_block(fs, ino) * (UINT64)(bs / 512u);
  g_fail_bs = bs;
  g_fail_off = off;
  g_armed = 1u;
  g_injected = 0u;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base, inodes_base, dirs_base, root_links;
  UINT32    f, d, i;
  UINT8    *buf;
  UINT8    *back;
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
                  "root links %u, used_dirs %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base,
          (unsigned)inodes_base, (unsigned)root_links, (unsigned)dirs_base);

  buf = (UINT8 *)calloc(1, (size_t)bs * 3u);
  back = (UINT8 *)calloc(1, (size_t)bs * 3u);
  if (buf == NULL || back == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  for (i = 0u; i < bs * 3u; i++) {
    buf[i] = (UINT8)((i * 37u + 11u) & 0xFFu);
  }

  /* ---- case 1: unlink a 3-block file, truncate's inode clear fails ------- */
  f = ext4_creat(&fs, ROOT_INO, "f1");
  CHECK(f != 0u);
  CHECK(ext4_write(&fs, f, 0, buf, bs * 3u) == (INT64)(bs * 3u));
  CHECK(fs.free_blocks == free_base - 3u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  log_clear();
  arm_trunc_fault(&fs, f);
  rc = ext4_unlink(&fs, ROOT_INO, "f1");
  fprintf(stderr, "case 1: unlink rc %d, injected %u, lookup %u, free %u/%u, "
                  "log '%s'\n",
          rc, (unsigned)g_injected,
          (unsigned)ext4_lookup(&fs, ROOT_INO, "f1"),
          (unsigned)fs.free_blocks, (unsigned)fs.free_inodes, g_log);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(strstr(g_log, "truncate failed; restoring name") != NULL);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == f);
  CHECK(fs.free_blocks == free_base - 3u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  memset(back, 0, (size_t)bs * 3u);
  CHECK(ext4_read(&fs, f, 0, back, bs * 3u) == (INT64)(bs * 3u));
  CHECK(memcmp(back, buf, (size_t)bs * 3u) == 0);

  /* The restored name and the whole accounting survive a remount. */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == f);
  CHECK(fs.free_blocks == free_base - 3u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  memset(back, 0, (size_t)bs * 3u);
  CHECK(ext4_read(&fs, f, 0, back, bs * 3u) == (INT64)(bs * 3u));
  CHECK(memcmp(back, buf, (size_t)bs * 3u) == 0);

  /* A healthy retry unlinks and releases everything. */
  rc = ext4_unlink(&fs, ROOT_INO, "f1");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == 0u);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);

  /* ---- case 2: rmdir an empty directory, inode clear fails --------------- */
  d = ext4_mkdir(&fs, ROOT_INO, "d1");
  CHECK(d != 0u);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);
  log_clear();
  arm_trunc_fault(&fs, d);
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
  CHECK(strstr(g_log, "truncate failed; restoring name") != NULL);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == d);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);

  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == d);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);

  rc = ext4_unlink(&fs, ROOT_INO, "d1");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  free(buf);
  free(back);
  fprintf(stderr, "[EXT4-UNLINK-TRUNC] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
