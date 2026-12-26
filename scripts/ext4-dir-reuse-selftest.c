/**
 * Novus OS - ext4 directory space reuse after a delete (host).
 *
 * A deleted record keeps its rec_len. If nothing merges it with the record in
 * front of it, the hole it leaves is exactly as big as the name that used to
 * live there, and the next name that needs more room cannot use it - so the
 * directory appends a fresh block instead. ext4 folds the dead record into its
 * predecessor on delete (ext4_generic_delete_entry); this driver used to leave
 * the hole alone, which made a directory that had ever been rewritten only
 * grow: a 40-byte hole never took a 100-byte name.
 *
 * The test builds the smallest shape that shows it. The root block is filled
 * name by name until only its last record is left, six adjacent names are
 * deleted, and two names that need 100 bytes each are created. With the fold
 * the six holes become one 240-byte slot that holds both names in the block
 * that already exists; without it both land in a freshly appended block, so
 * the directory doubles in size for no reason.
 *
 * Usage: ext4-dir-reuse-selftest [--nocsum]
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
#define TAIL      12u
/* 29-byte names cost 40 bytes a record. "." and ".." take 24 of the 4084
 * usable bytes, so exactly 101 records fit and a 20-byte record is left over -
 * too small for the 40-byte record the next name needs, which is the "block is
 * full" state the reuse test starts from. */
#define FILL      101u
#define NLONG     92u  /* 92-byte name: (8 + 92 + 3) & ~3 = 100 bytes */
#define NLONGS    2u
#define HOLE_AT   10u  /* first of the six deleted names */
#define NHOLES    6u

static UINT8 *g_medium;
static UINT64 g_sectors;
static blkdev_t g_dev;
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

/* ---- what the listing delivers ------------------------------------------ */

#define MAXNAMES 200
static char   g_names[MAXNAMES][256];
static UINT32 g_nnames;

static void name_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  if (g_nnames < MAXNAMES) {
    size_t i = 0u;

    while (name[i] != '\0' && i + 1u < sizeof(g_names[0])) {
      g_names[g_nnames][i] = name[i];
      i++;
    }
    g_names[g_nnames][i] = '\0';
    g_nnames++;
  }
}

static int listed(const char *name) {
  UINT32 i;

  for (i = 0u; i < g_nnames; i++) {
    if (strcmp(g_names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int list_root(ext4_fs_t *fs) {
  g_nnames = 0u;
  memset(g_names, 0, sizeof(g_names));
  return ext4_readdir(fs, ROOT_INO, name_cb, NULL);
}

static UINT32 root_blocks(ext4_fs_t *fs) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ROOT_INO, &in) != 0) {
    return 0u;
  }
  return (UINT32)((in.size + fs->block_size - 1u) / fs->block_size);
}

/* The first block's record chain has to end at room with no record running
 * past it: a fold that took a rec_len from before metadata_csum was enabled
 * would end at block_size and the tail would then cut it. */
static UINT32 block0_chain_ok(ext4_fs_t *fs) {
  ext4_inode_t in;
  UINT64       phys = 0;
  UINT32       room = (UINT32)fs->block_size;
  UINT32       off = 0u;
  UINT8       *b;

  if (fs->metadata_csum != 0u) {
    room -= TAIL;
  }
  if (ext4_inode_read(fs, ROOT_INO, &in) != 0) {
    return 0u;
  }
  if (ext4_map_block(fs, ROOT_INO, &in, 0u, &phys) != 1) {
    return 0u;
  }
  b = g_medium + phys * fs->block_size;
  while (off + 8u <= room) {
    UINT32 rec = ext4_rd16(b + off + 4);

    if (rec < 8u || (rec & 3u) != 0u) {
      fprintf(stderr, "block 0 off%u: rec_len %u is not a record\n",
              (unsigned)off, (unsigned)rec);
      return 0u;
    }
    if (off + rec > room) {
      fprintf(stderr, "block 0 off%u: record runs past room %u\n",
              (unsigned)off, (unsigned)room);
      return 0u;
    }
    if (off + rec == room) {
      return 1u;
    }
    off += rec;
  }
  fprintf(stderr, "block 0: chain stops at %u, room %u\n",
          (unsigned)off, (unsigned)room);
  return 0u;
}

int main(int argc, char **argv) {
  static char fill[FILL][48];
  static char lng[NLONGS][256];
  ext4_fs_t fs;
  UINT32    i;
  int       detect = 1;
  UINT32    blocks_before;
  UINT32    blocks_after;
  UINT32    lost = 0u;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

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
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u\n",
          (unsigned)fs.block_size, (unsigned)fs.metadata_csum);

  /* ---- fill the block: 29-byte names, 40-byte records ------------------ */
  for (i = 0u; i < FILL; i++) {
    UINT32 k;

    snprintf(fill[i], sizeof(fill[i]), "f%03u_", (unsigned)i);
    for (k = (UINT32)strlen(fill[i]); k < 29u; k++) {
      fill[i][k] = (char)('a' + (k % 26u));
    }
    fill[i][29] = '\0';
  }
  for (i = 0u; i < FILL; i++) {
    UINT32 ino = ext4_creat(&fs, ROOT_INO, fill[i]);

    if (ino == 0u) {
      fprintf(stderr, "fill stopped at %u of %u\n", (unsigned)i,
              (unsigned)FILL);
      break;
    }
  }
  CHECK(i == FILL);
  blocks_before = root_blocks(&fs);
  fprintf(stderr, "filled: root holds %u block(s)\n", (unsigned)blocks_before);
  CHECK(blocks_before == 1u); /* the fill has to fit in one block */

  /* ---- delete six adjacent names --------------------------------------- */
  for (i = HOLE_AT; i < HOLE_AT + NHOLES; i++) {
    if (ext4_unlink(&fs, ROOT_INO, fill[i]) != 0) {
      fprintf(stderr, "unlink of %s failed\n", fill[i]);
      CHECK(0 && "unlink of a name the fill created failed");
    }
  }

  /* ---- two names that need a 100-byte record --------------------------- */
  for (i = 0u; i < NLONGS; i++) {
    UINT32 k;

    snprintf(lng[i], sizeof(lng[i]), "L%u_", (unsigned)i);
    for (k = (UINT32)strlen(lng[i]); k < NLONG; k++) {
      lng[i][k] = (char)('A' + (k % 26u));
    }
    lng[i][NLONG] = '\0';
    if (ext4_creat(&fs, ROOT_INO, lng[i]) == 0u) {
      fprintf(stderr, "create of long name %u failed\n", (unsigned)i);
      CHECK(0 && "create of a 92-byte name failed");
    }
  }

  blocks_after = root_blocks(&fs);
  fprintf(stderr, "after 6 deletes + %u 100-byte records: %u block(s)\n",
          (unsigned)NLONGS, (unsigned)blocks_after);
  /* The six 40-byte holes are 240 bytes together; both names fit there. A
   * driver that leaves the holes as they are has to append a block. */
  CHECK(blocks_after == blocks_before);

  CHECK(ext4_sync(&fs) == 0);

  /* ---- nothing the fill created may have been lost --------------------- */
  CHECK(list_root(&fs) == 0);
  for (i = 0u; i < FILL; i++) {
    int deleted = (i >= HOLE_AT && i < HOLE_AT + NHOLES);

    if (!listed(fill[i]) && deleted == 0) {
      fprintf(stderr, "lost: %s\n", fill[i]);
      lost++;
    }
    if (listed(fill[i]) && deleted != 0) {
      fprintf(stderr, "deleted name still listed: %s\n", fill[i]);
      lost++;
    }
  }
  for (i = 0u; i < NLONGS; i++) {
    if (!listed(lng[i])) {
      fprintf(stderr, "lost: %s\n", lng[i]);
      lost++;
    }
    if (ext4_lookup(&fs, ROOT_INO, lng[i]) == 0u) {
      fprintf(stderr, "not found: %s\n", lng[i]);
      lost++;
    }
  }
  fprintf(stderr, "listed %u names, problems %u\n", (unsigned)g_nnames,
          (unsigned)lost);
  CHECK(lost == 0u);

  /* ---- chain geometry: the fold stayed inside room --------------------- */
  CHECK(block0_chain_ok(&fs) == 1u);

  /* ---- and it survives a remount --------------------------------------- */
  ext4_unmount(&fs);
  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  CHECK(root_blocks(&fs) == blocks_before);
  CHECK(list_root(&fs) == 0);
  for (i = 0u; i < NLONGS; i++) {
    CHECK(listed(lng[i]));
  }
  CHECK(block0_chain_ok(&fs) == 1u);

  fprintf(stderr, "[EXT4-REUSE] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
