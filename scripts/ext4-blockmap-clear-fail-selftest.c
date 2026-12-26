/**
 * Novus OS - ext4 block map: a pointer rollback that could not clear its slot
 * must not free the block the slot still names (host).
 *
 * When a classic block map grows into its depth-2 tree, blockmap_hook()
 * rewrites the existing leaf block (adding a data pointer) and then the
 * existing root block (which already points at that leaf). If that second
 * write fails, the fail path puts the leaf slot back to zero and returns the
 * caller's data block to the bitmap. That clear write is itself a disk write,
 * and the old code cast it to void: when it too failed, the leaf on the medium
 * kept naming the data block while the bitmap handed the block out again - the
 * live map of "big" pointed at a free block, so the next allocation could take
 * it and two files would share a block. The data block's own write succeeded
 * earlier, so the contents are real, but the bitmap bit is zero.
 *
 * The fix: after the clear attempts, walk which blocks are still reachable
 * from a slot that could not be cleared and leave them allocated (a leak).
 * When the caller's block is one of them, blockmap_link() answers -2 so the
 * caller does not free it either.
 *
 * The fixture writes a block-mapped file up to the first depth-2 logical block
 * (12 + block_size/4), so the leaf block L1 and root block R exist; the next
 * block (target) takes the failing path. A dry run records the write sequence
 * to find the index of the root rewrite; the trial then fails that write and
 * the clear write that follows it. After a remount the medium is checked:
 * every mapped data block of "big" has its bitmap bit set, and the target
 * block - if the map still names it - must be allocated.
 *
 * Usage: ext4-blockmap-clear-fail-selftest [--nocsum]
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
#define LOG_MAX   64u

static UINT8  *g_medium;
static UINT8  *g_snap;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static int    g_log_on;
static UINT32 g_log_n;
static UINT64 g_log_blk[LOG_MAX];
static UINT32 g_log_bytes[LOG_MAX];

static int    g_armed;
static UINT32 g_wcount;
static UINT32 g_fail1, g_fail2;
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
  if (g_log_on != 0 && g_log_n < LOG_MAX) {
    g_log_blk[g_log_n] = sector / 8u;
    g_log_bytes[g_log_n] = (UINT32)count * 512u;
    g_log_n++;
  }
  if (g_armed != 0) {
    g_wcount++;
    if (g_wcount == g_fail1 || (g_fail2 != 0u && g_wcount == g_fail2)) {
      /* The device took the request and lost it: the sector is untouched. */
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

static void fill_block(UINT8 *buf, UINT32 bs, UINT32 lblk) {
  UINT32 j;

  for (j = 0; j < bs; j++) {
    buf[j] = (UINT8)(((lblk * 131u) + j * 7u + (j >> 8)) & 0xFFu);
  }
}

/* Is the bitmap bit for `blk` set? 1 = allocated, 0 = free, -1 = unreadable. */
static int blk_used(ext4_fs_t *fs, UINT64 blk) {
  UINT8  bitmap[4096];
  UINT32 g, flex, i;
  UINT64 base;

  if (blk < fs->first_data_block) {
    return -1;
  }
  g = (UINT32)((blk - fs->first_data_block) / fs->blocks_per_group);
  if (g >= fs->group_count) {
    return -1;
  }
  flex = ext4_flex_leader(fs, g);
  base = (UINT64)flex * fs->blocks_per_group + fs->first_data_block;
  if (blk < base) {
    return -1;
  }
  i = (UINT32)(blk - base);
  if (i >= fs->block_size * 8u) {
    return -1;
  }
  if (ext4_blk_read(fs, fs->groups[flex].block_bitmap, bitmap) != 0) {
    return -1;
  }
  return ((bitmap[i / 8u] & (UINT8)(1u << (i % 8u))) != 0u) ? 1 : 0;
}

static int mount_clean(ext4_fs_t *fs) {
  memset(fs, 0, sizeof(*fs));
  if (ext4_mount(fs, &g_dev) != 0) {
    return -1;
  }
  fs->feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  return 0;
}

int main(int argc, char **argv) {
  ext4_fs_t    fs;
  ext4_inode_t in;
  UINT8       *buf;
  UINT8       *rblk;
  UINT8       *rbuf;
  UINT32 bs, n, first_d2, target;
  UINT32 ino;
  UINT64 R, L1, phys;
  UINT32 i, pos_r;
  int    rc;
  int    detect = 1;
  int    bad_maps, bad_bits, dangling, used, map_rc;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  g_snap = (UINT8 *)malloc(VOL_BYTES);
  buf = (UINT8 *)malloc(4096u);
  rblk = (UINT8 *)malloc(4096u);
  rbuf = (UINT8 *)malloc(4096u);
  if (g_medium == NULL || g_snap == NULL || buf == NULL || rblk == NULL ||
      rbuf == NULL) {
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
  fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  bs = fs.block_size;
  CHECK(bs == 4096u);
  n = bs / 4u;
  first_d2 = 12u + n;   /* first logical block under the depth-2 root */
  target = first_d2 + 1u; /* same root and leaf, next leaf slot */
  CHECK(fs.free_blocks > target + 16u);
  fprintf(stderr,
          "mounted: bs=%u n=%u first_d2=%u target=%u free=%u csum=%u\n",
          (unsigned)bs, (unsigned)n, (unsigned)first_d2, (unsigned)target,
          (unsigned)fs.free_blocks, (unsigned)fs.metadata_csum);

  /* ---- build a block-mapped file whose map has R -> L1, L1[0] mapped ---- */
  ino = ext4_creat(&fs, ROOT_INO, "big");
  CHECK(ino != 0u);
  rc = 1;
  for (i = 0; i <= first_d2; i++) {
    fill_block(buf, bs, i);
    if (ext4_write(&fs, ino, (UINT64)i * bs, buf, bs) != (INT64)bs) {
      rc = 0;
      break;
    }
  }
  CHECK(rc == 1);
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == (UINT64)(first_d2 + 1u) * bs);
  CHECK(ext4_rd16(in.i_block) != EXT4_EXTENT_MAGIC);
  R = ext4_rd32(in.i_block + 13u * 4u);
  CHECK(R != 0u);
  CHECK(ext4_blk_read(&fs, R, rblk) == 0);
  L1 = ext4_rd32(rblk + 0);
  CHECK(L1 != 0u && L1 != R);
  fprintf(stderr, "map: R=%llu L1=%llu\n", (unsigned long long)R,
          (unsigned long long)L1);

  memcpy(g_snap, g_medium, VOL_BYTES);

  /* ---- dry run: record the write sequence of the target block write ---- */
  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  fill_block(buf, bs, target);
  g_log_on = 1;
  g_log_n = 0;
  g_armed = 0;
  g_injected = 0;
  rc = (int)ext4_write(&fs, ino, (UINT64)target * bs, buf, bs);
  g_log_on = 0;
  CHECK(rc == (INT64)bs);
  pos_r = 0;
  for (i = 0; i < g_log_n; i++) {
    fprintf(stderr, "  write %u: block %llu (%u bytes)\n", (unsigned)(i + 1u),
            (unsigned long long)g_log_blk[i], (unsigned)g_log_bytes[i]);
    if (g_log_bytes[i] == bs && g_log_blk[i] == R) {
      pos_r = i + 1u;
    }
  }
  CHECK(pos_r != 0u);

  /* ---- trial: the root rewrite and the clear write after it both fail --- */
  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  fill_block(buf, bs, target);
  g_wcount = 0;
  g_injected = 0;
  g_fail1 = pos_r;
  g_fail2 = pos_r + 1u;
  g_armed = 1;
  rc = (int)ext4_write(&fs, ino, (UINT64)target * bs, buf, bs);
  g_armed = 0;
  fprintf(stderr, "trial: write returned %d, injected %u (fail #%u, #%u)\n",
          rc, (unsigned)g_injected, (unsigned)g_fail1, (unsigned)g_fail2);
  CHECK(rc == -1);
  CHECK(g_injected == 2u);

  ext4_unmount(&fs);
  CHECK(mount_clean(&fs) == 0);
  CHECK(ext4_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == (UINT64)(first_d2 + 1u) * bs);

  bad_maps = 0;
  bad_bits = 0;
  for (i = 0; i <= first_d2; i++) {
    phys = 0;
    if (ext4_map_block(&fs, ino, &in, i, &phys) != 1 || phys == 0u) {
      bad_maps++;
      continue;
    }
    if (blk_used(&fs, phys) != 1) {
      bad_bits++;
    }
  }
  CHECK(bad_maps == 0);
  CHECK(bad_bits == 0);
  /* Data that was already on the medium reads back unchanged. */
  fill_block(rbuf, bs, first_d2);
  memset(rblk, 0, bs);
  CHECK(ext4_read(&fs, ino, (UINT64)first_d2 * bs, rblk, bs) == (INT64)bs);
  CHECK(memcmp(rblk, rbuf, bs) == 0);

  phys = 0;
  map_rc = ext4_map_block(&fs, ino, &in, target, &phys);
  used = (phys != 0u) ? blk_used(&fs, phys) : -1;
  dangling = (map_rc == 1 && phys != 0u && used == 0) ? 1 : 0;
  fprintf(stderr,
          "trial on medium: target map_rc=%d phys=%llu used=%d dangling=%d\n",
          map_rc, (unsigned long long)phys, used, dangling);
  /* The map on the medium must never name a block the bitmap says is free. */
  CHECK(dangling == 0);
  if (map_rc == 1 && phys != 0u) {
    CHECK(used == 1); /* kept (leaked) rather than handed to the next owner */
  }

  fprintf(stderr, "[EXT4-BMCLEAR] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
