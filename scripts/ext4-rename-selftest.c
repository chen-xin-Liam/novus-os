/**
 * Novus OS - ext4 rename self test (host).
 *
 * The back end had no rename at all: ext4_vfs() left the dispatch layer's
 * rename hook NULL, SYS_RENAME answered FS_ENOTSUP and every `mv` inside an
 * ext4 volume fell back to copy-and-delete - the file crossed the bus twice,
 * needed free space equal to its own size, and a directory tree was rebuilt
 * record by record instead of moved.
 *
 * The test formats a real volume in memory, so the bitmaps are the authority:
 * a rename that leaked a block or an inode shows up as a change in
 * fs.free_blocks / fs.free_inodes, and one that lost a name shows up as a
 * lookup that no longer resolves.
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8   *g_img;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { fputs(s, stderr); }
void kputs_hex(UINT64 v) { fprintf(stderr, "%llx", (unsigned long long)v); }
void kputs_dec(UINT64 v) { fprintf(stderr, "%llu", (unsigned long long)v); }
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

static int img_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_img + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int img_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_img + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return img_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return img_write(dev->ctx, sector, count, buf);
}

static UINT32 links_of(ext4_fs_t *fs, UINT32 ino) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return 0u;
  }
  return in.links;
}

/* How many entries of `dir` carry `name`. A rename that inserted the new name
 * without dropping the old one leaves one of these counts at 2. */
typedef struct {
  const char *name;
  UINT32      hits;
  UINT32      total;
} count_ctx_t;

static void count_cb(void *arg, UINT32 ino, const char *name) {
  count_ctx_t *c = (count_ctx_t *)arg;

  (void)ino;
  c->total++;
  if (name != NULL) {
    UINT32 i = 0;

    while (name[i] != '\0' && c->name[i] != '\0' && name[i] == c->name[i]) {
      i++;
    }
    if (name[i] == '\0' && c->name[i] == '\0') {
      c->hits++;
    }
  }
}

static UINT32 count_name(ext4_fs_t *fs, UINT32 dir, const char *name,
                         UINT32 *total) {
  count_ctx_t c;

  c.name = name;
  c.hits = 0;
  c.total = 0;
  if (ext4_readdir(fs, dir, count_cb, &c) != 0) {
    return 0xFFFFFFFFu;
  }
  if (total != NULL) {
    *total = c.total;
  }
  return c.hits;
}

/* Read a whole file and check every byte against `want`. */
static int payload_ok(ext4_fs_t *fs, UINT32 ino, UINT8 want, UINT32 len) {
  UINT8  buf[16384];
  UINT32 i;

  if (len > sizeof(buf)) {
    return 0;
  }
  if (ext4_read(fs, ino, 0, buf, len) != (INT64)len) {
    return 0;
  }
  for (i = 0; i < len; i++) {
    if (buf[i] != want) {
      return 0;
    }
  }
  return 1;
}

static int fill(ext4_fs_t *fs, UINT32 ino, UINT8 byte, UINT32 len) {
  UINT8  buf[16384];

  if (len > sizeof(buf)) {
    return -1;
  }
  memset(buf, byte, len);
  return (ext4_write(fs, ino, 0, buf, len) == (INT64)len) ? 0 : -1;
}

int main(void) {
  ext4_fs_t fs;
  UINT64    bytes = 8u * 1024u * 1024u;
  UINT32    blocks0, inodes0;
  UINT32    root_links0;

  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) {
    return 2;
  }

  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "rename";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = img_read;
  g_dev.write = img_write;

  if (ext4_format(&fs, &g_dev, bytes) != 0) {
    fprintf(stderr, "FORMAT FAILED\n");
    return 1;
  }
  if (ext4_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "MOUNT FAILED\n");
    return 1;
  }
  CHECK(fs.read_only == 0u);

  blocks0 = fs.free_blocks;
  inodes0 = fs.free_inodes;
  root_links0 = links_of(&fs, fs.root_ino);

  /* ---- a rename inside one directory: the name moves, nothing else ---- */
  {
    UINT32 f = ext4_creat(&fs, fs.root_ino, "a.txt");
    UINT32 before;

    CHECK(f != 0u);
    CHECK(fill(&fs, f, 0xA1, 1500) == 0);
    before = fs.free_blocks;

    CHECK(ext4_rename(&fs, fs.root_ino, "a.txt", fs.root_ino, "b.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "a.txt") == 0u);
    CHECK(ext4_lookup(&fs, fs.root_ino, "b.txt") == f);
    CHECK(count_name(&fs, fs.root_ino, "a.txt", NULL) == 0u);
    CHECK(count_name(&fs, fs.root_ino, "b.txt", NULL) == 1u);
    CHECK(payload_ok(&fs, f, 0xA1, 1500));
    /* One name became another: no block, no inode, no directory growth. */
    CHECK(fs.free_blocks == before);
    CHECK(fs.free_inodes == inodes0 - 1u);

    /* The same name in the same parent is a no-op, not a second entry. */
    CHECK(ext4_rename(&fs, fs.root_ino, "b.txt", fs.root_ino, "b.txt") == 0);
    CHECK(count_name(&fs, fs.root_ino, "b.txt", NULL) == 1u);

    /* A name that is not there is refused, and nothing appears. */
    CHECK(ext4_rename(&fs, fs.root_ino, "missing.txt", fs.root_ino,
                      "other.txt") != 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "other.txt") == 0u);
  }

  /* ---- a file moved into a subdirectory keeps its data and its inode ---- */
  {
    UINT32 d = ext4_mkdir(&fs, fs.root_ino, "d");
    UINT32 f = ext4_lookup(&fs, fs.root_ino, "b.txt");
    UINT32 before = fs.free_blocks;

    CHECK(d != 0u);
    CHECK(ext4_rename(&fs, fs.root_ino, "b.txt", d, "c.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "b.txt") == 0u);
    CHECK(ext4_lookup(&fs, d, "c.txt") == f);
    CHECK(payload_ok(&fs, f, 0xA1, 1500));
    CHECK(fs.free_blocks == before);
    /* A file moving between parents changes no link count: "d" still has only
     * its own "..", and the root gained none. */
    CHECK(links_of(&fs, d) == 2u);
    CHECK(links_of(&fs, fs.root_ino) == root_links0 + 1u);
  }

  /* ---- a rename onto an existing name replaces it and frees its blocks -- */
  {
    UINT32 root = fs.root_ino;
    UINT32 d = ext4_lookup(&fs, root, "d");
    UINT32 f = ext4_lookup(&fs, d, "c.txt");
    UINT32 victim = ext4_creat(&fs, root, "victim.txt");
    UINT32 before_blocks;
    UINT32 before_inodes;

    CHECK(victim != 0u);
    CHECK(fill(&fs, victim, 0xB2, 3000) == 0);
    before_blocks = fs.free_blocks;
    before_inodes = fs.free_inodes;

    CHECK(ext4_rename(&fs, d, "c.txt", root, "victim.txt") == 0);
    CHECK(ext4_lookup(&fs, d, "c.txt") == 0u);
    CHECK(ext4_lookup(&fs, root, "victim.txt") == f);
    CHECK(count_name(&fs, root, "victim.txt", NULL) == 1u);
    CHECK(payload_ok(&fs, f, 0xA1, 1500)); /* the survivor's bytes */
    /* The replaced file had one data block and one inode; both came back. */
    CHECK(fs.free_blocks == before_blocks + 1u);
    CHECK(fs.free_inodes == before_inodes + 1u);
  }

  /* ---- a directory moved across parents takes its ".." with it --------- */
  {
    UINT32 p1 = ext4_mkdir(&fs, fs.root_ino, "p1");
    UINT32 p2 = ext4_mkdir(&fs, fs.root_ino, "p2");
    UINT32 sub;
    UINT32 k;
    UINT32 before_blocks;
    UINT32 before_inodes;

    CHECK(p1 != 0u && p2 != 0u);
    sub = ext4_mkdir(&fs, p1, "sub");
    CHECK(sub != 0u);
    k = ext4_creat(&fs, sub, "k.txt");
    CHECK(k != 0u);
    CHECK(fill(&fs, k, 0xC3, 2500) == 0);
    CHECK(links_of(&fs, p1) == 3u); /* "." + "sub"'s ".." + root's entry */
    CHECK(links_of(&fs, p2) == 2u);
    CHECK(links_of(&fs, sub) == 2u);
    before_blocks = fs.free_blocks;
    before_inodes = fs.free_inodes;

    CHECK(ext4_rename(&fs, p1, "sub", p2, "sub") == 0);
    CHECK(ext4_lookup(&fs, p1, "sub") == 0u);
    CHECK(ext4_lookup(&fs, p2, "sub") == sub);
    /* The moved directory's own ".." must follow, or `cd ..` from it lands in
     * the directory it no longer lives in. */
    CHECK(ext4_lookup(&fs, sub, "..") == p2);
    CHECK(links_of(&fs, p1) == 2u);
    CHECK(links_of(&fs, p2) == 3u);
    CHECK(links_of(&fs, sub) == 2u);
    CHECK(ext4_lookup(&fs, sub, "k.txt") == k);
    CHECK(payload_ok(&fs, k, 0xC3, 2500));
    /* A move is not a copy: no block and no inode was spent. */
    CHECK(fs.free_blocks == before_blocks);
    CHECK(fs.free_inodes == before_inodes);

    /* ---- a directory cannot be moved into its own subtree --------------- */
    CHECK(ext4_rename(&fs, p2, "sub", sub, "inner") != 0);
    CHECK(ext4_lookup(&fs, sub, "inner") == 0u);
    CHECK(ext4_lookup(&fs, p2, "sub") == sub);
    CHECK(ext4_rename(&fs, p2, "sub", sub, "sub") != 0);
    CHECK(ext4_lookup(&fs, p2, "sub") == sub);
    CHECK(fs.free_blocks == before_blocks);

    /* ---- "." and ".." are structure, not names -------------------------- */
    CHECK(ext4_rename(&fs, fs.root_ino, ".", fs.root_ino, "dot") != 0);
    CHECK(ext4_rename(&fs, fs.root_ino, "..", fs.root_ino, "dotdot") != 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "dot") == 0u);
    CHECK(ext4_lookup(&fs, fs.root_ino, "dotdot") == 0u);

    /* ---- a directory renamed inside its parent keeps its ".." ---------- */
    CHECK(ext4_rename(&fs, p2, "sub", p2, "sub2") == 0);
    CHECK(ext4_lookup(&fs, p2, "sub") == 0u);
    CHECK(ext4_lookup(&fs, p2, "sub2") == sub);
    CHECK(ext4_lookup(&fs, sub, "..") == p2);
    CHECK(links_of(&fs, p2) == 3u);
    CHECK(payload_ok(&fs, k, 0xC3, 2500));
  }

  /* ---- a type clash is refused in both directions ---------------------- */
  {
    UINT32 root = fs.root_ino;
    UINT32 p1 = ext4_lookup(&fs, root, "p1");
    UINT32 p2 = ext4_lookup(&fs, root, "p2");

    /* A directory may not replace a file... */
    CHECK(ext4_rename(&fs, p2, "sub2", root, "victim.txt") != 0);
    CHECK(ext4_lookup(&fs, p2, "sub2") != 0u);
    CHECK(ext4_lookup(&fs, root, "victim.txt") != 0u);
    /* ...and a file may not replace a directory. */
    CHECK(ext4_rename(&fs, root, "victim.txt", root, "p1") != 0);
    CHECK(ext4_lookup(&fs, root, "victim.txt") != 0u);
    CHECK(ext4_lookup(&fs, root, "p1") == p1);
  }

  /* ---- a case-only rename is a real rename, not a no-op ---------------- */
  {
    UINT32 f = ext4_creat(&fs, fs.root_ino, "case.txt");

    CHECK(f != 0u);
    CHECK(ext4_rename(&fs, fs.root_ino, "case.txt", fs.root_ino,
                      "CASE.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "case.txt") == 0u);
    CHECK(ext4_lookup(&fs, fs.root_ino, "CASE.txt") == f);
    CHECK(count_name(&fs, fs.root_ino, "CASE.txt", NULL) == 1u);
  }

  /* ---- drain: every rename above left the volume exactly as it was ---- */
  {
    UINT32 root = fs.root_ino;
    UINT32 d = ext4_lookup(&fs, root, "d");
    UINT32 p2 = ext4_lookup(&fs, root, "p2");
    UINT32 sub = ext4_lookup(&fs, p2, "sub2");
    UINT32 big = ext4_creat(&fs, root, "big.bin");
    UINT32 i;

    /* A multi-block file moved with a name change still reads back whole. */
    CHECK(big != 0u);
    CHECK(fill(&fs, big, 0xD4, 9000) == 0);
    for (i = 0; i < 3u; i++) {
      CHECK(ext4_rename(&fs, root, "big.bin", d, "big.bin") == 0);
      CHECK(payload_ok(&fs, big, 0xD4, 9000));
      CHECK(ext4_rename(&fs, d, "big.bin", root, "big.bin") == 0);
      CHECK(payload_ok(&fs, big, 0xD4, 9000));
    }
    CHECK(count_name(&fs, root, "big.bin", NULL) == 1u);
    CHECK(count_name(&fs, d, "big.bin", NULL) == 0u);

    CHECK(ext4_unlink(&fs, root, "big.bin") == 0);
    CHECK(ext4_unlink(&fs, root, "CASE.txt") == 0);
    CHECK(ext4_unlink(&fs, root, "victim.txt") == 0);
    CHECK(ext4_unlink(&fs, sub, "k.txt") == 0);
    CHECK(ext4_unlink(&fs, p2, "sub2") == 0);
    CHECK(ext4_unlink(&fs, root, "p1") == 0);
    CHECK(ext4_unlink(&fs, root, "p2") == 0);
    CHECK(ext4_unlink(&fs, root, "d") == 0);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    CHECK(links_of(&fs, root) == root_links0);
  }

  if (failures != 0) {
    fprintf(stderr, "ext4-rename: %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("ext4-rename: %u checks, 0 failures\n", checks);
  return 0;
}
