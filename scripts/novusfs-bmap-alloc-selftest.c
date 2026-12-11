/* Host-side check for "a block the mapping allocated is never orphaned".
 *
 * novusfs_inode_bmap() hands a block out of the bitmap and then has to write
 * the pointer that names it into an indirect level block, straight to the
 * medium. Two things could go wrong there, and both left the block marked
 * used with nothing in the file system referring to it:
 *
 *   - the level write itself failed (a device error, a short transfer), so
 *     the pointer never landed and the block had no owner at all;
 *   - the level write landed but the request then failed at its first record,
 *     where write_data()'s rollback used to skip the whole undo because the
 *     request had not moved `pos` past the old end yet. The level block named
 *     one extension block, the trim that would have returned it never ran.
 *
 * On the 8 MiB system volume that is one block lost per failed attempt, and a
 * retry loop - the shape of an update that keeps being restarted - eats the
 * volume without ever writing a byte of the file.
 *
 * The case is made deterministic by failing one chosen block: the test reads
 * the level block out of the inode after the prefix is committed, then arms a
 * one-shot write error on that block and extends the file. Every pointer the
 * inode can still reach has to be a block the bitmap says is used (no freed
 * block left reachable: the abandon path must never give back a block that is
 * still named), and the free count has to come back exactly.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define MIB (1024u * 1024u)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 buf[5u * MIB];
static UINT8 back[MIB];
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 bad_device_calls;
static UINT64 device_writes;
static UINT64 device_fail_block; /* one-shot write error on this block, 0 = none */
static UINT64 device_fail_after; /* one-shot error on the Nth write from now */
static UINT32 device_fail_fired;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    bad_device_calls++;
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  if (first + span > BLOCKS) {
    bad_device_calls++;
    return 0;
  }
  return 1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *bufout) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(bufout, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *bufin) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  device_writes++;
  if (device_fail_block != 0u && block == device_fail_block) {
    device_fail_block = 0u; /* exactly one write fails, the disk is back after */
    device_fail_fired++;
    return -1;
  }
  if (device_fail_after != 0u && --device_fail_after == 0u) {
    device_fail_fired++;
    return -1;
  }
  memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *data, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *data++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;

    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  (void)data;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* ------------------------------------------------------------------ */

static void pattern(UINT8 *dst, UINT64 len, UINT32 salt) {
  UINT64 i;

  for (i = 0; i < len; i++) {
    dst[i] = (UINT8)((i * 31u + (i >> 8) + salt) & 0xFFu);
  }
}

static int mount_fresh(blkdev_t *dev) {
  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, dev) != 0) {
    return -1;
  }
  novusfs_unmount(&fs);
  return novusfs_mount(&fs, dev);
}

static int verify_prefix(UINT32 ino, UINT64 len, UINT32 salt) {
  UINT64 off;

  for (off = 0; off < len; off += MIB) {
    UINT64 n = len - off < MIB ? len - off : MIB;
    UINT8 want[MIB];

    pattern(want, n, salt);
    if (novusfs_read(&fs, ino, off, back, n) != (INT64)n) {
      return -1;
    }
    if (memcmp(back, want, (size_t)n) != 0) {
      return -2;
    }
  }
  return 0;
}

/* Every pointer the inode can still reach must be a block the allocator says
 * is used. The reverse (a used block nothing points at) is the leak the free
 * count measures; this direction is the one a too-eager abandon would break. */
static int pointers_all_allocated(const novusfs_inode_t *in) {
  UINT64 *level;
  UINT32 i;

  for (i = 0; i < NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u && novusfs_balloc_is_used(&fs, in->dblock[i]) != 1) {
      return 0;
    }
  }
  if (in->iblk != 0u) {
    if (novusfs_balloc_is_used(&fs, in->iblk) != 1) {
      return 0;
    }
    level = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);
    if (level == NULL) {
      return 0;
    }
    if (novusfs_read_block(&fs, in->iblk, level) != 0) {
      kfree(level);
      return 0;
    }
    for (i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
      if (level[i] != 0u && novusfs_balloc_is_used(&fs, level[i]) != 1) {
        kfree(level);
        return 0;
      }
    }
    kfree(level);
  }
  if (in->diblk != 0u) {
    UINT64 *l1;
    UINT32 j;

    if (novusfs_balloc_is_used(&fs, in->diblk) != 1) {
      return 0;
    }
    l1 = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);
    if (l1 == NULL) {
      return 0;
    }
    if (novusfs_read_block(&fs, in->diblk, l1) != 0) {
      kfree(l1);
      return 0;
    }
    for (i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
      UINT64 *l2;

      if (l1[i] == 0u) {
        continue;
      }
      if (novusfs_balloc_is_used(&fs, l1[i]) != 1) {
        kfree(l1);
        return 0;
      }
      l2 = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);
      if (l2 == NULL) {
        kfree(l1);
        return 0;
      }
      if (novusfs_read_block(&fs, l1[i], l2) != 0) {
        kfree(l2);
        kfree(l1);
        return 0;
      }
      for (j = 0; j < NOVUSFS_INDIRECT_CNT; j++) {
        if (l2[j] != 0u && novusfs_balloc_is_used(&fs, l2[j]) != 1) {
          kfree(l2);
          kfree(l1);
          return 0;
        }
      }
      kfree(l2);
    }
    kfree(l1);
  }
  return 1;
}

int main(void) {
  blkdev_t dev = {
    .name = "bmap-alloc", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  novusfs_inode_t in;
  UINT64 free0, before, after;
  UINT32 ino;
  INT64 w;

  CHECK(mount_fresh(&dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 > 1700u);
  printf("[BMAPALLOC] volume %u blocks, %llu free\n", BLOCKS,
         (unsigned long long)free0);

  /* ---- 1. the level block write fails while the file extends. ---- */
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "level.bin");
  CHECK(ino != 0u);
  pattern(buf, 500u * NOVUSFS_BLOCK_SIZE, 21);
  w = novusfs_write(&fs, ino, 0u, buf, 500u * NOVUSFS_BLOCK_SIZE);
  CHECK(w == (INT64)(500u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.iblk != 0u); /* the prefix reaches the single-indirect level */
  CHECK(pointers_all_allocated(&in));
  before = novusfs_balloc_free_count(&fs);
  device_fail_fired = 0u;
  device_fail_block = in.iblk;
  pattern(buf, 20u * NOVUSFS_BLOCK_SIZE, 22);
  w = novusfs_write(&fs, ino, 500u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  after = novusfs_balloc_free_count(&fs);
  CHECK(w == -1);
  CHECK(device_fail_fired == 1u); /* the injection hit the level write */
  CHECK(after == before);
  printf("[BMAPALLOC] level write failed: w=%lld, free %llu -> %llu\n",
         (long long)w, (unsigned long long)before,
         (unsigned long long)after);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 500u * NOVUSFS_BLOCK_SIZE);
  CHECK(pointers_all_allocated(&in));
  CHECK(verify_prefix(ino, 500u * NOVUSFS_BLOCK_SIZE, 21) == 0);

  /* The retry has to work: the volume still has every block it had. */
  w = novusfs_write(&fs, ino, 500u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  CHECK(w == (INT64)(20u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 520u * NOVUSFS_BLOCK_SIZE);
  printf("[BMAPALLOC] retry: w=%lld, size=%u\n", (long long)w, in.size);
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "level.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);
  CHECK(bad_device_calls == 0u);

  /* ---- 2. a failure at the very first record of an extension. ----
   * The level pointer for the new data block is already on the medium when
   * the ring append of the first record fails, and `pos` is still == the old
   * size. That is the state in which the rollback used to return immediately
   * ("the request did not grow the file yet") and leave the named block
   * behind. */
  CHECK(mount_fresh(&dev) == 0);
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "first.bin");
  CHECK(ino != 0u);
  pattern(buf, 500u * NOVUSFS_BLOCK_SIZE, 31);
  CHECK(novusfs_write(&fs, ino, 0u, buf, 500u * NOVUSFS_BLOCK_SIZE) ==
        (INT64)(500u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  before = novusfs_balloc_free_count(&fs);
  device_fail_fired = 0u;
  device_fail_after = 2u; /* the second write of the request: its first record */
  pattern(buf, 20u * NOVUSFS_BLOCK_SIZE, 32);
  w = novusfs_write(&fs, ino, 500u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  after = novusfs_balloc_free_count(&fs);
  CHECK(w == -1);
  CHECK(device_fail_fired == 1u);
  CHECK(after == before);
  printf("[BMAPALLOC] first record failed: w=%lld, free %llu -> %llu\n",
         (long long)w, (unsigned long long)before,
         (unsigned long long)after);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 500u * NOVUSFS_BLOCK_SIZE);
  CHECK(pointers_all_allocated(&in));
  CHECK(verify_prefix(ino, 500u * NOVUSFS_BLOCK_SIZE, 31) == 0);
  /* The retry lands the whole extension. */
  w = novusfs_write(&fs, ino, 500u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  CHECK(w == (INT64)(20u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 520u * NOVUSFS_BLOCK_SIZE);
  pattern(back, 20u * NOVUSFS_BLOCK_SIZE, 32);
  CHECK(novusfs_read(&fs, ino, 500u * NOVUSFS_BLOCK_SIZE, back,
                     20u * NOVUSFS_BLOCK_SIZE) == (INT64)(20u * NOVUSFS_BLOCK_SIZE));
  {
    UINT8 want[20u * NOVUSFS_BLOCK_SIZE];

    pattern(want, 20u * NOVUSFS_BLOCK_SIZE, 32);
    CHECK(memcmp(back, want, 20u * NOVUSFS_BLOCK_SIZE) == 0);
  }
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "first.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);

  /* ---- 3. a new L1 in the double-indirect tree, linked into a diblk whose
   * write fails: the new level must be given back, not leaked. ---- */
  CHECK(mount_fresh(&dev) == 0);
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "dbl.bin");
  CHECK(ino != 0u);
  pattern(buf, 1024u * NOVUSFS_BLOCK_SIZE, 41);
  CHECK(novusfs_write(&fs, ino, 0u, buf, 1024u * NOVUSFS_BLOCK_SIZE) ==
        (INT64)(1024u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.diblk != 0u);
  CHECK(pointers_all_allocated(&in));
  before = novusfs_balloc_free_count(&fs);
  device_fail_fired = 0u;
  device_fail_block = in.diblk;
  pattern(buf, 20u * NOVUSFS_BLOCK_SIZE, 42);
  /* lblk 1024..1043 crosses the 1031 boundary where a second L1 is linked. */
  w = novusfs_write(&fs, ino, 1024u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  after = novusfs_balloc_free_count(&fs);
  CHECK(w == -1);
  CHECK(device_fail_fired == 1u);
  CHECK(after == before);
  printf("[BMAPALLOC] diblk link failed: w=%lld, free %llu -> %llu\n",
         (long long)w, (unsigned long long)before,
         (unsigned long long)after);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 1024u * NOVUSFS_BLOCK_SIZE);
  CHECK(pointers_all_allocated(&in));
  CHECK(verify_prefix(ino, 1024u * NOVUSFS_BLOCK_SIZE, 41) == 0);

  /* Retry and then drop everything: the volume comes back whole. */
  w = novusfs_write(&fs, ino, 1024u * NOVUSFS_BLOCK_SIZE, buf,
                    20u * NOVUSFS_BLOCK_SIZE);
  CHECK(w == (INT64)(20u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 1044u * NOVUSFS_BLOCK_SIZE);
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "dbl.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);

  /* ---- 4. a failed write into a hole must leave the hole a hole. ----
   * The level block is updated before the record is appended, and it is
   * written straight to the medium. When the request then fails, the rollback
   * only trims from the file's old end on - so a block mapped inside the file
   * (a hole the request was about to fill) stays named by the mapping while
   * the request reports failure. The file's contents change behind the
   * caller's back: the hole reads as whatever that block held before, which
   * is the block of a file that was deleted a moment ago, and the block stays
   * marked used for good. */
  CHECK(mount_fresh(&dev) == 0);
  /* Lay down a recognisable pattern, then delete the file: its blocks are
   * free again and still hold those bytes. */
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "victim.bin");
  CHECK(ino != 0u);
  pattern(buf, 200u * NOVUSFS_BLOCK_SIZE, 51);
  CHECK(novusfs_write(&fs, ino, 0u, buf, 200u * NOVUSFS_BLOCK_SIZE) ==
        (INT64)(200u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "victim.bin") == 0);

  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "hole.bin");
  CHECK(ino != 0u);
  pattern(buf, NOVUSFS_BLOCK_SIZE, 52);
  /* One block at 400: lblk 0..399 is a hole and the inode has an iblk. */
  CHECK(novusfs_write(&fs, ino, 400u * NOVUSFS_BLOCK_SIZE, buf,
                      NOVUSFS_BLOCK_SIZE) == (INT64)NOVUSFS_BLOCK_SIZE);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.iblk != 0u);
  CHECK(novusfs_inode_bmap(&fs, &in, 300u, 0) == 0u);
  before = novusfs_balloc_free_count(&fs);
  device_fail_fired = 0u;
  device_fail_after = 2u; /* 1: the iblk entry, 2: the record append */
  pattern(buf, NOVUSFS_BLOCK_SIZE, 53);
  w = novusfs_write(&fs, ino, 300u * NOVUSFS_BLOCK_SIZE, buf,
                    NOVUSFS_BLOCK_SIZE);
  after = novusfs_balloc_free_count(&fs);
  CHECK(w == -1);
  CHECK(device_fail_fired == 1u);
  printf("[BMAPALLOC] hole write failed: w=%lld, free %llu -> %llu\n",
         (long long)w, (unsigned long long)before,
         (unsigned long long)after);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 401u * NOVUSFS_BLOCK_SIZE);
  CHECK(novusfs_inode_bmap(&fs, &in, 300u, 0) == 0u);
  CHECK(after == before);
  CHECK(pointers_all_allocated(&in));
  CHECK(novusfs_read(&fs, ino, 300u * NOVUSFS_BLOCK_SIZE, back,
                     NOVUSFS_BLOCK_SIZE) == (INT64)NOVUSFS_BLOCK_SIZE);
  {
    UINT32 nonzero = 0u;

    for (UINT32 i = 0; i < NOVUSFS_BLOCK_SIZE; i++) {
      if (back[i] != 0u) {
        nonzero++;
      }
    }
    printf("[BMAPALLOC] hole bytes after the failed write: %u nonzero\n",
           nonzero);
    CHECK(nonzero == 0u);
  }
  /* The retry has to land, and only then may the hole hold data. */
  w = novusfs_write(&fs, ino, 300u * NOVUSFS_BLOCK_SIZE, buf,
                    NOVUSFS_BLOCK_SIZE);
  CHECK(w == (INT64)NOVUSFS_BLOCK_SIZE);
  {
    UINT8 want[NOVUSFS_BLOCK_SIZE];

    pattern(want, NOVUSFS_BLOCK_SIZE, 53);
    CHECK(novusfs_read(&fs, ino, 300u * NOVUSFS_BLOCK_SIZE, back,
                       NOVUSFS_BLOCK_SIZE) == (INT64)NOVUSFS_BLOCK_SIZE);
    CHECK(memcmp(back, want, NOVUSFS_BLOCK_SIZE) == 0);
  }
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "hole.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);

  /* ---- 5. the bitmap survives a remount with the same free count. ---- */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);
  CHECK(bad_device_calls == 0u);

  printf("[BMAPALLOC-TEST] %u checks, %u failures\n", checks, failures);
  novusfs_unmount(&fs);
  return failures != 0u ? 1 : 0;
}
