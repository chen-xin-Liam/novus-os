/* Host-side check for duplicate names in a NovusFS directory.
 *
 * novusfs_dir_add() appends a record and never asks whether the name is
 * already there, and novusfs_dir_lookup() answered 0 both for "no such name"
 * and for "the directory block could not be read". Every creator above that
 * layer (the VFS write path, mkdir -p, the seeder, the shell) checks first and
 * then creates, so one failed read was enough to put a *second* entry for the
 * same name into the directory:
 *
 *   - the first inode becomes unreachable (nothing resolves to it again) and
 *     keeps its blocks, on an 8 MiB volume where blocks are the scarce thing;
 *   - unlink() clears one record, returns success, and the name still resolves
 *     to the shadow entry - "rm f" that leaves f in place;
 *   - a second mkdir hides the first directory with everything inside it, and
 *     rmdir then removes the empty twin.
 *
 * The creators now refuse a name that is already there, and refuse at all when
 * the walk could not be read (fs->lookup_err), so "free name" is never a guess.
 * The checks below pin: one entry per name for creat and mkdir, a directory or
 * a file name is not a free name for the other, unlink really makes the name
 * go away, a read error refuses the create and spends no block, and ordinary
 * nested creation is untouched.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u                         /* 4 MiB */
#define IMG_BYTES (BLOCKS * NOVUSFS_BLOCK_SIZE)

static UINT8 *medium;
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT64 fault_block;                   /* FS block whose reads fail, 0 == none */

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
  if (fault_block != 0u) {
    UINT64 bad = fault_block * NOVUSFS_BLOCK_SIZE;

    if (off < bad + NOVUSFS_BLOCK_SIZE && bad < off + len) {
      return -1; /* this block behaves like a sector the drive cannot read */
    }
  }
  memcpy(buf, medium + off, (size_t)len);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(medium + off, buf, (size_t)len);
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

typedef struct {
  const char *want;
  UINT32      hits;
  UINT32      total;
} count_ctx_t;

static void count_cb(void *ctx, UINT32 ino, const char *name) {
  count_ctx_t *c = (count_ctx_t *)ctx;

  (void)ino;
  c->total++;
  if (c->want != NULL && strcmp(name, c->want) == 0) {
    c->hits++;
  }
}

/* How many records in `dir` carry `name` (0 means "not there" only when the
 * volume is readable - the caller turns the fault off first). */
static UINT32 count_name(UINT32 dir, const char *name) {
  count_ctx_t c;

  c.want = name;
  c.hits = 0;
  c.total = 0;
  if (novusfs_dir_readdir(&fs, dir, count_cb, &c) != 0) {
    return 0xFFFFFFFFu; /* "could not read", never equal to a real count */
  }
  return c.hits;
}

static UINT32 count_all(UINT32 dir) {
  count_ctx_t c;

  c.want = NULL;
  c.hits = 0;
  c.total = 0;
  if (novusfs_dir_readdir(&fs, dir, count_cb, &c) != 0) {
    return 0xFFFFFFFFu;
  }
  return c.total;
}

int main(void) {
  blkdev_t dev = {
    .name = "dupname",
    .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  novusfs_inode_t din;
  UINT32 root;
  UINT32 f1 = 0;
  UINT32 f2 = 0;
  UINT32 d = 0;
  UINT32 io = 0;
  UINT64 dirblk = 0;
  UINT64 free0, free1;
  UINT32 entries0;
  UINT8 payload[64];

  medium = (UINT8 *)malloc(IMG_BYTES);
  if (medium == NULL) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  memset(medium, 0, IMG_BYTES);
  memset(payload, 0x3C, sizeof(payload));

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  root = fs.sb.root_inode;
  CHECK(root != 0);
  free0 = novusfs_balloc_free_count(&fs);

  /* 1. creat() twice for one name leaves one entry. The second call used to
   *    return a fresh inode and append a second record; the first inode then
   *    had no name left and its blocks were never returned. */
  CHECK(count_name(root, "dup.txt") == 0);
  f1 = novusfs_creat(&fs, root, "dup.txt");
  CHECK(f1 != 0);
  CHECK(count_name(root, "dup.txt") == 1);
  CHECK(novusfs_write(&fs, f1, 0, payload, sizeof(payload)) ==
        (INT64)sizeof(payload));
  free1 = novusfs_balloc_free_count(&fs);
  f2 = novusfs_creat(&fs, root, "dup.txt");
  CHECK(f2 == 0);
  CHECK(count_name(root, "dup.txt") == 1);
  CHECK(novusfs_balloc_free_count(&fs) == free1); /* no block spent on it */
  CHECK(fs.lookup_err == 0u);                     /* refused by the name, not a read */

  /* 2. mkdir() twice for one name leaves one entry, and the directory that is
   *    already there keeps its block. */
  d = novusfs_mkdir(&fs, root, "d");
  CHECK(d != 0);
  CHECK(count_name(root, "d") == 1);
  free1 = novusfs_balloc_free_count(&fs);
  CHECK(novusfs_mkdir(&fs, root, "d") == 0);
  CHECK(count_name(root, "d") == 1);
  CHECK(novusfs_balloc_free_count(&fs) == free1);

  /* 3. A name occupied by the other kind is not a free name either: the old
   *    code let mkdir put a directory over a file and creat put a file over a
   *    directory. */
  CHECK(novusfs_mkdir(&fs, root, "dup.txt") == 0);
  CHECK(count_name(root, "dup.txt") == 1);
  CHECK(novusfs_creat(&fs, root, "d") == 0);
  CHECK(count_name(root, "d") == 1);
  {
    UINT16 mode = 0;
    UINT64 size = 0;

    CHECK(novusfs_stat(&fs, f1, &size, &mode) == 0);
    CHECK(size == sizeof(payload));
    CHECK(mode == NOVUSFS_IFILE);
  }

  /* 4. unlink() takes the only record away: the name must not resolve after a
   *    successful rm. With a shadow entry it did, which is exactly the "the
   *    file came back" report this check pins. */
  CHECK(novusfs_unlink(&fs, root, "dup.txt") == 0);
  CHECK(novusfs_lookup_path(&fs, root, "/dup.txt") == 0);
  CHECK(count_name(root, "dup.txt") == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free0 - 1u); /* only /d's block */

  /* 5. A directory block that cannot be read is not "the name is free". The
   *    create has to refuse and spend nothing; claiming the name was free is
   *    what produced the duplicate in the first place. */
  CHECK(novusfs_inode_read(&fs, root, &din) == 0);
  dirblk = novusfs_inode_bmap(&fs, &din, 0, 0);
  CHECK(dirblk != 0);
  entries0 = count_all(root);
  CHECK(entries0 != 0xFFFFFFFFu);
  free1 = novusfs_balloc_free_count(&fs);
  fault_block = dirblk;
  io = novusfs_creat(&fs, root, "io.txt");
  CHECK(io == 0);
  CHECK(fs.lookup_err == 1u);
  CHECK(novusfs_mkdir(&fs, root, "iod") == 0);
  CHECK(fs.lookup_err == 1u);
  fault_block = 0;
  CHECK(count_name(root, "io.txt") == 0);
  CHECK(count_name(root, "iod") == 0);
  CHECK(count_all(root) == entries0);
  CHECK(novusfs_balloc_free_count(&fs) == free1);

  /* 6. With the medium readable again the same name is free as it should be,
   *    and the refusal left no stale error behind. */
  io = novusfs_creat(&fs, root, "io.txt");
  CHECK(io != 0);
  CHECK(fs.lookup_err == 0u);
  CHECK(count_name(root, "io.txt") == 1);
  CHECK(novusfs_mkdir(&fs, root, "iod") != 0);
  CHECK(count_name(root, "iod") == 1);

  /* 7. Ordinary nested creation, the seeder's path, is untouched. */
  CHECK(novusfs_mkdir_p(&fs, "/a/b/c") != 0);
  CHECK(novusfs_lookup_path(&fs, root, "/a/b/c") != 0);
  CHECK(count_name(root, "a") == 1);

  novusfs_unmount(&fs);
  free(medium);
  printf("[DUPNAME-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
