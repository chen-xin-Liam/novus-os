/**
 * Novus OS - ext4 metadata_csum image test (host).
 *
 * Mounts a real ext4 image made by mkfs.ext4 (which turns metadata_csum on by
 * default), creates a file, writes it, makes and removes another, and writes
 * the result back out. The caller then runs `e2fsck -fn` on the copy: the
 * checksums - superblock, both bitmaps, every group descriptor and every inode
 * this touched - have to verify, or e2fsck reports them as corrupt metadata.
 *
 * Usage: ext4-image-csum-selftest <in.img> <out.img>
 */

#include <stdio.h>
#include <stdlib.h>


#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8 *g_img;
static UINT64 g_sectors;
static blkdev_t g_dev;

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

static void list_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  fprintf(stderr, "  %u %s\n", (unsigned)ino, name);
}

int main(int argc, char **argv) {
  FILE    *f;
  long     size;
  ext4_fs_t fs;
  UINT8    pattern[5000];
  UINT32   a, b, d, c;
  UINT32   i;
  int      rc = 0;

  if (argc < 3) {
    fprintf(stderr, "usage: %s <in.img> <out.img>\n", argv[0]);
    return 2;
  }
  f = fopen(argv[1], "rb");
  if (f == NULL) {
    perror(argv[1]);
    return 2;
  }
  fseek(f, 0, SEEK_END);
  size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0 || (size % 512) != 0) {
    fprintf(stderr, "bad image size %ld\n", size);
    return 2;
  }
  g_img = (UINT8 *)malloc((size_t)size);
  if (g_img == NULL || fread(g_img, 1, (size_t)size, f) != (size_t)size) {
    fprintf(stderr, "read failed\n");
    return 2;
  }
  fclose(f);
  g_sectors = (UINT64)size / 512u;

  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "img";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = img_read;
  g_dev.write = img_write;

  if (ext4_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "MOUNT FAILED\n");
    return 1;
  }
  fprintf(stderr, "mounted: %u byte blocks, %u groups, desc %u, csum %u\n",
          (unsigned)fs.block_size, (unsigned)fs.group_count,
          (unsigned)fs.desc_size, (unsigned)fs.metadata_csum);
  if (fs.metadata_csum == 0u) {
    fprintf(stderr, "image has no metadata_csum: plain-write regression\n");
  }
  if (fs.read_only != 0u) {
    fprintf(stderr, "volume mounted read-only; writes cannot be tested\n");
    return 1;
  }

  fprintf(stderr, "root before:\n");
  (void)ext4_readdir(&fs, fs.root_ino, list_cb, NULL);

  for (i = 0u; i < sizeof(pattern); i++) {
    pattern[i] = (UINT8)(i * 7u + 3u);
  }

  a = ext4_creat(&fs, fs.root_ino, "csum-a.txt");
  if (a == 0u) {
    fprintf(stderr, "FAIL creat a\n");
    rc = 1;
  } else if (ext4_write(&fs, a, 0u, pattern, sizeof(pattern)) !=
             (int)sizeof(pattern)) {
    fprintf(stderr, "FAIL write a\n");
    rc = 1;
  }

  b = ext4_creat(&fs, fs.root_ino, "csum-b.txt");
  if (b == 0u) {
    fprintf(stderr, "FAIL creat b\n");
    rc = 1;
  } else if (ext4_unlink(&fs, fs.root_ino, "csum-b.txt") != 0) {
    fprintf(stderr, "FAIL unlink b\n");
    rc = 1;
  }

  d = ext4_mkdir(&fs, fs.root_ino, "csum-dir");
  if (d == 0u) {
    fprintf(stderr, "FAIL mkdir\n");
    rc = 1;
  }

  /* Enough entries to grow csum-dir past one block: every new directory
   * block gets its own checksum tail, and a stale tail there would cost the
   * whole directory. */
  if (d != 0u) {
    UINT32 k;

    for (k = 0u; k < 60u; k++) {
      char nm[16];
      UINT32 f2;

      nm[0] = 'f';
      nm[1] = (char)('0' + (k / 10u) % 10u);
      nm[2] = (char)('0' + k % 10u);
      nm[3] = '\0';
      f2 = ext4_creat(&fs, d, nm);
      if (f2 == 0u || ext4_write(&fs, f2, 0u, pattern, 10u) != 10) {
        fprintf(stderr, "FAIL creat/write %s\n", nm);
        rc = 1;
        break;
      }
    }
  }

  c = ext4_creat(&fs, fs.root_ino, "csum-c.txt");
  if (c == 0u) {
    fprintf(stderr, "FAIL creat c\n");
    rc = 1;
  } else if (ext4_write(&fs, c, 0u, pattern, 200u) != 200) {
    fprintf(stderr, "FAIL write c\n");
    rc = 1;
  }

  if (a != 0u) {
    fprintf(stderr, "created a=%u b=%u d=%u c=%u\n", (unsigned)a,
            (unsigned)b, (unsigned)d, (unsigned)c);
  }
  fprintf(stderr, "root after:\n");
  (void)ext4_readdir(&fs, fs.root_ino, list_cb, NULL);

  if (ext4_sync(&fs) != 0) {
    fprintf(stderr, "FAIL sync\n");
    rc = 1;
  }
  ext4_unmount(&fs);

  f = fopen(argv[2], "wb");
  if (f == NULL || fwrite(g_img, 1, (size_t)size, f) != (size_t)size) {
    fprintf(stderr, "write out failed\n");
    return 2;
  }
  fclose(f);
  fprintf(stderr, "wrote %s\n", argv[2]);
  return rc;
}

/* mount.c also carries the in-kernel self test, which wants a ramdisk and a
 * formatter. This harness has neither; the symbols only need to exist. */
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }
int ext4_format(ext4_fs_t *fs, blkdev_t *dev, UINT64 bytes) {
  (void)fs; (void)dev; (void)bytes;
  return -1;
}
