/**
 * Novus OS - ext4 classic block-map file write whose final inode write fails
 * must leave the volume as the old inode describes it (host).
 *
 * ext4_write() on a block-mapped inode publishes each fresh block as it goes:
 * blockmap_link() writes the pointer into an existing indirect block (or
 * allocates the missing levels and writes them) before the inode write at the
 * end carries the new size and i_blocks. If that inode write fails, the old
 * inode on the medium still describes the old map:
 *
 *   - every data block and every fresh indirect block charged to the bitmap
 *     had nothing the published inode reaches: a leak;
 *   - an existing indirect block on the medium already named the new data
 *     blocks, so after the failed write the old map grew stale pointers (the
 *     blocks past i_size) that the bitmap still had allocated.
 *
 * The fix snapshots each existing indirect block before blockmap_link()
 * rewrites it; when the inode write fails it lists the blocks the new
 * in-memory map names, restores the snapshots and returns every block only
 * the new map owned to the bitmap. The write reports -1 with the file as it
 * was.
 *
 * Cases (8 MiB volume, csum and nocsum, extents feature cleared so every inode
 * is a classic block map):
 *   1. empty file, one 16-block write: 12 direct slots plus 4 blocks through
 *      a fresh single-indirect block that is then rewritten in place;
 *   2. a 13-block file (12 direct + block 12 through an existing single-
 *      indirect block), then a 4-block append that rewrites that existing
 *      indirect block in place before the inode write.
 * For every device write of a clean run, one trial loses exactly that write
 * and remounts. Size, data, map, bitmap and block accounting must agree.
 *
 * Usage: ext4-write-blockmap-fail-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES  (8u * 1024u * 1024u)
#define ROOT_INO   2u
#define LOG_MAX    512u
#define C1_BLOCKS  16u
#define C2_PRE     13u
#define C2_APPEND  4u

static UINT8  *g_medium;
static UINT8  *g_snap;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static int    g_log_on;
static UINT32 g_log_n;
static UINT64 g_log_blk[LOG_MAX];

static int    g_armed;
static UINT32 g_wcount;
static UINT32 g_fail1;
static UINT32 g_injected;

static UINT8  g_tmp[4096];
static UINT8  g_tmp2[4096];
static UINT8  g_tmp3[4096];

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
    g_log_n++;
  }
  if (g_armed != 0) {
    g_wcount++;
    if (g_wcount == g_fail1) {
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

/* Mount and force the classic block-map layout: the extents incompat bit is
 * cleared in memory the way an ext2/ext3 volume (or -O ^extent) lacks it, so
 * every inode created or written here is block mapped. */
static int mount_clean(ext4_fs_t *fs) {
  memset(fs, 0, sizeof(*fs));
  if (ext4_mount(fs, &g_dev) != 0) {
    return -1;
  }
  fs->feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  return 0;
}

static void fill_block(UINT8 *dst, UINT32 bs, UINT32 lblk) {
  UINT32 j;

  for (j = 0u; j < bs; j++) {
    dst[j] = (UINT8)((lblk * 97u + j * 13u + ((j >> 8) * 7u) + 0x21u) & 0xFFu);
  }
}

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

/* Count data and pointer blocks of one indirect subtree on the medium. */
static int count_tree(ext4_fs_t *fs, UINT64 blk, UINT32 depth,
                      UINT64 *data, UINT64 *tree) {
  UINT32 i, cnt = fs->block_size / 4u;
  UINT8 *buf;

  if (blk < fs->first_data_block || blk >= fs->blocks_count) {
    return -1;
  }
  if (depth == 0u) {
    (*data)++;
    return 0;
  }
  if (depth > 3u) {
    return -1;
  }
  buf = (depth == 3u) ? g_tmp3 : (depth == 2u ? g_tmp2 : g_tmp);
  (*tree)++;
  if (ext4_blk_read(fs, blk, buf) != 0) {
    return -1;
  }
  for (i = 0u; i < cnt; i++) {
    UINT64 child = ext4_rd32(buf + i * 4u);

    if (child == 0u) {
      continue;
    }
    if (count_tree(fs, child, depth - 1u, data, tree) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Count data and indirect blocks named by the inode on the medium. Returns -1
 * when the inode carries an extent header (the wrong layout). */
static int count_refs(ext4_fs_t *fs, UINT32 ino, UINT64 *data, UINT64 *tree) {
  ext4_inode_t in;
  UINT32 i, depth;
  UINT64 d = 0u, t = 0u;

  *data = 0u;
  *tree = 0u;
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (ext4_rd16(in.i_block) == EXT4_EXTENT_MAGIC) {
    return -1;
  }
  for (i = 0u; i < 12u; i++) {
    if (ext4_rd32(in.i_block + i * 4u) != 0u) {
      d++;
    }
  }
  for (depth = 1u; depth <= 3u; depth++) {
    UINT64 p = ext4_rd32(in.i_block + (12u + depth - 1u) * 4u);

    if (p == 0u) {
      continue;
    }
    if (count_tree(fs, p, depth, &d, &t) != 0) {
      return -1;
    }
  }
  *data = d;
  *tree = t;
  return 0;
}

/* Every data and indirect block the inode maps must have its bitmap bit set. */
static int check_tree_used(ext4_fs_t *fs, UINT64 blk, UINT32 depth) {
  UINT32 i, cnt = fs->block_size / 4u;
  UINT8 *buf;

  if (blk_used(fs, blk) != 1) {
    return -1;
  }
  if (depth == 0u) {
    return 0;
  }
  buf = (depth == 3u) ? g_tmp3 : (depth == 2u ? g_tmp2 : g_tmp);
  if (ext4_blk_read(fs, blk, buf) != 0) {
    return -1;
  }
  for (i = 0u; i < cnt; i++) {
    UINT64 child = ext4_rd32(buf + i * 4u);

    if (child == 0u) {
      continue;
    }
    if (check_tree_used(fs, child, depth - 1u) != 0) {
      return -1;
    }
  }
  return 0;
}

static int mapped_blocks_used(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;
  UINT32 i, depth;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (ext4_rd16(in.i_block) == EXT4_EXTENT_MAGIC) {
    return -1;
  }
  for (i = 0u; i < 12u; i++) {
    UINT64 p = ext4_rd32(in.i_block + i * 4u);

    if (p != 0u && blk_used(fs, p) != 1) {
      return -1;
    }
  }
  for (depth = 1u; depth <= 3u; depth++) {
    UINT64 p = ext4_rd32(in.i_block + (12u + depth - 1u) * 4u);

    if (p != 0u && check_tree_used(fs, p, depth) != 0) {
      return -1;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT8    *pat;
  UINT8    *back;
  UINT32    bs, pre, k, W;
  UINT32    ino_f, ino_s;
  UINT32    free_base;
  UINT64    base_data, base_tree;
  INT64     rc;
  int       detect = 1;
  UINT32    violations = 0, trials = 0, missing_inj = 0;
  UINT32    c1_full = 0, c1_partial = 0, c1_fail = 0;
  UINT32    c2_full = 0, c2_partial = 0, c2_fail = 0;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  g_snap = (UINT8 *)malloc(VOL_BYTES);
  pat = (UINT8 *)malloc(VOL_BYTES / 2u);
  back = (UINT8 *)malloc(VOL_BYTES / 2u);
  if (g_medium == NULL || g_snap == NULL || pat == NULL || back == NULL) {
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
  bs = (UINT32)fs.block_size;
  CHECK(bs == 4096u);
  pre = C2_PRE;

  ino_f = ext4_creat(&fs, ROOT_INO, "f");
  CHECK(ino_f != 0u);
  {
    ext4_inode_t in;

    CHECK(ext4_inode_read(&fs, ino_f, &in) == 0);
    CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
  }
  free_base = fs.free_blocks;
  fprintf(stderr, "mounted: bs=%u ino_f=%u free=%u csum=%u\n",
          (unsigned)bs, (unsigned)ino_f, (unsigned)free_base,
          (unsigned)fs.metadata_csum);

  /* ---- case 1: empty file, 16 fresh blocks in one write ---------------- */
  for (k = 0u; k < C1_BLOCKS; k++) {
    fill_block(pat + k * bs, bs, k);
  }
  memcpy(g_snap, g_medium, VOL_BYTES);

  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  g_log_on = 1;
  g_log_n = 0;
  g_armed = 0;
  g_injected = 0;
  rc = ext4_write(&fs, ino_f, 0, pat, C1_BLOCKS * bs);
  g_log_on = 0;
  CHECK(rc == (INT64)(C1_BLOCKS * bs));
  W = g_log_n;
  CHECK(W >= 2u && W < LOG_MAX);
  fprintf(stderr, "case1 dry write of %u blocks: %u device writes\n",
          (unsigned)C1_BLOCKS, (unsigned)W);

  for (k = 1u; k <= W; k++) {
    UINT64 size, data, tree;
    UINT32 used;
    int good = 1;

    memcpy(g_medium, g_snap, VOL_BYTES);
    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "case1 trial %u: remount before failed\n", (unsigned)k);
      violations++;
      continue;
    }
    g_wcount = 0;
    g_injected = 0;
    g_fail1 = k;
    g_armed = 1;
    rc = ext4_write(&fs, ino_f, 0, pat, C1_BLOCKS * bs);
    g_armed = 0;
    trials++;
    if (g_injected != 1u) {
      missing_inj++;
    }
    ext4_unmount(&fs);
    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "case1 trial %u: remount after failed\n", (unsigned)k);
      violations++;
      continue;
    }
    {
      ext4_inode_t in;

      if (ext4_inode_read(&fs, ino_f, &in) != 0) {
        size = (UINT64)-1;
      } else {
        size = in.size;
      }
    }
    memset(back, 0, C1_BLOCKS * bs);
    if (rc < 0) {
      c1_fail++;
      if (size != 0u) {
        good = 0;
      }
    } else if (rc == (INT64)(C1_BLOCKS * bs)) {
      c1_full++;
      if ((UINT64)rc != size) {
        good = 0;
      }
    } else {
      c1_partial++;
      if (rc <= 0 || (UINT64)rc != size || ((UINT32)rc % bs) != 0u) {
        good = 0;
      }
    }
    if (rc >= 0 && (UINT64)rc == size && size != 0u) {
      if (ext4_read(&fs, ino_f, 0, back, (UINT32)size) != (INT64)size ||
          memcmp(back, pat, (size_t)size) != 0) {
        good = 0;
      }
    }
    if (count_refs(&fs, ino_f, &data, &tree) != 0) {
      data = 0xFFFFFFFFu;
      tree = 0xFFFFFFFFu;
      good = 0;
    }
    used = (free_base >= fs.free_blocks) ? (free_base - fs.free_blocks)
                                         : 0xFFFFFFFFu;
    if (rc < 0) {
      if (data != 0u || tree != 0u || used != 0u) {
        good = 0;
      }
    } else {
      UINT64 nblk = (UINT64)rc / bs;
      UINT64 ntree = (nblk > 12u) ? 1u : 0u;

      if (data != nblk || tree != ntree || used != data + tree) {
        good = 0;
      }
    }
    if (rc >= 0 && mapped_blocks_used(&fs, ino_f) != 0) {
      good = 0;
    }
    if (good == 0) {
      fprintf(stderr,
              "case1 trial %u (lost write %u): rc=%lld size=%llu data=%llu "
              "tree=%llu used=%u free=%u base=%u\n",
              (unsigned)k, (unsigned)k, (long long)rc,
              (unsigned long long)size, (unsigned long long)data,
              (unsigned long long)tree, (unsigned)used,
              (unsigned)fs.free_blocks, (unsigned)free_base);
      violations++;
    }
  }
  fprintf(stderr, "case1: trials=%u full=%u partial=%u fail=%u\n",
          (unsigned)W, (unsigned)c1_full, (unsigned)c1_partial,
          (unsigned)c1_fail);

  /* ---- case 2: existing single-indirect block rewritten in place -------- */
  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  ino_s = ext4_creat(&fs, ROOT_INO, "s");
  CHECK(ino_s != 0u);
  for (k = 0u; k < pre; k++) {
    fill_block(pat + k * bs, bs, k);
  }
  for (k = 0u; k < C2_APPEND; k++) {
    fill_block(pat + (pre + k) * bs, bs, pre + k);
  }
  rc = ext4_write(&fs, ino_s, 0, pat, pre * bs);
  CHECK(rc == (INT64)(pre * bs));
  CHECK(count_refs(&fs, ino_s, &base_data, &base_tree) == 0);
  CHECK(base_data == pre && base_tree == 1u);
  free_base = fs.free_blocks;
  memcpy(g_snap, g_medium, VOL_BYTES);
  fprintf(stderr, "case2 built: pre=%u data=%llu tree=%llu free=%u\n",
          (unsigned)pre, (unsigned long long)base_data,
          (unsigned long long)base_tree, (unsigned)free_base);

  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  g_log_on = 1;
  g_log_n = 0;
  g_armed = 0;
  g_injected = 0;
  rc = ext4_write(&fs, ino_s, (UINT64)pre * bs, pat + pre * bs,
                  C2_APPEND * bs);
  g_log_on = 0;
  CHECK(rc == (INT64)(C2_APPEND * bs));
  W = g_log_n;
  CHECK(W >= 2u && W < LOG_MAX);
  fprintf(stderr, "case2 dry append: %u device writes\n", (unsigned)W);

  for (k = 1u; k <= W; k++) {
    UINT64 size, data, tree;
    UINT32 used;
    int good = 1;
    ext4_inode_t in;

    memcpy(g_medium, g_snap, VOL_BYTES);
    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "case2 trial %u: remount before failed\n", (unsigned)k);
      violations++;
      continue;
    }
    g_wcount = 0;
    g_injected = 0;
    g_fail1 = k;
    g_armed = 1;
    rc = ext4_write(&fs, ino_s, (UINT64)pre * bs, pat + pre * bs,
                    C2_APPEND * bs);
    g_armed = 0;
    trials++;
    if (g_injected != 1u) {
      missing_inj++;
    }
    ext4_unmount(&fs);
    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "case2 trial %u: remount after failed\n", (unsigned)k);
      violations++;
      continue;
    }
    if (ext4_inode_read(&fs, ino_s, &in) != 0) {
      size = (UINT64)-1;
    } else {
      size = in.size;
    }
    if (rc == (INT64)(C2_APPEND * bs)) {
      c2_full++;
      if (size != (UINT64)(pre + C2_APPEND) * bs) {
        good = 0;
      }
    } else if (rc < 0) {
      c2_fail++;
      if (size != (UINT64)pre * bs) {
        good = 0;
      }
    } else {
      c2_partial++;
      if ((UINT64)rc + (UINT64)pre * bs != size ||
          ((UINT32)rc % bs) != 0u) {
        good = 0;
      }
    }
    if (size > 0u && size <= (UINT64)(pre + C2_APPEND) * bs) {
      memset(back, 0, pre * bs + C2_APPEND * bs);
      if (ext4_read(&fs, ino_s, 0, back, (UINT32)size) != (INT64)size ||
          memcmp(back, pat, (size_t)size) != 0) {
        good = 0;
      }
    } else {
      good = 0;
    }
    if (count_refs(&fs, ino_s, &data, &tree) != 0) {
      data = 0xFFFFFFFFu;
      tree = 0xFFFFFFFFu;
      good = 0;
    }
    used = (free_base >= fs.free_blocks) ? (free_base - fs.free_blocks)
                                         : 0xFFFFFFFFu;
    if (rc >= 0) {
      UINT64 nblk = (UINT64)rc / bs;

      /* rc counts the bytes this append landed; the map keeps the 13 blocks
       * already there plus those. The indirect block already existed: only
       * the new data blocks are charged to the bitmap. */
      if (data != base_data + nblk || tree != 1u || used != nblk) {
        good = 0;
      }
    } else if (rc < 0) {
      if (data != base_data || tree != base_tree || used != 0u) {
        good = 0;
      }
    }
    if (rc >= 0 && mapped_blocks_used(&fs, ino_s) != 0) {
      good = 0;
    }
    if (good == 0) {
      fprintf(stderr,
              "case2 trial %u (lost write %u): rc=%lld size=%llu data=%llu "
              "tree=%llu used=%u free=%u base=%u\n",
              (unsigned)k, (unsigned)k, (long long)rc,
              (unsigned long long)size, (unsigned long long)data,
              (unsigned long long)tree, (unsigned)used,
              (unsigned)fs.free_blocks, (unsigned)free_base);
      violations++;
    }
  }
  fprintf(stderr, "case2: trials=%u full=%u partial=%u fail=%u\n",
          (unsigned)W, (unsigned)c2_full, (unsigned)c2_partial,
          (unsigned)c2_fail);

  fprintf(stderr,
          "total: trials=%u violations=%u missing_inj=%u\n",
          (unsigned)trials, (unsigned)violations, (unsigned)missing_inj);
  CHECK(missing_inj == 0u);
  CHECK(c1_full == 0u);
  CHECK(violations == 0u);

  fprintf(stderr, "[EXT4-WRBM] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
