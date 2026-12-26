/**
 * Novus OS - ext4 write that stops part way (host).
 *
 * A three-block write whose second block write fails is the smallest shape
 * that shows three defects at once, all of them in the extent branch of
 * ext4_write():
 *
 *   - the block the write had already given the file went to the bitmap and
 *     then vanished with the in-memory inode, because the extent branch
 *     returned without storing it. The bitmap keeps those blocks allocated
 *     with nothing pointing at them: an 8 MiB system volume loses a few blocks
 *     per failed write and no later truncate or unlink can get them back (the
 *     blockmap branch already stored the inode for exactly this reason; the
 *     extent branch did not);
 *   - i_size was never moved to cover the block that did land, so the file's
 *     extent map and its length disagreed;
 *   - the caller was told -1, "nothing was written", although a whole block of
 *     its data was already on the medium.
 *
 * The contract this test holds the driver to: a write reports the bytes that
 * landed (a short count, which every caller already loops on) or -1 with no
 * data added - never -1 with blocks allocated on the side, and never a size
 * that disagrees with what the file owns. Removing the file must give every
 * block back, including one given to it by a write that then failed.
 *
 * Fault injection keys on the payload, not on a write counter: metadata writes
 * (bitmaps, inode table, extent leaves) interleave with the data block writes,
 * and only the data of a chosen block carries the pattern.
 *
 * Usage: ext4-write-fail-selftest [--nocsum]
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
#define NBLOCKS   3u
#define SIG_LEN   32u

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

/* The payload the next failing write has to carry: one whole block whose first
 * SIG_LEN bytes are g_pattern[g_fail_off..]. g_armed == 0 means disarmed. */
static const UINT8 *g_pattern;
static UINT32       g_fail_off;
static UINT32       g_fail_bs;
static UINT32       g_armed;
static UINT32       g_injected;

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
  if (g_armed != 0u && g_pattern != NULL &&
      (UINT64)count * 512u == (UINT64)g_fail_bs &&
      memcmp(buf, g_pattern + g_fail_off, SIG_LEN) == 0) {
    /* The device took the request and lost it: the sector is untouched, and
     * the caller is told so. Disarm so the inode write that follows lands. */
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

static UINT64 inode_size(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return (UINT64)-1;
  }
  return in.size;
}

static UINT32 inode_blocks(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0xFFFFFFFFu;
  }
  return in.blocks;
}

int main(int argc, char **argv) {
  static UINT8 pattern[NBLOCKS * 4096u];
  static UINT8 back[NBLOCKS * 4096u];
  ext4_fs_t fs;
  UINT32    ino;
  UINT32    bs;
  UINT32    free0, free1;
  INT64     rc;
  UINT32    i;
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
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum);
  CHECK(bs <= 4096u);

  ino = ext4_creat(&fs, ROOT_INO, "w");
  CHECK(ino != 0u);
  for (i = 0u; i < NBLOCKS * bs; i++) {
    /* Not periodic in 256: fault injection keys on the payload, and a block
     * that repeated an earlier block would arm the fault on the wrong one. */
    pattern[i] = (UINT8)(((i ^ (i >> 8) ^ (i >> 16)) * 31u + 7u) & 0xFFu);
  }
  CHECK(inode_size(&fs, ino) == 0u);
  free0 = fs.free_blocks;

  /* ---- case 1: the second block of three never reaches the medium ------ */
  g_pattern = pattern;
  g_fail_off = bs;
  g_fail_bs = bs;
  g_armed = 1u;
  g_injected = 0u;
  rc = ext4_write(&fs, ino, 0, pattern, NBLOCKS * bs);
  CHECK(g_injected == 1u);
  fprintf(stderr, "case 1: write returned %lld\n", (long long)rc);
  /* What landed is reported: exactly the first block. */
  CHECK(rc == (INT64)bs);

  free1 = fs.free_blocks;
  fprintf(stderr, "case 1: free before %u, after %u, size %llu, blocks %u\n",
          (unsigned)free0, (unsigned)free1,
          (unsigned long long)inode_size(&fs, ino),
          (unsigned)inode_blocks(&fs, ino));
  /* One block belongs to the file now, and the inode on the medium says so. A
   * driver that dropped the inode would leave two blocks gone instead. */
  CHECK(free0 >= free1);
  CHECK(free0 - free1 == 1u);
  CHECK(inode_size(&fs, ino) == (UINT64)bs);
  CHECK(inode_blocks(&fs, ino) == bs / 512u);
  memset(back, 0, sizeof(back));
  if (ext4_read(&fs, ino, 0, back, bs) != (INT64)bs) {
    CHECK(0 && "reading the block that did land failed");
  } else {
    CHECK(memcmp(back, pattern, bs) == 0);
  }

  /* ---- the rest of the data goes in with no fault armed ----------------- */
  rc = ext4_write(&fs, ino, bs, pattern + bs, (NBLOCKS - 1u) * bs);
  CHECK(rc == (INT64)((NBLOCKS - 1u) * bs));
  CHECK(fs.free_blocks + NBLOCKS == free0);
  CHECK(inode_size(&fs, ino) == (UINT64)(NBLOCKS * bs));
  CHECK(inode_blocks(&fs, ino) == (NBLOCKS * bs) / 512u);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, 0, back, NBLOCKS * bs) == (INT64)(NBLOCKS * bs));
  CHECK(memcmp(back, pattern, NBLOCKS * bs) == 0);

  /* Removing the file gives every block back - including the one the failed
   * write created. Orphans would stay gone here. */
  CHECK(ext4_sync(&fs) == 0);
  CHECK(ext4_unlink(&fs, ROOT_INO, "w") == 0);
  CHECK(fs.free_blocks == free0);

  /* ---- case 2: the very first block is lost ----------------------------- */
  {
    UINT32 ino2 = ext4_creat(&fs, ROOT_INO, "w2");
    UINT32 free2;

    CHECK(ino2 != 0u);
    free2 = fs.free_blocks;
    g_pattern = pattern;
    g_fail_off = 0u; /* first block */
    g_fail_bs = bs;
    g_armed = 1u;
    g_injected = 0u;
    rc = ext4_write(&fs, ino2, 0, pattern, NBLOCKS * bs);
    CHECK(g_injected == 1u);
    fprintf(stderr, "case 2: write returned %lld, size %llu, blocks %u, free %u\n",
            (long long)rc, (unsigned long long)inode_size(&fs, ino2),
            (unsigned)inode_blocks(&fs, ino2), (unsigned)fs.free_blocks);
    /* No data landed and no mapping was published, so the volume is exactly
     * as it was: -1 means the file did not change, block count included. */
    CHECK(rc == -1);
    CHECK(inode_size(&fs, ino2) == 0u);
    CHECK(fs.free_blocks == free2);
    CHECK(inode_blocks(&fs, ino2) == 0u);
    CHECK(ext4_unlink(&fs, ROOT_INO, "w2") == 0);
    CHECK(fs.free_blocks == free2);
  }

  /* ---- and the accounting is on the medium, not just in memory ---------- */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(ext4_lookup(&fs, ROOT_INO, "w") == 0u);
  CHECK(fs.free_blocks == free0);

  fprintf(stderr, "[EXT4-WFAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
