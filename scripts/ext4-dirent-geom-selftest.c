/**
 * Novus OS - ext4 directory record geometry test (host).
 *
 * A directory block is a chain of records, and every scan in fs/ext4/dir.c
 * walks it by hopping rec_len bytes at a time and then trusting the 8-bit name
 * length behind the header. Neither number was ever checked against the other,
 * so a block that is not a record chain at all still got walked as one:
 *
 *   - the name read runs out of its own record into the next one, and when the
 *     record sits at the end of a 4 KiB block it runs out of the block - 255
 *     bytes of whatever follows g_dirblk, delivered to the caller as a file
 *     name;
 *   - dir_add_entry() charges dir_rec_len(name_len) bytes to the record and
 *     hands the rest over as slack. `rest` underflows when the name is longer
 *     than the record, the "slack" comes out huge, and the new entry is written
 *     at off + used: past the end of the block buffer, i.e. a write outside
 *     g_dirblk, reported to the caller as a successful create.
 *
 * metadata_csum does not cover either case. Its tail protects a block against
 * being read as a mixture of two versions, but an ext2/ext3 volume has no tail
 * at all, and a block whose tail is twelve zero bytes is explicitly accepted as
 * "never stamped" (see dir_block_whole).
 *
 * What this test drives, on a volume the driver formatted:
 *
 *   1. a block whose second record claims a 255-byte name in a 12-byte record:
 *      listing and lookup refuse the directory instead of delivering a name
 *      taken from outside the record
 *   2. a block packed with full 12-byte records whose last one claims the same
 *      over-long name: create refuses instead of writing past the block (and
 *      reporting success for a name that never reached the medium)
 *   3. a record whose rec_len is not 4-byte aligned is refused the same way
 *   4. an untouched directory still creates, lists, looks up and unlinks: the
 *      gate must not refuse a legal chain
 *   5. a metadata_csum volume (stamped the way mkfs.ext4 does, so the driver's
 *      own dir_write() produces the tails) passes the gate and still works -
 *      the buffer bound is the block size, not room(), because a legal record
 *      may run into the tail
 *
 * Usage: ext4-dirent-geom-selftest
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", (int)__LINE__, #c); \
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
  memcpy(g_medium + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return med_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return med_write(dev->ctx, sector, count, buf);
}

/* ---- medium / directory fixtures --------------------------------------- */

static void fresh_volume(ext4_fs_t *fs) {
  memset(g_medium, 0, (size_t)VOL_BYTES);
  memset(fs, 0, sizeof(*fs));
  if (ext4_format(fs, &g_dev, VOL_BYTES) != 0) {
    fprintf(stderr, "format failed\n");
    exit(2);
  }
}

/* Physical block 0 of the root directory, as it sits on the medium. */
static UINT8 *root_block(ext4_fs_t *fs) {
  ext4_inode_t root;
  UINT64       phys = 0;

  if (ext4_inode_read(fs, ROOT_INO, &root) != 0 ||
      ext4_map_block(fs, ROOT_INO, &root, 0u, &phys) != 1 || phys == 0u) {
    fprintf(stderr, "root block unmapped\n");
    exit(2);
  }
  return g_medium + phys * fs->block_size;
}

/* One directory record. `ino` 0 makes it a deleted record (its name bytes are
 * never read). */
static void put_rec(UINT8 *blk, UINT32 off, UINT32 ino, UINT32 rec,
                    UINT32 nlen, const char *name) {
  blk[off + 0u] = (UINT8)(ino & 0xFFu);
  blk[off + 1u] = (UINT8)((ino >> 8) & 0xFFu);
  blk[off + 2u] = (UINT8)((ino >> 16) & 0xFFu);
  blk[off + 3u] = (UINT8)((ino >> 24) & 0xFFu);
  blk[off + 4u] = (UINT8)(rec & 0xFFu);
  blk[off + 5u] = (UINT8)((rec >> 8) & 0xFFu);
  blk[off + 6u] = (UINT8)(nlen & 0xFFu);
  blk[off + 7u] = 1u;
  if (name != NULL) {
    memcpy(blk + off + 8u, name, strlen(name));
  }
}

/* Every block begins with "." and "..", and the driver only ever leaves the
 * last record slack. This writes a chain where every record but the last is
 * exactly as long as its own name needs, which is what makes the scan reach the
 * end of the block. */
static void fill_full_records(UINT8 *blk, UINT32 block_size) {
  UINT32 off = 0u;
  UINT32 n = 0u;

  memset(blk, 0, block_size);
  put_rec(blk, 0u, ROOT_INO, 12u, 1u, ".");
  put_rec(blk, 12u, ROOT_INO, 12u, 2u, "..");
  for (off = 24u; off + 12u <= block_size; off += 12u) {
    put_rec(blk, off, 0u, 12u, 0u, NULL);
    n++;
  }
  (void)n;
}

/* A chain of full records (nothing has slack) whose last record claims a
 * 255-byte name: 264 bytes charged against a 12-byte record. */
static void craft_underflow_tail(ext4_fs_t *fs) {
  UINT8 *blk = root_block(fs);
  UINT32 bs = fs->block_size;

  fill_full_records(blk, bs);
  put_rec(blk, bs - 12u, 99u, 12u, 255u, NULL);
  /* The bytes the name claims to occupy: real, printable, and outside the
   * record. A reader that trusts name_len picks them up as a file name. */
  memset(blk + bs - 12u + 8u, 'Q', 4u);
}

/* The second record claims a 255-byte name inside 12 bytes, so the name read
 * leaves the record and - for a record that sits at the end of the block -
 * leaves the block. Here it leaves the record only; the point is that every
 * name from that record on is untrustworthy. */
static void craft_overlong_middle(ext4_fs_t *fs) {
  UINT8 *blk = root_block(fs);
  UINT32 bs = fs->block_size;
  UINT32 off;

  memset(blk, 0, bs);
  put_rec(blk, 0u, ROOT_INO, 12u, 1u, ".");
  put_rec(blk, 12u, 99u, 12u, 255u, NULL);
  put_rec(blk, 24u, ROOT_INO, 12u, 2u, "..");
  for (off = 36u; off + 12u <= bs; off += 12u) {
    put_rec(blk, off, 0u, 12u, 0u, NULL);
  }
}

/* ---- callbacks --------------------------------------------------------- */

typedef struct {
  UINT32 names;
  UINT32 longest;
  UINT32 saw_root;
} list_ctx_t;

static void list_cb(void *arg, UINT32 ino, const char *name) {
  list_ctx_t *c = (list_ctx_t *)arg;
  UINT32      n = (UINT32)strlen(name);

  c->names++;
  if (n > c->longest) {
    c->longest = n;
  }
  if (ino == ROOT_INO) {
    c->saw_root++;
  }
}

int main(void) {
  ext4_fs_t  fs;
  UINT32     i;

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

  /* ---- 1. an over-long name in a 12-byte record: listing and lookup refuse
   * ---- the directory instead of delivering a name taken from the next record
   */
  {
    list_ctx_t lc;

    fresh_volume(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    /* A real name after the bad record: the point of the refusal is that no
     * scan may claim to know what this block holds. */
    CHECK(ext4_creat(&fs, ROOT_INO, "real.txt") != 0u);
    craft_overlong_middle(&fs);

    memset(&lc, 0, sizeof(lc));
    if (ext4_readdir(&fs, ROOT_INO, list_cb, &lc) != 0) {
      lc.names = 0xFFFFFFFFu; /* refused: nothing was delivered */
      lc.longest = 0u;
    }
    CHECK(lc.names == 0xFFFFFFFFu);
    CHECK(lc.longest <= 56u); /* the ABI's own limit, and never 255 */

    /* Lookup used to walk the same chain and match against the same garbage. */
    CHECK(ext4_lookup(&fs, ROOT_INO, "..") == 0u);
    CHECK(ext4_lookup(&fs, ROOT_INO, "real.txt") == 0u);
  }

  /* ---- 2. the same over-long name at the end of a chain with no slack:
   * ---- create refuses, instead of writing the new entry past the block and
   * ---- reporting success for a name that never reached the medium
   */
  {
    fresh_volume(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    craft_underflow_tail(&fs);

    /* "abcdefgh" needs 16 bytes; every record in the block is 12, so the scan
     * has no slack to take and reaches the bad record. */
    CHECK(ext4_creat(&fs, ROOT_INO, "abcdefgh") == 0u);
    /* And nothing was created: the name is not in the medium's block. */
    CHECK(ext4_lookup(&fs, ROOT_INO, "abcdefgh") == 0u);
  }

  /* ---- 3. a record length that is not 4-byte aligned is refused too -------
   */
  {
    UINT8 *blk;

    fresh_volume(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    blk = root_block(&fs);
    put_rec(blk, 0u, ROOT_INO, 14u, 1u, "."); /* 14 is not a multiple of 4 */
    CHECK(ext4_lookup(&fs, ROOT_INO, "..") == 0u);
  }

  /* ---- 4. a legal directory still works: the gate must not refuse a chain
   * ---- the driver wrote itself
   */
  {
    list_ctx_t lc;
    UINT32     ino;
    UINT32     base_names;
    UINT32     base_longest;

    fresh_volume(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    /* A formatted volume already holds a couple of entries of its own; the
     * count is taken rather than assumed. */
    memset(&lc, 0, sizeof(lc));
    CHECK(ext4_readdir(&fs, ROOT_INO, list_cb, &lc) == 0);
    base_names = lc.names;
    base_longest = lc.longest;
    CHECK(base_names >= 2u);
    for (i = 0u; i < 12u; i++) {
      char name[16];
      snprintf(name, sizeof(name), "f%02u.txt", (unsigned)i);
      CHECK(ext4_creat(&fs, ROOT_INO, name) != 0u);
    }
    memset(&lc, 0, sizeof(lc));
    CHECK(ext4_readdir(&fs, ROOT_INO, list_cb, &lc) == 0);
    CHECK(lc.names == base_names + 12u);
    CHECK(lc.longest == (base_longest > 8u ? base_longest : 8u));
    ino = ext4_lookup(&fs, ROOT_INO, "f05.txt");
    CHECK(ino != 0u);
    CHECK(ext4_unlink(&fs, ROOT_INO, "f05.txt") == 0);
    CHECK(ext4_lookup(&fs, ROOT_INO, "f05.txt") == 0u);
    CHECK(ext4_creat(&fs, ROOT_INO, "f05.txt") != 0u); /* slot reuse */
  }

  /* ---- 5. a metadata_csum volume: the driver's own tails must pass the gate
   * ---- (a legal record may run into the tail; the bound is the block size)
   */
  {
    list_ctx_t lc;
    ext4_fs_t  fs2;
    UINT32     base_names;

    fresh_volume(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    CHECK(fixture_stamp_volume(g_medium) == 0);
    memset(&fs2, 0, sizeof(fs2));
    CHECK(ext4_mount(&fs2, &g_dev) == 0);
    CHECK(fs2.metadata_csum == 1u);
    memset(&lc, 0, sizeof(lc));
    CHECK(ext4_readdir(&fs2, ROOT_INO, list_cb, &lc) == 0);
    base_names = lc.names;
    for (i = 0u; i < 6u; i++) {
      char name[16];
      snprintf(name, sizeof(name), "c%02u.txt", (unsigned)i);
      CHECK(ext4_creat(&fs2, ROOT_INO, name) != 0u);
    }
    memset(&lc, 0, sizeof(lc));
    CHECK(ext4_readdir(&fs2, ROOT_INO, list_cb, &lc) == 0);
    CHECK(lc.names == base_names + 6u);
    CHECK(ext4_lookup(&fs2, ROOT_INO, "c03.txt") != 0u);
    CHECK(ext4_unlink(&fs2, ROOT_INO, "c03.txt") == 0);
    /* And the same volume's chain, made unbelievable, is refused. */
    craft_underflow_tail(&fs2);
    CHECK(ext4_readdir(&fs2, ROOT_INO, list_cb, &lc) != 0);
  }

  printf("[EXT4-DGEOM] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
