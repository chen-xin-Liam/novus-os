/* Host-side check for rename() onto an existing name when the walk fails.
 *
 * novusfs_dir_lookup() answers 0 both for "no such name" and for "the
 * directory could not be read". rename() used the answer to decide whether the
 * destination has to be removed first, so a single failed read was enough to
 * take "could not read" for "the name is free": the removal was skipped, the
 * new name was appended on top of the entry that was still there, and the old
 * name was removed afterwards. The rename reported success while the directory
 * held two entries for the destination name - the older inode unreachable and
 * still holding its blocks, the newer one answering every lookup with the
 * other file's data. That is the atomic-replace pattern ("write a temp name,
 * rename it over the real file") losing the file it replaced.
 *
 * Two things are pinned here:
 *   - rename() refuses when the destination directory could not be walked,
 *     before anything is written (the tree is untouched);
 *   - dir_add() itself refuses a name that is already stored, because it is
 *     the only code that sees the records it is about to write next to.
 * The ordinary paths - plain rename, rename over an existing file, a directory
 * move, mkdir -p - have to keep working.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u                         /* 4 MiB */
#define IMG_BYTES (BLOCKS * NOVUSFS_BLOCK_SIZE)

static UINT8 *medium;
static novusfs_fs_t fs;
static UINT32 checks, failures;

/* Fault injection on one filesystem block: the next `ok_left` reads of it
 * succeed, the next `fail_left` reads fail, then it is healthy again. A whole
 * block that never answers would make rename() fail in dir_add() anyway; the
 * bug needs a read that fails once, which is what a marginal sector does. */
static UINT64 fault_block;
static UINT32 fault_ok_left;
static UINT32 fault_fail_left;
static UINT32 fault_hits;                    /* reads that were failed */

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

static int in_range(UINT64 off, UINT64 len) {
  return off + len <= IMG_BYTES && (off % BLKDEV_SECTOR_SIZE) == 0 &&
         (len % BLKDEV_SECTOR_SIZE) == 0 && len != 0;
}

static void arm(UINT64 blk, UINT32 ok_reads, UINT32 failing_reads) {
  fault_block = blk;
  fault_ok_left = ok_reads;
  fault_fail_left = failing_reads;
  fault_hits = 0;
}

static void disarm(void) {
  fault_block = 0u;
  fault_ok_left = 0u;
  fault_fail_left = 0u;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  if (fault_block != 0u) {
    UINT64 bad = fault_block * NOVUSFS_BLOCK_SIZE;

    if (off < bad + NOVUSFS_BLOCK_SIZE && bad < off + len) {
      if (fault_ok_left > 0u) {
        fault_ok_left--;
      } else if (fault_fail_left > 0u) {
        fault_fail_left--;
        fault_hits++;
        return -1;
      }
    }
  }
  memcpy(buf, medium + off, (size_t)len);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(medium + off, buf, (size_t)len);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0) {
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
  for (UINT64 i = 0; i + run_len <= bits; i++) {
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

typedef struct {
  const char *want;
  UINT32      hits;
  UINT32      total;
} count_ctx_t;

static void count_cb(void *ctx, UINT32 ino, const char *name) {
  count_ctx_t *c = (count_ctx_t *)ctx;

  (void)ino;
  c->total++;
  if (c->want != NULL && strcmp(name, c->want) == 0) {
    c->hits++;
  }
}

static UINT32 count_name(UINT32 dir, const char *name) {
  count_ctx_t c;

  c.want = name;
  c.hits = 0;
  c.total = 0;
  if (novusfs_dir_readdir(&fs, dir, count_cb, &c) != 0) {
    return 0xFFFFFFFFu;
  }
  return c.hits;
}

static UINT32 count_all(UINT32 dir) {  count_ctx_t c;

  c.want = NULL;
  c.hits = 0;
  c.total = 0;
  if (novusfs_dir_readdir(&fs, dir, count_cb, &c) != 0) {
    return 0xFFFFFFFFu;
  }
  return c.total;
}

/* Read a small file back and compare it with `want`. */
static int same_bytes(UINT32 ino, const UINT8 *want, UINT64 len) {
  UINT8 got[64];

  if (len > sizeof(got)) {
    return 0;
  }
  memset(got, 0, sizeof(got));
  if (novusfs_read(&fs, ino, 0, got, len) != (INT64)len) {
    return 0;
  }
  return memcmp(got, want, (size_t)len) == 0;
}

int main(void) {
  blkdev_t dev = {
    .name = "renamedup",
    .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  novusfs_inode_t din;
  UINT32 root;
  UINT32 fa = 0;
  UINT32 fb = 0;
  UINT32 fx = 0;
  UINT32 fy = 0;
  UINT32 dir = 0;
  UINT32 extra = 0;
  UINT64 dirblk = 0;
  UINT64 free0, free1;
  UINT32 entries0;
  UINT64 txid;
  UINT8 pay_a[32];
  UINT8 pay_b[32];
  UINT8 pay_x[64];
  UINT8 pay_y[64];

  medium = (UINT8 *)malloc(IMG_BYTES);
  if (medium == NULL) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  memset(medium, 0, IMG_BYTES);
  memset(pay_a, 0xA1, sizeof(pay_a));
  memset(pay_b, 0xB2, sizeof(pay_b));
  memset(pay_x, 0x58, sizeof(pay_x));
  memset(pay_y, 0x59, sizeof(pay_y));

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  root = fs.sb.root_inode;
  CHECK(root != 0);
  free0 = novusfs_balloc_free_count(&fs);

  /* Locate the root's first data block: the fault has to hit exactly this
   * one, because the inode table lives somewhere else. */
  CHECK(novusfs_inode_read(&fs, root, &din) == 0);
  dirblk = novusfs_inode_bmap(&fs, &din, 0, 0);
  CHECK(dirblk != 0);

  /* 1. A plain rename still moves the name and keeps the contents. */
  fa = novusfs_creat(&fs, root, "a.txt");
  CHECK(fa != 0);
  CHECK(novusfs_write(&fs, fa, 0, pay_a, sizeof(pay_a)) == (INT64)sizeof(pay_a));
  CHECK(novusfs_rename(&fs, root, "a.txt", root, "c.txt") == 0);
  CHECK(count_name(root, "a.txt") == 0);
  CHECK(count_name(root, "c.txt") == 1);
  CHECK(novusfs_lookup_path(&fs, root, "/c.txt") == fa);
  CHECK(same_bytes(fa, pay_a, sizeof(pay_a)));

  /* 2. Renaming over an existing file replaces it: the old inode and its blocks
   *    go back, and the new contents are the ones that were moved. */
  fb = novusfs_creat(&fs, root, "b.txt");
  CHECK(fb != 0);
  CHECK(novusfs_write(&fs, fb, 0, pay_b, sizeof(pay_b)) == (INT64)sizeof(pay_b));
  CHECK(novusfs_rename(&fs, root, "b.txt", root, "c.txt") == 0);
  CHECK(count_name(root, "b.txt") == 0);
  CHECK(count_name(root, "c.txt") == 1);
  CHECK(novusfs_lookup_path(&fs, root, "/c.txt") == fb);
  CHECK(same_bytes(fb, pay_b, sizeof(pay_b)));
  CHECK(novusfs_balloc_free_count(&fs) == free0 - 1u); /* only /c.txt is left */

  /* 3. The bug: the destination walk fails once. rename() must refuse and leave
   *    both files exactly as they were - the destination still resolves to its
   *    own inode with its own contents, and no second entry appeared. */
  fx = novusfs_creat(&fs, root, "x.txt");
  CHECK(fx != 0);
  CHECK(novusfs_write(&fs, fx, 0, pay_x, sizeof(pay_x)) == (INT64)sizeof(pay_x));
  fy = novusfs_creat(&fs, root, "y.txt");
  CHECK(fy != 0);
  CHECK(novusfs_write(&fs, fy, 0, pay_y, sizeof(pay_y)) == (INT64)sizeof(pay_y));
  entries0 = count_all(root);
  CHECK(entries0 != 0xFFFFFFFFu);
  free1 = novusfs_balloc_free_count(&fs);

  /* The source lookup reads the block once, the destination lookup reads it
   * again: fail that second read. */
  arm(dirblk, 1u, 1u);
  CHECK(novusfs_rename(&fs, root, "x.txt", root, "y.txt") != 0);
  disarm();
  CHECK(fault_hits == 1u);                 /* the fault really fired */
  CHECK(count_name(root, "y.txt") == 1);
  CHECK(count_name(root, "x.txt") == 1);
  CHECK(count_all(root) == entries0);
  CHECK(novusfs_lookup_path(&fs, root, "/y.txt") == fy);
  CHECK(novusfs_lookup_path(&fs, root, "/x.txt") == fx);
  CHECK(same_bytes(fy, pay_y, sizeof(pay_y)));
  CHECK(same_bytes(fx, pay_x, sizeof(pay_x)));
  CHECK(novusfs_balloc_free_count(&fs) == free1);

  /* 4. And the same rename goes through once the medium answers again, so the
   *    refusal above was the read error and not a new rule against replacing. */
  CHECK(novusfs_rename(&fs, root, "x.txt", root, "y.txt") == 0);
  CHECK(count_name(root, "x.txt") == 0);
  CHECK(count_name(root, "y.txt") == 1);
  CHECK(novusfs_lookup_path(&fs, root, "/y.txt") == fx);
  CHECK(same_bytes(fx, pay_x, sizeof(pay_x)));

  /* 5. dir_add() refuses a name that is already stored, whoever calls it: the
   *    seeder and the shell both add records after a lookup of their own, and a
   *    lookup that answered 0 for a failed read must not turn into a duplicate
   *    at the entry layer either. */
  extra = novusfs_inode_alloc(&fs, NOVUSFS_IFILE);
  CHECK(extra != 0);
  free1 = novusfs_balloc_free_count(&fs);
  entries0 = count_all(root);
  CHECK(novusfs_inode_read(&fs, root, &din) == 0);
  txid = novusfs_wal_begin(&fs);
  CHECK(txid != 0u);
  CHECK(novusfs_dir_add(&fs, &din, "y.txt", extra, txid) != 0);
  novusfs_wal_abort(&fs, txid);
  novusfs_inode_free(&fs, extra);
  CHECK(count_name(root, "y.txt") == 1);
  CHECK(count_all(root) == entries0);
  CHECK(novusfs_balloc_free_count(&fs) == free1);
  CHECK(fs.lookup_err == 0u);              /* a name conflict is not a read error */

  /* 6. Moving a directory and mkdir -p keep working: the new refusal applies to
   *    a name, not to a second record in a different directory. */
  dir = novusfs_mkdir(&fs, root, "d1");
  CHECK(dir != 0);
  CHECK(novusfs_mkdir(&fs, root, "d2") != 0);
  CHECK(novusfs_rename(&fs, root, "d1", root, "d2") != 0); /* never over a dir */
  CHECK(novusfs_lookup_path(&fs, root, "/d1") == dir);
  CHECK(novusfs_rename(&fs, root, "d1", root, "d3") == 0);
  CHECK(novusfs_lookup_path(&fs, root, "/d3") == dir);
  CHECK(novusfs_dir_lookup(&fs, dir, "..") == root);
  CHECK(novusfs_mkdir_p(&fs, "/a/b/c") != 0);
  CHECK(novusfs_lookup_path(&fs, root, "/a/b/c") != 0);

  novusfs_unmount(&fs);
  free(medium);
  printf("[RENAMEDUP-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
