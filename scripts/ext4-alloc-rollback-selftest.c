/**
 * Novus OS - ext4 allocation whose descriptor or superblock write fails (host).
 *
 * ext4_alloc_block/ext4_free_block/ext4_alloc_inode/ext4_free_inode write the
 * bitmap block first and then the group descriptor (and the superblock) that
 * names the new bit and carries its crc32c. The descriptor writes used to be
 * cast to void and the call still returned success:
 *
 *   - on a metadata_csum volume the on-disk bitmap then held a bit whose
 *     descriptor still carried the old checksum. Every later alloc or free in
 *     the group refused that bitmap as torn ("bitmap checksum mismatch ...
 *     refusing to allocate/freeing refused"), so one lost descriptor write
 *     turned the group - on an 8 MiB system volume the only group - unusable
 *     across a remount, while the free counters had already moved;
 *   - the superblock write was discarded the same way, leaving its free
 *     count one ahead of the descriptor and the bitmap.
 *
 * The contract here: a failed descriptor or superblock write makes the alloc
 * or free return -1, puts the bit, the in-memory descriptors and the counters
 * back, and leaves the bitmap block on the medium identical to what it was
 * before the call. The volume must still mount, allocate and free afterwards.
 *
 * Fault injection keys on the written sector, the byte count, and a 16-bit
 * field offset/value so only the descriptor (or superblock) write fails and
 * the bitmap write just before it lands.
 *
 * Usage: ext4-alloc-rollback-selftest [--nocsum]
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

/* Not in ext4_int.h; volume.c exports it so the descriptor table can be found. */
UINT64 ext4_gd_table_block(const ext4_fs_t *fs);

#define VOL_BYTES (8u * 1024u * 1024u)

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static UINT64 g_fail_sector;
static UINT32 g_fail_bytes;
static UINT32 g_fail_off;
static UINT16 g_fail_val;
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
      (UINT64)count * 512u == (UINT64)g_fail_bytes &&
      ext4_rd16((const UINT8 *)buf + g_fail_off) == g_fail_val) {
    /* The device did not store the block and said so. Disarm so the rollback
     * writes that follow land. */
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

/* Fail the next write of `bytes` at `sector` whose 16-bit field at `off`
 * carries `val`. */
static void arm_write(UINT64 sector, UINT32 bytes, UINT32 off, UINT16 val) {
  g_fail_sector = sector;
  g_fail_bytes = bytes;
  g_fail_off = off;
  g_fail_val = val;
  g_armed = 1u;
  g_injected = 0u;
}

static int remount(ext4_fs_t *fs) {
  ext4_unmount(fs);
  memset(fs, 0, sizeof(*fs));
  return ext4_mount(fs, &g_dev);
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base, inodes_base;
  UINT64    gd_blk, bmap_blk, imap_blk;
  UINT64    gd_sector;
  UINT8    *snap_bmap = NULL;
  UINT8    *snap_imap = NULL;
  UINT8    *cur = NULL;
  UINT8    *snap2 = NULL;
  UINT64    blk;
  UINT32    ino;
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
  free_base = fs.free_blocks;
  inodes_base = fs.free_inodes;
  gd_blk = ext4_gd_table_block(&fs);
  gd_sector = gd_blk * (UINT64)(bs / 512u);
  bmap_blk = fs.groups[0].block_bitmap;
  imap_blk = fs.groups[0].inode_bitmap;
  snap_bmap = (UINT8 *)calloc(1, bs);
  snap_imap = (UINT8 *)calloc(1, bs);
  cur = (UINT8 *)calloc(1, bs);
  snap2 = (UINT8 *)calloc(1, bs);
  if (snap_bmap == NULL || snap_imap == NULL || cur == NULL || snap2 == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  CHECK(ext4_blk_read(&fs, bmap_blk, snap_bmap) == 0);
  CHECK(ext4_blk_read(&fs, imap_blk, snap_imap) == 0);
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, gd blk %llu, "
                  "bmap %llu, imap %llu, free %u, free inodes %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned long long)gd_blk,
          (unsigned long long)bmap_blk, (unsigned long long)imap_blk,
          (unsigned)free_base, (unsigned)inodes_base);

  /* ---- case 1: block alloc, group descriptor write fails ------------------ */
  arm_write(gd_sector, bs, 0x0Cu, (UINT16)(free_base - 1u));
  blk = 0;
  rc = ext4_alloc_block(&fs, &blk);
  fprintf(stderr, "case 1: alloc block, descriptor fails: rc %d, injected %u, "
                  "blk %llu, free %u/%u\n",
          rc, (unsigned)g_injected, (unsigned long long)blk,
          (unsigned)fs.free_blocks, (unsigned)fs.groups[0].free_blocks);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);
  CHECK(ext4_blk_read(&fs, bmap_blk, cur) == 0 &&
        memcmp(cur, snap_bmap, (size_t)bs) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);
  CHECK(ext4_blk_read(&fs, bmap_blk, cur) == 0 &&
        memcmp(cur, snap_bmap, (size_t)bs) == 0);

  /* ---- case 2: block alloc, superblock write fails ------------------------ */
  arm_write(EXT4_SUPER_OFFSET / BLKDEV_SECTOR_SIZE, EXT4_SUPER_SIZE, 0x0Cu,
            (UINT16)(free_base - 1u));
  blk = 0;
  rc = ext4_alloc_block(&fs, &blk);
  fprintf(stderr, "case 2: alloc block, superblock fails: rc %d, injected %u, "
                  "blk %llu, free %u/%u, sb %u\n",
          rc, (unsigned)g_injected, (unsigned long long)blk,
          (unsigned)fs.free_blocks, (unsigned)fs.groups[0].free_blocks,
          (unsigned)ext4_rd32(g_medium + EXT4_SUPER_OFFSET + 0x0Cu));
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);
  CHECK(ext4_rd32(g_medium + EXT4_SUPER_OFFSET + 0x0Cu) == free_base);
  CHECK(ext4_blk_read(&fs, bmap_blk, cur) == 0 &&
        memcmp(cur, snap_bmap, (size_t)bs) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);

  /* ---- case 3: block free, group descriptor write fails ------------------- */
  blk = 0;
  CHECK(ext4_alloc_block(&fs, &blk) == 0);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.groups[0].free_blocks == free_base - 1u);
  CHECK(ext4_blk_read(&fs, bmap_blk, snap2) == 0);
  arm_write(gd_sector, bs, 0x0Cu, (UINT16)free_base);
  rc = ext4_free_block(&fs, blk);
  fprintf(stderr, "case 3: free block, descriptor fails: rc %d, injected %u, "
                  "free %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)fs.free_blocks,
          (unsigned)fs.groups[0].free_blocks);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.groups[0].free_blocks == free_base - 1u);
  CHECK(ext4_blk_read(&fs, bmap_blk, cur) == 0 &&
        memcmp(cur, snap2, (size_t)bs) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.groups[0].free_blocks == free_base - 1u);
  CHECK(ext4_free_block(&fs, blk) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);
  CHECK(ext4_blk_read(&fs, bmap_blk, cur) == 0 &&
        memcmp(cur, snap_bmap, (size_t)bs) == 0);

  /* ---- case 4: inode alloc, group descriptor write fails ------------------ */
  arm_write(gd_sector, bs, 0x0Eu, (UINT16)(inodes_base - 1u));
  ino = 0;
  rc = ext4_alloc_inode(&fs, &ino);
  fprintf(stderr, "case 4: alloc inode, descriptor fails: rc %d, injected %u, "
                  "ino %u, free inodes %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)ino,
          (unsigned)fs.free_inodes, (unsigned)fs.groups[0].free_inodes);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].free_inodes == inodes_base);
  CHECK(ext4_blk_read(&fs, imap_blk, cur) == 0 &&
        memcmp(cur, snap_imap, (size_t)bs) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].free_inodes == inodes_base);

  /* ---- case 5: inode free, group descriptor write fails ------------------- */
  ino = 0;
  CHECK(ext4_alloc_inode(&fs, &ino) == 0 && ino != 0u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(ext4_blk_read(&fs, imap_blk, snap2) == 0);
  arm_write(gd_sector, bs, 0x0Eu, (UINT16)inodes_base);
  rc = ext4_free_inode(&fs, ino);
  fprintf(stderr, "case 5: free inode, descriptor fails: rc %d, injected %u, "
                  "free inodes %u/%u\n",
          rc, (unsigned)g_injected, (unsigned)fs.free_inodes,
          (unsigned)fs.groups[0].free_inodes);
  CHECK(g_injected == 1u);
  CHECK(rc == -1);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(fs.groups[0].free_inodes == inodes_base - 1u);
  CHECK(ext4_blk_read(&fs, imap_blk, cur) == 0 &&
        memcmp(cur, snap2, (size_t)bs) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(ext4_free_inode(&fs, ino) == 0);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].free_inodes == inodes_base);
  CHECK(ext4_blk_read(&fs, imap_blk, cur) == 0 &&
        memcmp(cur, snap_imap, (size_t)bs) == 0);

  /* ---- case 6: after all of that the volume still allocates and frees ----- */
  blk = 0;
  ino = 0;
  CHECK(ext4_alloc_block(&fs, &blk) == 0);
  CHECK(ext4_alloc_inode(&fs, &ino) == 0 && ino != 0u);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_base - 1u);
  CHECK(fs.groups[0].free_blocks == free_base - 1u);
  CHECK(fs.free_inodes == inodes_base - 1u);
  CHECK(ext4_free_block(&fs, blk) == 0);
  CHECK(ext4_free_inode(&fs, ino) == 0);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(fs.groups[0].free_blocks == free_base);
  CHECK(fs.free_inodes == inodes_base);
  CHECK(fs.groups[0].free_inodes == inodes_base);

  fprintf(stderr, "[EXT4-ALLOC-ROLLBACK] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
