/**
 * Novus OS - ext4 file write whose final inode write fails must leave the
 * volume as the old inode describes it (host).
 *
 * ext4_write() maps fresh blocks as it goes and writes the inode once at the
 * end to publish the new size, block count and map. If that inode write fails,
 * the inode on the medium still describes the old map:
 *
 *   - every data block the write allocated (and any promoted/split leaf block)
 *     stayed charged to the bitmap with nothing naming it: a leak;
 *   - on a depth-1 leaf split the old leaf had already been trimmed on the
 *     medium and the fresh leaf written before the inode root was updated. The
 *     lost inode write left the old root pointing at the trimmed old leaf, so
 *     every extent that had moved into the fresh leaf was gone from the file:
 *     existing data read back as holes.
 *
 * The fix snapshots the leaves the write is about to rewrite and lists the
 * blocks the new in-memory tree owns that the old tree does not; when the
 * inode write fails the snapshots go back first and then the listed blocks
 * return to the bitmap. The write reports -1 with the file exactly as it was.
 *
 * Cases (8 MiB volume, csum and nocsum):
 *   1. empty file, one 8-block write: all eight blocks are fresh (root fills,
 *      the fifth block promotes the root to a depth-1 leaf, the leaf is then
 *      rewritten in place);
 *   2. a file whose depth-1 leaf holds every slot ((block_size-12)/12 = 340
 *      extents), then a one-block append that forces a leaf split and trims
 *      the old leaf before the inode write.
 * For every device write of a clean run, one trial loses exactly that write
 * and remounts. The file's size, data, extent map and the bitmap accounting
 * must agree: whatever the write reports is what landed, nothing leaks.
 *
 * Usage: ext4-write-inode-fail-selftest [--nocsum]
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
#define LOG_MAX   256u
#define C1_BLOCKS 8u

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

static int mount_clean(ext4_fs_t *fs) {
  memset(fs, 0, sizeof(*fs));
  return ext4_mount(fs, &g_dev);
}

static UINT64 idx_block(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

static void fill_block(UINT8 *dst, UINT32 bs, UINT32 lblk) {
  UINT32 j;

  for (j = 0u; j < bs; j++) {
    dst[j] = (UINT8)((lblk * 97u + j * 13u + ((j >> 8) * 7u) + 0x21u) & 0xFFu);
  }
}

/* Count data blocks and extent-tree blocks named by the inode on the medium.
 * Returns -1 when the tree cannot be read as a depth 0..2 extent tree. */
static int count_refs(ext4_fs_t *fs, UINT32 ino, UINT64 *data, UINT64 *tree) {
  ext4_inode_t in;
  const UINT8 *root;
  UINT32 depth, entries, i, leaf_max;
  UINT64 d = 0u, t = 0u;

  *data = 0u;
  *tree = 0u;
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  root = in.i_block;
  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    return -1;
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  leaf_max = (fs->block_size - 12u) / 12u;
  if (depth > 2u || entries > EXT4_EXTENTS_PER_LEAF) {
    return -1;
  }
  if (depth == 0u) {
    for (i = 0u; i < entries; i++) {
      const UINT8 *e = root + 12u + i * 12u;
      UINT32 raw = ext4_rd16(e + 4);
      d += (raw > 32768u) ? (UINT64)(raw & 0x7FFFu) : (UINT64)raw;
    }
    *data = d;
    return 0;
  }
  for (i = 0u; i < entries; i++) {
    UINT64 child = idx_block(root + 12u + i * 12u);

    t++;
    if (ext4_blk_read(fs, child, g_tmp) != 0 ||
        ext4_rd16(g_tmp) != EXT4_EXTENT_MAGIC) {
      return -1;
    }
    if (depth == 1u) {
      UINT32 le = ext4_rd16(g_tmp + 2), j;

      if (ext4_rd16(g_tmp + 6) != 0u || le > leaf_max) {
        return -1;
      }
      for (j = 0u; j < le; j++) {
        UINT32 raw = ext4_rd16(g_tmp + 12u + j * 12u + 4);

        d += (raw > 32768u) ? (UINT64)(raw & 0x7FFFu) : (UINT64)raw;
      }
    } else {
      UINT32 me = ext4_rd16(g_tmp + 2), j;

      if (ext4_rd16(g_tmp + 6) != 1u || me > leaf_max) {
        return -1;
      }
      memcpy(g_tmp2, g_tmp, fs->block_size);
      for (j = 0u; j < me; j++) {
        UINT64 gc = idx_block(g_tmp2 + 12u + j * 12u);
        UINT32 le, q;

        t++;
        if (ext4_blk_read(fs, gc, g_tmp) != 0 ||
            ext4_rd16(g_tmp) != EXT4_EXTENT_MAGIC ||
            ext4_rd16(g_tmp + 6) != 0u) {
          return -1;
        }
        le = ext4_rd16(g_tmp + 2);
        if (le > leaf_max) {
          return -1;
        }
        for (q = 0u; q < le; q++) {
          UINT32 raw = ext4_rd16(g_tmp + 12u + q * 12u + 4);

          d += (raw > 32768u) ? (UINT64)(raw & 0x7FFFu) : (UINT64)raw;
        }
      }
    }
  }
  *data = d;
  *tree = t;
  return 0;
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

/* Every data block the inode maps must still have its bitmap bit set. */
static int mapped_blocks_used(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;
  const UINT8 *root;
  UINT32 depth, entries, i, leaf_max;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  root = in.i_block;
  if (ext4_rd16(root) != EXT4_EXTENT_MAGIC) {
    return -1;
  }
  depth = ext4_rd16(root + 6);
  entries = ext4_rd16(root + 2);
  leaf_max = (fs->block_size - 12u) / 12u;
  if (depth > 1u || entries > EXT4_EXTENTS_PER_LEAF) {
    return -1;
  }
  if (depth == 0u) {
    for (i = 0u; i < entries; i++) {
      const UINT8 *e = root + 12u + i * 12u;
      UINT64 phys = ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);

      if (blk_used(fs, phys) != 1) {
        return -1;
      }
    }
    return 0;
  }
  for (i = 0u; i < entries; i++) {
    UINT64 leaf = idx_block(root + 12u + i * 12u);
    UINT32 le, j;

    if (blk_used(fs, leaf) != 1) {
      return -1;
    }
    if (ext4_blk_read(fs, leaf, g_tmp) != 0 ||
        ext4_rd16(g_tmp) != EXT4_EXTENT_MAGIC ||
        ext4_rd16(g_tmp + 6) != 0u) {
      return -1;
    }
    le = ext4_rd16(g_tmp + 2);
    if (le > leaf_max) {
      return -1;
    }
    for (j = 0u; j < le; j++) {
      const UINT8 *e = g_tmp + 12u + j * 12u;
      UINT64 phys = ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);
      UINT32 raw = ext4_rd16(e + 4);
      UINT32 len = (raw > 32768u) ? (raw & 0x7FFFu) : raw;
      UINT32 q;

      for (q = 0u; q < len; q++) {
        if (blk_used(fs, phys + q) != 1) {
          return -1;
        }
      }
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT8    *pat;
  UINT8    *back;
  UINT32    bs, leaf_max, pre;
  UINT32    ino_f, ino_s, k, W;
  UINT32    free_base;
  INT64     rc;
  int       detect = 1;
  UINT32    violations = 0, trials = 0, missing_inj = 0;
  UINT32    c1_full = 0, c1_partial = 0, c1_fail = 0;
  UINT32    c2_full = 0, c2_fail = 0;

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
  bs = (UINT32)fs.block_size;
  CHECK(bs == 4096u);
  leaf_max = (bs - 12u) / 12u;
  pre = leaf_max;

  ino_f = ext4_creat(&fs, ROOT_INO, "f");
  CHECK(ino_f != 0u);
  free_base = fs.free_blocks;
  fprintf(stderr, "mounted: bs=%u leaf_max=%u ino_f=%u free=%u csum=%u\n",
          (unsigned)bs, (unsigned)leaf_max, (unsigned)ino_f,
          (unsigned)free_base, (unsigned)fs.metadata_csum);

  /* ---- case 1: empty file, 8 fresh blocks in one write ---------------- */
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
    if (rc >= 0 && (UINT64)rc == size) {
      if (size != 0u) {
        if (ext4_read(&fs, ino_f, 0, back, (UINT32)size) != (INT64)size ||
            memcmp(back, pat, (size_t)size) != 0) {
          good = 0;
        }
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

      if (data != nblk || used != data + tree) {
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

  /* ---- case 2: leaf-full file, one-block append forces a leaf split --- */
  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  ino_s = ext4_creat(&fs, ROOT_INO, "s");
  CHECK(ino_s != 0u);
  for (k = 0u; k < pre; k++) {
    fill_block(pat + k * bs, bs, k);
  }
  fill_block(pat + pre * bs, bs, pre); /* the block appended below */
  rc = ext4_write(&fs, ino_s, 0, pat, pre * bs);
  CHECK(rc == (INT64)(pre * bs));
  {
    ext4_inode_t in;
    UINT64 data = 0u, tree = 0u;

    CHECK(ext4_inode_read(&fs, ino_s, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 1u); /* promoted to a depth-1 leaf */
    CHECK(count_refs(&fs, ino_s, &data, &tree) == 0);
    CHECK(data == pre && tree == 1u);
  }
  free_base = fs.free_blocks;
  memcpy(g_snap, g_medium, VOL_BYTES);
  fprintf(stderr, "case2 built: pre=%u free=%u\n", (unsigned)pre,
          (unsigned)free_base);

  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  g_log_on = 1;
  g_log_n = 0;
  g_armed = 0;
  g_injected = 0;
  rc = ext4_write(&fs, ino_s, (UINT64)pre * bs, pat + pre * bs, bs);
  g_log_on = 0;
  CHECK(rc == (INT64)bs);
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
    rc = ext4_write(&fs, ino_s, (UINT64)pre * bs, pat + pre * bs, bs);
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
    if (rc == (INT64)bs) {
      c2_full++;
      if (size != (UINT64)(pre + 1u) * bs) {
        good = 0;
      }
    } else if (rc < 0) {
      c2_fail++;
      if (size != (UINT64)pre * bs) {
        good = 0;
      }
    } else {
      good = 0;
    }
    memset(back, 0, pre * bs + bs);
    if (size > 0u && size <= (UINT64)(pre + 1u) * bs) {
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
    if (rc == (INT64)bs) {
      /* one data block + one fresh leaf */
      if (data != (UINT64)(pre + 1u) || tree != 2u || used != 2u) {
        good = 0;
      }
    } else if (rc < 0) {
      if (data != (UINT64)pre || tree != 1u || used != 0u) {
        good = 0;
      }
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
  fprintf(stderr, "case2: trials=%u full=%u fail=%u\n",
          (unsigned)W, (unsigned)c2_full, (unsigned)c2_fail);

  fprintf(stderr,
          "total: trials=%u violations=%u missing_inj=%u\n",
          (unsigned)trials, (unsigned)violations, (unsigned)missing_inj);
  CHECK(missing_inj == 0u);
  CHECK(c1_full == 0u);
  CHECK(c2_full == 0u);
  CHECK(violations == 0u);

  fprintf(stderr, "[EXT4-WRINO] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
