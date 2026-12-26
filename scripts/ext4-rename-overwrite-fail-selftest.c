/**
 * Novus OS - ext4 rename over an existing name must not lose the destination
 * when the replacement cannot be written (host).
 *
 * ext4_rename() used to handle "a replaces b" by unlinking b first - dropping
 * its name, freeing its blocks and releasing its inode - and only then
 * inserting the new name. If that insert failed (a lost directory-block
 * write, a directory that could not grow), rename returned -1 while the old
 * name "a" was still the source name and "b" had vanished: the destination
 * file was gone for good even though the call reported failure.
 *
 * The fix: when the destination name exists, point that record at the source
 * inode in place (one directory-block write, name and rec_len untouched) and
 * only release the old destination inode after the old name is gone. A failed
 * write before the swap leaves both names exactly as they were; a rollback
 * after a failed old-name drop restores the destination record.
 *
 * The fixture builds an 8 MiB volume with "a" (one block, pattern A) and "b"
 * (two blocks, pattern B), snapshots the medium, and runs one fault-injected
 * rename per write index of a clean rename: each trial loses exactly the k-th
 * device write. After a remount the names and contents on the medium must
 * satisfy: rename succeeded -> "a" gone and "b" reads A; rename failed with
 * "a" still present -> "b" still exists and reads B (no partial rename). A
 * rename that reports failure after its names already swapped (only the
 * old-destination release failed afterwards) is allowed only with "a" gone
 * and "b" reading A.
 *
 * Usage: ext4-rename-overwrite-fail-selftest [--nocsum]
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
#define LOG_MAX   128u

static UINT8  *g_medium;
static UINT8  *g_snap;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static int    g_log_on;
static UINT32 g_log_n;
static UINT64 g_log_blk[LOG_MAX];
static UINT32 g_log_bytes[LOG_MAX];

static int    g_armed;
static UINT32 g_wcount;
static UINT32 g_fail1;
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
  if (g_log_on != 0 && g_log_n < LOG_MAX) {
    g_log_blk[g_log_n] = sector / 8u;
    g_log_bytes[g_log_n] = (UINT32)count * 512u;
    g_log_n++;
  }
  if (g_armed != 0) {
    g_wcount++;
    if (g_wcount == g_fail1) {
      /* The device took the request and lost it: the sector is untouched. */
      g_injected++;
      return -1;
    }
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

/* Pattern A (one block) and pattern B (two blocks) are distinct everywhere. */
static void fill_a(UINT8 *buf, UINT32 bs) {
  UINT32 j;

  for (j = 0; j < bs; j++) {
    buf[j] = (UINT8)((j * 3u + 0x11u + (j >> 7)) & 0xFFu);
  }
}

static void fill_b(UINT8 *buf, UINT32 bs, UINT32 lblk) {
  UINT32 j;

  for (j = 0; j < bs; j++) {
    buf[j] = (UINT8)(((lblk * 89u) + j * 5u + 0x80u) & 0xFFu);
  }
}

static int mount_clean(ext4_fs_t *fs) {
  memset(fs, 0, sizeof(*fs));
  return ext4_mount(fs, &g_dev);
}

/* Read `name` from the root into `buf`; *ino_out = 0 when absent. Returns -1
 * when the name exists but its metadata or data cannot be read. */
static int read_named(ext4_fs_t *fs, const char *name, UINT32 *ino_out,
                      UINT8 *buf, UINT64 *size_out) {
  ext4_inode_t in;
  UINT32       ino = ext4_lookup(fs, ROOT_INO, name);

  *ino_out = ino;
  *size_out = 0;
  if (ino == 0u) {
    return 0;
  }
  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  *size_out = in.size;
  if (in.size > 0u) {
    if (in.size > 8192u) {
      return -1;
    }
    if (ext4_read(fs, ino, 0, buf, (UINT32)in.size) != (INT64)in.size) {
      return -1;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT8    abuf[8192];
  UINT8    bbuf[8192];
  UINT8    expect_a[4096];
  UINT8    expect_b[8192];
  UINT32   bs, ino_a, ino_b, k, W;
  int      rc, detect = 1;
  UINT32   violations = 0, trials = 0, ok_runs = 0, fail_unswapped = 0;
  UINT32   fail_swapped = 0, missing_inj = 0;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  g_snap = (UINT8 *)malloc(VOL_BYTES);
  if (g_medium == NULL || g_snap == NULL) {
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
  bs = fs.block_size;
  CHECK(bs == 4096u);

  ino_a = ext4_creat(&fs, ROOT_INO, "a");
  CHECK(ino_a != 0u);
  fill_a(expect_a, bs);
  CHECK(ext4_write(&fs, ino_a, 0, expect_a, bs) == (INT64)bs);

  ino_b = ext4_creat(&fs, ROOT_INO, "b");
  CHECK(ino_b != 0u && ino_b != ino_a);
  fill_b(expect_b, bs, 0);
  fill_b(expect_b + bs, bs, 1);
  CHECK(ext4_write(&fs, ino_b, 0, expect_b, 2u * bs) == (INT64)(2u * bs));

  fprintf(stderr, "mounted: bs=%u ino_a=%u ino_b=%u free=%u csum=%u\n",
          (unsigned)bs, (unsigned)ino_a, (unsigned)ino_b,
          (unsigned)fs.free_blocks, (unsigned)fs.metadata_csum);

  memcpy(g_snap, g_medium, VOL_BYTES);

  /* ---- dry run: how many device writes does a clean rename perform? ---- */
  memcpy(g_medium, g_snap, VOL_BYTES);
  CHECK(mount_clean(&fs) == 0);
  g_log_on = 1;
  g_log_n = 0;
  g_armed = 0;
  g_injected = 0;
  rc = ext4_rename(&fs, ROOT_INO, "a", ROOT_INO, "b");
  g_log_on = 0;
  CHECK(rc == 0);
  W = g_log_n;
  CHECK(W >= 2u && W < LOG_MAX);
  fprintf(stderr, "dry rename: written blocks=%u\n", (unsigned)W);
  for (k = 0; k < W; k++) {
    fprintf(stderr, "  write %u: block %llu (%u bytes)\n", (unsigned)(k + 1u),
            (unsigned long long)g_log_blk[k], (unsigned)g_log_bytes[k]);
  }

  /* ---- one single lost write per trial, for every write of the rename ---- */
  for (k = 1u; k <= W; k++) {
    UINT32 a_ino, b_ino;
    UINT64 a_size, b_size;
    int    a_rd, b_rd;
    int    a_is_src = 0, b_is_dst = 0, b_is_src = 0;

    memcpy(g_medium, g_snap, VOL_BYTES);
    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "trial %u: remount before failed\n", (unsigned)k);
      violations++;
      continue;
    }
    g_wcount = 0;
    g_injected = 0;
    g_fail1 = k;
    g_armed = 1;
    rc = ext4_rename(&fs, ROOT_INO, "a", ROOT_INO, "b");
    g_armed = 0;
    trials++;
    if (g_injected != 1u) {
      missing_inj++;
    }
    ext4_unmount(&fs);

    if (mount_clean(&fs) != 0) {
      fprintf(stderr, "trial %u: remount after failed\n", (unsigned)k);
      violations++;
      continue;
    }
    a_ino = 0;
    b_ino = 0;
    a_size = 0;
    b_size = 0;
    memset(abuf, 0, sizeof(abuf));
    memset(bbuf, 0, sizeof(bbuf));
    a_rd = read_named(&fs, "a", &a_ino, abuf, &a_size);
    b_rd = read_named(&fs, "b", &b_ino, bbuf, &b_size);
    if (a_rd == 0 && a_ino != 0u && a_size == bs &&
        memcmp(abuf, expect_a, bs) == 0) {
      a_is_src = 1;
    }
    if (b_rd == 0 && b_ino != 0u && b_size == 2u * bs &&
        memcmp(bbuf, expect_b, 2u * bs) == 0) {
      b_is_dst = 1;
    }
    if (b_rd == 0 && b_ino != 0u && b_size == bs &&
        memcmp(bbuf, expect_a, bs) == 0) {
      b_is_src = 1;
    }

    if (rc == 0) {
      ok_runs++;
      if (!(a_ino == 0u && b_ino == ino_a && b_is_src != 0 &&
            b_is_dst == 0)) {
        fprintf(stderr,
                "trial %u (lost write %u): rc=0 but a_ino=%u b_ino=%u "
                "b_size=%llu b_dst=%d b_src=%d\n",
                (unsigned)k, (unsigned)k, (unsigned)a_ino, (unsigned)b_ino,
                (unsigned long long)b_size, b_is_dst, b_is_src);
        violations++;
      }
      continue;
    }

    if (a_ino != 0u) {
      /* The old name survived: the rename did not happen, so the destination
       * must still exist and still hold its own data. */
      fail_unswapped++;
      if (!(a_is_src != 0 && a_ino == ino_a && b_ino == ino_b &&
            b_is_dst != 0)) {
        fprintf(stderr,
                "trial %u (lost write %u): rc=%d but a_ino=%u b_ino=%u "
                "a_src=%d b_dst=%d b_src=%d b_size=%llu\n",
                (unsigned)k, (unsigned)k, rc, (unsigned)a_ino,
                (unsigned)b_ino, a_is_src, b_is_dst, b_is_src,
                (unsigned long long)b_size);
        violations++;
      }
    } else {
      /* The names already swapped; only releasing the old destination inode
       * failed afterwards. The rename itself must be complete on the medium. */
      fail_swapped++;
      if (!(b_ino == ino_a && b_is_src != 0 && b_is_dst == 0)) {
        fprintf(stderr,
                "trial %u (lost write %u): rc=%d a gone but b_ino=%u "
                "b_dst=%d b_src=%d b_size=%llu\n",
                (unsigned)k, (unsigned)k, rc, (unsigned)b_ino, b_is_dst,
                b_is_src, (unsigned long long)b_size);
        violations++;
      }
    }
  }

  fprintf(stderr,
          "trials=%u violations=%u ok=%u fail_unswapped=%u fail_swapped=%u "
          "missing_inj=%u\n",
          (unsigned)trials, (unsigned)violations, (unsigned)ok_runs,
          (unsigned)fail_unswapped, (unsigned)fail_swapped,
          (unsigned)missing_inj);
  CHECK(trials == W);
  CHECK(missing_inj == 0u);
  CHECK(fail_unswapped >= 1u); /* the repoint write is lost in at least one trial */
  CHECK(violations == 0u);

  fprintf(stderr, "[EXT4-RENOW] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
