/**
 * Novus OS - ext4 block map: a data block published before its data (host).
 *
 * ext4_write() gives a hole a fresh block and then copies the payload into it.
 * On an ext4 volume with the extents feature the block is published only after
 * the payload reaches the medium; the classic block map branch used to do it
 * the other way round: blockmap_add() took a block off the bitmap and wrote
 * the pointer into the inode (and into an indirect block, when the map needs
 * one) *before* the data write, and a failed write then left the map naming a
 * block whose contents are whatever its previous owner left there. Three
 * things follow, and this test pins each of them down:
 *
 *   - a write of the very first block that fails returns -1, "nothing was
 *     written", while a block is gone from the bitmap and i_blocks counts it;
 *   - the map names a block the file's size does not cover, so the inode and
 *     its contents disagree;
 *   - a retry that fills only part of that block keeps the old owner's bytes
 *     in the rest of it: a short write into a reused block hands a deleted
 *     file's data back to the caller.
 *
 * The volume is put in block map mode the way an ext2/ext3 volume (or an ext4
 * volume made with -O ^extent) is: the extents incompat bit is cleared before
 * the first file is created, so every inode this test writes is block mapped.
 * The fixture first writes a whole block of 0xAA under another name and
 * deletes it, so the block the file reuses still carries that pattern.
 *
 * Fault injection keys on the payload, not on a write counter: metadata writes
 * (bitmaps, inode table, indirect blocks) interleave with the data block
 * writes, and only the data of a chosen block carries the pattern.
 *
 * Usage: ext4-blockmap-fail-selftest [--nocsum]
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
#define STALE     0xAAu
#define PART      100u

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

/* The payload the next failing write has to carry: a whole block whose first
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

/* The first byte in [from,to) that is not `want`, or -1 when every one is. */
static long first_not(UINT8 *buf, UINT32 from, UINT32 to, UINT8 want) {
  UINT32 i;

  for (i = from; i < to; i++) {
    if (buf[i] != want) {
      return (long)i;
    }
  }
  return -1;
}

int main(int argc, char **argv) {
  static UINT8 pattern[NBLOCKS * 4096u];
  static UINT8 back[NBLOCKS * 4096u];
  static UINT8 tail[PART];
  ext4_fs_t fs;
  UINT32    ino;
  UINT32    bs;
  UINT32    free0, free_after_vol;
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
  /* An ext2/ext3 volume - or an ext4 one made with -O ^extent - has no extents
   * feature, and every inode there is a classic block map. */
  fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  bs = (UINT32)fs.block_size;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, extents off\n",
          (unsigned)bs, (unsigned)fs.metadata_csum);
  CHECK(bs <= 4096u);

  for (i = 0u; i < NBLOCKS * bs; i++) {
    /* Not periodic in 256: fault injection keys on the payload, and a block
     * that repeated an earlier block would arm the fault on the wrong one. */
    pattern[i] = (UINT8)(((i ^ (i >> 8) ^ (i >> 16)) * 31u + 7u) & 0xFFu);
  }
  for (i = 0u; i < PART; i++) {
    tail[i] = (UINT8)(0x40u + (i & 0x3Fu));
  }

  /* ---- the block the file will reuse still holds the old owner's bytes --- */
  {
    UINT32 a = ext4_creat(&fs, ROOT_INO, "stale");
    UINT8  fill[4096];

    CHECK(a != 0u);
    memset(fill, STALE, bs);
    CHECK(ext4_write(&fs, a, 0, fill, bs) == (INT64)bs);
    CHECK(ext4_unlink(&fs, ROOT_INO, "stale") == 0);
  }

  free0 = fs.free_blocks;
  ino = ext4_creat(&fs, ROOT_INO, "b");
  CHECK(ino != 0u);
  /* The file was created on a block-mapped volume, and its inode has to say
   * so: an extent header here would mean the branch under test never ran. */
  {
    ext4_inode_t in;

    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
  }
  CHECK(inode_size(&fs, ino) == 0u);

  /* ---- case 1: the very first block of the write is lost --------------- */
  g_pattern = pattern;
  g_fail_off = 0u;
  g_fail_bs = bs;
  g_armed = 1u;
  g_injected = 0u;
  rc = ext4_write(&fs, ino, 0, pattern, NBLOCKS * bs);
  CHECK(g_injected == 1u);
  fprintf(stderr,
          "case 1: write returned %lld, size %llu, blocks %u, free %u (was %u)\n",
          (long long)rc, (unsigned long long)inode_size(&fs, ino),
          (unsigned)inode_blocks(&fs, ino), (unsigned)fs.free_blocks,
          (unsigned)free0);
  /* No data landed, so the volume must be exactly as it was: -1 means the file
   * did not change, block count included, and nothing is mapped. */
  CHECK(rc == -1);
  CHECK(inode_size(&fs, ino) == 0u);
  CHECK(inode_blocks(&fs, ino) == 0u);
  CHECK(fs.free_blocks == free0);

  /* ---- case 2: a short write into the block the retry reuses ------------ */
  rc = ext4_write(&fs, ino, 0, tail, PART);
  CHECK(rc == (INT64)PART);
  rc = ext4_write(&fs, ino, 2000u, tail, PART);
  CHECK(rc == (INT64)PART);
  CHECK(inode_size(&fs, ino) == 2100u);
  memset(back, 0, sizeof(back));
  CHECK(ext4_read(&fs, ino, 0, back, 2100u) == 2100);
  CHECK(memcmp(back, tail, PART) == 0);
  CHECK(memcmp(back + 2000u, tail, PART) == 0);
  fprintf(stderr, "case 2: first non-zero stale byte in [100,2000) is %ld\n",
          first_not(back, PART, 2000u, 0u));
  /* Nothing between the two short writes was ever written, so it reads as
   * zeros. A block that was mapped before its data landed would hand back the
   * deleted file's 0xAA here. */
  CHECK(first_not(back, PART, 2000u, 0u) < 0);

  CHECK(ext4_unlink(&fs, ROOT_INO, "b") == 0);
  CHECK(fs.free_blocks == free0);

  /* ---- case 3: the second block of three is lost ------------------------ */
  {
    UINT32 c = ext4_creat(&fs, ROOT_INO, "c");
    UINT32 freec;

    CHECK(c != 0u);
    freec = fs.free_blocks;
    g_pattern = pattern;
    g_fail_off = bs;
    g_fail_bs = bs;
    g_armed = 1u;
    g_injected = 0u;
    rc = ext4_write(&fs, c, 0, pattern, NBLOCKS * bs);
    CHECK(g_injected == 1u);
    fprintf(stderr,
            "case 3: write returned %lld, size %llu, blocks %u, free %u (was %u)\n",
            (long long)rc, (unsigned long long)inode_size(&fs, c),
            (unsigned)inode_blocks(&fs, c), (unsigned)fs.free_blocks,
            (unsigned)freec);
    /* The first block landed: it is reported and owned. The second never did,
     * so it is neither mapped nor paid for. */
    CHECK(rc == (INT64)bs);
    CHECK(inode_size(&fs, c) == (UINT64)bs);
    CHECK(inode_blocks(&fs, c) == bs / 512u);
    CHECK(freec >= fs.free_blocks);
    CHECK(freec - fs.free_blocks == 1u);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, c, 0, back, bs) == (INT64)bs);
    CHECK(memcmp(back, pattern, bs) == 0);

    /* The rest goes in with no fault armed, and the file is whole. */
    rc = ext4_write(&fs, c, bs, pattern + bs, (NBLOCKS - 1u) * bs);
    CHECK(rc == (INT64)((NBLOCKS - 1u) * bs));
    CHECK(inode_size(&fs, c) == (UINT64)(NBLOCKS * bs));
    CHECK(inode_blocks(&fs, c) == (NBLOCKS * bs) / 512u);
    CHECK(fs.free_blocks + NBLOCKS == freec);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, c, 0, back, NBLOCKS * bs) == (INT64)(NBLOCKS * bs));
    CHECK(memcmp(back, pattern, NBLOCKS * bs) == 0);

    CHECK(ext4_sync(&fs) == 0);
    CHECK(ext4_unlink(&fs, ROOT_INO, "c") == 0);
    CHECK(fs.free_blocks == freec);
  }

  /* ---- and the accounting is on the medium, not just in memory ---------- */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  free_after_vol = fs.free_blocks;
  fprintf(stderr, "remount: free %u (started at %u)\n",
          (unsigned)free_after_vol, (unsigned)free0);
  CHECK(free_after_vol == free0);

  fprintf(stderr, "[EXT4-BMFAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
