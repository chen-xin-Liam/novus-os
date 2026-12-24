/**
 * Novus OS - ext4 hard links (host).
 *
 * The driver had no hard link at all: vfs_ext4.c left the dispatch layer's
 * `link` hook NULL, so `ln`, `cp -l` and every "write a temp file, link it
 * into place" updater came back with VFS_RENAME_NOSYS on an ext4 volume while
 * the same commands worked on NovusFS. ext4_link() is the missing half.
 *
 * This test does not trust the driver to grade itself. It formats a volume
 * with our own formatter, drives ext4_link(), and then reads the inode records
 * straight out of the image bytes - the same way another OS would - to check
 * the link count that actually landed on the medium. The list of names is read
 * back through readdir, so a second record for one name shows up as two.
 *
 * e2fsck (when the host has it) is the outside judge of the volume.
 *
 * Usage: ext4-link-selftest <out.img>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8  *g_img;
static UINT64  g_sectors;
static UINT64  g_block_size;
static blkdev_t g_dev;

static UINT64 g_now = 1700001000ull;
static UINT32 g_checks;
static UINT32 g_fails;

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

UINT64 rtc_unix(void) { return g_now; }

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

static void check(const char *what, int ok) {
  g_checks++;
  if (!ok) {
    g_fails++;
    fprintf(stderr, "FAIL %s\n", what);
  } else {
    fprintf(stderr, "ok   %s\n", what);
  }
}

static UINT16 rd16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

/* i_links_count (0x1A) as it sits on the medium: the inode table block from
 * the group descriptor plus the slot offset, exactly how another OS finds it.
 * Deliberately not ext4_inode_read(). */
static const UINT8 *raw_inode(ext4_fs_t *fs, UINT32 ino) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT64 off = (UINT64)((ino - 1u) % fs->inodes_per_group) * fs->inode_size;

  if (blk == 0u) {
    return NULL;
  }
  return g_img + blk * g_block_size + off;
}

static UINT32 raw_links(ext4_fs_t *fs, UINT32 ino) {
  const UINT8 *p = raw_inode(fs, ino);

  return p == NULL ? 0xFFFFFFFFu : (UINT32)rd16(p + 0x1A);
}

/* Name census through readdir: how many records carry `name`. A create path
 * that appends a record next to an existing one shows up here as 2. */
typedef struct {
  const char *want;
  UINT32      hits;
  UINT32      total;
} name_count_t;

static void count_cb(void *arg, UINT32 ino, const char *name) {
  name_count_t *c = (name_count_t *)arg;

  (void)ino;
  if (name == NULL) {
    return;
  }
  c->total++;
  if (c->want != NULL && strcmp(name, c->want) == 0) {
    c->hits++;
  }
}

static UINT32 names_in(ext4_fs_t *fs, UINT32 dir_ino, const char *want) {
  name_count_t c;

  c.want = want;
  c.hits = 0u;
  c.total = 0u;
  if (ext4_readdir(fs, dir_ino, count_cb, &c) != 0) {
    return 0xFFFFFFFFu;
  }
  return c.hits;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT64    bytes = 8ull * 1024ull * 1024ull;
  UINT32    root_ino;
  UINT32    file_ino;
  UINT32    dir_ino;
  UINT32    seen;
  UINT8     data[512];
  UINT8     back[512];
  UINT32    i;
  FILE     *f;
  char      longname[EXT4_NAME_MAX + 4];

  if (argc < 2) {
    fprintf(stderr, "usage: %s <out.img>\n", argv[0]);
    return 2;
  }
  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "link";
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
  g_block_size = fs.block_size;
  root_ino = fs.root_ino;

  for (i = 0u; i < sizeof(data); i++) {
    data[i] = (UINT8)(i * 7u + 3u);
  }
  file_ino = ext4_creat(&fs, root_ino, "a.txt");
  check("creat a.txt", file_ino != 0u);
  if (file_ino == 0u) {
    return 1;
  }
  check("write 512 bytes into a.txt",
        ext4_write(&fs, file_ino, 0u, data, sizeof(data)) == (INT64)sizeof(data));
  check("a.txt starts with one link", raw_links(&fs, file_ino) == 1u);

  /* 1. The second name lands on the same inode and the medium says two links. */
  /* A name appearing in a directory is a change to that directory: its own
   * ctime/mtime have to move, or nothing watching the directory (a file manager,
   * `make`, an inotify-style poll on timestamps) notices that an entry came or
   * went. The clock is advanced first so a stale record cannot pass by luck. */
  g_now = 1700001100ull;
  check("link a.txt -> b.txt", ext4_link(&fs, file_ino, root_ino, "b.txt") == 0);
  {
    const UINT8 *rp = raw_inode(&fs, root_ino);

    check("medium: root directory i_mtime followed the new name",
          rp != NULL && rd32(rp + 0x10) == (UINT32)g_now);
    check("medium: root directory i_ctime followed the new name",
          rp != NULL && rd32(rp + 0x0C) == (UINT32)g_now);
  }
  check("b.txt resolves to the same inode",
        ext4_lookup(&fs, root_ino, "b.txt") == file_ino);
  check("medium: i_links_count is 2", raw_links(&fs, file_ino) == 2u);
  {
    ext4_inode_t in;

    if (ext4_inode_read(&fs, file_ino, &in) == 0) {
      check("parsed inode agrees on two links", in.links == 2u);
      check("link moved the inode's ctime", in.ctime == (UINT32)g_now);
    } else {
      check("inode readable after link", 0);
    }
  }

  /* 2. The new name reads the same bytes, so the two names really share data. */
  seen = ext4_lookup(&fs, root_ino, "b.txt");
  memset(back, 0, sizeof(back));
  check("b.txt reads 512 bytes",
        seen == file_ino &&
            ext4_read(&fs, seen, 0u, back, sizeof(back)) == (INT64)sizeof(back));
  check("b.txt returns the bytes a.txt owns", memcmp(back, data, sizeof(data)) == 0);

  /* 3. A link in another directory is the same inode again. */
  dir_ino = ext4_mkdir(&fs, root_ino, "sub");
  check("mkdir sub", dir_ino != 0u);
  if (dir_ino != 0u) {
    g_now = 1700001200ull;
    check("link a.txt -> sub/c.txt",
          ext4_link(&fs, file_ino, dir_ino, "c.txt") == 0);
    check("sub/c.txt resolves to the same inode",
          ext4_lookup(&fs, dir_ino, "c.txt") == file_ino);
    check("medium: i_links_count is 3", raw_links(&fs, file_ino) == 3u);
    {
      const UINT8 *dp = raw_inode(&fs, dir_ino);

      check("medium: the directory that gained the name was stamped",
            dp != NULL && rd32(dp + 0x10) == (UINT32)g_now);
    }
  }

  /* 4. A name that is already taken is refused, and refused without a second
   * record: ext4 has one live record per name in a directory. */
  check("linking b.txt onto itself is refused",
        ext4_link(&fs, file_ino, root_ino, "b.txt") != 0);
  check("refused duplicate left one b.txt record",
        names_in(&fs, root_ino, "b.txt") == 1u);
  check("refused duplicate left the count at 3", raw_links(&fs, file_ino) == 3u);

  /* 5. A directory can never be hard linked: that is how a tree gets a cycle. */
  if (dir_ino != 0u) {
    check("linking a directory is refused",
          ext4_link(&fs, dir_ino, root_ino, "sub2") != 0);
    check("refused directory link left no name", names_in(&fs, root_ino, "sub2") == 0u);
    check("refused directory link left the directory at two links",
          raw_links(&fs, dir_ino) == 2u);
  }

  /* 6. Structure names, an empty name and an over-long name are all refused. */
  check("linking as .. is refused", ext4_link(&fs, file_ino, root_ino, "..") != 0);
  check("linking as . is refused", ext4_link(&fs, file_ino, root_ino, ".") != 0);
  check("linking under an empty name is refused",
        ext4_link(&fs, file_ino, root_ino, "") != 0);
  for (i = 0u; i < (UINT32)sizeof(longname) - 1u; i++) {
    longname[i] = 'n';
  }
  longname[sizeof(longname) - 1u] = '\0';
  check("linking under a name past EXT4_NAME_MAX is refused",
        ext4_link(&fs, file_ino, root_ino, longname) != 0);

  /* 7. The destination has to be a directory, not a file. */
  check("linking into a file is refused",
        ext4_link(&fs, file_ino, file_ino, "d.txt") != 0);

  /* Keep a copy of the volume while the link is still on it. The final image
   * below has every name removed again, so an outside tool (e2fsck, debugfs)
   * can only see "one inode, several names" in this snapshot. */
  if (ext4_sync(&fs) == 0) {
    char  side[512];
    FILE *sf;

    snprintf(side, sizeof(side), "%s.linked.img", argv[1]);
    sf = fopen(side, "wb");
    if (sf == NULL || fwrite(g_img, 1, (size_t)bytes, sf) != (size_t)bytes) {
      fprintf(stderr, "ext4 link: cannot write %s\n", side);
    } else {
      fprintf(stderr, "ext4 link: inode %u carries three names in %s\n",
              (unsigned)file_ino, side);
    }
    if (sf != NULL) {
      fclose(sf);
    }
  }

  /* 8. Removing one of several names keeps the data: the inode still has two
   * links, so unlink drops a count instead of truncating the file. */
  check("unlink b.txt", ext4_unlink(&fs, root_ino, "b.txt") == 0);
  check("medium: i_links_count back to 2", raw_links(&fs, file_ino) == 2u);
  check("b.txt is gone", ext4_lookup(&fs, root_ino, "b.txt") == 0u);
  {
    ext4_inode_t in;

    check("inode survived the unlink", ext4_inode_read(&fs, file_ino, &in) == 0);
    check("survivor still has its 512 bytes", in.size == sizeof(data));
  }
  memset(back, 0, sizeof(back));
  check("a.txt still reads after its second name went away",
        ext4_read(&fs, file_ino, 0u, back, sizeof(back)) == (INT64)sizeof(back) &&
            memcmp(back, data, sizeof(data)) == 0);

  /* 9. Name length is a real limit, not a clamp. A 255-byte name is legal and
   * has to round-trip; a 256-byte one has to be refused outright, because
   * clamping it to 255 puts a name on the volume the caller never asked for
   * (and two long names sharing a prefix then collide on one record). */
  {
    char   maxname[EXT4_NAME_MAX + 1u];
    char   over[EXT4_NAME_MAX + 2u];
    UINT32 max_ino;

    for (i = 0u; i < (UINT32)EXT4_NAME_MAX; i++) {
      maxname[i] = (char)('a' + (i % 26u));
    }
    maxname[EXT4_NAME_MAX] = '\0';
    max_ino = ext4_creat(&fs, root_ino, maxname);
    check("a 255-byte name is accepted", max_ino != 0u);
    check("the 255-byte name resolves", ext4_lookup(&fs, root_ino, maxname) == max_ino);
    if (max_ino != 0u) {
      check("unlink the 255-byte name", ext4_unlink(&fs, root_ino, maxname) == 0);
    }
    for (i = 0u; i < (UINT32)EXT4_NAME_MAX + 1u; i++) {
      over[i] = (char)('a' + (i % 26u));
    }
    over[EXT4_NAME_MAX + 1u] = '\0';
    check("creat refuses a 256-byte name", ext4_creat(&fs, root_ino, over) == 0u);
    check("mkdir refuses a 256-byte name", ext4_mkdir(&fs, root_ino, over) == 0u);
    over[EXT4_NAME_MAX] = '\0'; /* the name a clamp would have written */
    check("no truncated 255-byte record was left behind",
          ext4_lookup(&fs, root_ino, over) == 0u);
  }

  /* 10. A saturated count is refused instead of wrapping to 0 (fsck reads 0 as
   * an unlinked inode and would move the file to lost+found). */  {
    ext4_inode_t in;

    if (ext4_inode_read(&fs, file_ino, &in) == 0) {
      in.links = 0xFFFFu;
      check("force i_links_count to 0xFFFF",
            ext4_inode_write(&fs, file_ino, &in) == 0);
      check("linking at 0xFFFF is refused",
            ext4_link(&fs, file_ino, root_ino, "saturated.txt") != 0);
      check("refused saturation left no name",
            names_in(&fs, root_ino, "saturated.txt") == 0u);
      check("medium: i_links_count stayed 0xFFFF", raw_links(&fs, file_ino) == 0xFFFFu);
      in.links = 2u;
      check("restore i_links_count", ext4_inode_write(&fs, file_ino, &in) == 0);
    } else {
      check("inode readable before saturation test", 0);
    }
  }

  /* 10. The last name going away still releases everything. */
  if (dir_ino != 0u) {
    check("unlink sub/c.txt", ext4_unlink(&fs, dir_ino, "c.txt") == 0);
  }
  check("unlink a.txt", ext4_unlink(&fs, root_ino, "a.txt") == 0);
  check("last unlink released the inode", raw_links(&fs, file_ino) == 0u);

  if (ext4_sync(&fs) != 0) {
    fprintf(stderr, "SYNC FAILED\n");
    return 1;
  }
  ext4_unmount(&fs);

  f = fopen(argv[1], "wb");
  if (f == NULL || fwrite(g_img, 1, (size_t)bytes, f) != (size_t)bytes) {
    perror(argv[1]);
    return 2;
  }
  fclose(f);
  fprintf(stderr, "ext4 link: ino root=%u file=%u dir=%u\n", (unsigned)root_ino,
          (unsigned)file_ino, (unsigned)dir_ino);
  fprintf(stderr, "ext4 link: %u checks, %u failures\n", (unsigned)g_checks,
          (unsigned)g_fails);
  return g_fails == 0u ? 0 : 1;
}
