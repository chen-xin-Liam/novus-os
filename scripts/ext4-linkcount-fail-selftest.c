/**
 * Novus OS - ext4 mkdir/unlink whose link-count or directory-count write fails
 * (host).
 *
 * Both paths used to cast the parent's inode write and the group descriptor
 * write to void:
 *
 *   mkdir: after the name was in the parent, the parent's link count was
 *     bumped and written with the result discarded. A failed inode-table write
 *     (a lost sector, a medium that refused it) still returned a live
 *     subdirectory whose parent claimed two links: every `..` in that child is
 *     a link the parent never paid for, and e2fsck reports the over-linked
 *     directory. The group's `used_dirs` had the same hole.
 *
 *   unlink: the empty directory's name was removed first, then the parent's
 *     link count was decremented and written with the result discarded, then
 *     the child was truncated and freed. A failed write still returned 0 with
 *     the parent's on-disk count one too high. A hard link whose link count
 *     write failed returned -1 after the name had already been removed, so the
 *     name was gone while the on-disk count still paid for it.
 *
 * The contract here: the link/directory accounting writes are checked and
 * ordered before the name is published or removed; a failure returns without
 * leaving a half-done change behind (no new name for mkdir, the old name still
 * there for unlink) and the free counters / bitmaps are back where they were,
 * across a remount.
 *
 * Fault injection keys on the physical block holding the inode table record
 * *and* the link-count value the buffer carries, so the new child's own inode
 * write (which lands in the same table block) is not the one that fails.
 *
 * Usage: ext4-linkcount-fail-selftest [--nocsum]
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
static UINT32 g_fail_off;   /* byte offset inside the block, 0xFFFFFFFF = any */
static UINT16 g_fail_val;   /* value the 16-bit field there must carry */
static UINT32 g_armed;
static UINT32 g_injected;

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
  if (g_armed != 0u && sector == g_fail_sector &&
      (UINT64)count * 512u == (UINT64)g_fail_bs &&
      (g_fail_off == 0xFFFFFFFFu ||
       ext4_rd16((const UINT8 *)buf + g_fail_off) == g_fail_val)) {
    /* The device did not store the block and said so. Disarm so the retry
     * after the failed call lands. */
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

/* Byte offset of an inode's record inside its inode-table block. */
static UINT32 inode_within(const ext4_fs_t *fs, UINT32 ino) {
  UINT32 index = (ino - 1u) % fs->inodes_per_group;
  UINT64 off = (UINT64)index * fs->inode_size;

  return (UINT32)(off % fs->block_size);
}

/* Fail the next write of the inode-table block that carries `want_links` in
 * this inode's i_links_count field. */
static void arm_inode_links_fault(ext4_fs_t *fs, UINT32 ino,
                                  UINT16 want_links) {
  UINT64 iblk = ext4_inode_block(fs, ino);
  UINT32 bs = (UINT32)fs->block_size;

  g_fail_sector = iblk * (UINT64)(bs / 512u);
  g_fail_bs = bs;
  g_fail_off = inode_within(fs, ino) + 0x1Au;
  g_fail_val = want_links;
  g_armed = 1u;
  g_injected = 0u;
}

static UINT32 links_of(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0u;
  }
  return in.links;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base, inodes_base, dirs_base, root_links;
  UINT32    d, h;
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
  CHECK(bs <= 4096u);
  free_base = fs.free_blocks;
  inodes_base = fs.free_inodes;
  dirs_base = fs.groups[0].used_dirs;
  root_links = links_of(&fs, ROOT_INO);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, free %u/%u, "
                  "root links %u, used_dirs %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base,
          (unsigned)inodes_base, (unsigned)root_links, (unsigned)dirs_base);

  /* ---- case 1: mkdir, parent link-count write fails ---------------------- */
  arm_inode_links_fault(&fs, ROOT_INO, (UINT16)(root_links + 1u));
  d = ext4_mkdir(&fs, ROOT_INO, "d1");
  fprintf(stderr, "case 1: mkdir -> %u, injected %u, free %u/%u, links %u\n",
          (unsigned)d, (unsigned)g_injected, (unsigned)fs.free_blocks,
          (unsigned)fs.free_inodes, (unsigned)links_of(&fs, ROOT_INO));
  CHECK(g_injected == 1u);
  CHECK(d == 0u);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  /* The same state has to survive a remount: no name, no leaked block or
   * inode, link count and used_dirs untouched. */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  /* Healthy mkdir still works and still pays for the "..". */
  d = ext4_mkdir(&fs, ROOT_INO, "d2");
  CHECK(d != 0u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);

  /* ---- case 2: rmdir, parent link-count write fails ---------------------- */
  arm_inode_links_fault(&fs, ROOT_INO, (UINT16)root_links);
  rc = ext4_unlink(&fs, ROOT_INO, "d2");
  fprintf(stderr, "case 2: rmdir rc %d, injected %u, free %u/%u, links %u, "
                  "used_dirs %u\n",
          rc, (unsigned)g_injected, (unsigned)fs.free_blocks,
          (unsigned)fs.free_inodes, (unsigned)links_of(&fs, ROOT_INO),
          (unsigned)fs.groups[0].used_dirs);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d2") == d);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 1u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 1u);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(links_of(&fs, d) == 2u); /* the child was not half-released */

  /* Healthy retry removes the name, the block and the inode, and releases the
   * parent's link. */
  rc = ext4_unlink(&fs, ROOT_INO, "d2");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d2") == 0u);
  CHECK(links_of(&fs, ROOT_INO) == root_links);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);

  /* ---- case 3: hard-link unlink, inode link-count write fails ----------- */
  h = ext4_creat(&fs, ROOT_INO, "h1");
  CHECK(h != 0u);
  {
    ext4_inode_t in;

    CHECK(ext4_inode_read(&fs, h, &in) == 0);
    in.links = 2u; /* a second name points at this inode */
    CHECK(ext4_inode_write(&fs, h, &in) == 0);
  }
  arm_inode_links_fault(&fs, h, 1u);
  rc = ext4_unlink(&fs, ROOT_INO, "h1");
  fprintf(stderr, "case 3: unlink hard link rc %d, injected %u, lookup %u, "
                  "links %u\n",
          rc, (unsigned)g_injected,
          (unsigned)ext4_lookup(&fs, ROOT_INO, "h1"),
          (unsigned)links_of(&fs, h));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(ext4_lookup(&fs, ROOT_INO, "h1") == h); /* the name is still there */
  CHECK(links_of(&fs, h) == 2u);

  /* Retry once the medium is healthy: the name goes and the count drops by
   * one, leaving the inode alive for its other name. */
  rc = ext4_unlink(&fs, ROOT_INO, "h1");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "h1") == 0u);
  CHECK(links_of(&fs, h) == 1u);

  /* Tidy the surviving inode away by hand (its second name is not on this
   * volume - the test only set the count) and check the bitmaps balance. */
  {
    ext4_inode_t in;

    CHECK(ext4_inode_read(&fs, h, &in) == 0);
    in.links = 0u;
    CHECK(ext4_inode_write(&fs, h, &in) == 0);
  }
  CHECK(ext4_inode_truncate(&fs, h) == 0);
  CHECK(ext4_free_inode(&fs, h) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);

  /* ---- accounting survives a remount ------------------------------------ */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d1") == 0u);
  CHECK(ext4_lookup(&fs, ROOT_INO, "d2") == 0u);
  CHECK(ext4_lookup(&fs, ROOT_INO, "h1") == 0u);

  fprintf(stderr, "[EXT4-LINKCOUNT] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
