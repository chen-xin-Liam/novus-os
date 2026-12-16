/* Host-side check for the NTFS boot-sector geometry gate (ntf_geometry()).
 *
 * The gate is what stands between an on-disk byte and every offset the driver
 * computes, so the cases below are the shapes the old mount() accepted and then
 * mis-read:
 *
 * 1. "sectors per cluster" that is not a power of two. NTFS requires one; the
 *    old check was only `spc != 0`, so spc=3 mounted with cluster_size=1536 and
 *    cluster_count = total/3 - every cluster offset landed one and a half
 *    clusters away from where the file really was, and reads returned the wrong
 *    bytes with a success code.
 *
 * 2. "clusters per record" bytes below -16 (0xC0 and down). The record size was
 *    computed as `1u << (UINT32)(-rec)`, a shift of 32 or more on a 32-bit
 *    value: undefined in C, and on x86 the count is masked, so the volume was
 *    refused (or, on another compiler, accepted) for a reason unrelated to the
 *    byte on the disk.
 *
 * 3. An index record size that is a whole number of clusters but not a power of
 *    two (3 clusters of 4 KiB = 12288). The old check was `>= 1024`, so it
 *    mounted and the record stride straddled two index records.
 *
 * 4. A 4Kn volume (bps 4096). This driver addresses in 512-byte units, so the
 *    volume is out of scope - but the refusal has to say "sector size" instead
 *    of "record size", which is what the shared gate now does.
 *
 * The old gate is reproduced below as old_gate() so each case can show what
 * the previous code decided, not just what the new code decides.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u

static UINT8  image[TOTAL_SECTORS * SECTOR];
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
void kputs_dec(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* The geometry checks exactly as mount() had them before this change. */
static int old_gate(const UINT8 *sb, UINT32 *cluster, UINT32 *rec,
                    UINT32 *idx, UINT32 *cluster_count) {
  UINT32 bps = (UINT32)((UINT16)sb[0x0B] | ((UINT16)sb[0x0C] << 8));
  UINT32 spc = sb[0x0D];
  INT8   rb = (INT8)sb[0x40];
  INT8   ib = (INT8)sb[0x44];
  UINT64 total = 0u;
  UINT32 i;

  if (bps != 512u || spc == 0u) {
    return 0;
  }
  *cluster = bps * spc;
  /* The shift the old code performed, including its undefined shift counts.
   * The mask keeps the host result identical to the x86 kernel's. */
  *rec = (rb < 0) ? (1u << ((UINT32)(-rb) & 31u)) : (UINT32)rb * *cluster;
  *idx = (ib < 0) ? (1u << ((UINT32)(-ib) & 31u)) : (UINT32)ib * *cluster;
  if (*rec != NTFS_RECORD_SIZE || *idx < NTFS_RECORD_SIZE) {
    return 0;
  }
  for (i = 0u; i < 8u; i++) {
    total |= (UINT64)sb[0x28u + i] << (8u * i);
  }
  *cluster_count = (UINT32)(total / spc);
  return 1;
}

static void put_boot(UINT8 *sb, UINT32 bps, UINT32 spc, UINT8 rec, UINT8 idx) {
  memset(sb, 0, SECTOR);
  sb[0] = 0xEBu;
  sb[1] = 0x52u;
  sb[2] = 0x90u;
  memcpy(sb + 3, "NTFS    ", 8);
  sb[0x0B] = (UINT8)(bps & 0xFFu);
  sb[0x0C] = (UINT8)(bps >> 8);
  sb[0x0D] = (UINT8)spc;
  sb[0x40] = rec;
  sb[0x44] = idx;
  /* total sectors = the whole image, mft at cluster 4 */
  sb[0x28] = (UINT8)(TOTAL_SECTORS & 0xFFu);
  sb[0x29] = (UINT8)((TOTAL_SECTORS >> 8) & 0xFFu);
  sb[0x30] = 4u;
  sb[0x38] = 8u;
  sb[510] = 0x55u;
  sb[511] = 0xAAu;
}

/* One case: run both gates on the same boot sector and report what each said. */
static void case_check(const char *name, UINT32 bps, UINT32 spc, UINT8 rec,
                       UINT8 idx, int want_new, int want_old, const char *want_why) {
  UINT8      sb[SECTOR];
  ntfs_geom_t g;
  const char *why = "?";

  put_boot(sb, bps, spc, rec, idx);
  memset(&g, 0, sizeof(g));
  g.bytes_per_sector = 0xDEADu;
  {
    int ok = ntf_geometry(sb, &g, &why);
    UINT32 ocluster = 0u, orec = 0u, oidx = 0u, oclusters = 0u;
    int oldok = old_gate(sb, &ocluster, &orec, &oidx, &oclusters);

    if (ok != want_new) {
      fprintf(stderr, "case %s: gate=%d want=%d why=%s\n", name, ok, want_new,
              why);
    }
    CHECK(ok == want_new);
    if (!want_new) {
      CHECK(strcmp(why, want_why) == 0);
      /* A refusal must not leave a half-filled geometry behind: the caller
       * copies these straight into the session. */
      CHECK(g.bytes_per_sector == 0xDEADu);
    } else {
      CHECK(why[0] == 0);
      CHECK(g.bytes_per_sector == bps);
      CHECK(g.sectors_per_cluster == spc);
      CHECK(g.cluster_size == bps * spc);
      CHECK(g.mft_record_size == NTFS_RECORD_SIZE);
    }
    printf("  %-22s new=%d (%s) old=%d cluster=%u rec=%u idx=%u clusters=%u\n",
           name, ok, ok ? "ok" : why, oldok, ocluster, orec, oidx, oclusters);
    CHECK(oldok == want_old);
  }
}

int main(void) {
  blkdev_t dev;
  ntfs_fs_t fs;
  UINT8    payload[300];
  UINT32   i;

  memset(&dev, 0, sizeof(dev));
  memset(&fs, 0, sizeof(fs));
  memset(image, 0, sizeof(image));
  /* The mount gate compares the boot sector's TotalSectors against the medium,
   * so the stub has to describe the medium the way blkdev does. */
  dev.sector_count = TOTAL_SECTORS;

  printf("[NTFS-GEOM] gate cases\n");
  /* The shape the formatter writes: 512-byte sectors, 8 sectors per cluster,
   * 1 KiB records (-10), 4 KiB index records (-12). */
  case_check("formatter-shape", 512u, 8u, 0xF6u, 0xF4u, 1, 1, "");
  /* 64 KiB clusters are the largest NTFS defines, and the directory code
   * already documents them, so they stay in scope. */
  case_check("64k-cluster", 512u, 128u, 0xF6u, 0xF0u, 1, 1, "");
  /* Not a power of two: old gate accepted, cluster_size 1536. */
  case_check("cluster-spc-3", 512u, 3u, 0xF6u, 0xF4u, 0, 1, "cluster size");
  /* Zero and non-power-of-two-high shapes. */
  case_check("cluster-spc-0", 512u, 0u, 0xF6u, 0xF4u, 0, 0, "cluster size");
  case_check("cluster-spc-255", 512u, 255u, 0xF6u, 0xF4u, 0, 1, "cluster size");
  /* 4Kn volume: out of scope for a 512-byte-unit blkdev, refused by name. */
  case_check("4kn-volume", 4096u, 1u, 0xF6u, 0xF4u, 0, 0, "sector size");
  /* Record size bytes below -16: the shift the old code ran. */
  case_check("record-0xc0", 512u, 8u, 0xC0u, 0xF4u, 0, 0, "MFT record size");
  case_check("record-0xff", 512u, 8u, 0xFFu, 0xF4u, 0, 0, "MFT record size");
  /* 4 KiB records are legal NTFS but not what this driver implements. */
  case_check("record-4k", 512u, 8u, 0xF4u, 0xF4u, 0, 0, "MFT record size");
  /* Index record: 3 clusters is not a power of two, old gate accepted 12288. */
  case_check("index-3-clusters", 512u, 8u, 0xF6u, 3u, 0, 1,
             "index record size");
  /* Index record smaller than one MFT record. */
  case_check("index-512", 512u, 8u, 0xF6u, 0xF7u, 0, 0, "index record size");
  /* Index record above the 64 KiB ceiling the directory code allocates. */
  case_check("index-128k", 512u, 8u, 0xF6u, 0xEEu, 0, 1, "index record size");

  printf("[NTFS-GEOM] probe and mount\n");
  {
    UINT8 sb[SECTOR];

    put_boot(sb, 512u, 8u, 0xF6u, 0xF4u);
    memcpy(image, sb, SECTOR);
    CHECK(ntfs_probe(&dev) == 1);

    /* Detection stays "is it NTFS"; admission is mount's job. */
    put_boot(sb, 4096u, 1u, 0xF6u, 0xF4u);
    memcpy(image, sb, SECTOR);
    CHECK(ntfs_probe(&dev) == 1);
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) != 0);
    CHECK(fs.mounted == 0u);
    CHECK(fs.cluster_size == 0u); /* nothing half-copied into the session */

    /* A corrupt cluster byte on an otherwise formatted volume is refused at
     * mount instead of mounted with the wrong stride. */
    memset(image, 0, sizeof(image));
    CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
    CHECK(fs.cluster_size == 4096u);
    ntfs_unmount(&fs);
    for (i = 0u; i < sizeof(payload); i++) {
      payload[i] = (UINT8)(i * 5u + 1u);
    }
    CHECK(ntfs_mount(&fs, &dev) == 0);
    CHECK(fs.cluster_count == TOTAL_SECTORS / 8u);
    CHECK(ntfs_create_with_data(&fs, fs.root_record, "keep.bin", payload,
                                (UINT32)sizeof(payload)) != 0u);
    ntfs_unmount(&fs);

    image[0x0D] = 3u; /* sectors per cluster: 3 */
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) != 0);
    CHECK(fs.mounted == 0u);

    image[0x0D] = 8u;
    image[0x44] = 3u; /* index record: three clusters */
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) != 0);

    /* Restoring the two bytes brings the same volume back. */
    image[0x44] = 0xF4u;
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) == 0);
    {
      UINT8  rd[sizeof(payload)];
      UINT32 rec = ntfs_lookup(&fs, fs.root_record, "keep.bin");

      CHECK(rec != 0u);
      memset(rd, 0, sizeof(rd));
      CHECK(ntfs_data_read(&fs, rec, 0u, rd, (UINT32)sizeof(rd)) ==
            (int)sizeof(rd));
      CHECK(memcmp(rd, payload, sizeof(rd)) == 0);
    }
    ntfs_unmount(&fs);
  }

  printf("[NTFS-GEOM] volume larger than the medium\n");
  {
    /* A clean 8 MiB volume whose boot sector is then made to claim more sectors
     * than the device holds: a truncated image (a partial download, a partition
     * shrunk behind NTFS's back). The claim used to be copied straight into
     * total_sectors, so cluster_count - the allocator's bound and the size df
     * reports - described a device that is not there. Allocation handed out
     * clusters in the phantom tail, the file was created, and the write failed
     * afterwards: an empty file plus an I/O error, with the space accounting
     * still claiming both halves. */
    UINT64 claims[2];
    UINT8  rd[sizeof(payload)];

    memset(image, 0, sizeof(image));
    CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
    ntfs_unmount(&fs);

    claims[0] = (UINT64)TOTAL_SECTORS * 2u; /* twice the medium */
    claims[1] = 0xFFFFF0ULL;                /* a wild claim */
    for (i = 0u; i < 2u; i++) {
      UINT32 rec;

      for (UINT32 b = 0u; b < 8u; b++)
        image[0x28u + b] = (UINT8)((claims[i] >> (8u * b)) & 0xFFu);
      memset(&fs, 0, sizeof(fs));
      CHECK(ntfs_mount(&fs, &dev) == 0);
      CHECK(fs.mounted == 1u);
      /* The medium decides, not the boot sector. */
      CHECK(fs.total_sectors == (UINT64)TOTAL_SECTORS);
      CHECK(fs.cluster_count == TOTAL_SECTORS / 8u);
      /* The invariant the old code broke: every cluster the driver can name has
       * a sector behind it. Old mount() divided the claim instead, so a device
       * of TOTAL_SECTORS sectors was described as claims[i]/8 clusters, and the
       * top ones addressed sectors the medium does not have. */
      CHECK((UINT64)fs.cluster_count * fs.sectors_per_cluster <=
            (UINT64)TOTAL_SECTORS);
      printf("  claim=%-12llu -> total=%-6llu clusters=%u (old said %llu)\n",
             (unsigned long long)claims[i],
             (unsigned long long)fs.total_sectors, (UINT32)fs.cluster_count,
             (unsigned long long)(claims[i] / 8u));
      /* Every cluster the driver can hand out now has a sector behind it, so a
       * write after the clamp round-trips instead of failing mid-file. */
      rec = ntfs_create_with_data(&fs, fs.root_record,
                                  i == 0u ? "clamp.bin" : "wild.bin", payload,
                                  (UINT32)sizeof(payload));
      CHECK(rec != 0u);
      memset(rd, 0, sizeof(rd));
      CHECK(ntfs_data_read(&fs, rec, 0u, rd, (UINT32)sizeof(rd)) ==
            (int)sizeof(rd));
      CHECK(memcmp(rd, payload, sizeof(rd)) == 0);
      rec = ntfs_lookup(&fs, fs.root_record,
                        i == 0u ? "clamp.bin" : "wild.bin");
      CHECK(rec != 0u);
      ntfs_unmount(&fs);
    }

    /* A volume that claims less than one cluster is still refused: after the
     * clamp it would divide down to zero clusters and every allocation would
     * report "no space" on a boot sector that is the thing that is wrong. */
    for (UINT32 b = 0u; b < 8u; b++)
      image[0x28u + b] = (UINT8)(((UINT64)4u >> (8u * b)) & 0xFFu);
    memset(&fs, 0, sizeof(fs));
    CHECK(ntfs_mount(&fs, &dev) != 0);
    CHECK(fs.mounted == 0u);
  }

  if (failures != 0u) {
    fprintf(stderr, "[NTFS-GEOM] %u of %u checks failed\n", failures, checks);
    return 1;
  }
  printf("[NTFS-GEOM] %u checks passed\n", checks);
  return 0;
}
