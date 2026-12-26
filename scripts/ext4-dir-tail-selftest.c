/**
 * Novus OS - ext4 directory entry vs. the checksum tail (host).
 *
 * A metadata_csum directory block keeps its last twelve bytes for the crc32c
 * tail, so an entry may only be laid out in [0, block_size - 12). Turn the
 * feature on over a volume whose blocks were written before it (what
 * `tune2fs -O metadata_csum` does to a live filesystem): every record chain
 * still ends at block_size, and those twelve bytes are all zero - "never
 * stamped", which dir_block_whole() has to accept or the volume would be
 * unreadable.
 *
 * That is the state this test builds: format, mount, then flip metadata_csum
 * the way mkfs/tune2fs do. The formatter wrote the root block's ".." record
 * with rec_len covering everything up to block_size, and no tail behind it.
 *
 * Adding a name used to hand the new entry *all* of the previous record's
 * slack, so the record ran across [room, block_size). dir_write() then stamps
 * its tail over those bytes. As long as the entry landed early in the block
 * only its own unused slack was overwritten; once the chain reached the end a
 * name was laid out across the line, the tail memset cut it, and the create
 * still returned a valid inode - the file existed but was not in the listing.
 * The test fills the block name by name, sizes the last name so its bytes are
 * laid across block_size - 12, and demands that every create it was told
 * succeeded is still listed afterwards.
 *
 * Usage: ext4-dir-tail-selftest [--nocsum]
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
/* 26-byte names cost 36 bytes a record, so a 4 KiB block's 4084 usable bytes
 * hold 113 of them: the fill has to go past that to reach the tail. */
#define NNAMES    130u
#define TAIL      12u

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

/* ---- records the listing delivers --------------------------------------- */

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

/* Where dir_add_entry() would split the last record of the root's first block:
 * the offset just behind the last record's own name. 0 means the block cannot
 * be walked or has no room left. */
static UINT32 root_block0_next_split(ext4_fs_t *fs) {
  ext4_inode_t in;
  UINT64       phys = 0;
  UINT8       *b;
  UINT32       off = 0u;
  UINT32       room = (UINT32)fs->block_size -
                      (fs->metadata_csum != 0u ? TAIL : 0u);

  if (ext4_inode_read(fs, ROOT_INO, &in) != 0) {
    return 0u;
  }
  if (ext4_map_block(fs, ROOT_INO, &in, 0u, &phys) != 1) {
    return 0u;
  }
  b = g_medium + phys * fs->block_size;
  while (off + 8u <= room) {
    UINT32 rec = ext4_rd16(b + off + 4);
    UINT32 used;

    if (rec < 8u || (UINT64)off + rec > (UINT64)fs->block_size) {
      return 0u;
    }
    used = (ext4_rd32(b + off) == 0u) ? 0u
                                      : ((8u + b[off + 6] + 3u) & ~(UINT32)3u);
    if ((UINT64)off + rec + 8u > (UINT64)room) {
      return off + used;   /* last record of the block */
    }
    off += rec;
  }
  return 0u;
}

int main(int argc, char **argv) {
  static char made[NNAMES][48];
  ext4_fs_t   fs;
  UINT32      created = 0u;
  UINT32      i;
  int         detect = 1;
  int         ok;
  int         lost = 0;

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

  /* ---- the state tune2fs leaves behind -------------------------------- *
   * The volume is formatted and mounted without the feature, so the root
   * block's chain ends at block_size with no tail. The bit then goes on and
   * the fixture stamps the superblock and the descriptors, exactly like the
   * fixture for the torn-block test. */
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

  /* ---- fill the root block name by name ------------------------------- *
   * Uniform 25-byte names walk the block in 36-byte records. The fill stops
   * when the last record's split point is close to the tail, and the final
   * name is sized from that offset so its bytes are laid across
   * block_size - 12 - the one place a name and the checksum tail can collide. */
  {
    UINT32 start = 0u;
    int    guard;

    for (guard = 0; guard < 400; guard++) {
      UINT32 ino;
      UINT32 split;

      split = root_block0_next_split(&fs);
      if (split == 0u) {
        break;
      }
      if ((UINT64)split + 200u >= (UINT64)fs.block_size) {
        start = split;
        break;
      }
      if (created >= NNAMES) {
        break;
      }
      snprintf(made[created], sizeof(made[created]),
               "f%03u_0123456789abcdefghij", (unsigned)created);
      ino = ext4_creat(&fs, ROOT_INO, made[created]);
      if (ino == 0u) {
        break;
      }
      if (ext4_write(&fs, ino, 0u, "x", 1u) != 1) {
        CHECK(0 && "write into a freshly created file failed");
        break;
      }
      created++;
    }
    CHECK(created >= 20u);
    CHECK(start != 0u);

    /* The crossing name: its last byte lands past block_size - 12. Only a
     * csum volume has that line - without the feature the whole block is
     * entry space, so there is nothing to collide with. */
    if (detect != 0 && start != 0u && created < NNAMES) {
      UINT32 room = (UINT32)fs.block_size - TAIL;
      UINT32 nl = (room >= start + 8u) ? (room - start - 8u + 1u) : 0u;
      UINT32 ino;

      for (; nl <= 255u; nl++) {
        UINT32 need = (8u + nl + 3u) & ~(UINT32)3u;

        if ((UINT64)start + (UINT64)need <= (UINT64)fs.block_size) {
          break;
        }
      }
      CHECK(nl <= 255u);
      if (nl <= 255u) {
        char  *nm = made[created];
        UINT32 k;

        memset(nm, 'g', nl);
        nm[0] = 'c';
        nm[1] = (char)('0' + (created / 100u) % 10u);
        nm[2] = (char)('0' + (created / 10u) % 10u);
        nm[3] = (char)('0' + created % 10u);
        for (k = 4u; k < nl; k++) {
          nm[k] = (char)('a' + (k % 26u));
        }
        nm[nl] = '\0';
        fprintf(stderr, "crossing name: %u bytes at offset %u (room %u)\n",
                (unsigned)nl, (unsigned)start, (unsigned)room);
        ino = ext4_creat(&fs, ROOT_INO, nm);
        if (ino != 0u) {
          CHECK(ext4_write(&fs, ino, 0u, "x", 1u) == 1);
          created++;
        } else {
          fprintf(stderr, "create at the tail was refused\n");
        }
      }
    }
  }
  fprintf(stderr, "created %u names\n", (unsigned)created);
  CHECK(ext4_sync(&fs) == 0);

  /* ---- every create that said yes must be listed ---------------------- */
  ok = (list_root(&fs) == 0);
  CHECK(ok);
  for (i = 0u; i < created; i++) {
    if (!listed(made[i])) {
      fprintf(stderr, "lost: %s\n", made[i]);
      lost++;
    }
  }
  fprintf(stderr, "listed %u names, lost %u\n", (unsigned)g_nnames,
          (unsigned)lost);
  CHECK(lost == 0u);
  CHECK(listed("."));
  CHECK(listed(".."));

  /* ---- the tail is a tail, not part of an entry ----------------------- *
   * On a csum volume the twelve bytes behind room must be the stamped tail:
   * magic type 0xDE and the 12-byte size field. A block whose chain claims
   * them would show an entry header there instead. Every block of the root
   * directory is walked through the inode's own mapping, so the check does not
   * depend on where the allocator put them. */
  if (detect != 0) {
    ext4_inode_t in;
    UINT32       room = (UINT32)fs.block_size - TAIL;
    UINT32       nblk;
    UINT32       blk;

    CHECK(ext4_inode_read(&fs, ROOT_INO, &in) == 0);
    nblk = (UINT32)((in.size + fs.block_size - 1u) / fs.block_size);
    CHECK(nblk >= 1u); /* the fill above has to have grown the directory */
    for (blk = 0u; blk < nblk; blk++) {
      UINT64 phys = 0;
      UINT32 off = 0u;
      UINT32 overrun = 0u;
      UINT32 ends_at_room = 0u;
      UINT8 *b;

      if (ext4_map_block(&fs, ROOT_INO, &in, blk, &phys) != 1) {
        CHECK(0 && "mapped directory block missing");
        continue;
      }
      b = g_medium + phys * fs.block_size;
      while (off + 8u <= room) {
        UINT32 rec = ext4_rd16(b + off + 4);

        if (rec < 8u || (off + rec) > room) {
          overrun = 1u;
          break;
        }
        if (off + rec == room) {
          ends_at_room = 1u;
          break;
        }
        off += rec;
      }
      if (overrun != 0u) {
        fprintf(stderr, "block %u: record runs past room %u\n",
                (unsigned)blk, (unsigned)room);
      }
      if (getenv("EXT4_TAIL_DUMP") != NULL) {
        UINT32 d = 0u;
        UINT32 n = 0u;

        while (d + 8u <= fs.block_size && n < 200u) {
          UINT32 rec = ext4_rd16(b + d + 4);
          UINT8  nl = b[d + 6];
          UINT32 ino = ext4_rd32(b + d);

          if (d > 3700u || d < 120u) {
            fprintf(stderr, "  blk%u off%u ino%u rec%u nlen%u name[%.*s]\n",
                    (unsigned)blk, (unsigned)d, (unsigned)ino, (unsigned)rec,
                    (unsigned)nl, (int)nl, (const char *)(b + d + 8u));
          }
          if (rec < 8u) {
            break;
          }
          d += rec;
          n++;
        }
      }
      CHECK(overrun == 0u);
      CHECK(ends_at_room != 0u);
      CHECK(b[room + 7u] == 0xDEu);
      CHECK(ext4_rd16(b + room + 4u) == (UINT16)TAIL);
    }
  }

  fprintf(stderr, "[EXT4-TAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  ext4_unmount(&fs);
  free(g_medium);
  return failures == 0u ? 0 : 1;
}
