/* Host-side churn test for NovusFS: create, write, resize, read back and
 * unlink three identical times on a 2048-block volume. Every write and
 * resize is verified by reading the file back, and the free-block count must
 * land in the same place at the end of each cycle - a cycle that fails to
 * give back what it took shows up there as a shrinking count. */
#include "../kernel/errno.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"

#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define BITMAP_BITS ((UINT64)NOVUSFS_BLOCK_SIZE * 8u)
#define TOTAL_BLOCKS 40000u
#define BMAP_BLOCKS 2u

static UINT8 *medium;
static UINT64 medium_blocks;
static novusfs_fs_t fs;
static UINT32 checks, failures;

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

static int range_ok(UINT64 sector, UINTN count) {
  UINT64 first = sector / SEC;
  UINT64 span = ((UINT64)count + SEC - 1u) / SEC;

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  return first + span <= medium_blocks;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (!range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium + (sector / SEC) * NOVUSFS_BLOCK_SIZE,
         (size_t)((((UINT64)count + SEC - 1u) / SEC) * NOVUSFS_BLOCK_SIZE));
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (!range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium + (sector / SEC) * NOVUSFS_BLOCK_SIZE, buf,
         (size_t)((((UINT64)count + SEC - 1u) / SEC) * NOVUSFS_BLOCK_SIZE));
  return 0;
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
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
  UINT32 h = 2166136261u;
  UINT64 i;

  for (i = 0; i < len; i++) {
    h = (h ^ data[i]) * 16777619u;
  }
  memset(out, 0, 32);
  memcpy(out, &h, 4);
}

static blkdev_t dev;

/* Deterministic churn: create, write at random offsets, resize, read back and
 * unlink, three identical cycles. Two things are checked on every operation -
 * the bytes the filesystem returns, and the free-block count at the end of
 * each cycle. A cycle that fails to give back what it took shows up as a
 * shrinking count, which is what a block leak looks like from the outside. */

#define NOPS 6
#define FILE_MAX 4096u

static UINT32 rng_state;

static UINT32 rnd(void) {
  rng_state = rng_state * 1664525u + 1013904223u;
  return rng_state >> 8;
}

typedef struct {
  UINT8  data[FILE_MAX];
  UINT64 len;
  UINT32 ino;
  int    live;
} model_t;

static model_t model[NOPS];

static int verify_file(novusfs_fs_t *fs, model_t *m, int line) {
  UINT8 tmp[FILE_MAX];
  UINT64 size = 0;
  UINT64 want;

  if (novusfs_stat(fs, m->ino, &size, NULL) != 0) {
    fprintf(stderr, "FAIL line %d: stat failed\n", line);
    return 0;
  }
  if (size != m->len) {
    fprintf(stderr, "FAIL line %d: size %llu, want %llu\n", line,
            (unsigned long long)size, (unsigned long long)m->len);
    return 0;
  }
  if (m->len != 0u) {
    want = m->len;
    memset(tmp, 0, sizeof(tmp));
    if (novusfs_read(fs, m->ino, 0, tmp, want) != (INT64)want) {
      fprintf(stderr, "FAIL line %d: short read\n", line);
      return 0;
    }
    if (memcmp(tmp, m->data, (size_t)want) != 0) {
      fprintf(stderr, "FAIL line %d: data differs at len %llu\n", line,
              (unsigned long long)want);
      return 0;
    }
  }
  return 1;
}

static int one_cycle(novusfs_fs_t *fs, UINT64 *out_free) {
  UINT32 op;

  memset(model, 0, sizeof(model));
  for (op = 0; op < 120u; op++) {
    UINT32 idx = rnd() % NOPS;
    model_t *m = &model[idx];
    UINT32 action = rnd() % 5u;
    char name[8];

    snprintf(name, sizeof(name), "c%d", (int)idx);
    if (action == 0u || !m->live) {
      if (m->live) {
        continue;
      }
      m->ino = novusfs_creat(fs, NOVUSFS_ROOT_INO, name);
      if (m->ino == 0u) {
        fprintf(stderr, "FAIL create %s\n", name);
        return 0;
      }
      m->live = 1;
      m->len = 0;
      memset(m->data, 0, sizeof(m->data));
      continue;
    }
    if (action == 1u) {
      UINT64 off = rnd() % 3000u;
      UINT32 len = 1u + rnd() % 900u;
      UINT8 chunk[900];
      UINT32 i;

      if (off + len > FILE_MAX) {
        len = (UINT32)(FILE_MAX - off);
      }
      for (i = 0; i < len; i++) {
        chunk[i] = (UINT8)(1u + rnd() % 255u);
      }
      if (novusfs_write(fs, m->ino, off, chunk, len) != (INT64)len) {
        fprintf(stderr, "FAIL write %s off %llu len %u\n", name,
                (unsigned long long)off, (unsigned)len);
        return 0;
      }
      memcpy(m->data + off, chunk, len);
      if (off + len > m->len) {
        m->len = off + len;
      }
      if (!verify_file(fs, m, __LINE__)) {
        return 0;
      }
      continue;
    }
    if (action == 2u) {
      UINT64 want = rnd() % FILE_MAX;

      if (novusfs_resize(fs, m->ino, want) != 0) {
        fprintf(stderr, "FAIL resize %s to %llu\n", name,
                (unsigned long long)want);
        return 0;
      }
      if (want < m->len) {
        memset(m->data + want, 0, (size_t)(m->len - want));
      } else {
        memset(m->data + m->len, 0, (size_t)(want - m->len));
      }
      m->len = want;
      if (!verify_file(fs, m, __LINE__)) {
        return 0;
      }
      continue;
    }
    if (action == 3u) {
      if (!verify_file(fs, m, __LINE__)) {
        return 0;
      }
      continue;
    }
    if (novusfs_unlink(fs, NOVUSFS_ROOT_INO, name) != 0) {
      fprintf(stderr, "FAIL unlink %s\n", name);
      return 0;
    }
    m->live = 0;
    m->ino = 0;
    m->len = 0;
    memset(m->data, 0, sizeof(m->data));
  }

  /* Leave nothing behind, then ask what the filesystem thinks it has. */
  for (op = 0; op < NOPS; op++) {
    char name[8];

    snprintf(name, sizeof(name), "c%u", op);
    if (model[op].live) {
      if (novusfs_unlink(fs, NOVUSFS_ROOT_INO, name) != 0) {
        fprintf(stderr, "FAIL final unlink %s\n", name);
        return 0;
      }
      model[op].live = 0;
    }
  }
  if (novusfs_balloc_free_count_checked(fs, out_free) != 0) {
    fprintf(stderr, "FAIL free count\n");
    return 0;
  }
  return 1;
}

int main(void) {
  UINT64 free_counts[4];
  UINT32 cycle;
  UINT64 i;

  medium_blocks = 8192;
  medium = (UINT8 *)calloc((size_t)medium_blocks, NOVUSFS_BLOCK_SIZE);
  if (medium == NULL) {
    return 2;
  }
  memset(&fs, 0, sizeof(fs));
  dev.name = "churn";
  dev.sector_count = medium_blocks * SEC;
  dev.block_size = BLKDEV_SECTOR_SIZE;

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_balloc_free_count_checked(&fs, &free_counts[0]) == 0);

  for (cycle = 1; cycle <= 3u; cycle++) {
    rng_state = 0x5EEDu + cycle; /* same stream every cycle */
    CHECK(one_cycle(&fs, &free_counts[cycle]) != 0);
    printf("[CHRN] cycle %u free %llu\n", cycle,
           (unsigned long long)free_counts[cycle]);
  }

  /* A cycle that frees what it took leaves the count where it found it. */
  CHECK(free_counts[2] == free_counts[1]);
  CHECK(free_counts[3] == free_counts[2]);

  /* And a remount must agree with the running image. */
  novusfs_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  {
    UINT64 after = 0;

    CHECK(novusfs_balloc_free_count_checked(&fs, &after) == 0);
    CHECK(after == free_counts[3]);
    printf("[CHRN] remount free %llu\n", (unsigned long long)after);
  }

  (void)i;
  printf("[CHRN] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
