/* Host-side power-loss check for NovusFS.
 *
 * The other host tests assume a device that never loses a byte.  Real disks
 * sit behind a write-back cache: a power cut keeps everything up to the last
 * blkdev_flush() and throws away whatever came after it, and a cut in the
 * middle of a flush keeps a prefix of that flush, possibly stopping inside a
 * single sector or block (a torn write).
 *
 * This test records every device operation of a real workload, then replays
 * the recording against both failure models at *every* cut point:
 *
 *   1. cache lost   - only writes that a completed flush made durable
 *                     survive; everything after the last flush is gone.
 *   2. flush torn   - same, plus a prefix of the interrupted flush, with the
 *                     write that was in flight half-landed.
 *   3. flush torn   - the same, but the interrupted write stops in the middle
 *      mid-sector     of a sector instead of on a boundary. A rotating disk
 *                     cannot do this; the flash on a stick can, and a sector
 *                     whose head is new and tail is old must not be mistaken
 *                     for either version.
 *
 * Each rebuilt image must then: mount, expose /d, show every file as either
 * absent, empty (the creat landed but the write did not) or complete and
 * byte-exact - never a mixture, never garbage - and account for every block
 * it still holds (free == free_at_start - files_with_data).  The volume must
 * still accept a new file afterwards, and a second mount must be just as
 * clean.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u                       /* 4 MiB */
#define IMG_BYTES (BLOCKS * NOVUSFS_BLOCK_SIZE)
#define NFILES 24u
#define MAXOPS 4096

static UINT8 *img;    /* the live medium the workload runs on */
static UINT8 *base;   /* snapshot taken right after format */
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 base_free;

struct op {
  int kind;                     /* 0 = write, 1 = flush */
  UINT64 off;                   /* byte offset of the write */
  UINT32 len;                   /* byte length of the write */
  UINT8 data[NOVUSFS_BLOCK_SIZE];
};

static struct op *ops;
static int nops;
static int record_ops;
static int n_writes, n_flushes;

static blkdev_t g_dev;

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

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(img + off, buf, (size_t)len);
  if (record_ops && nops < MAXOPS) {
    ops[nops].kind = 0;
    ops[nops].off = off;
    ops[nops].len = (UINT32)len;
    memcpy(ops[nops].data, buf, (size_t)len);
    nops++;
    n_writes++;
  }
  return 0;
}

/* The device advertises a write-back cache, so the FS's flushes reach this
 * hook.  Existing host tests leave `flush` NULL, which is why they cannot
 * observe any of this. */
static int cache_flush(void *ctx) {
  (void)ctx;
  if (record_ops && nops < MAXOPS) {
    ops[nops].kind = 1;
    nops++;
    n_flushes++;
  }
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

/* ------------------------------------------------------------------ */

static void pattern(UINT32 i, UINT8 *buf) {
  char head[16];
  int n = snprintf(head, sizeof(head), "file-%u", i);

  memset(buf, (int)(0x11u + i), NOVUSFS_BLOCK_SIZE);
  memcpy(buf, head, (size_t)n);
  buf[64] = (UINT8)i;
  buf[65] = (UINT8)(i ^ 0x5Au);
}

/* Result of one verification run. */
static UINT32 v_files;
static UINT32 v_empty;
static UINT32 v_full;
static UINT32 v_bad;

static void vcb(void *ctx, UINT32 ino, const char *name) {
  UINT8 expect[NOVUSFS_BLOCK_SIZE];
  UINT8 got[NOVUSFS_BLOCK_SIZE];
  UINT64 size = 0;
  UINT16 mode = 0;
  unsigned idx = 0;

  (void)ctx;
  if (!(name[0] == 'f' && name[1] != '\0')) {
    return;                       /* ".", "..", "probe" */
  }
  for (const char *p = name + 1; *p != '\0'; p++) {
    if (*p < '0' || *p > '9') {
      v_bad++;
      fprintf(stderr, "  bad name '%s'\n", name);
      return;
    }
    idx = idx * 10u + (unsigned)(*p - '0');
  }
  v_files++;
  if (idx >= NFILES) {
    v_bad++;
    return;
  }
  if (novusfs_stat(&fs, ino, &size, &mode) != 0) {
    v_bad++;
    return;
  }
  if (size == 0) {
    v_empty++;
    return;
  }
  if (size != NOVUSFS_BLOCK_SIZE) {
    v_bad++;
    fprintf(stderr, "  %s: size %llu\n", name, (unsigned long long)size);
    return;
  }
  pattern(idx, expect);
  memset(got, 0, sizeof(got));
  if (novusfs_read(&fs, ino, 0, got, NOVUSFS_BLOCK_SIZE) !=
      (INT64)NOVUSFS_BLOCK_SIZE) {
    v_bad++;
    return;
  }
  if (memcmp(got, expect, NOVUSFS_BLOCK_SIZE) != 0) {
    v_bad++;
    fprintf(stderr, "  %s: content mismatch\n", name);
    return;
  }
  v_full++;
}

/* Check: every block a live inode points at must be marked used. */
static void check_alloc(const char *tag) {
  UINT32 d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
  novusfs_inode_t in;
  char name[16];

  fprintf(stderr, "[check] %s tail=%llu write=%llu used=%llu\n", tag,
          (unsigned long long)fs.sb.wal_tail_ptr,
          (unsigned long long)fs.sb.wal_write_ptr,
          (unsigned long long)(fs.data_blocks - novusfs_balloc_free_count(&fs)));
  if (d == 0) {
    fprintf(stderr, "check_alloc: no /d\n");
    return;
  }
  if (novusfs_inode_read(&fs, d, &in) != 0) {
    fprintf(stderr, "check_alloc: /d inode unreadable\n");
    return;
  }
  for (UINT32 i = 0; i < NOVUSFS_NDIR; i++) {
    if (in.dblock[i] != 0 &&
        novusfs_balloc_is_used(&fs, in.dblock[i]) != 1) {
      fprintf(stderr, "check_alloc: /d block %llu marked free\n",
              (unsigned long long)in.dblock[i]);
    }
  }
  for (UINT32 k = 0; k < NFILES; k++) {
    UINT32 ino;

    snprintf(name, sizeof(name), "f%u", k);
    ino = novusfs_dir_lookup(&fs, d, name);
    if (ino == 0) {
      continue;
    }
    if (novusfs_inode_read(&fs, ino, &in) != 0) {
      continue;
    }
    for (UINT32 i = 0; i < NOVUSFS_NDIR; i++) {
      if (in.dblock[i] != 0 &&
          novusfs_balloc_is_used(&fs, in.dblock[i]) != 1) {
        fprintf(stderr, "check_alloc: %s block %llu marked free\n", name,
                (unsigned long long)in.dblock[i]);
      }
    }
  }
}

static int verify_work(int verbose, int allow_probe_write, int require_dir) {
  UINT32 d;
  UINT64 free_after;
  int rc = 0;

  memset(&fs, 0, sizeof(fs));
  if (novusfs_mount(&fs, &g_dev) != 0) {
    if (verbose) {
      fprintf(stderr, "  mount refused\n");
    }
    return -1;
  }
  UINT32 dir_blocks;
  v_files = v_empty = v_full = v_bad = 0;
  d = novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
  dir_blocks = d != 0 ? 1u : 0u;   /* 64 slots per block, 26 here */
  if (d == 0) {
    /* Before the mkdir transaction is durable there is no directory at all,
     * which is a perfectly consistent volume: nothing may be left of it. */
    if (require_dir) {
      if (verbose) {
        fprintf(stderr, "  /d missing after mount\n");
      }
      rc = -1;
      goto out;
    }
    d = fs.sb.root_inode;
  } else if (novusfs_dir_readdir(&fs, d, vcb, NULL) != 0) {
    if (verbose) {
      fprintf(stderr, "  readdir failed\n");
    }
    rc = -1;
    goto out;
  }
  if (v_bad != 0 || v_files != v_empty + v_full) {
    rc = -1;
    goto out;
  }
  free_after = novusfs_balloc_free_count(&fs);
  if (free_after != base_free - v_full - dir_blocks) {
    if (verbose) {
      fprintf(stderr, "  free %llu, expected %llu (%u files, %u with data)\n",
              (unsigned long long)free_after,
              (unsigned long long)(base_free - v_full - dir_blocks), v_files,
              v_full);
    }
    rc = -1;
    goto out;
  }
  if (allow_probe_write) {
    UINT8 probe[NOVUSFS_BLOCK_SIZE];
    UINT32 ino;

    pattern(0, probe);
    ino = novusfs_creat(&fs, d, "probe");
    if (ino == 0 ||
        novusfs_write(&fs, ino, 0, probe, NOVUSFS_BLOCK_SIZE) !=
            (INT64)NOVUSFS_BLOCK_SIZE) {
      if (verbose) {
        fprintf(stderr, "  volume stopped accepting writes\n");
      }
      rc = -1;
      goto out;
    }
  }
out:
  novusfs_unmount(&fs);
  return rc;
}

/* Build the image a cut point leaves behind.
 *
 * Every write before the last completed flush is durable.  With
 * `torn_writes < 0` the rest is simply gone (the cache died); otherwise the
 * first `torn_writes - 1` writes of the interrupted flush landed and the
 * next one is torn in half.  `sub_sector` makes that half-landing stop 100
 * bytes into a sector instead of on the sector boundary. */
static void rebuild(int cut, int torn_writes, int sub_sector) {
  int last_flush = -1;

  for (int i = 0; i < cut; i++) {
    if (ops[i].kind == 1) {
      last_flush = i;
    }
  }
  memcpy(img, base, IMG_BYTES);
  for (int i = 0; i < (last_flush < 0 ? 0 : last_flush); i++) {
    if (ops[i].kind == 0) {
      memcpy(img + ops[i].off, ops[i].data, ops[i].len);
    }
  }
  if (last_flush >= 0 && torn_writes >= 0) {
    for (int i = last_flush + 1; i < cut; i++) {
      UINT32 part;

      if (ops[i].kind != 0) {
        continue;
      }
      if (torn_writes == 1) {
        part = ops[i].len / 2u;
        part -= part % BLKDEV_SECTOR_SIZE;
        if (sub_sector) {
          part += 100u;   /* stop inside the sector, not on its boundary */
        }
        memcpy(img + ops[i].off, ops[i].data, part);
        break;
      }
      memcpy(img + ops[i].off, ops[i].data, ops[i].len);
      torn_writes--;
    }
  }
}

/* Build an image for the unordered-writeback case.
 *
 * A disk's write cache is free to write back dirty lines in any order.  The
 * three models above keep a prefix of the interrupted window, which assumes
 * writes land in issue order.  That is the best case: a completed FLUSH only
 * promises everything BEFORE it is durable; the writes that were issued after
 * the last completed flush have no ordering at all, and any subset of them
 * may reach the medium when power is cut.
 *
 * This model reproduces the one subset that matters for the WAL barriers:
 * the superblock write(s) issued in the cut window survive, plus one single
 * non-superblock write (the last one in that window), while all the other
 * writes are lost.  This covers both places where a barrier is required:
 * WAL ring records must be durable before the superblock publishes the new
 * write pointer, and redo home writes must be durable before the checkpoint
 * superblock retires the group.  If either barrier is missing, this image
 * leaves the superblock pointing at a ring/home state that is only half
 * there and mount either refuses the volume or replays an incomplete group.
 *
 * Returns 0 when the cut window has no mixed superblock + other write, so
 * there is nothing distinct to test; otherwise rebuilds img and returns 1. */
static int rebuild_unordered(int cut) {
  int last_flush = -1;
  int home_idx = -1;
  int has_sb = 0;

  for (int i = 0; i < cut; i++) {
    if (ops[i].kind == 1) {
      last_flush = i;
    }
  }
  for (int i = last_flush + 1; i < cut; i++) {
    if (ops[i].kind != 0) {
      continue;
    }
    if (ops[i].off < 2u * NOVUSFS_BLOCK_SIZE) {
      has_sb = 1;
    } else {
      home_idx = i;
    }
  }
  if (!has_sb || home_idx < 0) {
    return 0;
  }

  memcpy(img, base, IMG_BYTES);
  for (int i = 0; i < (last_flush < 0 ? 0 : last_flush); i++) {
    if (ops[i].kind == 0) {
      memcpy(img + ops[i].off, ops[i].data, ops[i].len);
    }
  }
  for (int i = last_flush + 1; i < cut; i++) {
    if (ops[i].kind != 0) {
      continue;
    }
    if (ops[i].off < 2u * NOVUSFS_BLOCK_SIZE || i == home_idx) {
      memcpy(img + ops[i].off, ops[i].data, ops[i].len);
    }
  }
  return 1;
}

int main(int argc, char **argv) {
  UINT8 buf[NOVUSFS_BLOCK_SIZE];
  UINT32 d;
  int images = 0;
  int model1_fail = 0, model2_fail = 0, model3_fail = 0, model4_fail = 0;
  int model4_cases = 0;
  int single_cut = -1;
  int single_model = 0;

  if (argc >= 4) {
    single_cut = atoi(argv[1]);
    single_model = atoi(argv[2]);
    verbose_serial = atoi(argv[3]);
  }

  img = (UINT8 *)malloc(IMG_BYTES);
  base = (UINT8 *)malloc(IMG_BYTES);
  ops = (struct op *)malloc(sizeof(struct op) * MAXOPS);
  if (img == NULL || base == NULL || ops == NULL) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  memset(img, 0, IMG_BYTES);
  g_dev.name = "crashtest";
  g_dev.sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK;
  g_dev.block_size = BLKDEV_SECTOR_SIZE;
  g_dev.flush = cache_flush;

  /* 1. Format, then start from a clean, completely durable volume. */
  CHECK(novusfs_format(&fs, &g_dev) == 0);
  novusfs_unmount(&fs);
  memcpy(base, img, IMG_BYTES);
  memcpy(img, base, IMG_BYTES);
  memset(&fs, 0, sizeof(fs));
  CHECK(novusfs_mount(&fs, &g_dev) == 0);
  base_free = novusfs_balloc_free_count(&fs);
  novusfs_unmount(&fs);
  printf("[CRASH] base free=%llu of %u blocks\n",
         (unsigned long long)base_free, BLOCKS);

  /* 2. Record the workload once, on the real medium. */
  record_ops = 1;
  nops = 0;
  CHECK(novusfs_mount(&fs, &g_dev) == 0);
  d = novusfs_mkdir(&fs, fs.sb.root_inode, "d");
  CHECK(d != 0);
  for (UINT32 i = 0; i < NFILES; i++) {
    char name[16];
    UINT32 ino;

    snprintf(name, sizeof(name), "f%u", i);
    ino = novusfs_creat(&fs, d, name);
    CHECK(ino != 0);
    pattern(i, buf);
    CHECK(novusfs_write(&fs, ino, 0, buf, NOVUSFS_BLOCK_SIZE) ==
          (INT64)NOVUSFS_BLOCK_SIZE);
  }
  CHECK(novusfs_unlink(&fs, d, "f3") == 0);
  CHECK(novusfs_unlink(&fs, d, "f7") == 0);
  /* Emptying a file is the other way blocks go back to the bitmap, and it has
   * to be as atomic as unlink: the cleared inode and the freed bits reach the
   * medium in one commit, or a cut between them leaves the volume with a
   * zero-length file whose blocks nothing will ever hand out again. */
  {
    UINT32 t = novusfs_dir_lookup(&fs, d, "f5");

    CHECK(t != 0);
    CHECK(novusfs_truncate(&fs, t) == 0);
  }
  novusfs_unmount(&fs);
  record_ops = 0;
  CHECK(nops > 40);
  CHECK(nops < MAXOPS);
  printf("[CRASH] %d device ops recorded (%d writes, %d flushes)\n", nops,
         n_writes, n_flushes);

  /* 3. The uninterrupted run must pass the same checks: that is what makes
   *    "free == base_free - files_with_data" a meaningful expectation.
   *    The callback reads every file, which also proves that readdir does
   *    not hand its callers a stale directory block. */
  CHECK(verify_work(1, 1, 1) == 0);
  CHECK(v_files == NFILES - 2);
  CHECK(v_full == NFILES - 3);   /* f5 was truncated: present but empty */
  CHECK(v_empty == 1);

  /* Debug mode: one cut point with the FS's own serial output visible. */
  if (single_cut >= 0) {
    fprintf(stderr, "[cut] layout bmap@%llu inode@%llu data@%llu blocks=%llu\n",
            (unsigned long long)fs.sb.free_bmap_start,
            (unsigned long long)fs.sb.inode_tbl_start,
            (unsigned long long)fs.data_start,
            (unsigned long long)fs.data_blocks);
    for (int i = single_cut - 6; i < single_cut + 6; i++) {
      if (i >= 0) {
        fprintf(stderr, "[cut] op%d %s blk=%llu len=%u\n", i,
                ops[i].kind == 1 ? "flush" : "write",
                (unsigned long long)(ops[i].off / NOVUSFS_BLOCK_SIZE),
                ops[i].len);
      }
    }
    rebuild(single_cut, single_model == 0 ? -1 : 1 + single_cut % 3, single_model == 3 ? 1 : 0);
    memset(&fs, 0, sizeof(fs));
    if (novusfs_mount(&fs, &g_dev) == 0) {
      check_alloc("mounted");
      novusfs_unmount(&fs);
      rebuild(single_cut, single_model == 0 ? -1 : 1 + single_cut % 3, single_model == 3 ? 1 : 0);
    } else {
      fprintf(stderr, "[cut] mount refused\n");
    }
    if (verify_work(1, 1, 0) != 0) {
      fprintf(stderr, "single cut %d model %d: FAILED\n", single_cut,
              single_model);
      return 1;
    }
    fprintf(stderr, "single cut %d model %d: clean (%u files, %u full)\n",
            single_cut, single_model, v_files, v_full);
    return 0;
  }

  /* 4. Every cut point, both failure models. */
  for (int cut = 0; cut <= nops; cut++) {
    int tear = 1 + cut % 3;

    rebuild(cut, -1, 0);
    if (verify_work(1, 0, 0) != 0) {
      failures++;
      model1_fail++;
      fprintf(stderr, "  ^ cut=%d model=cache-lost\n", cut);
    }
    checks++;
    images++;

    rebuild(cut, tear, 0);
    if (verify_work(1, 0, 0) != 0) {
      failures++;
      model2_fail++;
      fprintf(stderr, "  ^ cut=%d model=flush-torn tear=%d\n", cut, tear);
    }
    checks++;
    images++;

    /* Third model: the interrupted write stops 100 bytes into a sector, so
     * that sector is neither the old version nor the new one. */
    rebuild(cut, tear, 1);
    if (verify_work(1, 0, 0) != 0) {
      failures++;
      model3_fail++;
      fprintf(stderr, "  ^ cut=%d model=flush-torn-partial-sector tear=%d\n",
              cut, tear);
    }
    checks++;
    images++;

    /* Fourth model: unordered writeback of the dirty window after the last
     * completed flush.  The superblock write(s) and one other write survive;
     * their siblings do not. */
    if (rebuild_unordered(cut)) {
      model4_cases++;
      if (verify_work(1, 0, 0) != 0) {
        failures++;
        model4_fail++;
        fprintf(stderr, "  ^ cut=%d model=unordered-writeback\n", cut);
      }
      checks++;
      images++;
    }
  }
  if (model4_cases != 0) {
    fprintf(stderr, "[CRASH] %d cut windows mix an unflushed superblock "
            "write with another write (missing write barrier)\n",
            model4_cases);
    failures += model4_cases - model4_fail;
    model4_fail = model4_cases;
  }
  printf("[CRASH] %d cut points, %d unordered-writeback cases = %d images "
         "(cache-lost fail=%d, flush-torn fail=%d, partial-sector fail=%d, "
         "unordered fail=%d)\n",
         nops + 1, model4_cases, images, model1_fail, model2_fail,
         model3_fail, model4_fail);

  /* 5. A crashed-and-recovered volume must still behave like a volume:
   *    take a new file, then mount twice more without complaint. */
  rebuild(nops / 2, 1, 0);
  CHECK(verify_work(1, 1, 1) == 0);
  rebuild(nops / 3, 2, 0);
  CHECK(verify_work(1, 0, 1) == 0);
  CHECK(verify_work(1, 0, 1) == 0);

  printf("[CRASH-TEST] %u checks, %u failures, ops=%d, images=%d\n", checks,
         failures, nops, images);
  return failures == 0 ? 0 : 1;
}
