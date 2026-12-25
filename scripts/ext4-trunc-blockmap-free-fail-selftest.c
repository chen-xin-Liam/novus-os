/**
 * Novus OS - ext4 block-map truncate when the allocator refuses a block (host).
 *
 * ext4_inode_truncate() clears the inode and walks the block map, handing
 * every direct pointer, indirect subtree and data block to ext4_free_block().
 * blockmap_free_tree() used to stop at the first refused release and
 * blockmap_walk() returned -1 right there, so every block still named later in
 * the map was stranded as well: one bad bitmap write cost the whole remainder
 * of the file's allocation, not just the refused block. The extent branch was
 * given the same treatment earlier; the classic block-map branch is the
 * ext2/ext3 path and was left behind.
 *
 * The contract here:
 *   - a refused release is recorded, the walk keeps going and the other
 *     blocks of the same map (other direct pointers, later indirect children,
 *     the indirect block itself) are still handed back;
 *   - ext4_inode_truncate() returns -1 when any release was refused, and the
 *     inode is left cleared;
 *   - the refused block stays allocated (a fresh file is not given it) and
 *     the free count survives a remount.
 *
 * The volume is put in block-map mode the same way ext4-blockmap-fail-selftest
 * does it (extents incompat bit cleared before the first file is created).
 * Fault injection keys on the flex group's block bitmap write whose bit for
 * one chosen block is being cleared, so it hits exactly that release.
 *
 * Usage: ext4-trunc-blockmap-free-fail-selftest [--nocsum]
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

static UINT8   *g_medium;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;
static UINT32   g_bs;

static UINT64 g_fail_bmap_blk;
static UINT32 g_fail_bit;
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
  if (g_armed != 0u && g_bs != 0u &&
      sector == g_fail_bmap_blk * (UINT64)(g_bs / 512u) &&
      (UINT64)count * 512u == (UINT64)g_bs) {
    const UINT8 *b = (const UINT8 *)buf;

    /* Only the write that clears this block's bit is refused. */
    if ((b[g_fail_bit / 8u] & (UINT8)(1u << (g_fail_bit % 8u))) == 0u) {
      g_armed = 0u;
      g_injected++;
      return -1;
    }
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

static void fill_pattern(UINT8 *buf, UINT32 len, UINT32 salt) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    buf[i] = (UINT8)((((i ^ (i >> 8) ^ (i >> 16)) * 31u + 7u + salt) & 0xFFu));
  }
}

/* Arrange for the next bitmap write that clears `blk`'s bit to fail. */
static int arm_free_fault(ext4_fs_t *fs, UINT64 blk) {
  UINT32 g;
  UINT32 flex;
  UINT64 base;
  UINT64 bit;

  if (blk < fs->first_data_block || blk >= fs->blocks_count) {
    return -1;
  }
  g = (UINT32)((blk - fs->first_data_block) / fs->blocks_per_group);
  flex = ext4_flex_leader(fs, g);
  if (flex >= fs->group_count) {
    return -1;
  }
  base = (UINT64)flex * fs->blocks_per_group + fs->first_data_block;
  if (blk < base) {
    return -1;
  }
  bit = blk - base;
  if (bit >= (UINT64)fs->block_size * 8u) {
    return -1;
  }
  g_fail_bmap_blk = fs->groups[flex].block_bitmap;
  g_fail_bit = (UINT32)bit;
  g_armed = 1u;
  g_injected = 0u;
  return 0;
}

static int write_blocks(ext4_fs_t *fs, UINT32 ino, UINT32 bs, UINT32 n) {
  UINT8 buf[4096];
  UINT32 i;

  for (i = 0u; i < n; i++) {
    fill_pattern(buf, bs, i + 1u);
    if (ext4_write(fs, ino, (UINT64)i * bs, buf, bs) != (INT64)bs) {
      return -1;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  static UINT8 buf[4096];
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base;
  UINT32    carried = 0u;
  UINT32    ino;
  INT64     rc;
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
  /* Classic block map: no extents feature, so every inode created here uses
   * direct pointers and the indirect trees. */
  fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  bs = (UINT32)fs.block_size;
  g_bs = bs;
  CHECK(bs <= 4096u);
  free_base = fs.free_blocks;
  fprintf(stderr,
          "mounted: %u byte blocks, metadata_csum %u, extents off, free %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base);

  /* ---- case 1: three direct pointers, the first release refused --------- */
  {
    ext4_inode_t in;
    UINT64       victim;
    UINT32       free_full;
    UINT32       after;

    ino = ext4_creat(&fs, ROOT_INO, "b0");
    CHECK(ino != 0u);
    CHECK(write_blocks(&fs, ino, bs, 3u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block) != EXT4_EXTENT_MAGIC);
    CHECK(ext4_rd32(in.i_block + 0u) != 0u);
    CHECK(ext4_rd32(in.i_block + 4u) != 0u);
    CHECK(ext4_rd32(in.i_block + 8u) != 0u);
    victim = ext4_rd32(in.i_block + 0u);
    free_full = fs.free_blocks;
    CHECK(free_full == free_base - 3u);

    CHECK(arm_free_fault(&fs, victim) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 1 (direct pointers): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    after = fs.free_blocks;
    /* The two later direct pointers are still released; only the refused
     * block is stranded. */
    CHECK(after == free_full + 2u);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u);
    CHECK(in.blocks == 0u);
    CHECK(ext4_rd32(in.i_block + 0u) == 0u);

    /* The refused block is still allocated: a fresh file gets other blocks. */
    {
      UINT32 ino2 = ext4_creat(&fs, ROOT_INO, "c0");
      UINT32 k;

      CHECK(ino2 != 0u);
      for (k = 0u; k < 3u; k++) {
        fill_pattern(buf, bs, 0x40u + k);
        CHECK(ext4_write(&fs, ino2, (UINT64)k * bs, buf, bs) == (INT64)bs);
      }
      CHECK(fs.free_blocks == after - 3u);
      memset(&in, 0, sizeof(in));
      CHECK(ext4_inode_read(&fs, ino2, &in) == 0);
      for (k = 0u; k < 12u; k++) {
        CHECK(ext4_rd32(in.i_block + k * 4u) != (UINT32)victim);
      }
      CHECK(ext4_unlink(&fs, ROOT_INO, "c0") == 0);
      CHECK(fs.free_blocks == after);
    }

    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
    CHECK(fs.free_blocks == after);
    CHECK(ext4_lookup(&fs, ROOT_INO, "b0") == ino);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);
    CHECK(ext4_unlink(&fs, ROOT_INO, "b0") == 0);
    CHECK(fs.free_blocks == after);
    carried = 1u;
  }

  /* ---- case 2: single indirect, first child release refused ------------- */
  {
    ext4_inode_t in;
    UINT8       *ind;
    UINT64       indblk;
    UINT64       victim;
    UINT32       free_full;
    UINT32       after;

    ino = ext4_creat(&fs, ROOT_INO, "b1");
    CHECK(ino != 0u);
    CHECK(write_blocks(&fs, ino, bs, 14u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    indblk = ext4_rd32(in.i_block + 12u * 4u);
    CHECK(indblk != 0u);
    free_full = fs.free_blocks;
    CHECK(free_full == free_base - carried - 15u); /* 14 data + 1 indirect */

    ind = (UINT8 *)kmalloc(bs);
    CHECK(ind != NULL);
    if (ind == NULL) {
      return 2;
    }
    CHECK(ext4_blk_read(&fs, indblk, ind) == 0);
    victim = ext4_rd32(ind + 0u);
    CHECK(victim != 0u);
    CHECK(ext4_rd32(ind + 4u) != 0u);
    kfree(ind);

    CHECK(arm_free_fault(&fs, victim) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 2 (indirect child): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    after = fs.free_blocks;
    /* 12 direct blocks, the second indirect child and the indirect block
     * itself are all released; only the refused child is stranded. */
    CHECK(after == free_full + 14u);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);

    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
    CHECK(fs.free_blocks == after);
    CHECK(ext4_unlink(&fs, ROOT_INO, "b1") == 0);
    CHECK(fs.free_blocks == after);
    carried += 1u;
  }

  /* ---- case 3: single indirect block itself refused --------------------- */
  {
    ext4_inode_t in;
    UINT64       indblk;
    UINT32       free_full;
    UINT32       after;

    ino = ext4_creat(&fs, ROOT_INO, "b2");
    CHECK(ino != 0u);
    CHECK(write_blocks(&fs, ino, bs, 14u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    indblk = ext4_rd32(in.i_block + 12u * 4u);
    CHECK(indblk != 0u);
    free_full = fs.free_blocks;
    CHECK(free_full == free_base - carried - 15u);

    CHECK(arm_free_fault(&fs, indblk) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 3 (indirect block): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    after = fs.free_blocks;
    CHECK(after == free_full + 14u); /* all data freed, indirect stranded */
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);

    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
    CHECK(fs.free_blocks == after);
    CHECK(ext4_unlink(&fs, ROOT_INO, "b2") == 0);
    CHECK(fs.free_blocks == after);
  }

  fprintf(stderr, "[EXT4-TRUNCBMFREE] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
