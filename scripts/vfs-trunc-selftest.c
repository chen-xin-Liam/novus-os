/* Host-side check for open(O_TRUNC): emptying a file through the VFS.
 *
 * The kernel's open() took a flags word and only ever looked at bit 0
 * ("create when missing"). O_TRUNC (0x200) was accepted and ignored, and the
 * VFS had no truncate operation to call anyway, so every rewrite of a file was
 * really "write at offset 0" - which leaves everything the file used to hold
 * past the new end in place. `echo short > f` over a longer f stayed long, and
 * the shell and the file manager only looked right because each of them
 * unlinked the target first: a full disk or a failed create then cost the user
 * the file instead of leaving an empty one.
 *
 * What this check requires of a truncate, in order:
 *   - size goes to 0 and a read returns nothing, not the old blocks;
 *   - every block of the file comes back to the bitmap (free count exact, no
 *     leak and no double free), and the inode names none of them;
 *   - the emptied file takes a new, shorter write with no stale tail;
 *   - truncating an empty file, a directory, or a missing inode changes
 *     nothing and says so;
 *   - the state survives a remount;
 *   - a device error while the cleared inode is being written leaves the file
 *     exactly as it was: nothing is released before the inode that named those
 *     blocks is durable.
 *
 * The second half covers the same tail rule one level up, in vfs_write_file():
 * a whole-file write shorter than the file already is - the update service
 * journal is the kernel caller that changes length - must shrink the file, and
 * the shorter size must survive a remount. Without it the reader of that file
 * parsed the new head together with the previous, longer record.
 *
 * Build/run: scripts/vfs-trunc-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define FILE_LEN 20000u /* five blocks: past the direct pointers, no indirect */
#define SHORT_LEN 100u

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 data[FILE_LEN];
static UINT8 back[FILE_LEN];
static novusfs_fs_t fs;
static vfs_fs_t *view;
static UINT32 checks, failures;
static UINT64 bad_device_calls;
static UINT64 device_writes;
static UINT64 device_fail_block; /* write errors on this block, 0 = none */
static UINT32 device_fail_left;  /* how many of those writes still fail */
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
  if (device_fail_block != 0u && block == device_fail_block &&
      device_fail_left != 0u) {
    device_fail_left--; /* the disk answers again once this budget is spent */
    device_fail_fired++;
    return -1;
  }
  memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *d, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *d++;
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

VOID novus_rs_sha256(const UINT8 *d, UINT64 len, UINT8 *out) {
  (void)d;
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

/* Every block the inode names has to be one the bitmap says is used; the
 * reverse direction (used but unreachable) is what the free count measures. */
static int pointers_all_allocated(const novusfs_inode_t *in) {
  UINT64 *level;
  UINT32 i;

  for (i = 0; i < NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u &&
        novusfs_balloc_is_used(&fs, in->dblock[i]) != 1) {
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
  if (in->diblk != 0u && novusfs_balloc_is_used(&fs, in->diblk) != 1) {
    return 0;
  }
  return 1;
}

static int file_matches(UINT32 ino, UINT64 len, UINT32 salt) {
  UINT8 want[FILE_LEN];

  pattern(want, len, salt);
  if (len > FILE_LEN) {
    return 0;
  }
  memset(back, 0, sizeof(back));
  if (novusfs_read(&fs, ino, 0, back, len) != (INT64)len) {
    return 0;
  }
  return memcmp(back, want, (size_t)len) == 0;
}

static UINT64 inode_table_block(UINT32 ino) {
  /* 128-byte inodes, 32 per block. */
  return fs.sb.inode_tbl_start + (UINT64)(ino / 32u);
}

int main(void) {
  blkdev_t dev = {
    .name = "vfs-trunc", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT64 free_empty, free_full, free_after, free_keep;
  UINT32 ino, dir_ino;
  novusfs_inode_t in;

  if (mount_fresh(&dev) != 0) {
    fprintf(stderr, "FAIL: could not format/mount the 8 MiB volume\n");
    return 1;
  }
  free_empty = novusfs_balloc_free_count(&fs);
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);

  /* A five-block file: blocks 0..4 of the mapping. */
  pattern(data, FILE_LEN, 7u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == FILE_LEN);
    CHECK(mode == VFS_MODE_FILE);
  }
  free_full = novusfs_balloc_free_count(&fs);
  CHECK(free_full == free_empty - 5u);
  CHECK(file_matches(ino, FILE_LEN, 7u));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.blocks == 5u);
  CHECK(pointers_all_allocated(&in));

  /* The file is emptied in place. */
  CHECK(vfs_truncate(view, ino) == 0);
  {
    UINT64 size = 12345;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == 0u);
    CHECK(mode == VFS_MODE_FILE);
  }
  CHECK(view->read(view, ino, 0, back, FILE_LEN) == 0);
  free_after = novusfs_balloc_free_count(&fs);
  CHECK(free_after == free_empty);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.size == 0u);
  CHECK(in.blocks == 0u);
  CHECK(in.iblk == 0u);
  CHECK(in.diblk == 0u);
  {
    UINT32 i;
    int all_zero = 1;

    for (i = 0; i < NOVUSFS_NDIR; i++) {
      if (in.dblock[i] != 0u) {
        all_zero = 0;
      }
    }
    CHECK(all_zero);
  }

  /* Truncating an empty file is a no-op that reports success. */
  free_keep = novusfs_balloc_free_count(&fs);
  CHECK(vfs_truncate(view, ino) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_keep);

  /* A shorter write now leaves nothing of the old contents behind. */
  pattern(data, SHORT_LEN, 11u);
  CHECK(vfs_write_file(view, "/big.bin", data, SHORT_LEN) == 0);
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == SHORT_LEN);
  }
  CHECK(file_matches(ino, SHORT_LEN, 11u));
  CHECK(view->read(view, ino, SHORT_LEN, back, 16) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 1u);

  /* The size and the bitmap survive a remount: the cleared inode is on the
   * medium, not only in memory. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  view = vfs_novusfs_wrap(&fs);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == SHORT_LEN);
  }
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 1u);
  CHECK(file_matches(ino, SHORT_LEN, 11u));

  /* A directory and a missing inode are refused, and nothing is released. */
  dir_ino = fs.sb.root_inode;
  free_keep = novusfs_balloc_free_count(&fs);
  CHECK(vfs_truncate(view, dir_ino) == -1);
  CHECK(vfs_truncate(view, 900u) == -1);
  CHECK(novusfs_balloc_free_count(&fs) == free_keep);

  /* One write error on the inode-table block is healed by the retry inside the
   * commit: the truncate completes and hands back exactly the file's blocks.
   * Before the retry existed the single failure ended the redo, the commit
   * retired the group anyway, and the file stayed as it was under a "failed"
   * answer - see the persistent case below for what that cost. */
  pattern(data, FILE_LEN, 23u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  free_full = novusfs_balloc_free_count(&fs);
  CHECK(free_full == free_empty - 5u);
  device_fail_block = inode_table_block(ino);
  device_fail_left = 1u;
  device_fail_fired = 0u;
  CHECK(vfs_truncate(view, ino) == 0);
  CHECK(device_fail_fired == 1u);
  {
    UINT64 size = 1u;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == 0u);
  }
  CHECK(novusfs_balloc_free_count(&fs) == free_empty);
  CHECK(novusfs_wal_used_bytes(&fs) == 0u);

  /* A block that keeps refusing. The commit marker is already on the medium,
   * so the transaction IS committed: the call reports success and the ring
   * keeps the group, because the home inode could not be written yet. What
   * must never happen is the old behaviour - retiring the group, which threw
   * away the only copy of the cleared inode and left the file whole forever
   * under a "committed" answer. Nothing may be handed back while the home
   * inode still names the blocks, and a remount after the device recovers
   * has to finish the redo instead of leaving the truncate half done. */
  pattern(data, FILE_LEN, 23u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  free_full = novusfs_balloc_free_count(&fs);
  CHECK(free_full == free_empty - 5u);
  device_fail_block = inode_table_block(ino);
  device_fail_left = 1000u;
  device_fail_fired = 0u;
  CHECK(vfs_truncate(view, ino) == -1);
  CHECK(device_fail_fired >= 2u); /* the commit retried before keeping the group */
  CHECK(novusfs_wal_used_bytes(&fs) != 0u);
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    /* The home image is one failed write behind, and it still says the file
     * is whole: that is why nothing may be freed here. */
    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == FILE_LEN);
  }
  CHECK(novusfs_balloc_free_count(&fs) == free_full);
  CHECK(file_matches(ino, FILE_LEN, 23u));
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.blocks == 5u);
  CHECK(pointers_all_allocated(&in));

  /* The device answers again; the remount replays the kept group. */
  device_fail_block = 0u;
  device_fail_left = 0u;
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  view = vfs_novusfs_wrap(&fs);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  {
    UINT64 size = 1u;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == 0u);
  }
  CHECK(novusfs_balloc_free_count(&fs) == free_empty);

  /* Retrying on a disk that answers works, and returns exactly five blocks. */
  CHECK(vfs_truncate(view, ino) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_empty);

  /* A whole-file write that is shorter than what the file holds has to
   * shrink it. vfs_write_file() is the writer the kernel's own components
   * use (the update service journal is 60..120 bytes depending on the
   * message, the session record is fixed), and it wrote at offset 0 only:
   * the file stayed at the old size and every byte past `len` survived, so a
   * 60-byte journal was read back as the previous 120-byte one plus a new
   * head. The reader trusts the size it gets, so the record it parsed was
   * never the one that was written. */
  pattern(data, FILE_LEN, 31u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 5u);
  pattern(data, SHORT_LEN, 37u);
  CHECK(vfs_write_file(view, "/big.bin", data, SHORT_LEN) == 0);
  {
    UINT64 size = 12345;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == SHORT_LEN);
    CHECK(mode == VFS_MODE_FILE);
  }
  CHECK(file_matches(ino, SHORT_LEN, 37u));
  CHECK(view->read(view, ino, SHORT_LEN, back, 16) == 0); /* past the new end */
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 1u);
  CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
  CHECK(in.blocks == 1u);
  CHECK(in.iblk == 0u);
  CHECK(in.diblk == 0u);
  CHECK(pointers_all_allocated(&in));

  /* Between the two extremes: four old blocks down to two, still a shrink
   * inside blocks the file already owned. */
  pattern(data, FILE_LEN, 41u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  {
    const UINT32 mid_len = NOVUSFS_BLOCK_SIZE + 100u;

    pattern(data, mid_len, 43u);
    CHECK(vfs_write_file(view, "/big.bin", data, mid_len) == 0);
    {
      UINT64 size = 0;
      UINT16 mode = 0;

      CHECK(view->stat(view, ino, &size, &mode) == 0);
      CHECK(size == mid_len);
    }
    CHECK(file_matches(ino, mid_len, 43u));
    CHECK(novusfs_balloc_free_count(&fs) == free_empty - 2u);
    CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
    CHECK(in.blocks == 2u);

    /* Empty content is a shrink to zero, not a no-op. */
    CHECK(vfs_write_file(view, "/big.bin", data, 0u) == 0);
    {
      UINT64 size = 12345;
      UINT16 mode = 0;

      CHECK(view->stat(view, ino, &size, &mode) == 0);
      CHECK(size == 0u);
    }
    CHECK(novusfs_balloc_free_count(&fs) == free_empty);
    CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
    CHECK(in.blocks == 0u);
    CHECK(in.iblk == 0u);
    CHECK(in.diblk == 0u);
  }

  /* The shorter inode survives a remount: the size the writer asked for is on
   * the medium, not only in the in-memory copy. */
  pattern(data, FILE_LEN, 47u);
  CHECK(vfs_write_file(view, "/big.bin", data, FILE_LEN) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 5u);
  pattern(data, SHORT_LEN, 53u);
  CHECK(vfs_write_file(view, "/big.bin", data, SHORT_LEN) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  view = vfs_novusfs_wrap(&fs);
  ino = vfs_lookup_path(view, "/big.bin");
  CHECK(ino != 0u);
  {
    UINT64 size = 0;
    UINT16 mode = 0;

    CHECK(view->stat(view, ino, &size, &mode) == 0);
    CHECK(size == SHORT_LEN);
  }
  CHECK(file_matches(ino, SHORT_LEN, 53u));
  CHECK(novusfs_balloc_free_count(&fs) == free_empty - 1u);
  /* Back to an empty volume for the sections that measure against free_empty. */
  CHECK(vfs_truncate(view, ino) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free_empty);

  /* Depth 2: a file big enough to need the double-indirect block. The
   * sections above only reach the direct and single-indirect levels, so a
   * trim that stopped there would empty the inode, report size 0 and leak
   * one diblk + one L1 + one L2 per file - invisible to every check above,
   * because each of them measures a file below 524 blocks. */
  {
    const UINT64 deep_blocks = 1100u; /* past NDIR + 512: needs diblk */
    const UINT64 deep_len = deep_blocks * NOVUSFS_BLOCK_SIZE;
    UINT8       *deep = (UINT8 *)malloc((size_t)deep_len);
    UINT64       b;

    CHECK(deep != NULL);
    if (deep != NULL) {
      for (b = 0; b < deep_len; b++) {
        deep[b] = (UINT8)((b / NOVUSFS_BLOCK_SIZE) * 37u + (b % 251u));
      }
      CHECK(vfs_write_file(view, "/deep.bin", deep, (UINT32)deep_len) == 0);
      ino = vfs_lookup_path(view, "/deep.bin");
      CHECK(ino != 0u);
      {
        UINT64 size = 0;
        UINT16 mode = 0;

        CHECK(view->stat(view, ino, &size, &mode) == 0);
        CHECK(size == deep_len);
      }
      CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
      CHECK(in.diblk != 0u); /* the level this section exists for */
      CHECK(pointers_all_allocated(&in));
      /* Three samples: first, middle and last block read back. */
      CHECK(view->read(view, ino, 0, back, 512) == 512);
      CHECK(memcmp(back, deep, 512) == 0);
      CHECK(view->read(view, ino, deep_len / 2u, back, 512) == 512);
      CHECK(memcmp(back, deep + deep_len / 2u, 512) == 0);
      CHECK(view->read(view, ino, deep_len - 512u, back, 512) == 512);
      CHECK(memcmp(back, deep + deep_len - 512u, 512) == 0);

      /* Every block, including the indirect layers, comes back. */
      CHECK(vfs_truncate(view, ino) == 0);
      CHECK(novusfs_balloc_free_count(&fs) == free_empty);
      {
        UINT64 size = 12345;
        UINT16 mode = 0;

        CHECK(view->stat(view, ino, &size, &mode) == 0);
        CHECK(size == 0u);
      }
      CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 0u);
      CHECK(in.iblk == 0u);
      CHECK(in.diblk == 0u);

      /* And it stays empty across a remount: nothing was left half-freed. */
      novusfs_unmount(&fs);
      CHECK(novusfs_mount(&fs, &dev) == 0);
      view = vfs_novusfs_wrap(&fs);
      CHECK(novusfs_balloc_free_count(&fs) == free_empty);
      ino = vfs_lookup_path(view, "/deep.bin");
      CHECK(ino != 0u);
      CHECK(novusfs_inode_read(&fs, ino, &in) == 0);
      CHECK(in.size == 0u);
      CHECK(in.diblk == 0u);
      free(deep);
    }
  }

  /* The whole run never asked the device for something outside the volume. */
  CHECK(bad_device_calls == 0u);
  CHECK(device_writes != 0u);

  fprintf(stderr, "[VFSTRUNC-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
