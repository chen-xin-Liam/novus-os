/**
 * Novus OS - ext4 inode truncate whose inode-table write fails (host).
 *
 * ext4_inode_truncate() used to release every data block (and every extent
 * leaf / indirect block) into the bitmap first and only then write the cleared
 * inode back. When that inode-table write failed - a lost sector, a medium
 * that refused the write - the call returned -1, but the blocks were already
 * marked free while the on-disk inode still carried its old size and its old
 * extent tree or block map. The next allocation handed those very blocks to
 * another file, which overwrote the first file's data, and a retry of the
 * truncate freed them a second time.
 *
 * The contract here: the inode-table write is the commit point. If it fails,
 * the truncate returns -1 and the volume is byte-for-byte unchanged (free
 * count, inode, map, data all intact); once it succeeds the blocks are
 * unreferenced and are released. Both depth-0 extents and depth-1 extent trees
 * (a leaf block that has to be released too) are covered.
 *
 * Fault injection keys on the physical inode-table block, so it does not
 * depend on whether the driver frees before or after the inode write.
 *
 * Usage: ext4-trunc-fail-selftest [--nocsum]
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

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static UINT64 g_fail_sector;
static UINT32 g_fail_bs;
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
      (UINT64)count * 512u == (UINT64)g_fail_bs) {
    /* The device did not store the inode table block and said so. Disarm so
     * the retry after the failed call lands. */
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

static void fill_pattern(UINT8 *buf, UINT32 len, UINT32 salt) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    buf[i] = (UINT8)((((i ^ (i >> 8) ^ (i >> 16)) * 31u + 7u + salt) & 0xFFu));
  }
}

static void arm_inode_fault(ext4_fs_t *fs, UINT32 ino) {
  UINT64 iblk = ext4_inode_block(fs, ino);
  UINT32 bs = (UINT32)fs->block_size;

  g_fail_sector = iblk * (UINT64)(bs / 512u);
  g_fail_bs = bs;
  g_armed = 1u;
  g_injected = 0u;
}

int main(int argc, char **argv) {
  static UINT8 pattern[3u * 4096u];
  static UINT8 other[3u * 4096u];
  static UINT8 back[3u * 4096u];
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base, free_creat, free_full;
  UINT32    ino;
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
  CHECK(bs <= 4096u);
  free_base = fs.free_blocks;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, free %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base);

  /* ---- case 1: depth-0 extents, three data blocks in the inode ---------- */
  {
    ext4_inode_t in;

    ino = ext4_creat(&fs, ROOT_INO, "t0");
    CHECK(ino != 0u);
    free_creat = fs.free_blocks;
    fill_pattern(pattern, 3u * bs, 0u);
    rc = ext4_write(&fs, ino, 0, pattern, 3u * bs);
    CHECK(rc == (INT64)(3u * bs));
    free_full = fs.free_blocks;
    CHECK(free_creat >= free_full && free_creat - free_full == 3u);

    arm_inode_fault(&fs, ino);
    rc = ext4_inode_truncate(&fs, ino);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    fprintf(stderr, "case 1: truncate rc %lld, free %u (was %u), injected %u\n",
            (long long)rc, (unsigned)fs.free_blocks, (unsigned)free_full,
            (unsigned)g_injected);
    /* Nothing was released: the inode write did not land. */
    CHECK(fs.free_blocks == free_full);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == (UINT64)(3u * bs));
    CHECK(in.blocks == (3u * bs) / 512u);
    CHECK(ext4_rd16(in.i_block) == 0xF30Au);
    memset(back, 0, sizeof(back));
    CHECK(ext4_read(&fs, ino, 0, back, 3u * bs) == (INT64)(3u * bs));
    CHECK(memcmp(back, pattern, 3u * bs) == 0);

    /* Allocating a new file must not reuse any block this file still owns:
     * under the old order the freed blocks were handed out and the payload
     * overwrote t0's data. */
    {
      UINT32 ino2 = ext4_creat(&fs, ROOT_INO, "o0");

      CHECK(ino2 != 0u);
      fill_pattern(other, 3u * bs, 0x55u);
      rc = ext4_write(&fs, ino2, 0, other, 3u * bs);
      CHECK(rc == (INT64)(3u * bs));
      memset(back, 0, sizeof(back));
      CHECK(ext4_read(&fs, ino, 0, back, 3u * bs) == (INT64)(3u * bs));
      CHECK(memcmp(back, pattern, 3u * bs) == 0);
      CHECK(ext4_unlink(&fs, ROOT_INO, "o0") == 0);
      CHECK(fs.free_blocks == free_full);
    }

    /* Retry with the medium healthy: now the inode lands and the blocks go
     * back, exactly once. */
    rc = ext4_inode_truncate(&fs, ino);
    CHECK(rc == 0);
    CHECK(fs.free_blocks == free_creat);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u);
    CHECK(in.blocks == 0u);
    CHECK(ext4_read(&fs, ino, 0, back, bs) == 0);
    CHECK(ext4_unlink(&fs, ROOT_INO, "t0") == 0);
    CHECK(fs.free_blocks == free_base);
  }

  /* ---- case 2: depth-1 extent tree (six scattered extents + leaf block) -- */
  {
    ext4_inode_t in;

    ino = ext4_creat(&fs, ROOT_INO, "t1");
    CHECK(ino != 0u);
    free_creat = fs.free_blocks;
    for (i = 0u; i < 6u; i++) {
      UINT32 lblk = i * 2u; /* every other logical block: extents cannot merge */

      fill_pattern(pattern, bs, i + 1u);
      rc = ext4_write(&fs, ino, (UINT64)lblk * bs, pattern, bs);
      CHECK(rc == (INT64)bs);
    }
    free_full = fs.free_blocks;
    fprintf(stderr, "case 2: free %u after 6 extents (was %u)\n",
            (unsigned)free_full, (unsigned)free_creat);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 1u); /* depth 1: root -> leaf */
    CHECK(in.size == (UINT64)(11u * bs));
    CHECK(in.blocks == (7u * bs) / 512u);
    CHECK(free_creat >= free_full && free_creat - free_full == 7u);

    arm_inode_fault(&fs, ino);
    rc = ext4_inode_truncate(&fs, ino);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    fprintf(stderr, "case 2: truncate rc %lld, free %u (was %u), injected %u\n",
            (long long)rc, (unsigned)fs.free_blocks, (unsigned)free_full,
            (unsigned)g_injected);
    /* Neither the data blocks nor the extent leaf block were released. */
    CHECK(fs.free_blocks == free_full);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 1u);
    CHECK(in.size == (UINT64)(11u * bs));
    CHECK(in.blocks == (7u * bs) / 512u);
    for (i = 0u; i < 6u; i++) {
      UINT32 lblk = i * 2u;

      fill_pattern(pattern, bs, i + 1u);
      memset(back, 0, bs);
      CHECK(ext4_read(&fs, ino, (UINT64)lblk * bs, back, bs) == (INT64)bs);
      CHECK(memcmp(back, pattern, bs) == 0);
    }
    /* A hole between two extents still reads as zeros. */
    memset(back, 0xAA, bs);
    CHECK(ext4_read(&fs, ino, (UINT64)bs, back, bs) == (INT64)bs);
    {
      UINT32 k;
      int    zero = 1;

      for (k = 0u; k < bs; k++) {
        if (back[k] != 0u) {
          zero = 0;
          break;
        }
      }
      CHECK(zero == 1);
    }

    /* Retry: inode clears, then the leaf and all six data blocks are freed. */
    rc = ext4_inode_truncate(&fs, ino);
    CHECK(rc == 0);
    CHECK(fs.free_blocks == free_creat);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u);
    CHECK(in.blocks == 0u);
    CHECK(ext4_read(&fs, ino, 0, back, bs) == 0);
    CHECK(ext4_unlink(&fs, ROOT_INO, "t1") == 0);
    CHECK(fs.free_blocks == free_base);
  }

  /* ---- accounting survives a remount ------------------------------------ */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(fs.free_blocks == free_base);
  CHECK(ext4_lookup(&fs, ROOT_INO, "t0") == 0u);
  CHECK(ext4_lookup(&fs, ROOT_INO, "t1") == 0u);

  fprintf(stderr, "[EXT4-TRUNCFAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
