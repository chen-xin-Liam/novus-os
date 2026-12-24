/**
 * Novus OS - NTFS built-in regression test.
 */

#include "kernel.h"
#include "novus/block.h"
#include "ntfs.h"

#define NTFS_TEST_BYTES (4u * 1024u * 1024u)

typedef struct {
  const char *want;
  int         seen;
} ntf_ls_ctx_t;

static void ntf_pick(void *arg, UINT32 ino, const char *name) {
  ntf_ls_ctx_t *c = (ntf_ls_ctx_t *)arg;
  UINT32        i = 0u;

  (void)ino;
  while (c->want[i] != '\0' && name[i] != '\0' && c->want[i] == name[i]) {
    i++;
  }
  if (c->want[i] == '\0' && name[i] == '\0') {
    c->seen = 1;
  }
}

int ntfs_selftest(void) {
  blkdev_t  *dev;
  ntfs_fs_t  fs;
  UINT8      pattern[64];
  UINT8      back[64];
  UINT32     f, d, i;
  int        ok = 1;

  dev = blkdev_ramdisk_init(NTFS_TEST_BYTES);
  if (dev == NULL) {
    kputs("[NTFS] selftest FAIL (ramdisk)\n");
    return -1;
  }
  if (ntfs_format(&fs, dev, NTFS_TEST_BYTES) != 0) {
    kputs("[NTFS] selftest FAIL (format)\n");
    return -1;
  }
  if (ntfs_mount(&fs, dev) != 0) {
    kputs("[NTFS] selftest FAIL (mount)\n");
    return -1;
  }
  for (i = 0u; i < sizeof(pattern); i++) {
    pattern[i] = (UINT8)(i * 13u + 5u);
  }

  f = ntfs_creat(&fs, fs.root_record, "persist.txt");
  if (f == 0u) {
    kputs("[NTFS] selftest FAIL (creat)\n");
    ok = 0;
    goto done;
  }
  if (ntfs_data_write(&fs, f, 0u, pattern, sizeof(pattern)) !=
      (int)sizeof(pattern)) {
    kputs("[NTFS] selftest FAIL (write)\n");
    ok = 0;
    goto done;
  }
  if (ntfs_data_read(&fs, f, 0u, back, sizeof(back)) != (int)sizeof(back) ||
      memcmp(back, pattern, sizeof(back)) != 0) {
    kputs("[NTFS] selftest FAIL (read back)\n");
    ok = 0;
    goto done;
  }
  d = ntfs_mkdir(&fs, fs.root_record, "ntfsdir");
  if (d == 0u) {
    kputs("[NTFS] selftest FAIL (mkdir)\n");
    ok = 0;
    goto done;
  }
  if (ntfs_lookup(&fs, fs.root_record, "persist.txt") != f ||
      ntfs_lookup(&fs, fs.root_record, "ntfsdir") != d) {
    kputs("[NTFS] selftest FAIL (lookup)\n");
    ok = 0;
    goto done;
  }
  {
    ntf_ls_ctx_t c;
    c.want = "persist.txt";
    c.seen = 0;
    if (ntfs_readdir(&fs, fs.root_record, ntf_pick, &c) != 0 || c.seen == 0) {
      kputs("[NTFS] selftest FAIL (readdir)\n");
      ok = 0;
      goto done;
    }
  }
  if (ntfs_unlink(&fs, fs.root_record, "persist.txt") != 0) {
    kputs("[NTFS] selftest FAIL (unlink)\n");
    ok = 0;
    goto done;
  }
  ntfs_unmount(&fs);

  if (ntfs_mount(&fs, dev) != 0) {
    kputs("[NTFS] selftest FAIL (remount)\n");
    return -1;
  }
  if (ntfs_lookup(&fs, fs.root_record, "persist.txt") != 0u) {
    kputs("[NTFS] selftest FAIL (unlink not persisted)\n");
    ok = 0;
  }
  if (ntfs_lookup(&fs, fs.root_record, "ntfsdir") != d) {
    kputs("[NTFS] selftest FAIL (dir lost)\n");
    ok = 0;
  }

done:
  ntfs_unmount(&fs);
  if (ok) {
    kputs("[NTFS] selftest: PASS\n");
    return 0;
  }
  return -1;
}
