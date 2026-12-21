/* Host-side check: a write that reports failure but leaves bytes behind.
 *
 * Every other host test either assumes the device never fails, or fails a
 * write *cleanly* - the call returns -1 and the medium is untouched.  Real
 * hardware is allowed to do neither.  A flash page can be half programmed
 * before the controller gives up, a USB stick can drop the last sector of a
 * transfer and answer with an error, and the driver has no way to know how
 * much of the request reached the medium.  So a failed write means "the on-
 * disk bytes are now some prefix of what I asked for", not "nothing changed".
 *
 * The volume keeps running after such a failure (the shell does not reboot),
 * which is what makes this different from the power-cut tests: the FS
 * continues with in-memory state while the medium holds a story of its own.
 * Whatever it does next - retry, roll back, allocate, commit - has to end in a
 * volume that still mounts, still reads every file byte-exact, still accounts
 * for every block, and still accepts writes.
 *
 * For each of three operations (create+write, unlink, truncate) this test
 * fails each of the writes it issues, one at a time, each with its own
 * residue: nothing landed, half the transfer landed on a sector boundary, or
 * half plus 100 bytes (the transfer stops inside a sector).  After the
 * failure it keeps using the same mounted volume - creates a file, writes it,
 * unmounts - and only then remounts and checks:
 *
 *   - mount succeeds, /d is there;
 *   - every file is either empty or byte-exact: never half a file;
 *   - free == base_free - (blocks named by live inodes), and every named
 *     block is marked used;
 *   - the volume took the new file.
 *
 * Build/run: scripts/novusfs-partial-write-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"

#define BLOCKS 512u /* 2 MiB */
#define IMG_BYTES (BLOCKS * NOVUSFS_BLOCK_SIZE)
#define NFILES 4u
#define MAXW 4096

static UINT8 *img;  /* the live medium */
static UINT8 *base; /* the durable volume every trial starts from */
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 base_free; /* free blocks of the baseline image, and its live count */
static UINT32 base_live;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static int verbose_serial;
void kputs(const char *s) {
  if (verbose_serial) {
    fputs(s, stderr);
  }
}
void kputs_hex(UINT64 v) {
  if (verbose_serial) {
    fprintf(stderr, "%llx", (unsigned long long)v);
  }
}

void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

/* ---- the device ---------------------------------------------------- */

static UINT64 g_sectors;
static int armed;        /* failpoint armed */
static UINT64 fail_at;   /* 1-based index of the write that fails, 0 = none */
static int frac_mode;    /* 0 = nothing lands, 1 = half, 2 = half + 100 bytes */
static UINT64 writes_seen;
static UINT32 fired;
static UINT32 flush_calls;

static int in_range(UINT64 off, UINT64 len) {
  return off + len <= IMG_BYTES && (off % BLKDEV_SECTOR_SIZE) == 0 &&
         (len % BLKDEV_SECTOR_SIZE) == 0 && len != 0;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(buf, img + off, (size_t)len);
  return 0;
}

/* A failed write lands `part` bytes: that is the whole point of this test.
 *
 * frac_mode picks the residue: 0 nothing, 1 the first half, 2 the first half
 * plus a partial sector, 3 every sector but the last. The last one matters
 * because a device that fails on its final sector leaves the *end* of a block
 * updated and its start intact - the opposite of what halving produces, and
 * the only way to reach a record that lives in the back of a 4 KiB block. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;
  UINT64 part;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  if (armed) {
    writes_seen++;
    if (fail_at != 0 && writes_seen == fail_at) {
      if (frac_mode == 3) {
        part = (len > BLKDEV_SECTOR_SIZE) ? len - BLKDEV_SECTOR_SIZE : 0u;
      } else {
        part = len / 2u;
        part -= part % BLKDEV_SECTOR_SIZE;
        if (frac_mode == 2) {
          part += 100u;
        }
      }
      if (frac_mode != 0) {
        memcpy(img + off, buf, (size_t)part);
      }
      fired++;
      return -1;
    }
  }
  memcpy(img + off, buf, (size_t)len);
  return 0;
}

static int cache_flush(void *ctx) {
  (void)ctx;
  flush_calls++;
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

/* ---- workload ------------------------------------------------------ */

static blkdev_t g_dev;

static void pattern(UINT32 i, UINT8 *buf) {
  char head[16];
  int n = snprintf(head, sizeof(head), "file-%u", i);

  memset(buf, (int)(0x21u + i), NOVUSFS_BLOCK_SIZE);
  memcpy(buf, head, (size_t)n);
  buf[64] = (UINT8)i;
  buf[65] = (UINT8)(i ^ 0xA5u);
}

#define PATTERN_G 0x99u

static void pattern_g(UINT8 *buf) {
  memset(buf, PATTERN_G, NOVUSFS_BLOCK_SIZE);
  memcpy(buf, "created-after-failure", 21);
}

enum { OP_CREATE = 0, OP_UNLINK = 1, OP_TRUNCATE = 2 };

static int run_op(int kind, UINT32 d) {
  UINT8 buf[NOVUSFS_BLOCK_SIZE];
  UINT32 ino;
  int rc = 0;

  switch (kind) {
  case OP_CREATE:
    ino = novusfs_creat(&fs, d, "g");
    if (ino == 0) {
      return -1;
    }
    pattern_g(buf);
    if (novusfs_write(&fs, ino, 0, buf, NOVUSFS_BLOCK_SIZE) !=
        (INT64)NOVUSFS_BLOCK_SIZE) {
      rc = -1;
    }
    break;
  case OP_UNLINK:
    rc = novusfs_unlink(&fs, d, "f1");
    break;
  case OP_TRUNCATE:
    ino = novusfs_dir_lookup(&fs, d, "f2");
    if (ino == 0) {
      return -1;
    }
    rc = novusfs_truncate(&fs, ino);
    break;
  default:
    return -1;
  }
  return rc;
}

/* ---- verification -------------------------------------------------- */

static UINT32 v_files;
static UINT32 v_bad;
static UINT32 v_live_blocks;
static UINT64 v_free;

static void count_block(UINT64 blk) {
  if (blk == 0) {
    return;
  }
  v_live_blocks++;
  if (novusfs_balloc_is_used(&fs, blk) != 1) {
    v_bad++;
    fprintf(stderr, "  block %llu is named but marked free\n",
            (unsigned long long)blk);
  }
}

static void count_inode(const novusfs_inode_t *in) {
  for (UINT32 i = 0; i < NOVUSFS_NDIR; i++) {
    count_block(in->dblock[i]);
  }
  count_block(in->iblk);
  count_block(in->diblk);
}

static void vcb(void *ctx, UINT32 ino, const char *name) {
  UINT8 expect[NOVUSFS_BLOCK_SIZE];
  UINT8 got[NOVUSFS_BLOCK_SIZE];
  novusfs_inode_t in;
  UINT64 size = 0;
  UINT16 mode = 0;

  (void)ctx;
  if (name[0] == '.' && name[1] == '\0') {
    return;
  }
  if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
    return;
  }
  v_files++;
  if (novusfs_inode_read(&fs, ino, &in) != 0 ||
      novusfs_stat(&fs, ino, &size, &mode) != 0) {
    v_bad++;
    fprintf(stderr, "  %s: inode unreadable\n", name);
    return;
  }
  count_inode(&in);
  if (verbose_serial) {
    fprintf(stderr, "  [v] %s ino=%u size=%llu d0=%llu d1=%llu ib=%llu dib=%llu\n",
            name, ino, (unsigned long long)size,
            (unsigned long long)in.dblock[0], (unsigned long long)in.dblock[1],
            (unsigned long long)in.iblk, (unsigned long long)in.diblk);
  }
  if (size == 0) {
    return; /* the creat landed, the write did not: allowed */
  }
  if (size != NOVUSFS_BLOCK_SIZE) {
    v_bad++;
    fprintf(stderr, "  %s: size %llu\n", name, (unsigned long long)size);
    return;
  }
  if (strcmp(name, "probe") == 0) {
    pattern_g(expect); /* the trial writes the probe with the g pattern */
  } else if (strcmp(name, "g") == 0) {
    pattern_g(expect);
  } else if (name[0] == 'f' && name[1] >= '0' && name[1] <= '9' &&
             name[2] == '\0') {
    pattern((UINT32)(name[1] - '0'), expect);
  } else {
    v_bad++;
    fprintf(stderr, "  unexpected name '%s'\n", name);
    return;
  }
  memset(got, 0, sizeof(got));
  if (novusfs_read(&fs, ino, 0, got, NOVUSFS_BLOCK_SIZE) !=
      (INT64)NOVUSFS_BLOCK_SIZE) {
    v_bad++;
    fprintf(stderr, "  %s: short read\n", name);
    return;
  }
  if (memcmp(got, expect, NOVUSFS_BLOCK_SIZE) != 0) {
    v_bad++;
    fprintf(stderr, "  %s: content mismatch\n", name);
  }
}

/* Mount the image in `img`, check it, and leave it mounted on success. */
static int verify_image(const char *tag, int *out_files) {
  UINT32 d;
  UINT64 free_now;
  novusfs_inode_t root;

  v_files = 0;
  v_bad = 0;
  v_live_blocks = 0;
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "  [%s] mount refused\n", tag);
    return -1;
  }
  d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
  if (d == 0) {
    fprintf(stderr, "  [%s] /d is gone\n", tag);
    novusfs_unmount(&fs);
    return -1;
  }
  if (novusfs_inode_read(&fs, fs.sb.root_inode, &root) != 0) {
    fprintf(stderr, "  [%s] root inode unreadable\n", tag);
    novusfs_unmount(&fs);
    return -1;
  }
  count_inode(&root);
  if (novusfs_dir_readdir(&fs, d, vcb, NULL) != 0) {
    fprintf(stderr, "  [%s] readdir failed\n", tag);
    novusfs_unmount(&fs);
    return -1;
  }
  {
    novusfs_inode_t din;

    if (novusfs_inode_read(&fs, d, &din) != 0) {
      fprintf(stderr, "  [%s] /d inode unreadable\n", tag);
      novusfs_unmount(&fs);
      return -1;
    }
    count_inode(&din);
  }
  free_now = novusfs_balloc_free_count(&fs);
  v_free = free_now;
  /* Every block a live inode gained since the baseline must come out of the
   * free count, and every block it lost must come back - nothing more, nothing
   * less.  Comparing against the baseline (rather than against the whole
   * volume) keeps the reservation of bitmap/inode-table/WAL out of the sum. */
  if (base_live != 0 && free_now != base_free - (v_live_blocks - base_live)) {
    fprintf(stderr, "  [%s] free %llu, expected %llu (%u live blocks, base %u)\n",
            tag, (unsigned long long)free_now,
            (unsigned long long)(base_free - (v_live_blocks - base_live)),
            v_live_blocks, base_live);
    v_bad++;
  }
  if (out_files != NULL) {
    *out_files = (int)v_files;
  }
  if (v_bad != 0) {
    novusfs_unmount(&fs);
    return -1;
  }
  return 0; /* still mounted */
}

/* How many inode slots the medium itself says are in use.
 *
 * Read straight out of `img`, not through the mounted instance: the point of
 * the check is what a later mount - or a forensic tool - would see, and the
 * in-memory copy cannot disagree with the medium it was read from. */
static UINT32 count_used_inodes(UINT64 tbl_start, UINT64 tbl_blocks,
                                UINT32 inode_count) {
  UINT32 used = 0u;

  for (UINT64 b = 0; b < tbl_blocks; b++) {
    const UINT8 *blk = img + (tbl_start + b) * NOVUSFS_BLOCK_SIZE;

    for (UINT32 i = 0; i < NOVUSFS_INODES_PER_BLOCK; i++) {
      novusfs_inode_t in;

      if ((UINT64)b * NOVUSFS_INODES_PER_BLOCK + i + 1u >= inode_count) {
        return used;
      }
      memcpy(&in, blk + (UINT64)i * NOVUSFS_INODE_SIZE, sizeof(in));
      if (in.mode != NOVUSFS_IFREE) {
        used++;
      }
    }
  }
  return used;
}

/* Which slot the allocator is about to take, and where that record sits inside
 * its 4 KiB table block. The allocator scans blocks in order and slots in
 * order, so the first IFREE slot is the answer - and the offset says whether a
 * torn write that stops early can possibly have reached it. */
static int first_free_slot(UINT64 tbl_start, UINT64 tbl_blocks,
                           UINT32 inode_count, UINT32 *slot, UINT32 *off) {
  for (UINT64 b = 0; b < tbl_blocks; b++) {
    const UINT8 *blk = img + (tbl_start + b) * NOVUSFS_BLOCK_SIZE;

    for (UINT32 i = 0; i < NOVUSFS_INODES_PER_BLOCK; i++) {
      novusfs_inode_t in;
      UINT32 ino = (UINT32)(b * NOVUSFS_INODES_PER_BLOCK + i) + 1u;

      if (ino >= inode_count) {
        return -1;
      }
      memcpy(&in, blk + (UINT64)i * NOVUSFS_INODE_SIZE, sizeof(in));
      if (in.mode == NOVUSFS_IFREE) {
        *slot = ino;
        *off = i * NOVUSFS_INODE_SIZE;
        return 0;
      }
    }
  }
  return -1;
}

/* ---- trials -------------------------------------------------------- */

/* Run one operation with the k-th write failing and a residue of `frac`.
 * Returns 0 when the volume came out of it consistent. */
static int trial(int kind, UINT64 k, int frac, UINT32 *out_writes) {
  UINT8 buf[NOVUSFS_BLOCK_SIZE];
  UINT32 d;
  UINT32 ino;
  int rc;
  int files = 0;
  int probe_ok;

  memcpy(img, base, IMG_BYTES);
  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "  trial op=%d k=%llu: base image no longer mounts\n", kind,
            (unsigned long long)k);
    return -1;
  }
  d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
  if (d == 0) {
    fprintf(stderr, "  trial op=%d k=%llu: /d missing\n", kind,
            (unsigned long long)k);
    novusfs_unmount(&fs);
    return -1;
  }

  writes_seen = 0;
  fired = 0;
  armed = 1;
  fail_at = k;
  frac_mode = frac;
  rc = run_op(kind, d);
  armed = 0;
  if (fired != 1) {
    fprintf(stderr, "  trial op=%d k=%llu: failpoint fired %u times\n", kind,
            (unsigned long long)k, fired);
    novusfs_unmount(&fs);
    return -1;
  }
  if (out_writes != NULL) {
    *out_writes = (UINT32)writes_seen;
  }
  if (k == 0) {
    /* Calibration run: nothing failed, so it must report success. */
    if (rc != 0) {
      fprintf(stderr, "  trial op=%d: calibration run failed\n", kind);
      novusfs_unmount(&fs);
      return -1;
    }
  }

  /* The volume is still in use. A failed write must not leave it wedged:
   * creating and filling a file has to work right here, on the same mount. */
  ino = novusfs_creat(&fs, d, "probe");
  pattern_g(buf);
  probe_ok = ino != 0 &&
             novusfs_write(&fs, ino, 0, buf, NOVUSFS_BLOCK_SIZE) ==
                 (INT64)NOVUSFS_BLOCK_SIZE;
  novusfs_unmount(&fs);
  if (!probe_ok) {
    fprintf(stderr, "  trial op=%d k=%llu frac=%d: volume stopped accepting "
            "writes after a %s write (rc=%d)\n",
            kind, (unsigned long long)k, frac, k == 0 ? "clean" : "failed", rc);
    return -1;
  }

  if (verify_image("remount", &files) != 0) {
    fprintf(stderr, "  ^ op=%d k=%llu frac=%d rc=%d\n", kind,
            (unsigned long long)k, frac, rc);
    return -1;
  }
  novusfs_unmount(&fs);
  return 0;
}

int main(int argc, char **argv) {
  UINT8 buf[NOVUSFS_BLOCK_SIZE];
  UINT32 d;
  UINT32 widths[3];
  int total = 0;
  static const char *names[3] = {"create+write", "unlink", "truncate"};

  if (argc >= 2) {
    verbose_serial = atoi(argv[1]);
  }
  img = (UINT8 *)malloc(IMG_BYTES);
  base = (UINT8 *)malloc(IMG_BYTES);
  if (img == NULL || base == NULL) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  memset(img, 0, IMG_BYTES);
  g_dev.name = "partial-write";
  g_dev.sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK;
  g_dev.block_size = BLKDEV_SECTOR_SIZE;
  g_dev.flush = cache_flush;
  g_sectors = g_dev.sector_count;

  /* A fresh, fully durable volume with /d and four one-block files. */
  CHECK(novusfs_format(&fs, &g_dev) == 0);
  novusfs_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(novusfs_mount(&fs, &g_dev) == 0);
  d = novusfs_mkdir(&fs, fs.sb.root_inode, "d");
  CHECK(d != 0);
  for (UINT32 i = 0; i < NFILES; i++) {
    char name[8];
    UINT32 ino;

    snprintf(name, sizeof(name), "f%u", i);
    ino = novusfs_creat(&fs, d, name);
    CHECK(ino != 0);
    pattern(i, buf);
    CHECK(novusfs_write(&fs, ino, 0, buf, NOVUSFS_BLOCK_SIZE) ==
          (INT64)NOVUSFS_BLOCK_SIZE);
  }
  novusfs_unmount(&fs);
  memcpy(base, img, IMG_BYTES);
  /* The untouched image has to pass the same checks, or they mean nothing -
   * and its numbers are the baseline every trial is measured against. */
  CHECK(verify_image("baseline", NULL) == 0);
  base_free = v_free;
  base_live = v_live_blocks;
  novusfs_unmount(&fs);
  printf("[PARTIAL] base free=%llu of %u blocks (%u live), %u flushes during "
         "setup\n", (unsigned long long)base_free, BLOCKS, base_live,
         flush_calls);

  /* How many writes does each operation issue? */
  for (int kind = 0; kind < 3; kind++) {
    widths[kind] = 0;
    memset(&fs, 0, sizeof(fs));
    CHECK(novusfs_mount(&fs, &g_dev) == 0);
    d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
    writes_seen = 0;
    fired = 0;
    armed = 1;
    fail_at = 0; /* arm but never match: just count */
    frac_mode = 0;
    CHECK(d != 0);
    CHECK(run_op(kind, d) == 0);
    widths[kind] = (UINT32)writes_seen;
    armed = 0;
    novusfs_unmount(&fs);
    printf("[PARTIAL] op '%s' issues %u device writes\n", names[kind],
           widths[kind]);
    CHECK(widths[kind] > 0);
    CHECK(widths[kind] < MAXW);
  }

  /* The inode table write is the one place where a device error used to be
   * reported as "no free inode" - a volume with hundreds of free inodes
   * claiming it was out of them.  Fail each of the first writes of a creat
   * in turn, find the one that hits the inode table, and require that the
   * allocator says "the medium failed" (alloc_err) rather than "the table is
   * full", and that the volume takes the create immediately afterwards. */
  {
    UINT32 saw_dev_err = 0;

    for (UINT32 k = 1; k <= 8; k++) {
      UINT32 ino;

      memcpy(img, base, IMG_BYTES);
      memset(&fs, 0, sizeof(fs));
      CHECK(novusfs_mount(&fs, &g_dev) == 0);
      d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
      writes_seen = 0;
      fired = 0;
      armed = 1;
      fail_at = k;
      frac_mode = 0;
      ino = novusfs_creat(&fs, d, "t");
      armed = 0;
      if (writes_seen < k) {
        novusfs_unmount(&fs); /* the operation is shorter than k writes */
        continue;
      }
      if (ino == 0 && fs.alloc_err != 0u) {
        saw_dev_err++;
        CHECK(fs.alloc_err == 1u);
        /* The medium failed, not the capacity: the very next attempt on the
         * same mount must work. */
        ino = novusfs_creat(&fs, d, "t");
        CHECK(ino != 0);
        CHECK(fs.alloc_err == 0u);
      } else {
        CHECK(fs.alloc_err == 0u);
      }
      novusfs_unmount(&fs);
    }
    CHECK(saw_dev_err == 1u); /* exactly one of them wrote the inode table */
  }

  /* A torn inode-table write must not cost an inode slot for good.
   *
   * The allocator picks the first slot whose mode is IFREE, patches that
   * 128-byte record into the block image and writes the whole block back. A
   * device that fails after the first half of the block landed leaves the
   * chosen slot marked "in use" on the medium with nothing pointing at it,
   * and since the scan only ever looks for IFREE, that slot is gone until the
   * volume is formatted: one inode per failed create, out of 1024. The slot is
   * still recoverable inside the allocator - the block it read before patching
   * is that record's only other copy - so the fix keeps it and writes it back
   * when the write reports failure.
   *
   * The trial counts inodes on the medium before the failed create (used0),
   * right after it (used1) and after a create that is allowed to finish
   * (used2): used1 must equal used0 and used2 must be used0 + 1. */
  {
    UINT32 torn_k = 0u;
    UINT32 used0 = 0u;
    UINT32 used1 = 0u;
    UINT32 used2 = 0u;

    /* Find the write inside a creat that is the inode-table block, the same
     * way the block above does: only that one reports through alloc_err. */
    for (UINT32 k = 1u; k <= 8u && torn_k == 0u; k++) {
      UINT32 ino;

      memcpy(img, base, IMG_BYTES);
      memset(&fs, 0, sizeof(fs));
      CHECK(novusfs_mount(&fs, &g_dev) == 0);
      d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
      writes_seen = 0u;
      fired = 0u;
      armed = 1;
      fail_at = k;
      frac_mode = 1; /* half the block lands: the torn case */
      ino = novusfs_creat(&fs, d, "torn");
      armed = 0;
      if (writes_seen >= k && ino == 0u && fs.alloc_err != 0u) {
        torn_k = k;
      }
      novusfs_unmount(&fs);
    }
    CHECK(torn_k != 0u);

    if (torn_k != 0u) {
      UINT32 ino;

      memcpy(img, base, IMG_BYTES);
      memset(&fs, 0, sizeof(fs));
      CHECK(novusfs_mount(&fs, &g_dev) == 0);
      d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
      CHECK(d != 0);
      used0 = count_used_inodes(fs.sb.inode_tbl_start, fs.sb.inode_tbl_blocks,
                                fs.sb.inode_count);
      /* Where the allocator is about to write, and whether the residue this
       * trial produces actually reaches that record. A torn write that stops
       * short of the slot would leave it IFREE by luck, and the check below
       * would pass while proving nothing. */
      {
        UINT32 slot = 0u;
        UINT32 off = 0u;

        CHECK(first_free_slot(fs.sb.inode_tbl_start, fs.sb.inode_tbl_blocks,
                              fs.sb.inode_count, &slot, &off) == 0);
        CHECK(off + NOVUSFS_INODE_SIZE <= NOVUSFS_BLOCK_SIZE -
                                              BLKDEV_SECTOR_SIZE);
        fprintf(stderr, "  inode slot %u at offset %u of its block is the one "
                "the failed create picks\n", slot, off);
      }
      writes_seen = 0u;
      fired = 0u;
      armed = 1;
      fail_at = torn_k;
      frac_mode = 3; /* every sector but the last: the record at the back lands */
      ino = novusfs_creat(&fs, d, "torn1");
      armed = 0;
      CHECK(ino == 0u);
      CHECK(fs.alloc_err != 0u);
      used1 = count_used_inodes(fs.sb.inode_tbl_start, fs.sb.inode_tbl_blocks,
                                fs.sb.inode_count);
      CHECK(used1 == used0);
      if (used1 != used0) {
        fprintf(stderr, "  torn inode-table write consumed %u slot(s) "
                "(used0=%u used1=%u, fail_at=%u)\n",
                used1 - used0, used0, used1, torn_k);
      }
      /* The same mount must still be able to hand out an inode, and it must
       * be the one the failure gave back. */
      ino = novusfs_creat(&fs, d, "after");
      CHECK(ino != 0u);
      used2 = count_used_inodes(fs.sb.inode_tbl_start, fs.sb.inode_tbl_blocks,
                                fs.sb.inode_count);
      CHECK(used2 == used0 + 1u);
      novusfs_unmount(&fs);
      printf("[PARTIAL] torn inode-table write at device write %u: inodes in "
             "use %u -> %u -> %u\n", torn_k, used0, used1, used2);
    }
  }

  /* Fail every write of every operation, one at a time, with three residue
   * models. */
  for (int kind = 0; kind < 3; kind++) {
    for (UINT32 k = 1; k <= widths[kind]; k++) {
      int frac = (int)(k % 3u); /* 0 = nothing landed, 1 = half, 2 = mid-sector */

      total++;
      if (trial(kind, k, frac, NULL) != 0) {
        fprintf(stderr, "  ^^ %s write %u of %u, residue mode %d\n", names[kind],
                k, widths[kind], frac);
        failures++;
      }
      checks++;
    }
    /* And once more with nothing landed, the model the older tests used: the
     * volume must survive that too, on the same code path. */
    total++;
    if (trial(kind, 1, 0, NULL) != 0) {
      fprintf(stderr, "  ^^ %s write 1, residue mode 0\n", names[kind]);
      failures++;
    }
    checks++;
  }

  printf("[PARTIAL] %d trials, %u flushes, %u checks, %u failures\n", total,
         flush_calls, checks, failures);
  printf("[PARTIAL-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
