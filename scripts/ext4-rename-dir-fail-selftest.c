/**
 * Novus OS - ext4 cross-parent directory rename whose metadata write fails
 * (host).
 *
 * The old order moved the names first, then repointed the child's ".." and
 * adjusted the two parents' link counts. A failed inode write in the second
 * half returned -1 with the directory already under its new name: ".." still
 * pointed at the old parent (or the counts had not followed), so `cd ..`
 * landed in the wrong place and the parent link counts disagreed with the
 * tree. Even a failed ".." write left both names moved and the counts stale.
 *
 * The contract now: the ".." rewrite and the two link-count writes happen
 * before the names move (the ".." block is verified whole up front, so that
 * write cannot half-fail a torn block), and every later failure undoes what
 * was done in reverse order. A failed rename returns -1 with the source name
 * still the only one, ".." still on the old parent and all counters where they
 * were, across a remount. A healthy rename still moves name, ".." and both
 * counts.
 *
 * Usage: ext4-rename-dir-fail-selftest [--nocsum]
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
    /* The device did not store the block and said so. Disarm so the rollback
     * write (or the retry) lands. */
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

/* Fail the next whole-block write to `phys`. */
static void arm_block_fault(ext4_fs_t *fs, UINT64 phys) {
  UINT32 bs = (UINT32)fs->block_size;

  g_fail_sector = phys * (UINT64)(bs / 512u);
  g_fail_bs = bs;
  g_fail_off = 0xFFFFFFFFu;
  g_fail_val = 0u;
  g_armed = 1u;
  g_injected = 0u;
}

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

/* Physical block holding logical block `lblk` of inode `ino`. */
static UINT64 phys_of(ext4_fs_t *fs, UINT32 ino, UINT32 lblk) {
  ext4_inode_t in;
  UINT64       phys = 0;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0u;
  }
  if (ext4_map_block(fs, ino, &in, lblk, &phys) != 1) {
    return 0u;
  }
  return phys;
}

/* Everything a refused rename must leave untouched. */
static void expect_unchanged(ext4_fs_t *fs, UINT32 a, UINT32 b, UINT32 c,
                             UINT32 free_b, UINT32 inodes_b, UINT32 dirs_b) {
  CHECK(ext4_lookup(fs, a, "c") == c);
  CHECK(ext4_lookup(fs, b, "c1") == 0u);
  CHECK(ext4_lookup(fs, c, "..") == a);
  CHECK(links_of(fs, a) == 3u);
  CHECK(links_of(fs, b) == 2u);
  CHECK(fs->free_blocks == free_b);
  CHECK(fs->free_inodes == inodes_b);
  CHECK(fs->groups[0].used_dirs == dirs_b);
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base, inodes_base, dirs_base, root_links;
  UINT32    free_b, inodes_b, dirs_b;
  UINT32    a, b, c;
  UINT64    c_phys, b_phys;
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

  /* root/a/c and root/b */
  a = ext4_mkdir(&fs, ROOT_INO, "a");
  b = ext4_mkdir(&fs, ROOT_INO, "b");
  CHECK(a != 0u && b != 0u && a != b);
  c = ext4_mkdir(&fs, a, "c");
  CHECK(c != 0u && c != a && c != b);
  CHECK(ext4_lookup(&fs, c, "..") == a);
  CHECK(links_of(&fs, a) == 3u);
  CHECK(links_of(&fs, b) == 2u);
  CHECK(links_of(&fs, ROOT_INO) == root_links + 2u);
  CHECK(fs.free_blocks == free_base - 3u);
  CHECK(fs.free_inodes == inodes_base - 3u);
  CHECK(fs.groups[0].used_dirs == dirs_base + 3u);
  free_b = fs.free_blocks;
  inodes_b = fs.free_inodes;
  dirs_b = fs.groups[0].used_dirs;
  c_phys = phys_of(&fs, c, 0);
  b_phys = phys_of(&fs, b, 0);
  CHECK(c_phys != 0u && b_phys != 0u);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, a=%u b=%u c=%u, "
                  "c_phys %llu, b_phys %llu, free %u/%u, used_dirs %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)a, (unsigned)b,
          (unsigned)c, (unsigned long long)c_phys, (unsigned long long)b_phys,
          (unsigned)free_b, (unsigned)inodes_b, (unsigned)dirs_b);

  /* ---- case 1: ".." block write fails ------------------------------------ */
  arm_block_fault(&fs, c_phys);
  rc = ext4_rename(&fs, a, "c", b, "c1");
  fprintf(stderr, "case 1: .. write fails: rc %d, injected %u, a/c %u, b/c1 %u, "
                  ".. %u, links %u/%u, free %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)ext4_lookup(&fs, a, "c"),
          (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, c, ".."), (unsigned)links_of(&fs, a),
          (unsigned)links_of(&fs, b), (unsigned)fs.free_blocks,
          (unsigned)fs.free_inodes);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  expect_unchanged(&fs, a, b, c, free_b, inodes_b, dirs_b);

  /* Refused rename must survive a remount unchanged. */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  expect_unchanged(&fs, a, b, c, free_b, inodes_b, dirs_b);

  /* ---- case 2: old parent's link-count write fails ----------------------- */
  arm_inode_links_fault(&fs, a, 2u);
  rc = ext4_rename(&fs, a, "c", b, "c1");
  fprintf(stderr, "case 2: old parent links fail: rc %d, injected %u, a/c %u, "
                  "b/c1 %u, .. %u, links %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)ext4_lookup(&fs, a, "c"),
          (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, c, ".."), (unsigned)links_of(&fs, a),
          (unsigned)links_of(&fs, b));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  expect_unchanged(&fs, a, b, c, free_b, inodes_b, dirs_b);

  /* ---- case 3: new parent's link-count write fails ----------------------- */
  arm_inode_links_fault(&fs, b, 3u);
  rc = ext4_rename(&fs, a, "c", b, "c1");
  fprintf(stderr, "case 3: new parent links fail: rc %d, injected %u, a/c %u, "
                  "b/c1 %u, .. %u, links %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)ext4_lookup(&fs, a, "c"),
          (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, c, ".."), (unsigned)links_of(&fs, a),
          (unsigned)links_of(&fs, b));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  expect_unchanged(&fs, a, b, c, free_b, inodes_b, dirs_b);

  /* ---- case 4: inserting the new name fails ------------------------------ */
  arm_block_fault(&fs, b_phys);
  rc = ext4_rename(&fs, a, "c", b, "c1");
  fprintf(stderr, "case 4: new name insert fails: rc %d, injected %u, a/c %u, "
                  "b/c1 %u, .. %u, links %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)ext4_lookup(&fs, a, "c"),
          (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, c, ".."), (unsigned)links_of(&fs, a),
          (unsigned)links_of(&fs, b));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  expect_unchanged(&fs, a, b, c, free_b, inodes_b, dirs_b);

  /* ---- case 5: healthy rename moves name, ".." and both counts ----------- */
  rc = ext4_rename(&fs, a, "c", b, "c1");
  fprintf(stderr, "case 5: healthy rename: rc %d, a/c %u, b/c1 %u, .. %u, "
                  "links %u/%u\n",
          rc, (unsigned)ext4_lookup(&fs, a, "c"),
          (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, c, ".."), (unsigned)links_of(&fs, a),
          (unsigned)links_of(&fs, b));
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, a, "c") == 0u);
  CHECK(ext4_lookup(&fs, b, "c1") == c);
  CHECK(ext4_lookup(&fs, c, "..") == b);
  CHECK(links_of(&fs, a) == 2u);
  CHECK(links_of(&fs, b) == 3u);
  CHECK(fs.free_blocks == free_b);
  CHECK(fs.free_inodes == inodes_b);
  CHECK(fs.groups[0].used_dirs == dirs_b);

  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, a, "c") == 0u);
  CHECK(ext4_lookup(&fs, b, "c1") == c);
  CHECK(ext4_lookup(&fs, c, "..") == b);
  CHECK(links_of(&fs, a) == 2u);
  CHECK(links_of(&fs, b) == 3u);
  CHECK(fs.free_blocks == free_b);

  /* ---- case 6: same-parent rename whose insert write fails ---------------- */
  arm_block_fault(&fs, b_phys);
  rc = ext4_rename(&fs, b, "c1", b, "c2");
  fprintf(stderr, "case 6: same-parent insert fails: rc %d, injected %u, "
                  "b/c1 %u, b/c2 %u\n",
          rc, (unsigned)g_injected, (unsigned)ext4_lookup(&fs, b, "c1"),
          (unsigned)ext4_lookup(&fs, b, "c2"));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(ext4_lookup(&fs, b, "c1") == c);
  CHECK(ext4_lookup(&fs, b, "c2") == 0u);
  CHECK(ext4_lookup(&fs, c, "..") == b);
  CHECK(links_of(&fs, b) == 3u);

  /* Healthy same-parent rename still works. */
  rc = ext4_rename(&fs, b, "c1", b, "c2");
  CHECK(rc == 0);
  CHECK(ext4_lookup(&fs, b, "c1") == 0u);
  CHECK(ext4_lookup(&fs, b, "c2") == c);

  /* ---- tidy up: every block, inode and count comes back ------------------ */
  CHECK(ext4_unlink(&fs, b, "c2") == 0);
  CHECK(ext4_unlink(&fs, ROOT_INO, "b") == 0);
  CHECK(ext4_unlink(&fs, ROOT_INO, "a") == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].used_dirs == dirs_base);
  CHECK(links_of(&fs, ROOT_INO) == root_links);

  fprintf(stderr, "[EXT4-RENAME-DIR_FAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
