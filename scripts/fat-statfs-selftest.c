/* Host-side check for FAT free-space reporting.
 *
 * `SYS_STATFS` -> `vfs_space_path()` -> `vfs_fs_t::statfs` is how `df`, the
 * file manager's status line and any "is there room" check ask. NovusFS and
 * ext4 answer from a counter in their superblock; FAT has none, so the answer
 * is the number of zero entries in the allocation table - which the reader's
 * adapter never implemented, so every FAT volume (every ESP, every USB stick)
 * answered "unknown".
 *
 * Three volumes are built here - FAT12, FAT16 and FAT32 - because the entry
 * width changes what a "free" mark looks like (12-bit entries straddle byte and
 * sector boundaries) and because the volume's cluster range does not cover the
 * whole FAT: entries past cluster_count are reserved marks, not free space, and
 * counting them would overstate the room a user is shown.
 *
 * Build/run: scripts/fat-statfs-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR 512u

static UINT8    bpb[512];
static UINT8   *fatbuf;
static UINT32   fat_start, fat_size, total_sectors, fat_bits;
static UINT32   clusters, spc;
static int      fail_reads;
static fat_fs_t fs;
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

/* The volume the fake device below is serving. */
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count,
                 const void *buf) {
  (void)d; (void)sector; (void)count; (void)buf;
  fprintf(stderr, "FAIL device: write attempted by a read-only test\n");
  failures++;
  return -1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT8 *out = (UINT8 *)buf;
  UINTN  i;

  (void)d;
  if (fail_reads) {
    return -1;
  }
  if (count == 0u || sector + count > total_sectors) {
    return -1;
  }
  for (i = 0; i < count; i++, sector++) {
    if (sector == 0u) {
      memcpy(out + i * SECTOR, bpb, SECTOR);
    } else if (sector >= fat_start && sector < fat_start + fat_size) {
      memcpy(out + i * SECTOR, fatbuf + (sector - fat_start) * SECTOR, SECTOR);
    } else {
      memset(out + i * SECTOR, 0, SECTOR);
    }
  }
  return 0;
}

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

/* Write one FAT entry, whatever the width of this volume is. */
static void fat_set(UINT32 clus, UINT32 value) {
  UINT8 *b;

  if (fat_bits == 12u) {
    UINT32 off = clus * 3u / 2u;

    b = fatbuf + off;
    if ((clus & 1u) != 0u) {
      value &= 0x0FFFu;
      b[0] = (UINT8)((b[0] & 0x0Fu) | ((value & 0x0Fu) << 4));
      b[1] = (UINT8)(value >> 4);
    } else {
      value &= 0x0FFFu;
      b[0] = (UINT8)value;
      b[1] = (UINT8)((b[1] & 0xF0u) | ((value >> 8) & 0x0Fu));
    }
    return;
  }
  if (fat_bits == 16u) {
    put16(fatbuf + clus * 2u, value & 0xFFFFu);
    return;
  }
  put32(fatbuf + clus * 4u, value & 0x0FFFFFFFu);
}

/* The reader's own entry decoder is what we are checking, so the expected
 * count is kept here as a running total instead of being read back. */
static UINT32 used_clusters;

static void fat_take(UINT32 clus) {
  fat_set(clus, fat_bits == 12u ? 0x0FFFu : fat_bits == 16u ? 0xFFFFu
                                                            : 0x0FFFFFFFu);
  used_clusters++;
}

/* Build the BPB of the volume described by the globals. */
static void build_bpb(UINT32 reserved, UINT32 root_entries, UINT32 root_cluster) {
  memset(bpb, 0, sizeof(bpb));
  bpb[0] = 0xEB;
  bpb[1] = 0x3C;
  bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = (UINT8)spc;
  put16(bpb + 14, reserved);
  bpb[16] = 1; /* one FAT */
  put16(bpb + 17, root_entries);
  if (fat_bits == 32u) {
    put16(bpb + 19, 0);
    put32(bpb + 32, total_sectors);
  } else {
    put16(bpb + 19, total_sectors);
  }
  bpb[21] = 0xF8; /* fixed disk media byte */
  put16(bpb + 22, fat_bits == 32u ? 0u : fat_size);
  if (fat_bits == 32u) {
    put32(bpb + 36, fat_size);
    put32(bpb + 44, root_cluster);
  }
  bpb[510] = 0x55;
  bpb[511] = 0xAA;
}

/* Mount the volume currently described by the globals. */
static int mount_volume(UINT32 reserved, UINT32 root_entries,
                        UINT32 root_cluster, UINT32 total, UINT32 fps,
                        UINT32 bytes, UINT32 root_dir_sectors) {
  blkdev_t dev;

  total_sectors = total;
  fat_size = fps;
  fat_start = reserved;
  spc = bytes;
  free(fatbuf);
  fatbuf = (UINT8 *)calloc((size_t)fps * SECTOR, 1);
  if (fatbuf == NULL) {
    return -1;
  }
  fat_set(0, fat_bits == 12u ? 0x0FF8u : fat_bits == 16u ? 0xFFF8u
                                                         : 0x0FFFFFF8u);
  fat_set(1, fat_bits == 12u ? 0x0FFFu : fat_bits == 16u ? 0xFFFFu
                                                         : 0x0FFFFFFFu);
  used_clusters = 0u;
  build_bpb(reserved, root_entries, root_cluster);
  clusters = (total - (reserved + fps + root_dir_sectors)) / bytes;

  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-statfs-selftest";
  dev.sector_count = total;
  dev.block_size = SECTOR;
  dev.flags = BLKDEV_FLAG_READONLY;
  memset(&fs, 0, sizeof(fs));
  return fat_mount(&fs, &dev);
}

/* One volume's checks, run for FAT12, FAT16 and FAT32. */
static void check_volume(const char *want_type, UINT32 bits) {
  UINT64 total = 0u, freeb = 0u;
  const char *type = NULL;
  vfs_fs_t view;
  UINT32 clus_bytes = spc * SECTOR;

  fat_bits = bits;

  CHECK(fat_statfs(&fs, &total, &freeb, &type) == 0);
  CHECK(total == (UINT64)clusters * clus_bytes);
  CHECK(type != NULL && strcmp(type, want_type) == 0);
  CHECK(freeb == (UINT64)(clusters - used_clusters) * clus_bytes);

  /* A second call must go back to the medium: no cached total. */
  fat_take(clusters + 1u); /* the last cluster of the volume */
  CHECK(fat_statfs(&fs, &total, &freeb, &type) == 0);
  CHECK(freeb == (UINT64)(clusters - used_clusters) * clus_bytes);

  /* Clusters 0 and 1 hold the media byte and the EOC mark, never data, so a
   * zero there is not free space. */
  fat_set(0u, 0u);
  fat_set(1u, 0u);
  CHECK(fat_statfs(&fs, &total, &freeb, &type) == 0);
  CHECK(freeb == (UINT64)(clusters - used_clusters) * clus_bytes);

  /* The VFS hook, i.e. what `vfs_space_path()` actually calls. */
  memset(&view, 0, sizeof(view));
  fat_vfs_init(&view, &fs);
  CHECK(view.statfs != NULL);
  CHECK(view.statfs != NULL && view.statfs(&view, &total, &freeb, &type) == 0);
  CHECK(type != NULL && strcmp(type, want_type) == 0);
  CHECK(freeb == (UINT64)(clusters - used_clusters) * clus_bytes);

  /* NULL out-parameters: a caller may want only one of the numbers. */
  CHECK(fat_statfs(&fs, NULL, NULL, NULL) == 0);
  CHECK(fat_statfs(&fs, &total, NULL, NULL) == 0 &&
        total == (UINT64)clusters * clus_bytes);
  CHECK(fat_statfs(&fs, NULL, &freeb, NULL) == 0 &&
        freeb == (UINT64)(clusters - used_clusters) * clus_bytes);

  /* ---- an unreadable table is "unknown", not "0 free" ----------------- */
  fail_reads = 1;
  CHECK(fat_statfs(&fs, &total, &freeb, &type) == -1);
  fail_reads = 0;

  /* ---- an unmounted struct has no geometry to report ------------------- */
  fs.mounted = 0u;
  CHECK(fat_statfs(&fs, &total, &freeb, &type) == -1);
  fs.mounted = 1u;
  CHECK(fat_statfs(&fs, &total, &freeb, &type) == 0);
}

int main(void) {
  /* ---- FAT12: 2880 sectors, 9-sector FAT, 224 root entries -------------- */
  fat_bits = 12u;
  CHECK(mount_volume(1u, 224u, 0u, 2880u, 9u, 1u, 14u) == 0);
  CHECK(fs.fat_type == 12u);
  CHECK(clusters < 4085u);
  check_volume("fat12", 12u);

  /* ---- FAT16: 8192 sectors, 32-sector FAT, 512 root entries ------------ */
  fat_bits = 16u;
  CHECK(mount_volume(1u, 512u, 0u, 8192u, 32u, 1u, 32u) == 0);
  CHECK(fs.fat_type == 16u);
  CHECK(clusters >= 4085u && clusters < 65525u);
  check_volume("fat16", 16u);

  /* ---- FAT32: 700000 sectors, 8 sectors per cluster, root cluster 2 ---- */
  fat_bits = 32u;
  CHECK(mount_volume(32u, 0u, 2u, 700000u, 700u, 8u, 0u) == 0);
  CHECK(fs.fat_type == 32u);
  CHECK(clusters >= 65525u);
  /* Entries past the volume's cluster range are filled with "in use" marks,
   * exactly as a formatter leaves them. Counting them would hide most of the
   * volume; the reader must stop at cluster_count. */
  for (UINT32 c = clusters + 2u; c < fat_size * 128u; c++) {
    fat_set(c, 0x0FFFFFFFu);
  }
  check_volume("fat32", 32u);

  free(fatbuf);
  fatbuf = NULL;
  if (failures != 0) {
    fprintf(stderr, "[FAT-STATFS] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("[FAT-STATFS] %u checks, 0 failures\n", checks);
  return 0;
}
