/**
 * Novus OS - ext4 "the medium is the authority" test (host).
 *
 * ext4_mount() used to take s_blocks_count from the superblock as fact. An
 * image that stopped downloading, or a partition shrunk without telling ext4,
 * leaves the volume describing blocks that no sector backs. ext4_alloc_block()
 * bounds itself with blocks_count, so the phantom tail was not free space that
 * failed later: the allocator handed a tail block to the write path, the bitmap
 * bit and the free counters were already on the medium when the data write
 * failed, and the block was leaked with an I/O error on top.
 *
 * The test formats an 8 MiB volume, then mounts it through a device that only
 * has 6 MiB (reads and writes past 6 MiB fail, as they would on a truncated
 * image), and checks that the mount shrinks the volume, recounts the free
 * blocks from the bitmaps, hands out nothing past the medium, and still
 * stores and reads a real file. A second mount with the old semantics
 * (sector_count unknown, so no clamp) shows the old bound: the allocator
 * returns blocks past the end of the medium and the device refuses to write
 * them. The crashing size (4 sectors) must be refused outright.
 *
 * Scope: a volume with one block group and no flex_bg - what this driver's own
 * formatter produces - so the bit of a bitmap is its block offset in the group.
 * The free-block oracle below reads the superblock, the group descriptors and
 * the bitmaps straight out of the image, independently of the driver.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

#define MIB        (1024u * 1024u)
#define FULL_BYTES (8u * MIB)
#define TRUNC_BYTES (6u * MIB)
#define SMALL_BYTES (1u * MIB)

static UINT8 *g_img;
static UINT64 g_sectors; /* what the image file holds */
static UINT64 g_limit;   /* what the device admits to having */
static blkdev_t g_dev;
static UINT32 checks;
static UINT32 failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* Everything the driver prints is kept so the test can assert on the message
 * that makes the truncation visible, not just on the numbers. */
static char g_log[8192];
static UINTN g_log_len;

static void log_reset(void) { g_log_len = 0; g_log[0] = '\0'; }

static int log_has(const char *needle) {
  UINTN i;
  UINTN n = strlen(needle);

  for (i = 0; i + n <= g_log_len; i++) {
    if (memcmp(g_log + i, needle, n) == 0) {
      return 1;
    }
  }
  return 0;
}

void kputs(const char *s) {
  fputs(s, stderr);
  while (*s != '\0' && g_log_len + 1 < sizeof(g_log)) {
    g_log[g_log_len++] = *s++;
  }
  g_log[g_log_len] = '\0';
}

void kputs_hex(UINT64 v) {
  char buf[24];

  snprintf(buf, sizeof(buf), "%llx", (unsigned long long)v);
  kputs(buf);
}

void kputs_dec(UINT64 v) {
  char buf[24];

  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
  kputs(buf);
}

void panic(const char *s) {
  fprintf(stderr, "panic: %s\n", s);
  exit(2);
}

void *kmalloc(UINT64 size) {
  void *p = calloc(1, (size_t)size);

  if (p == NULL) {
    fprintf(stderr, "oom\n");
    exit(2);
  }
  return p;
}

void kfree(void *p) { free(p); }

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* A medium that really is smaller than the image: anything at or past the limit
 * is refused the way an AHCI disk refuses an LBA it does not have. */
static int media_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_limit || sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_img + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int media_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_limit || sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_img + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  (void)dev;
  return media_read(dev != NULL ? dev->ctx : NULL, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  (void)dev;
  return media_write(dev != NULL ? dev->ctx : NULL, sector, count, buf);
}

/* ---- independent free-block oracle ------------------------------------ */

typedef struct {
  UINT64 blocks;
  UINT32 bpg;
  UINT32 first;
  UINT32 bs;
  UINT32 desc;
  UINT32 groups;
  UINT32 incompat;
} geom_t;

static int geom_read(geom_t *g) {
  const UINT8 *sb = g_img + 1024u;

  if (ext4_rd16(sb + 0x38) != 0xEF53u) {
    return -1;
  }
  g->incompat = ext4_rd32(sb + 0x60);
  g->bs = 1024u << ext4_rd32(sb + 0x18);
  g->bpg = ext4_rd32(sb + 0x20);
  g->first = ext4_rd32(sb + 0x14);
  g->desc = ext4_rd16(sb + 0xFE);
  if (g->desc == 0u) {
    g->desc = 32u;
  }
  g->blocks = ext4_rd32(sb + 0x04);
  if ((g->incompat & 0x80u) != 0u) { /* EXT4_FEATURE_INCOMPAT_64BIT */
    g->blocks |= (UINT64)ext4_rd32(sb + 0x164) << 32;
  }
  if (g->bpg == 0u || g->bs == 0u || g->blocks == 0u) {
    return -1;
  }
  g->groups = (UINT32)((g->blocks - g->first + g->bpg - 1u) / g->bpg);
  return 0;
}

/* Free blocks of the whole volume as the image describes them. */
static UINT64 image_free(UINT64 limit) {
  geom_t  g;
  UINT64  free_blocks = 0;
  UINT32  grp;

  if (geom_read(&g) != 0) {
    return (UINT64)-1;
  }
  if (limit > g.blocks) {
    limit = g.blocks;
  }
  for (grp = 0; grp < g.groups; grp++) {
    UINT64 gstart = (UINT64)g.first + (UINT64)grp * g.bpg;
    UINT64 gend = gstart + g.bpg;
    const UINT8 *d = g_img + (UINT64)(g.first + 1u) * g.bs + (UINT64)grp * g.desc;
    UINT64 bm = ext4_rd32(d + 0x00);
    const UINT8 *bits;
    UINT64 b;

    if ((g.incompat & 0x40000u) != 0u) { /* FLEX_BG: oracle is not written for it */
      return (UINT64)-1;
    }
    if (g.desc == 64u) {
      bm |= (UINT64)ext4_rd32(d + 0x20) << 32;
    }
    if (gend > g.blocks) {
      gend = g.blocks;
    }
    if (gstart >= limit) {
      break;
    }
    if (gend > limit) {
      gend = limit;
    }
    if (bm == 0u || bm * g.bs >= g_sectors * 512u) {
      return (UINT64)-1;
    }
    bits = g_img + bm * g.bs;
    for (b = gstart; b < gend; b++) {
      UINT64 i = b - gstart;

      if ((bits[i / 8u] & (UINT8)(1u << (i % 8u))) == 0u) {
        free_blocks++;
      }
    }
  }
  return free_blocks;
}

static void set_device(UINT64 limit_sectors) {
  g_limit = limit_sectors;
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "ext4clamp";
  g_dev.sector_count = limit_sectors;
  g_dev.block_size = 512u;
  g_dev.read = media_read;
  g_dev.write = media_write;
}

/* Format the whole image again, so the negative control starts from the
 * counters a formatter writes for the full volume. */
static int format_full(ext4_fs_t *fs) {
  g_limit = g_sectors;
  return ext4_format(fs, &g_dev, FULL_BYTES);
}

int main(void) {
  ext4_fs_t fs;
  ext4_fs_t mfs;
  geom_t    geom;
  UINT64    raw_blocks;
  UINT64    raw_free;
  UINT64    keep_free;
  UINT8     chunk[4096];
  UINT64    blks[2136];
  UINT32    nblk;
  UINT32    i;

  g_sectors = FULL_BYTES / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)FULL_BYTES);
  if (g_img == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  /* ---- A. a healthy volume behaves exactly as before ------------------- */
  set_device(g_sectors);
  log_reset();
  CHECK(format_full(&fs) == 0);
  CHECK(geom_read(&geom) == 0);
  CHECK(geom.groups == 1u);
  CHECK(geom.blocks == 2048u);
  raw_blocks = geom.blocks;
  raw_free = image_free(raw_blocks);
  fprintf(stderr, "formatted: %llu blocks, image says %llu free\n",
          (unsigned long long)raw_blocks, (unsigned long long)raw_free);
  CHECK(raw_free == 1978u); /* 2048 blocks, 70 of them metadata and root */

  log_reset();
  CHECK(ext4_mount(&mfs, &g_dev) == 0);
  CHECK(mfs.blocks_count == raw_blocks);
  CHECK(mfs.free_blocks == (UINT32)raw_free);
  CHECK(log_has("volume claims") == 0); /* nothing to warn about */
  CHECK(log_has("recounted") == 0);
  ext4_unmount(&mfs);

  /* ---- B. the medium is 6 MiB of an 8 MiB volume ----------------------- */
  set_device(TRUNC_BYTES / 512u);
  log_reset();
  CHECK(ext4_mount(&mfs, &g_dev) == 0);
  /* 8 MiB is 800h blocks, 6 MiB is 600h: the message has to name both. */
  CHECK(log_has("volume claims 800 blocks, device has 600 blocks"));
  CHECK(log_has("using the device size"));
  CHECK(mfs.blocks_count == 1536u);
  CHECK(mfs.group_count == 1u);
  /* 1536 blocks with the same 70 blocks of metadata: the tail is gone. */
  CHECK(mfs.free_blocks == 1466u);
  CHECK(mfs.free_blocks == (UINT32)image_free(mfs.blocks_count));
  CHECK(log_has("recounted over the device"));
  /* What the old mount believed: 1978 free blocks, 512 of them past the end. */
  keep_free = mfs.free_blocks;
  fprintf(stderr, "old mount said %llu free, new one says %u, phantom tail %u\n",
          (unsigned long long)image_free(raw_blocks), (unsigned)keep_free,
          (unsigned)(image_free(raw_blocks) - keep_free));
  CHECK(image_free(raw_blocks) - keep_free == 512u);

  /* Every block the allocator hands out has to exist on the medium. */
  nblk = 0u;
  while (nblk < (UINT32)(sizeof(blks) / sizeof(blks[0]))) {
    UINT64 b = 0;

    if (ext4_alloc_block(&mfs, &b) != 0) {
      break;
    }
    blks[nblk++] = b;
    if (b >= mfs.blocks_count) {
      fprintf(stderr, "phantom block %llu handed out (volume ends at %llu)\n",
              (unsigned long long)b, (unsigned long long)mfs.blocks_count);
      CHECK(0);
      break;
    }
  }
  fprintf(stderr, "allocated %u blocks, every one below %llu\n", (unsigned)nblk,
          (unsigned long long)mfs.blocks_count);
  CHECK(nblk == 1466u); /* the whole volume, and not one block more */
  CHECK(mfs.free_blocks == 0u);
  CHECK(ext4_alloc_block(&mfs, &blks[0]) != 0); /* nothing left */

  for (i = 0; i < nblk; i++) {
    CHECK(blks[i] < 1536u);
    CHECK(ext4_free_block(&mfs, blks[i]) == 0);
  }
  CHECK(mfs.free_blocks == 1466u);

  /* The usable part still stores a file, and a remount finds it. */
  {
    UINT32 ino;
    UINT8  back[4096];

    for (i = 0; i < sizeof(chunk); i++) {
      chunk[i] = (UINT8)(i * 31u + 7u);
    }
    ino = ext4_creat(&mfs, mfs.root_ino, "clamp.bin");
    CHECK(ino != 0u);
    {
      UINT32 written = 0u;

      while (written < SMALL_BYTES) {
        if (ext4_write(&mfs, ino, written, chunk, sizeof(chunk)) !=
            (INT64)sizeof(chunk)) {
          break;
        }
        written += sizeof(chunk);
      }
      fprintf(stderr, "wrote %u bytes of clamp.bin on the truncated volume\n",
              (unsigned)written);
      CHECK(written == SMALL_BYTES);
    }
    CHECK(ext4_sync(&mfs) == 0);
    ext4_unmount(&mfs);

    log_reset();
    CHECK(ext4_mount(&mfs, &g_dev) == 0);
    CHECK(ext4_lookup(&mfs, mfs.root_ino, "clamp.bin") == ino);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&mfs, ino, 0, back, sizeof(back)) == (INT64)sizeof(back));
    CHECK(memcmp(back, chunk, sizeof(chunk)) == 0);
    CHECK(ext4_read(&mfs, ino, sizeof(chunk), back, sizeof(back)) ==
          (INT64)sizeof(back));
    CHECK(memcmp(back, chunk, sizeof(chunk)) == 0);
    ext4_unmount(&mfs);
  }

  /* ---- C. a volume that has no block left is refused ------------------- */
  set_device(4u); /* 2 KiB: not even one 4 KiB block */
  log_reset();
  CHECK(ext4_mount(&mfs, &g_dev) != 0);
  CHECK(mfs.mounted == 0u);
  CHECK(log_has("volume claims 800 blocks, device has 0 blocks"));
  ext4_unmount(&mfs);

  /* ---- D. the old behaviour, for the record ---------------------------- */
  set_device(g_sectors);
  CHECK(format_full(&fs) == 0);
  /* Mount as the old code did: it never looked at the device size, so the
   * descriptor reports no size at all and the clamp is skipped. The medium is
   * still only 6 MiB, which is the point. */
  {
    blkdev_t old_dev = g_dev;

    old_dev.sector_count = 0u;
    g_limit = TRUNC_BYTES / 512u;
    log_reset();
    CHECK(ext4_mount(&mfs, &old_dev) == 0);
    CHECK(mfs.blocks_count == 2048u); /* the volume's own claim survives */
    nblk = 0u;
    while (nblk < (UINT32)(sizeof(blks) / sizeof(blks[0]))) {
      UINT64 b = 0;

      if (ext4_alloc_block(&mfs, &b) != 0) {
        break;
      }
      blks[nblk++] = b;
    }
    fprintf(stderr, "old bound: %u allocations, last one %llu\n", (unsigned)nblk,
            (unsigned long long)(nblk != 0u ? blks[nblk - 1u] : 0u));
    CHECK(nblk == 1978u); /* every block of the 8 MiB volume */
    CHECK(blks[nblk - 1u] >= 1536u); /* and 512 of them do not exist */
    CHECK(ext4_blk_write(&mfs, blks[nblk - 1u], g_img) != 0);
    fprintf(stderr, "old bound handed out block %llu, the medium refused it\n",
            (unsigned long long)blks[nblk - 1u]);
    ext4_unmount(&mfs);
  }

  fprintf(stderr, "[EXT4-CLAMP] %u checks, %u failures\n", (unsigned)checks,
          (unsigned)failures);
  if (failures != 0u) {
    return 1;
  }
  fprintf(stderr, "[EXT4-CLAMP] %u checks passed\n", (unsigned)checks);
  return 0;
}
