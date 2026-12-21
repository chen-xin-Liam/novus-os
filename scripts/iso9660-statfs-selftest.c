/* Host-side check for ISO 9660 volume-size reporting.
 *
 * `SYS_STATFS` -> `vfs_space_path()` -> `vfs_fs_t::statfs` is how `df`, the
 * file manager's status line and any "is there room" check ask. NovusFS, ext4,
 * NTFS, FAT and exFAT all answer; the ISO 9660 adapter never set the hook, so
 * every disc - including the live image this system boots from - answered
 * "unknown" while Windows shows the same media's capacity at once.
 *
 * An ISO 9660 volume has no allocation table, so the size it states is the
 * Volume Space Size in its descriptor (2048-byte logical blocks, field 80 of
 * the PVD/SVD). It also has no free space: closed media cannot be written, so
 * free = 0 is a real answer and must not be reported as "unknown" - a caller
 * that sees "unknown" cannot tell a full disc from a broken mount.
 *
 * What this checks, in order:
 *
 *   1. a primary-volume disc answers total = Volume Space Size * 2048,
 *      free = 0, fstype "ISO9660", and the hook is on the vfs_fs_t view;
 *   2. NULL out-parameters are allowed, one at a time and all three;
 *   3. on a disc carrying both a primary and a Joliet descriptor with
 *      different sizes, the answer follows the descriptor the mount actually
 *      used (Joliet) - a reader that always took the primary size is 2 MB off;
 *   4. a descriptor with Volume Space Size 0 answers -1 rather than "0 bytes
 *      total", which would read as an empty disc;
 *   5. an unmounted volume answers -1;
 *   6. the arithmetic is in 2048-byte logical blocks, not device sectors;
 *   7. a volume whose descriptor claims more blocks than the medium holds
 *      reports the medium, never the claim (a truncated download keeps the
 *      mastering tool's number);
 *   8. a root directory record that is not on the medium refuses the mount,
 *      including one that starts inside and runs past the end - the old code
 *      mounted and then failed every lookup with a generic I/O error;
 *   9. a logical block size this reader cannot address (512, 1024, 4096) is
 *      refused instead of being read as if a block were 2048 bytes, while an
 *      empty field (what a sloppy mastering tool writes) still opens.
 *
 * Build/run: scripts/iso9660-statfs-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iso9660.h"

#define SEC_BYTES 512u
#define IMG_SECTORS 128u /* 64 KiB: enough for descriptors plus a root dir */
#define IMG_BLOCKS (IMG_SECTORS * SEC_BYTES / 2048u)  /* 32 logical blocks */
#define BLK 2048u
#define LBA(x) ((x) * BLK)

static UINT8 image[IMG_SECTORS * SEC_BYTES];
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

/* ---- the device ------------------------------------------------------- */

static int fail_reads;

/* What vfs_space_path() would do with this view. Written as a helper so the
 * "hook missing" case fails assertions instead of jumping through a NULL
 * pointer - it is exactly the state the volume was in before this batch. */
static int vfs_statfs(vfs_fs_t *v, UINT64 *total, UINT64 *freeb,
                      const char **fstype) {
  if (v == NULL || v->statfs == NULL) {
    return -1;
  }
  return v->statfs(v, total, freeb, fstype);
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d; (void)sector; (void)count; (void)buf;
  fprintf(stderr, "FAIL device: write attempted on read-only media\n");
  failures++;
  return -1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (fail_reads) {
    return -1;
  }
  if (count == 0u || sector + count > IMG_SECTORS) {
    return -1;
  }
  memcpy(buf, image + (UINTN)sector * SEC_BYTES, (size_t)count * SEC_BYTES);
  return 0;
}

/* ---- image builder ---------------------------------------------------- */

static void put16le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
}

static void put16be(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static void put32le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static void put32be(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 24);
  p[1] = (UINT8)(v >> 16);
  p[2] = (UINT8)(v >> 8);
  p[3] = (UINT8)v;
}

/* One descriptor sector. `type` is 1 (primary) or 2 (Joliet); `vol_blocks` is
 * what the volume claims, `root_lba`/`root_size` describe the root directory,
 * both stored the both-endian way ECMA-119 asks for. */
static void build_descriptor_ex(UINT32 lba, int type, UINT32 vol_blocks,
                                UINT32 root_lba, UINT32 root_size,
                                UINT32 lbs) {
  UINT8 *vd = image + LBA(lba);

  memset(vd, 0, BLK);
  vd[0] = (UINT8)type;
  memcpy(vd + 1, "CD001", 5);
  vd[6] = 1;
  if (type == 2) {
    memcpy(vd + 88, "%/E", 3); /* Joliet escape sequence */
  }
  put32le(vd + 80, vol_blocks);
  put32be(vd + 84, vol_blocks);
  /* Logical Block Size, both-endian at 128/130 (ECMA-119 8.4.3). */
  put16le(vd + 128, lbs);
  put16be(vd + 130, lbs);
  /* Root directory record: length 34, extent at +2, size at +10. */
  vd[156] = 34;
  vd[157] = 0;
  put32le(vd + 158, root_lba);
  put32be(vd + 162, root_lba);
  put32le(vd + 166, root_size);
  put32be(vd + 170, root_size);
  memset(vd + 174, 0x70, 7);
  vd[181] = 2; /* directory */
  vd[184] = 1; /* volume sequence number */
  vd[186] = 1;
  vd[188] = 1; /* identifier length: one 0x00 byte ("this directory") */
  vd[189] = 0x00;
}

static void build_descriptor(UINT32 lba, int type, UINT32 vol_blocks,
                             UINT32 root_lba, UINT32 root_size) {
  build_descriptor_ex(lba, type, vol_blocks, root_lba, root_size, BLK);
}

static void build_terminator(UINT32 lba) {
  UINT8 *vd = image + LBA(lba);

  memset(vd, 0, BLK);
  vd[0] = 255;
  memcpy(vd + 1, "CD001", 5);
  vd[6] = 1;
}

/* A root directory record (34 bytes, name 0x00) inside a data sector. */
static void build_root(UINT32 lba) {
  UINT8 *p = image + LBA(lba);

  memset(p, 0, BLK);
  p[0] = 34;
  put32le(p + 2, lba);
  put32be(p + 6, lba);
  put32le(p + 10, BLK);
  put32be(p + 14, BLK);
  memset(p + 18, 0x70, 7);
  p[25] = 2;
  p[28] = 1;
  p[31] = 1;
  p[32] = 1;
  p[33] = 0x00;
}

static void build_primary(UINT32 vol_blocks) {
  memset(image, 0, sizeof(image));
  build_descriptor(16u, 1, vol_blocks, 20u, BLK);
  build_terminator(17u);
  build_root(20u);
}

/* A primary descriptor with a chosen root extent and logical block size: the
 * two fields this batch started checking. */
static void build_primary_ex(UINT32 vol_blocks, UINT32 root_lba,
                             UINT32 root_size, UINT32 lbs) {
  memset(image, 0, sizeof(image));
  build_descriptor_ex(16u, 1, vol_blocks, root_lba, root_size, lbs);
  build_terminator(17u);
  build_root(root_lba < IMG_BLOCKS ? root_lba : 20u);
}

static void build_joliet(void) {
  memset(image, 0, sizeof(image));
  build_descriptor(16u, 1, 20u, 20u, BLK);   /* primary: 20 blocks */
  build_descriptor(17u, 2, 30u, 21u, BLK);   /* Joliet:  30 blocks */
  build_terminator(18u);
  build_root(20u);
  build_root(21u);
}

int main(void) {
  blkdev_t dev;
  iso9660_fs_t fs;
  vfs_fs_t view;
  UINT64 total = 0u, freeb = 12345u;
  const char *type = NULL;

  memset(&dev, 0, sizeof(dev));
  dev.name = "iso9660-statfs-selftest";
  dev.sector_count = IMG_SECTORS;
  dev.block_size = SEC_BYTES;
  dev.flags = BLKDEV_FLAG_READONLY;

  /* ---- 1. a plain primary-volume disc ------------------------------- */
  build_primary(24u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  CHECK(fs.vol_blocks == 24u);
  CHECK(iso9660_statfs(&fs, &total, &freeb, &type) == 0);
  /* The size field counts 2048-byte logical blocks, not 512-byte sectors. */
  CHECK(total == 24ULL * BLK);
  CHECK(freeb == 0u);
  CHECK(type != NULL && strcmp(type, "ISO9660") == 0);

  /* ---- 2. the VFS hook, i.e. what vfs_space_path() calls ------------- */
  iso9660_vfs_init(&view, &fs);
  CHECK(view.statfs != NULL);
  CHECK(view.readonly != 0u);
  total = 0u;
  freeb = 1u;
  type = NULL;
  CHECK(vfs_statfs(&view, &total, &freeb, &type) == 0);
  CHECK(total == 24ULL * BLK);
  CHECK(freeb == 0u);
  CHECK(type != NULL && strcmp(type, "ISO9660") == 0);

  /* ---- 3. out-parameters are optional -------------------------------- */
  CHECK(vfs_statfs(&view, NULL, NULL, NULL) == 0);
  total = 0u;
  CHECK(vfs_statfs(&view, &total, NULL, NULL) == 0 && total == 24ULL * BLK);
  freeb = 1u;
  CHECK(vfs_statfs(&view, NULL, &freeb, NULL) == 0 && freeb == 0u);

  /* ---- 4. a disc with both trees: follow the descriptor in use ------- */
  build_joliet();
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  CHECK(fs.joliet != 0u);
  iso9660_vfs_init(&view, &fs);
  total = 0u;
  CHECK(view.statfs != NULL);
  CHECK(vfs_statfs(&view, &total, NULL, NULL) == 0);
  CHECK(total == 30ULL * BLK); /* Joliet's, not the primary's 20 */

  /* ---- 5. a descriptor that states no size is "unknown", not empty --- */
  build_primary(0u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  CHECK(iso9660_statfs(&fs, &total, &freeb, &type) == -1);

  /* ---- 6. an unmounted volume has no size to report ----------------- */
  build_primary(24u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  iso9660_unmount(&fs);
  CHECK(iso9660_statfs(&fs, &total, &freeb, &type) == -1);

  /* ---- 7. a device that cannot be read produces no mount ------------ */
  fail_reads = 1;
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) != 0);
  fail_reads = 0;
  CHECK(iso9660_statfs(&fs, &total, &freeb, &type) == -1);

  /* ---- 8. a volume that claims more than the medium holds -----------
   * The mastering tool's number survives a truncated download, a partial
   * dd and a sliced image; reporting it hands `df` a capacity the disc does
   * not have. The medium is 128 sectors = 32 blocks of 2048 bytes. */
  build_primary(9000u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  CHECK(fs.vol_blocks == IMG_BLOCKS);
  total = 0u;
  CHECK(iso9660_statfs(&fs, &total, NULL, NULL) == 0);
  CHECK(total == (UINT64)IMG_BLOCKS * BLK);
  CHECK(total <= (UINT64)IMG_SECTORS * SEC_BYTES);

  /* ---- 9. a root directory that is not on the medium is refused -----
   * Without this the mount answered and then every lookup failed with the
   * generic I/O error, which pointed at the reader instead of the descriptor. */
  build_primary_ex(24u, IMG_BLOCKS + 8u, BLK, BLK);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) != 0);
  /* A root that starts inside the medium but runs past its end is the same
   * mistake by one block: 31 + 2 blocks. */
  build_primary_ex(24u, IMG_BLOCKS - 1u, 2u * BLK, BLK);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) != 0);
  /* The last whole block on the medium is still legal. */
  build_primary_ex(24u, IMG_BLOCKS - 1u, BLK, BLK);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);

  /* ---- 10. a logical block size this reader cannot address is refused,
   * not read as if a block were 2048 bytes ---------------------------- */
  build_primary_ex(24u, 20u, BLK, 4096u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) != 0);
  build_primary_ex(24u, 20u, BLK, 512u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) != 0);

  /* ---- 11. a descriptor that leaves the field empty still opens:
   * zero is what an image built by a sloppy mastering tool carries, and it
   * has always been read as 2048 bytes -------------------------------- */
  build_primary_ex(24u, 20u, BLK, 0u);
  memset(&fs, 0, sizeof(fs));
  CHECK(iso9660_mount(&fs, &dev) == 0);
  total = 0u;
  CHECK(iso9660_statfs(&fs, &total, NULL, NULL) == 0);
  CHECK(total == 24ULL * BLK);

  if (failures != 0) {
    fprintf(stderr, "[ISO9660-STATFS] %u checks, %u failures\n", checks,
            failures);
    return 1;
  }
  printf("[ISO9660-STATFS] %u checks, 0 failures\n", checks);
  return 0;
}
