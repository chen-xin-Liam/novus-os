/**
 * Novus OS - ext4 inode timestamps (host).
 *
 * The driver used to write every inode with i_atime/i_ctime/i_mtime/i_dtime
 * left at zero: a file created by Novus OS read back as 1970-01-01 on any
 * other OS that mounted the volume, and a released inode carried i_dtime = 0
 * so nothing could tell it from one whose delete was half done. This test
 * formats a volume with our own formatter, drives the write paths, and reads
 * the raw inode records straight out of the image (not through the driver's
 * own parser) to prove which fields landed where.
 *
 * The clock is supplied by this file: the driver's rtc_unix() is a weak
 * reference, so the definition below is the one that answers.
 *
 * Usage: ext4-times-selftest <out.img>
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8  *g_img;
static UINT64  g_sectors;
static UINT64  g_block_size;
static blkdev_t g_dev;

static UINT64 g_now = 1700000000ull; /* the fake wall clock */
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

/* The driver's weak clock reference resolves to this. */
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

/* ---- checks ------------------------------------------------------------- */

static void check(const char *what, int ok) {
  g_checks++;
  if (!ok) {
    g_fails++;
    fprintf(stderr, "FAIL %s\n", what);
  } else {
    fprintf(stderr, "ok   %s\n", what);
  }
}

static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT16 rd16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

/* An inode with the extents flag has to keep a well-formed, zero-entry header
 * where the block map used to be. Zeroing i_block outright leaves the flag
 * claiming a tree over 60 bytes of zeros, which e2fsck reports as a corrupt
 * extent header. */
static int extent_header_empty(const UINT8 *p) {
  return rd16(p + 0x28) == 0xF30Au && rd16(p + 0x2A) == 0u &&
         rd16(p + 0x2C) == 4u && rd16(p + 0x2E) == 0u;
}

static UINT32 flags_of(const UINT8 *p) {
  return rd32(p + 0x20);
}

/* The inode record as it sits on the medium, found the way another OS would
 * find it: the inode table block from the group descriptor, plus the slot
 * offset inside it. Deliberately not ext4_inode_read(). */
static const UINT8 *raw_inode(ext4_fs_t *fs, UINT32 ino) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT64 off = (UINT64)((ino - 1u) % fs->inodes_per_group) * fs->inode_size;

  if (blk == 0u) {
    return NULL;
  }
  return g_img + blk * g_block_size + off;
}

static int inode_ok(ext4_fs_t *fs, UINT32 ino, const char *what,
                    UINT32 want_ctime, UINT32 want_mtime, UINT32 want_dtime) {
  const UINT8 *p = raw_inode(fs, ino);
  char         name[96];
  int          all = 1;

  if (p == NULL) {
    g_checks++;
    g_fails++;
    fprintf(stderr, "FAIL %s: no inode %u\n", what, (unsigned)ino);
    return 0;
  }
  snprintf(name, sizeof(name), "%s: raw i_ctime", what);
  check(name, rd32(p + 0x0C) == want_ctime);
  all = all && (rd32(p + 0x0C) == want_ctime);
  snprintf(name, sizeof(name), "%s: raw i_mtime", what);
  check(name, rd32(p + 0x10) == want_mtime);
  all = all && (rd32(p + 0x10) == want_mtime);
  snprintf(name, sizeof(name), "%s: raw i_dtime", what);
  check(name, rd32(p + 0x14) == want_dtime);
  all = all && (rd32(p + 0x14) == want_dtime);
  return all;
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  UINT64    bytes = 8ull * 1024ull * 1024ull;
  UINT32    file_ino;
  UINT32    dir_ino;
  UINT32    root_ino;
  UINT32    born;
  UINT8     data[512];
  UINT32    i;
  const UINT8 *p;
  FILE     *f;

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
  g_dev.name = "times";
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

  /* 1. A new file carries the clock in all three times, and no delete stamp. */
  born = (UINT32)g_now;
  file_ino = ext4_creat(&fs, root_ino, "clock.txt");
  check("creat returned an inode", file_ino != 0u);
  if (file_ino == 0u) {
    return 1;
  }
  {
    ext4_inode_t in;

    if (ext4_inode_read(&fs, file_ino, &in) == 0) {
      check("creat: i_ctime in the parsed inode", in.ctime == born);
      check("creat: i_mtime in the parsed inode", in.mtime == born);
      check("creat: i_atime in the parsed inode", in.atime == born);
      check("creat: i_crtime in the parsed inode", in.crtime == born);
    } else {
      check("creat: inode readable", 0);
    }
  }
  (void)inode_ok(&fs, file_ino, "creat", born, born, 0u);
  /* The birth time is one of the extra fields (0x90). It used to be left at
   * zero by every path in this driver, so statx()/`ls --time=birth` on another
   * OS answered "no birth time" for a file Novus OS had just made. */
  p = raw_inode(&fs, file_ino);
  check("creat: raw i_crtime is the creation time",
        p != NULL && rd32(p + 0x90) == born);

  /* 2. Writing the file moves ctime and mtime, not atime. */
  g_now = 1700000100ull;
  for (i = 0u; i < sizeof(data); i++) {
    data[i] = (UINT8)(i * 13u + 1u);
  }
  check("write of 512 bytes", ext4_write(&fs, file_ino, 0u, data, 512u) == 512);
  check("write: i_ctime and i_mtime are the new time",
        inode_ok(&fs, file_ino, "write", (UINT32)g_now, (UINT32)g_now, 0u));
  p = raw_inode(&fs, file_ino);
  check("write: i_atime left alone", p != NULL && rd32(p + 0x08) == born);
  /* Writing moves ctime/mtime, never the birth time. */
  check("write: i_crtime still the creation time",
        p != NULL && rd32(p + 0x90) == born);

  /* 3. A write that changes nothing still must not stamp a delete time, and a
   * second write later in the session moves mtime again. */
  g_now = 1700000300ull;
  check("second write", ext4_write(&fs, file_ino, 512u, data, 512u) == 512);
  check("second write: i_mtime follows the clock",
        inode_ok(&fs, file_ino, "second write", (UINT32)g_now,
                 (UINT32)g_now, 0u));

  /* 4. A new directory: its own times, plus the parent's mtime (a name
   * appeared in it). */
  g_now = 1700000400ull;
  dir_ino = ext4_mkdir(&fs, root_ino, "stamped");
  check("mkdir returned an inode", dir_ino != 0u);
  if (dir_ino != 0u) {
    (void)inode_ok(&fs, dir_ino, "mkdir", (UINT32)g_now, (UINT32)g_now, 0u);
  }
  p = raw_inode(&fs, root_ino);
  check("mkdir: parent i_mtime moved with the new name",
        p != NULL && rd32(p + 0x10) == (UINT32)g_now);
  if (dir_ino != 0u) {
    /* A directory gets the same extra-field budget as a file, so its birth
     * time has somewhere to live: without i_extra_isize the record says "no
     * extra fields" and i_crtime would sit in an area it declares unused. */
    p = raw_inode(&fs, dir_ino);
    check("mkdir: i_extra_isize covers the extra fields",
          p != NULL && rd16(p + 0x80) == 32u);
    check("mkdir: raw i_crtime is the creation time",
          p != NULL && rd32(p + 0x90) == (UINT32)g_now);
  }

  /* 5. Writing an inode back unchanged has to leave the stamps alone: the
   * record is patched in place, so a field this struct does not carry would
   * be zeroed by every later write. */
  {
    ext4_inode_t in;

    if (ext4_inode_read(&fs, file_ino, &in) == 0 &&
        ext4_inode_write(&fs, file_ino, &in) == 0) {
      check("read-modify-write keeps ictime/imtime",
            inode_ok(&fs, file_ino, "rewrite", in.ctime, in.mtime, in.dtime));
    } else {
      check("read-modify-write of the inode", 0);
    }
  }

  /* 6. Truncating the file moves ctime/mtime and leaves dtime at zero: the
   * inode still owns a name. The record also has to stay a legal ext4 inode:
   * with the extents flag set, "no blocks" is a zero-entry extent header, not
   * a wiped i_block (e2fsck: "has corrupt extent header"). */
  g_now = 1700000500ull;
  check("truncate to zero", ext4_inode_truncate(&fs, file_ino) == 0);
  check("truncate: i_ctime and i_mtime moved",
        inode_ok(&fs, file_ino, "truncate", (UINT32)g_now, (UINT32)g_now, 0u));
  p = raw_inode(&fs, file_ino);
  check("truncate: extent header kept, zero entries",
        p != NULL && (flags_of(p) & 0x00080000u) != 0u &&
            extent_header_empty(p));
  check("truncate: i_crtime survives", p != NULL && rd32(p + 0x90) == born);

  /* 7. Deleting it records i_dtime, drops the link count to zero (a released
   * inode that still claims a link is "in use, but has dtime set" to e2fsck),
   * and the record on the medium says when. */
  g_now = 1700000600ull;
  check("unlink", ext4_unlink(&fs, root_ino, "clock.txt") == 0);
  p = raw_inode(&fs, file_ino);
  check("unlink: raw i_dtime is the delete time",
        p != NULL && rd32(p + 0x14) == (UINT32)g_now);
  check("unlink: raw i_links_count is zero", p != NULL && rd16(p + 0x1A) == 0u);
  check("unlink: extent header still legal",
        p != NULL && extent_header_empty(p));
  /* A released record keeps its birth time until the inode is handed out again:
   * that is what lets a recovery tool say when the deleted file was made. */
  check("unlink: i_crtime still the creation time",
        p != NULL && rd32(p + 0x90) == born);

  /* Keep a snapshot of that moment. The next create reuses the inode, so an
   * outside tool (debugfs) can only see i_dtime on the medium in this copy. */
  if (ext4_sync(&fs) == 0) {
    char side[512];
    FILE *sf;

    snprintf(side, sizeof(side), "%s.unlink.img", argv[1]);
    sf = fopen(side, "wb");
    if (sf == NULL || fwrite(g_img, 1, (size_t)bytes, sf) != (size_t)bytes) {
      fprintf(stderr, "ext4 times: cannot write %s\n", side);
    } else {
      fprintf(stderr, "ext4 times: freed inode %u in %s\n", (unsigned)file_ino,
              side);
    }
    if (sf != NULL) {
      fclose(sf);
    }
  }

  /* 8. A volume with no clock: nothing is stamped, and the create still
   * works. Claiming 1970 would be worse than saying nothing. */
  g_now = 0ull;
  {
    UINT32 ino = ext4_creat(&fs, root_ino, "noclk.txt");

    check("create without a clock", ino != 0u);
    if (ino != 0u) {
      p = raw_inode(&fs, ino);
      check("no clock: times stay zero",
            p != NULL && rd32(p + 0x0C) == 0u && rd32(p + 0x10) == 0u);
      check("no clock: i_crtime stays zero",
            p != NULL && rd32(p + 0x90) == 0u);
    }
  }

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
  fprintf(stderr,
          "ext4 times: ino root=%u clock.txt=%u stamped=%u; clock %u..%u\n",
          (unsigned)root_ino, (unsigned)file_ino, (unsigned)dir_ino, born,
          (UINT32)1700000600u);
  fprintf(stderr, "ext4 times: %u checks, %u failures\n", (unsigned)g_checks,
          (unsigned)g_fails);
  return g_fails == 0u ? 0 : 1;
}
