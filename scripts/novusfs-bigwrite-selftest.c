#include "../kernel/errno.h"
/* Host-side check for "a write larger than the WAL ring still lands".
 *
 * NovusFS logs one full 4 KiB image per block of a request inside a single
 * transaction, and a transaction cannot reclaim the records it is still
 * writing (wal_make_room() refuses to push the tail past a record whose txid
 * is the active one).  The ring is NOVUSFS_WAL_BLOCKS images, so a request
 * above roughly 240 KiB reached "no room", aborted, and left every block it
 * had already allocated marked used in the bitmap with no inode naming it.
 *
 * vfs_write_file() hands the whole buffer to one fs->write() call, so a 1 MiB
 * update package - the size of a real staging write on the 8 MiB system
 * volume - failed with a bare short write and leaked ~64 blocks per attempt.
 * On a 2048-block volume that is 3 % of the volume gone per retry, which is
 * what "space gets tight after writing a 1 MiB staging file" looked like.
 *
 * This test pins both halves of the repair:
 *   - a single 1 MiB write into a fresh file succeeds and costs exactly the
 *     blocks it needs (data + one indirect level), the same as 4 KiB writes;
 *   - a 1 MiB write that runs out of space returns -1 *and* gives every block
 *     it had allocated back, so a retry on a full volume cannot slowly eat it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define MIB (1024u * 1024u)
#define MIB_BLOCKS (MIB / NOVUSFS_BLOCK_SIZE) /* 256 */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 big[MIB];
static UINT8 big2[2u * MIB];
static UINT8 back[MIB];
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 bad_device_calls;
static UINT64 device_writes;
static UINT64 device_fail_at; /* one-shot write error, 0 = never */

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

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  device_writes++;
  if (device_fail_at != 0u && device_writes == device_fail_at) {
    device_fail_at = 0u; /* exactly one write fails, the disk is back after */
    return -1;
  }
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *buf++;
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

/* Every byte of `big` carries its offset, so a block written at the wrong
 * place is caught instead of merely "some data came back". */
static void pattern(UINT8 *buf, UINT64 len, UINT32 salt) {
  UINT64 i;

  for (i = 0; i < len; i++) {
    buf[i] = (UINT8)((i * 31u + (i >> 8) + salt) & 0xFFu);
  }
}

static int verify_region(UINT32 ino, UINT64 len, UINT32 salt) {
  UINT64 off;

  for (off = 0; off < len; off += MIB) {
    UINT64 n = len - off < MIB ? len - off : MIB;
    UINT8 want[MIB];
    INT64 r;

    pattern(want, n, salt);
    r = novusfs_read(&fs, ino, off, back, n);
    if (r != (INT64)n) {
      return -1;
    }
    if (memcmp(back, want, (size_t)n) != 0) {
      return -2;
    }
  }
  return 0;
}

static int mount_fresh(blkdev_t *dev) {
  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, dev) != 0) {
    return -1;
  }
  novusfs_unmount(&fs);
  return novusfs_mount(&fs, dev);
}

int main(void) {
  blkdev_t dev = {
    .name = "bigwrite", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  novusfs_inode_t in;
  UINT64 free0, after_big, free_before_fail, free_after_fail;
  UINT32 ino, seg_ino, good = 0, probe, i;
  INT64 w;

  CHECK(mount_fresh(&dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 > 1700u);
  printf("[BIGWRITE] volume %u blocks, %llu free before any write\n",
         BLOCKS, (unsigned long long)free0);

  /* ---- 1. one 1 MiB write, a single call: the staging case. ---- */
  pattern(big, MIB, 7);
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "stage.bin");
  CHECK(ino != 0u);
  w = novusfs_write(&fs, ino, 0u, big, MIB);
  CHECK(w == (INT64)MIB);
  if (w != (INT64)MIB) {
    printf("[BIGWRITE] single 1 MiB write returned %lld\n", (long long)w);
  }
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == MIB);
  after_big = novusfs_balloc_free_count(&fs);
  /* 256 data blocks plus one indirect level: the same cost 4 KiB writes pay,
   * so the repair did not turn a big write into a cheaper or dearer one. */
  CHECK(free0 - after_big == MIB_BLOCKS + 1u);
  printf("[BIGWRITE] 1 MiB in one call: %llu blocks used (data %u + indirect)\n",
         (unsigned long long)(free0 - after_big), MIB_BLOCKS);
  CHECK(verify_region(ino, MIB, 7) == 0);

  /* Also exercise the two sides of the 48-block segment boundary directly:
   * one segment, then one block more. */
  seg_ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "seg.bin");
  CHECK(seg_ino != 0u);
  pattern(big, 49u * NOVUSFS_BLOCK_SIZE, 11);
  CHECK(novusfs_write(&fs, seg_ino, 0u, big, 48u * NOVUSFS_BLOCK_SIZE) ==
        (INT64)(48u * NOVUSFS_BLOCK_SIZE));
  CHECK(novusfs_write(&fs, seg_ino, 48u * NOVUSFS_BLOCK_SIZE,
                      big + 48u * NOVUSFS_BLOCK_SIZE,
                      NOVUSFS_BLOCK_SIZE) == (INT64)NOVUSFS_BLOCK_SIZE);
  CHECK(verify_region(seg_ino, 49u * NOVUSFS_BLOCK_SIZE, 11) == 0);
  /* One call that spans the boundary; the first 48 blocks are one segment and
   * the rest a second one. */
  CHECK(novusfs_write(&fs, seg_ino, 0u, big, 49u * NOVUSFS_BLOCK_SIZE) ==
        (INT64)(49u * NOVUSFS_BLOCK_SIZE));
  CHECK(verify_region(seg_ino, 49u * NOVUSFS_BLOCK_SIZE, 11) == 0);
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "seg.bin") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == after_big);

  /* ---- 2. the image still mounts with the file intact. ---- */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == after_big);
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "stage.bin") == ino);
  CHECK(verify_region(ino, MIB, 7) == 0);

  /* ---- 3. a write that does not fit must not eat the volume. ---- */
  for (i = 0; i < 16u; i++) {
    char name[24];
    UINT32 file;

    (void)snprintf(name, sizeof(name), "fill%u.bin", i);
    file = novusfs_creat(&fs, NOVUSFS_ROOT_INO, name);
    CHECK(file != 0u);
    pattern(big, MIB, 100u + i);
    w = novusfs_write(&fs, file, 0u, big, MIB);
    CHECK(w == (INT64)MIB);
    good++;
    if (novusfs_balloc_free_count(&fs) < 300u) {
      break;
    }
  }
  CHECK(good >= 5u);
  CHECK(novusfs_balloc_free_count(&fs) < 300u);

  /* Now a 2 MiB request against the few blocks that are left: it fails deep
   * inside the request, after allocating data blocks *and* the indirect level
   * that maps them. All of it has to come back. */
  {
    char name[24];
    UINT32 file;

    (void)snprintf(name, sizeof(name), "fill%u.bin", good);
    file = novusfs_creat(&fs, NOVUSFS_ROOT_INO, name);
    CHECK(file != 0u);
    pattern(big2, 2u * MIB, 41);
    free_before_fail = novusfs_balloc_free_count(&fs);
    w = novusfs_write(&fs, file, 0u, big2, 2u * MIB);
    free_after_fail = novusfs_balloc_free_count(&fs);
    CHECK(w == SVC_ENOSPC);
    CHECK(novusfs_inode_read(&fs, file, &in) == 0);
    CHECK(in.size == 0u);
    CHECK(in.blocks == 0u);
    CHECK(in.iblk == 0u && in.diblk == 0u);
    CHECK(free_after_fail == free_before_fail);
    printf("[BIGWRITE] out-of-space 2 MiB write: w=%lld, free %llu -> %llu, "
           "size=%u blocks=%u iblk=%llu\n", (long long)w,
           (unsigned long long)free_before_fail,
           (unsigned long long)free_after_fail, in.size, in.blocks,
           (unsigned long long)in.iblk);
  }

  /* The prefix files are the ones that fit; they still read back. */
  probe = novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "fill0.bin");
  CHECK(probe != 0u);
  CHECK(verify_region(probe, MIB, 100) == 0);

  /* ---- 4. even after the failure the volume mounts with the same free
   * count: the rollback's inode trim is durable, not just in memory. ---- */
  free_after_fail = novusfs_balloc_free_count(&fs);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_after_fail);
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "stage.bin") == ino);
  CHECK(verify_region(ino, MIB, 7) == 0);

  /* ---- 5. and deleting everything returns the volume to its free count. ---- */
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "stage.bin") == 0);
  for (i = 0; i < good; i++) {
    char name[24];

    (void)snprintf(name, sizeof(name), "fill%u.bin", i);
    CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, name) == 0);
  }
  {
    char name[24];

    (void)snprintf(name, sizeof(name), "fill%u.bin", good + 1u);
    (void)novusfs_unlink(&fs, NOVUSFS_ROOT_INO, name); /* the empty one */
  }
  CHECK(novusfs_balloc_free_count(&fs) == free0);
  CHECK(bad_device_calls == 0u);

  /* ---- 6. a disk error in the middle of the request must not cost blocks
   * either: the rollback returns what the half-written request allocated. ---- */
  CHECK(mount_fresh(&dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "flaky.bin");
  CHECK(ino != 0u);
  pattern(big, MIB, 55);
  device_fail_at = device_writes + 20u; /* inside the first segment's redo */
  w = novusfs_write(&fs, ino, 0u, big, MIB);
  CHECK(w == -1);
  CHECK(device_fail_at == 0u); /* the injection did fire */
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 0u);
  CHECK(in.blocks == 0u);
  CHECK(in.iblk == 0u && in.diblk == 0u);
  free_after_fail = novusfs_balloc_free_count(&fs);
  CHECK(free_after_fail == free0);
  printf("[BIGWRITE] device error mid-write: w=%lld, free %llu -> %llu, "
         "size=%u blocks=%u\n", (long long)w, (unsigned long long)free0,
         (unsigned long long)free_after_fail, in.size, in.blocks);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0);
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "flaky.bin") == ino);

  printf("[BIGWRITE-TEST] %u checks, %u failures\n", checks, failures);
  novusfs_unmount(&fs);
  return failures != 0u ? 1 : 0;
}
