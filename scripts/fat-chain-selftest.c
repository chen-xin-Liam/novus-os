/*
 * Host-side check for damaged cluster chains in the FAT reader.
 *
 * A FAT chain is a singly linked list held in the FAT itself, and the reader
 * used to trust every link that was not an end-of-chain mark. Three shapes that
 * real media produce were mishandled:
 *
 *   - the bad-cluster mark (0xFFF7 / 0x0FFFFFF7) and clusters left behind by a
 *     torn update that point past the last cluster of the volume were followed
 *     as if they were clusters. The computed offset lands outside the data
 *     area, the device refuses the read, and a directory with one damaged link
 *     failed as a whole instead of listing what survived;
 *   - a chain that loops (last cluster links back to an earlier one) never
 *     reaches an end-of-directory marker, so scanning a directory spun for
 *     ever: a `ls` that froze the machine instead of reporting damage;
 *   - a directory whose scan failed half way stayed marked as scanned, so the
 *     next `ls` reported the prefix of the directory it happened to collect as
 *     if it were the whole thing, silently hiding every later file.
 *
 * The 4 MiB FAT16 volume is built here sector by sector. The block device stub
 * records every out-of-range read, so "the walk asked for a sector that does
 * not exist" is a test failure rather than a quiet short read, and one knob
 * makes a single sector fail to exercise the retry path.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR            512u
#define TOTAL_SECTORS     8192u /* 4 MiB, one sector per cluster */
#define CLUSTER_BYTES     SECTOR
#define FAT_SECTOR        1u
#define FAT_SECTORS       32u
#define ROOT_SECTOR       33u
#define DATA_START_SECTOR 65u /* reserved 1 + FAT 32 + fixed root 32 */

#define CL_DOCS   7u  /* 7 -> 8 -> 9 -> EOC: an ordinary three-cluster chain */
#define CL_BAD    10u /* 10 -> 0xFFF7 (bad-cluster mark) */
#define CL_FAR    12u /* 12 -> 0x7FFF (past the last cluster of the volume) */
#define CL_LOOP   13u /* 13 -> 14 -> 13 */
#define CL_SPIN   16u /* 16 -> 17 -> 16, a file chain that loops */
#define CL_BADF   18u /* 18 -> 0xFFF7, a file chain that hits the bad mark */
#define CL_RSVF   19u /* 19 -> 0xFFF0 (reserved value) */
#define CL_RETRY  22u /* 22 -> 23 -> 24, one sector of which fails once */

static UINT8  image[TOTAL_SECTORS * SECTOR];
static fat_fs_t fs;
static UINT32 checks;
static UINT32 failures;
/* A 32 KiB file read one sector at a time: with a reader that restarts the
 * cluster walk from the file's first cluster on every call, the last chunk
 * walks all 64 clusters; the cost is the sum, 2080 FAT reads. */
#define CL_SEQ        100u
#define SEQ_CLUSTERS  64u
static UINT32 out_of_range;      /* reads the device had to refuse */
static UINT32 data_reads;        /* reads of the data area, for the loop bound */
static UINT32 fat_reads;         /* reads of the FAT area, for the sequential-read cost */
static UINT64 fail_sector = ~0ULL; /* the one sector that fails, if any */

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ---- the block device the reader sees --------------------------------- */

/* The reader logs a refused directory through kputs; the host test has no
 * serial port, so it only has to exist for the link. */
void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

/* fat.c also carries the debug-only FAT32 writer since PR #68, so it needs this
 * symbol at link time even though this case only reads. A read-only case that
 * ever gets here is a bug: refuse the write and count it. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  (void)sector;
  (void)count;
  (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector >= TOTAL_SECTORS ||
      sector + count > TOTAL_SECTORS) {
    fprintf(stderr, "device: refused read of sector %llu count %llu "
                    "(volume has %u)\n",
            (unsigned long long)sector, (unsigned long long)count,
            TOTAL_SECTORS);
    out_of_range++;
    return -1;
  }
  if (sector <= fail_sector && fail_sector < sector + count) {
    return -1; /* transient: the caller is expected to retry */
  }
  if (sector >= DATA_START_SECTOR) {
    data_reads++;
  } else if (sector >= FAT_SECTOR) {
    fat_reads++;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

/* ---- building the volume ---------------------------------------------- */

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static UINT8 *sector(UINT32 n) { return image + (UINTN)n * SECTOR; }

static UINT8 *cluster(UINT32 clus) {
  return sector(DATA_START_SECTOR + (clus - 2u));
}

static void fat_set(UINT32 clus, UINT32 value) {
  put16(sector(FAT_SECTOR) + clus * 2u, value);
}

static UINT32 data_sector(UINT32 clus) { return DATA_START_SECTOR + clus - 2u; }

/* One 8.3 entry, padded the way a writer does: the base is eight bytes and the
 * extension three, both space filled. */
static UINT32 entry(UINT8 *dir, UINT32 slot, const char *base, const char *ext,
                    UINT8 attr, UINT32 first_clus, UINT32 size) {
  UINT8 *e = dir + slot * 32u;
  UINTN  i;

  memset(e, ' ', 11);
  for (i = 0; base[i] != '\0' && i < 8u; i++) {
    e[i] = (UINT8)base[i];
  }
  for (i = 0; ext[i] != '\0' && i < 3u; i++) {
    e[8u + i] = (UINT8)ext[i];
  }
  e[11] = attr;
  e[12] = 0u;
  put16(e + 26, first_clus & 0xFFFFu);
  put32(e + 28, size);
  return slot + 1u;
}

/* A directory cluster that starts with the two dot entries every writer emits. */
static UINT32 dir_head(UINT8 *dir, UINT32 self) {
  UINT32 s = entry(dir, 0u, ".", "", 0x10, self, 0u);

  return entry(dir, s, "..", "", 0x10, 0u, 0u);
}

/* Fill the rest of a cluster with deleted entries. A directory only carries the
 * 0x00 end marker in its last cluster; every cluster before it is full, and a
 * reader that stops at the first empty slot would lose the tail of every
 * directory bigger than one cluster. */
static void fill_deleted(UINT8 *dir, UINT32 from) {
  UINT32 i;

  for (i = from; i < 16u; i++) {
    memset(dir + i * 32u, 0, 32);
    dir[i * 32u] = 0xE5u;
  }
}

static void build_image(void) {
  UINT8 *bpb = sector(0);
  UINT8 *root = sector(ROOT_SECTOR);
  UINT8 *d;
  UINT32 s;
  UINT32 i;

  memset(image, 0, sizeof(image));

  /* BPB, FAT16: 1 reserved, 1 FAT of 32 sectors, 512 root entries = 32
   * sectors, 1 sector per cluster, 8192 sectors total. */
  bpb[0] = 0xEB; bpb[1] = 0x3C; bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = 1;
  put16(bpb + 14, 1);
  bpb[16] = 1;
  put16(bpb + 17, 512);
  put16(bpb + 19, TOTAL_SECTORS);
  bpb[21] = 0xF8;
  put16(bpb + 22, FAT_SECTORS);
  put16(bpb + 24, 32);
  put16(bpb + 26, 64);
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  /* 8127 data clusters: (8192 - 65) / 1. */
  fat_set(0, 0xFFF8u);
  fat_set(1, 0xFFFFu);
  fat_set(2, 0xFFFFu);
  fat_set(3, 0xFFFFu);
  fat_set(4, 0xFFFFu);
  fat_set(5, 0xFFFFu);
  fat_set(6, 0xFFFFu);

  fat_set(CL_DOCS, 8u);
  fat_set(8u, 9u);
  fat_set(9u, 0xFFFFu);

  fat_set(CL_BAD, 0xFFF7u);  /* bad cluster: the chain is cut here */
  fat_set(CL_FAR, 0x7FFFu);  /* real FAT value, no such cluster on this volume */
  fat_set(CL_LOOP, 14u);
  fat_set(14u, CL_LOOP);
  fat_set(CL_SPIN, 17u);
  fat_set(17u, CL_SPIN);
  fat_set(CL_BADF, 0xFFF7u);
  fat_set(CL_RSVF, 0xFFF0u);
  fat_set(CL_RETRY, 23u);
  fat_set(23u, 24u);
  fat_set(24u, 0xFFFFu);

  /* Root directory. */
  s = dir_head(root, 0u);
  s = entry(root, s, "DOCS", "", 0x10, CL_DOCS, 0u);
  s = entry(root, s, "BADMID", "", 0x10, CL_BAD, 0u);
  s = entry(root, s, "FAROFF", "", 0x10, CL_FAR, 0u);
  s = entry(root, s, "LOOPDIR", "", 0x10, CL_LOOP, 0u);
  s = entry(root, s, "SPIN", "TXT", 0x20, CL_SPIN, 3u * CLUSTER_BYTES);
  s = entry(root, s, "BADF", "TXT", 0x20, CL_BADF, 3u * CLUSTER_BYTES);
  s = entry(root, s, "RSVF", "TXT", 0x20, CL_RSVF, 2u * CLUSTER_BYTES);
  /* A 64-cluster file whose every cluster carries its own number, so a read
   * that lands on the wrong cluster is visible in the bytes. */
  {
    UINT32 i;

    for (i = 0u; i < SEQ_CLUSTERS; i++) {
      UINT32 c = CL_SEQ + i;

      fat_set(c, (i + 1u < SEQ_CLUSTERS) ? c + 1u : 0xFFFFu);
      memset(cluster(c), (int)(c & 0xFFu), CLUSTER_BYTES);
    }
  }
  s = entry(root, s, "BIG", "DAT", 0x20, CL_SEQ, SEQ_CLUSTERS * CLUSTER_BYTES);
  (void)entry(root, s, "RETRYDIR", "", 0x10, CL_RETRY, 0u);

  /* An ordinary three-cluster directory: one file per cluster, the first two
   * filled to the brim so only the chain leads to the last one. */
  d = cluster(CL_DOCS);
  s = dir_head(d, CL_DOCS);
  s = entry(d, s, "DOC1", "TXT", 0x20, 2u, 1u);
  fill_deleted(d, s);
  d = cluster(8u);
  s = entry(d, 0u, "DOC2", "TXT", 0x20, 3u, 2u);
  fill_deleted(d, s);
  d = cluster(9u);
  (void)entry(d, 0u, "DOC3", "TXT", 0x20, 4u, 3u);

  /* The directory whose second link is the bad-cluster mark. Cluster 11 is
   * what a naive walk might land on; nothing lives there. */
  d = cluster(CL_BAD);
  s = dir_head(d, CL_BAD);
  s = entry(d, s, "BADONE", "TXT", 0x20, 5u, 4u);
  fill_deleted(d, s);

  /* The directory whose second link points past the last cluster. */
  d = cluster(CL_FAR);
  s = dir_head(d, CL_FAR);
  s = entry(d, s, "FARONE", "TXT", 0x20, 6u, 5u);
  fill_deleted(d, s);

  /* A two-cluster directory that links back to its first cluster. Both
   * clusters are full, so nothing but the loop itself can end the scan. */
  d = cluster(CL_LOOP);
  s = dir_head(d, CL_LOOP);
  s = entry(d, s, "LOOPA", "TXT", 0x20, 5u, 4u);
  fill_deleted(d, s);
  d = cluster(14u);
  s = entry(d, 0u, "LOOPB", "TXT", 0x20, 6u, 5u);
  fill_deleted(d, s);

  /* A three-cluster directory whose middle read fails once. */
  d = cluster(CL_RETRY);
  s = dir_head(d, CL_RETRY);
  s = entry(d, s, "RET1", "TXT", 0x20, 2u, 1u);
  fill_deleted(d, s);
  d = cluster(23u);
  s = entry(d, 0u, "RET2", "TXT", 0x20, 3u, 2u);
  fill_deleted(d, s);
  d = cluster(24u);
  (void)entry(d, 0u, "RET3", "TXT", 0x20, 4u, 3u);

  /* File contents. */
  for (i = 2u; i <= 6u; i++) {
    memset(cluster(i), 0, CLUSTER_BYTES);
  }
  memcpy(cluster(2u), "A", 1);
  memcpy(cluster(3u), "BB", 2);
  memcpy(cluster(4u), "CCC", 3);
  memcpy(cluster(5u), "DDDD", 4);
  memcpy(cluster(6u), "EEEEE", 5);
  memcpy(cluster(CL_SPIN), "S0", 2);
  memcpy(cluster(17u), "S1", 2);
  memcpy(cluster(CL_BADF), "B0", 2);
  memcpy(cluster(CL_RSVF), "R0", 2);

  /* Clusters that must never be read: the ones a broken link would name if the
   * reader trusted it. Nothing writes them, so a read there is visible as data
   * that cannot come from the chain. */
}

/* ---- assertions -------------------------------------------------------- */

typedef struct {
  char   seen[16][64];
  UINT32 n;
} listing_t;

static void list_cb(void *arg, UINT32 ino, const char *name) {
  listing_t *l = (listing_t *)arg;

  (void)ino;
  if (l->n < 16u) {
    memset(l->seen[l->n], 0, sizeof(l->seen[l->n]));
    strncpy(l->seen[l->n], name, sizeof(l->seen[l->n]) - 1u);
    l->n++;
  }
}

static int count_of(const listing_t *l, const char *want) {
  UINT32 i;
  UINT32 n = 0u;

  for (i = 0; i < l->n; i++) {
    if (strcmp(l->seen[i], want) == 0) {
      n++;
    }
  }
  return (int)n;
}

static int listed(UINT32 dir, listing_t *l) {
  memset(l, 0, sizeof(*l));
  return fat_readdir(&fs, dir, list_cb, l);
}

int main(void) {
  static UINT8 big[3u * CLUSTER_BYTES];
  listing_t ls;
  blkdev_t dev;
  char buf[64];
  UINT32 docs, bad, far, loop, retry;
  INT64 n;

  build_image();
  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-chain-selftest";
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  dev.flags = BLKDEV_FLAG_READONLY;

  CHECK(fat_mount(&fs, &dev) == 0);
  CHECK(fs.fat_type == 16u);
#ifndef FAT_NO_CHAIN_FIELDS
  /* The mount has to publish the volume's extent: the walk bounds are derived
   * from it, and a zero or stale count would either cut healthy chains short
   * or let a damaged one run past the last cluster. */
  CHECK(fs.cluster_count == 8127u);
  CHECK(fs.max_cluster == 8128u);
#endif

  /* 1. An ordinary multi-cluster directory still lists everything, and the
   *    bound the fix adds does not cut a healthy chain short. */
  docs = fat_lookup(&fs, FAT_ROOT_INO, "DOCS");
  CHECK(docs != 0u);
  CHECK(listed(docs, &ls) == 0);
  CHECK(ls.n == 3u);
  CHECK(count_of(&ls, "DOC1.TXT") == 1);
  CHECK(count_of(&ls, "DOC2.TXT") == 1);
  CHECK(count_of(&ls, "DOC3.TXT") == 1);
  CHECK(count_of(&ls, ".") == 0); /* dot entries are not listed */
  {
    UINT32 f = fat_lookup(&fs, docs, "doc3.txt");

    CHECK(f != 0u);
    n = fat_read(&fs, f, 0, buf, sizeof(buf) - 1u);
    CHECK(n == 3);
    CHECK(memcmp(buf, "CCC", 3) == 0);
  }

  /* 2. A chain that hits the bad-cluster mark shows what comes before it.
   *    The read of cluster 0xFFF7 would land far outside the volume. */
  bad = fat_lookup(&fs, FAT_ROOT_INO, "BADMID");
  CHECK(bad != 0u);
  CHECK(listed(bad, &ls) == 0);
  CHECK(ls.n == 1u);
  CHECK(count_of(&ls, "BADONE.TXT") == 1);
  CHECK(out_of_range == 0u);

  /* 3. A link to a cluster number that is real FAT syntax but not on this
   *    volume stops the walk the same way. */
  far = fat_lookup(&fs, FAT_ROOT_INO, "FAROFF");
  CHECK(far != 0u);
  CHECK(listed(far, &ls) == 0);
  CHECK(ls.n == 1u);
  CHECK(count_of(&ls, "FARONE.TXT") == 1);
  CHECK(out_of_range == 0u);

  /* 4. A directory chain that loops back on itself: the scan has to end, and
   *    it has to end with each cluster listed once. A walk bounded only by the
   *    volume's cluster count would do 8127 sector reads and list the same two
   *    files 60+ times until the node table filled; the loop is found instead. */
#ifndef FAT_SKIP_LOOP_CASE
  /* Negative control: a reader without the loop check hangs here for ever, so
   * the "before" run has to skip this case to reach the later checks. */
  loop = fat_lookup(&fs, FAT_ROOT_INO, "LOOPDIR");
  CHECK(loop != 0u);
  data_reads = 0u;
  CHECK(listed(loop, &ls) == 0);
  /* Exactly the two clusters the chain really has: the loop was found, not
   * merely stopped by a bound after re-reading the volume. */
  CHECK(data_reads == 2u);
  CHECK(ls.n == 2u);
  CHECK(count_of(&ls, "LOOPA.TXT") == 1);
  CHECK(count_of(&ls, "LOOPB.TXT") == 1);
#else
  (void)loop;
#endif

  /* 5. A file whose chain loops reads cluster after cluster until its size is
   *    satisfied, and stops there. */
  {
    UINT32 spin = fat_lookup(&fs, FAT_ROOT_INO, "SPIN.TXT");

    CHECK(spin != 0u);
    n = fat_read(&fs, spin, 0, big, (UINT32)sizeof(big));
    CHECK(n == (INT64)(3u * CLUSTER_BYTES));
    CHECK(big[0] == 'S' && big[1] == '0');
    CHECK(big[CLUSTER_BYTES] == 'S' && big[CLUSTER_BYTES + 1u] == '1');
    CHECK(big[2u * CLUSTER_BYTES] == 'S' && big[2u * CLUSTER_BYTES + 1u] == '0');
    CHECK(out_of_range == 0u);
  }

  /* 6. A file whose second link is the bad mark yields the first cluster and
   *    stops: the chain ends where the damage is, like a chain that ends with
   *    an end-of-chain mark short of the recorded size. */
  {
    UINT32 f = fat_lookup(&fs, FAT_ROOT_INO, "BADF.TXT");

    CHECK(f != 0u);
    n = fat_read(&fs, f, 0, big, (UINT32)sizeof(big));
    CHECK(n == (INT64)CLUSTER_BYTES);
    CHECK(big[0] == 'B' && big[1] == '0');
  }

  /* 7. A reserved value (0xFFF0, below the end-of-chain range) is not a
   *    cluster either. */
  {
    UINT32 f = fat_lookup(&fs, FAT_ROOT_INO, "RSVF.TXT");

    CHECK(f != 0u);
    n = fat_read(&fs, f, 0, big, (UINT32)sizeof(big));
    CHECK(n == (INT64)CLUSTER_BYTES);
    CHECK(big[0] == 'R' && big[1] == '0');
  }
  CHECK(out_of_range == 0u);

  /* 8. A directory whose middle sector fails once is not left half-scanned:
   *    the retry has to see all three files, not the first one. */
  retry = fat_lookup(&fs, FAT_ROOT_INO, "RETRYDIR");
  CHECK(retry != 0u);
  fail_sector = data_sector(23u);
  CHECK(fat_readdir(&fs, retry, list_cb, &ls) == -1);
  CHECK(fs.nodes[retry].scanned == 0u);
  fail_sector = ~0ULL;
  CHECK(listed(retry, &ls) == 0);
  CHECK(ls.n == 3u);
  CHECK(count_of(&ls, "RET1.TXT") == 1);
  CHECK(count_of(&ls, "RET2.TXT") == 1);
  CHECK(count_of(&ls, "RET3.TXT") == 1);

  /* 9. Nothing along the way asked the device for a sector outside the volume,
   *    and the root still reads normally. */
  CHECK(out_of_range == 0u);
  CHECK(listed(FAT_ROOT_INO, &ls) == 0);
  CHECK(ls.n == 9u);

  /* 10. The node table was not exhausted by repeats: 9 root entries, 3 + 1 + 1
   *     + 2 + 3 below them. */
  CHECK(fs.used_nodes == 21u);

  /* 11. A 32 KiB file read one sector at a time costs one FAT read per
   *     cluster. A reader that restarts the chain walk at the file's first
   *     cluster on every call walks 1 + 2 + ... + 64 = 2080 FAT sectors for
   *     the same bytes - and the FS syscall path asks for 4 KiB at a time,
   *     so a 5 MiB photo turns into ~98 M cluster steps. */
  {
    UINT32 f = fat_lookup(&fs, FAT_ROOT_INO, "BIG.DAT");
    UINT8 chunk[CLUSTER_BYTES];
    UINT32 i;
    UINT32 bad = 0u;

    CHECK(f != 0u);
    CHECK(fs.nodes[f].size == (UINT64)(SEQ_CLUSTERS * CLUSTER_BYTES));
    fat_reads = 0u;
    data_reads = 0u;
    for (i = 0u; i < SEQ_CLUSTERS; i++) {
      n = fat_read(&fs, f, (UINT64)i * CLUSTER_BYTES, chunk, CLUSTER_BYTES);
      if (n != (INT64)CLUSTER_BYTES) {
        bad++;
        continue;
      }
      if (chunk[0] != (UINT8)((CL_SEQ + i) & 0xFFu) ||
          chunk[CLUSTER_BYTES - 1u] != (UINT8)((CL_SEQ + i) & 0xFFu)) {
        bad++;
      }
    }
    CHECK(bad == 0u);
    CHECK(data_reads == SEQ_CLUSTERS);
    fprintf(stderr, "sequential read: %u clusters, %u FAT reads\n", SEQ_CLUSTERS,
            fat_reads);
    CHECK(fat_reads <= SEQ_CLUSTERS + SEQ_CLUSTERS / 2u);
  }

  fat_unmount(&fs);

  printf("[FAT-CHAIN-TEST] %u checks, %u failures\n", checks, failures);
  if (failures != 0u) {
    return 1;
  }
  return 0;
}
