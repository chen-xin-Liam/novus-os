/* Host-side check for NTFS rename.
 *
 * A record names its parent in its own unnamed $FILE_NAME attribute, and a
 * directory also carries "." and ".." entries inside its index. Rename used to
 * move only the directory entry in the old parent and add one in the new
 * parent, so after any cross-parent rename:
 *
 *   - the record still named the old parent, and ".." is resolved from that
 *     field, so climbing out of the moved directory landed on a parent that no
 *     longer listed it (or on nothing at all);
 *   - the moved directory's own ".." entry still named the old parent, so a
 *     listing showed the wrong parent;
 *   - the record still carried the old name, which is what a consistency check
 *     and any record-level reader see;
 *   - and there was no loop check, so a directory could be moved under one of
 *     its own children, after which every ".." walk from inside it either spun
 *     or left the tree.
 *
 * These checks run on a volume the driver's own formatter made, so the
 * expectations are the driver's own, not a fixture written by the test.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntfs_int.h"

#define TOTAL_SECTORS 16384u /* 8 MiB */
#define SECTOR        512u

static UINT8     image[TOTAL_SECTORS * SECTOR];
static ntfs_fs_t fs;
static UINT32    checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ---- kernel stubs ----------------------------------------------------- */

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }
void kputs_dec(UINT64 v) { (void)v; }

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(buf, image + sector * SECTOR, (size_t)count * SECTOR);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  memcpy(image + sector * SECTOR, buf, (size_t)count * SECTOR);
  return 0;
}

/* ---- record probes ---------------------------------------------------- */

typedef struct {
  UINT32 parent;
  UINT8  is_dir;
  UINT32 name_chars;
  char   name[NTFS_NAME_MAX + 1];
  UINT64 size;
} fname_t;

/* Decode the record's own unnamed $FILE_NAME: the parent it names, its name,
 * and the size it carries. Everything here is ASCII in this test. */
static int fname_info(ntfs_fs_t *fs, UINT32 rec, fname_t *out) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 off;
  UINT32 used;
  UINT32 i;

  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  off = ntf_rec_attr_off(buf);
  used = ntf_le32(buf + 0x18);
  if (used > NTFS_RECORD_SIZE) {
    return -1;
  }
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + off);
    UINT32 len = ntf_le32(buf + off + 4);
    UINT32 voff;
    UINT32 vlen;

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_FILE_NAME && buf[off + 9] == 0u) {
      voff = off + ntf_le16(buf + off + 0x14);
      vlen = ntf_le32(buf + off + 0x10);
      if (vlen < 0x42u || voff < off + NTFS_ATTR_HDR ||
          vlen > NTFS_RECORD_SIZE - voff) {
        return -1;
      }
      out->parent = (UINT32)ntf_le64(buf + voff);
      out->size = ntf_le64(buf + voff + 0x28);
      out->is_dir = (UINT8)((ntf_le32(buf + voff + 0x38) & 0x10u) ? 1u : 0u);
      out->name_chars = buf[voff + 0x40];
      if (out->name_chars > NTFS_NAME_MAX) {
        return -1;
      }
      for (i = 0u; i < out->name_chars; i++) {
        out->name[i] = (char)buf[voff + 0x42 + i * 2u];
      }
      out->name[out->name_chars] = '\0';
      return 0;
    }
    off += len;
  }
  return -1;
}

typedef struct {
  UINT32 n;
  char   names[16][32];
  UINT32 inos[16];
} listing_t;

static void listing_cb(void *arg, UINT32 ino, const char *name) {
  listing_t *l = (listing_t *)arg;
  size_t n;

  if (l->n >= 16u || name == NULL) {
    return;
  }
  n = strlen(name);
  if (n >= sizeof(l->names[0])) {
    n = sizeof(l->names[0]) - 1u;
  }
  memcpy(l->names[l->n], name, n);
  l->names[l->n][n] = '\0';
  l->inos[l->n] = ino;
  l->n++;
}

static UINT32 listing_ino(const listing_t *l, const char *name) {
  UINT32 i;

  for (i = 0u; i < l->n; i++) {
    if (strcmp(l->names[i], name) == 0) {
      return l->inos[i];
    }
  }
  return 0u;
}

/* Clusters the volume bitmap still reports free. */
static UINT64 free_clusters(void) {
  UINT64 n = 0u;
  UINT64 i;
  UINT8  b = 0u;

  for (i = 0u; i < fs.cluster_count; i++) {
    if ((i % 8u) == 0u) {
      if (ntf_run_read(&fs, fs.bmp_runs, fs.bmp_n_runs, i / 8u, &b, 1u) != 0) {
        return ~(UINT64)0u;
      }
    }
    if (((b >> (i % 8u)) & 1u) == 0u) {
      n++;
    }
  }
  return n;
}

/* A record slot whose in-use flag is clear. */
static int record_is_free(UINT32 rec) {
  UINT8 buf[NTFS_RECORD_SIZE];

  if (ntfs_record_read(&fs, rec, buf) != 0) {
    return 0;
  }
  return (ntf_le16(buf + 0x16) & NTFS_REC_IN_USE) == 0u;
}

int main(void) {
  blkdev_t dev;
  fname_t  fi;
  listing_t ls;
  UINT64   size = 0u;
  UINT8    data[8];
  UINT32   f, a, b, c, d, kid, taken, g;
  UINT32   rep, src, dst, srcd, nkid, full, u, big;
  UINT64   big0, big1, big2;

  memset(&dev, 0, sizeof(dev));
  CHECK(ntfs_format(&fs, &dev, (UINT64)TOTAL_SECTORS * SECTOR) == 0);
  CHECK(ntfs_mount(&fs, &dev) == 0);

  /* ---- 1. same-directory rename: the record's own name follows -------- */
  f = ntfs_create_with_data(&fs, fs.root_record, "old.txt",
                            (const UINT8 *)"abcde", 5u);
  CHECK(f != 0u);
  CHECK(fname_info(&fs, f, &fi) == 0);
  CHECK(fi.parent == fs.root_record);
  CHECK(strcmp(fi.name, "old.txt") == 0);

  CHECK(ntfs_rename(&fs, fs.root_record, "old.txt", fs.root_record,
                    "new.txt") == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "new.txt") == f);
  CHECK(ntfs_lookup(&fs, fs.root_record, "old.txt") == 0u);
  CHECK(fname_info(&fs, f, &fi) == 0);
  CHECK(strcmp(fi.name, "new.txt") == 0); /* the old code left "old.txt" */
  CHECK(fi.parent == fs.root_record);
  CHECK(fi.size == 5u);
  memset(data, 0, sizeof(data));
  CHECK(ntfs_data_size(&fs, f, &size) == 0);
  CHECK(size == 5u);
  CHECK(ntfs_data_read(&fs, f, 0u, data, 5u) == 5);
  CHECK(memcmp(data, "abcde", 5u) == 0);

  /* Renaming to the exact same name is a no-op: no index or record write. */
  CHECK(ntfs_rename(&fs, fs.root_record, "new.txt", fs.root_record,
                    "new.txt") == 0);
  CHECK(fname_info(&fs, f, &fi) == 0);
  CHECK(strcmp(fi.name, "new.txt") == 0);

  /* A case-only rename is a real rename. The index collation folds case, so
   * this used to compare equal to the old name and return success without
   * touching the record: the stored name kept its old case forever. */
  CHECK(ntfs_rename(&fs, fs.root_record, "new.txt", fs.root_record,
                    "NEW.TXT") == 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "new.txt") == f);
  CHECK(ntfs_lookup(&fs, fs.root_record, "NEW.TXT") == f);
  CHECK(fname_info(&fs, f, &fi) == 0);
  CHECK(strcmp(fi.name, "NEW.TXT") == 0); /* the old code left "new.txt" */
  CHECK(fi.parent == fs.root_record);
  CHECK(fi.size == 5u);
  memset(&ls, 0, sizeof(ls));
  CHECK(ntfs_readdir(&fs, fs.root_record, listing_cb, &ls) == 0);
  CHECK(listing_ino(&ls, "NEW.TXT") == f);

  /* ---- 2. cross-parent move of a directory: parent and ".." follow ---- */
  a = ntfs_mkdir(&fs, fs.root_record, "a");
  b = ntfs_mkdir(&fs, a, "b");
  c = ntfs_mkdir(&fs, fs.root_record, "c");
  CHECK(a != 0u);
  CHECK(b != 0u);
  CHECK(c != 0u);
  kid = ntfs_create_with_data(&fs, b, "kid.txt", (const UINT8 *)"hello", 5u);
  CHECK(kid != 0u);
  CHECK(ntfs_lookup(&fs, b, "..") == a);
  CHECK(ntfs_lookup(&fs, b, ".") == b);

  CHECK(ntfs_rename(&fs, a, "b", c, "moved") == 0);
  CHECK(ntfs_lookup(&fs, c, "moved") == b);
  CHECK(ntfs_lookup(&fs, a, "b") == 0u);
  CHECK(ntfs_lookup(&fs, b, "..") == c); /* the old code answered `a` */
  CHECK(ntfs_lookup(&fs, b, ".") == b);
  CHECK(fname_info(&fs, b, &fi) == 0);
  CHECK(fi.parent == c);
  CHECK(strcmp(fi.name, "moved") == 0);
  CHECK(fi.is_dir == 1u);

  memset(&ls, 0, sizeof(ls));
  CHECK(ntfs_readdir(&fs, b, listing_cb, &ls) == 0);
  CHECK(listing_ino(&ls, ".") == b);
  CHECK(listing_ino(&ls, "..") == c); /* the old code listed the old parent */
  CHECK(listing_ino(&ls, "kid.txt") == kid);
  CHECK(ls.n == 3u);

  CHECK(ntfs_lookup(&fs, b, "kid.txt") == kid);
  CHECK(ntfs_lookup(&fs, kid, "..") == b); /* the child never moved */
  CHECK(ntfs_lookup(&fs, c, "..") == fs.root_record);
  CHECK(ntfs_lookup(&fs, fs.root_record, "a") == a);
  CHECK(ntfs_lookup(&fs, fs.root_record, "c") == c);

  /* ---- 3. a directory cannot be moved into itself or its subtree ------ */
  d = ntfs_mkdir(&fs, b, "d");
  CHECK(d != 0u);
  CHECK(ntfs_rename(&fs, c, "moved", b, "loop") != 0); /* into itself */
  CHECK(ntfs_lookup(&fs, c, "moved") == b);
  CHECK(ntfs_lookup(&fs, b, "loop") == 0u);
  CHECK(ntfs_rename(&fs, c, "moved", d, "loop") != 0); /* into its child */
  CHECK(ntfs_lookup(&fs, d, "loop") == 0u);
  CHECK(fname_info(&fs, b, &fi) == 0);
  CHECK(fi.parent == c);
  CHECK(strcmp(fi.name, "moved") == 0);
  CHECK(ntfs_lookup(&fs, b, "..") == c);
  CHECK(ntfs_lookup(&fs, d, "..") == b);
  CHECK(ntfs_rename(&fs, fs.root_record, "a", a, "innermost") != 0);
  CHECK(ntfs_lookup(&fs, fs.root_record, "a") == a);
  CHECK(ntfs_lookup(&fs, a, "..") == fs.root_record);

  /* ---- 4. "." and ".." are not names rename may touch ----------------- */
  CHECK(ntfs_rename(&fs, b, ".", c, "zz") != 0);
  CHECK(ntfs_rename(&fs, b, "..", c, "zz") != 0);
  CHECK(ntfs_lookup(&fs, c, "zz") == 0u);
  CHECK(ntfs_lookup(&fs, b, "..") == c);
  CHECK(ntfs_lookup(&fs, b, ".") == b);

  /* ---- 5. an occupied target name is replaced (POSIX rename) ---------- */
  /* Rename used to refuse any occupied target, so `mv a b` with b present
   * failed, and every "write a temp file, then move it into place" pattern
   * (novu's own update apply, editors) could not work. */
  taken = ntfs_create_with_data(&fs, c, "taken.txt",
                                (const UINT8 *)"aaaa", 4u);
  CHECK(taken != 0u);
  rep = ntfs_create_with_data(&fs, c, "rep.txt", (const UINT8 *)"bbbbbb", 6u);
  CHECK(rep != 0u);
  CHECK(ntfs_rename(&fs, c, "rep.txt", c, "taken.txt") == 0);
  CHECK(ntfs_lookup(&fs, c, "rep.txt") == 0u);
  CHECK(ntfs_lookup(&fs, c, "taken.txt") == rep); /* the source took the name */
  CHECK(record_is_free(taken));                   /* the old record is gone */
  CHECK(fname_info(&fs, rep, &fi) == 0);
  CHECK(strcmp(fi.name, "taken.txt") == 0);
  CHECK(fi.parent == c);
  CHECK(fi.size == 6u);
  memset(data, 0, sizeof(data));
  CHECK(ntfs_data_read(&fs, rep, 0u, data, 6u) == 6);
  CHECK(memcmp(data, "bbbbbb", 6u) == 0);

  /* The same replace across directories: the source moves in from "a". */
  u = ntfs_create_with_data(&fs, a, "src2.txt", (const UINT8 *)"hello", 5u);
  CHECK(u != 0u);
  CHECK(ntfs_rename(&fs, a, "src2.txt", c, "taken.txt") == 0);
  CHECK(ntfs_lookup(&fs, a, "src2.txt") == 0u);
  CHECK(ntfs_lookup(&fs, c, "taken.txt") == u);
  CHECK(record_is_free(rep));
  CHECK(fname_info(&fs, u, &fi) == 0);
  CHECK(fi.parent == c);
  CHECK(strcmp(fi.name, "taken.txt") == 0);
  CHECK(fi.size == 5u);
  memset(data, 0, sizeof(data));
  CHECK(ntfs_data_read(&fs, u, 0u, data, 5u) == 5);
  CHECK(memcmp(data, "hello", 5u) == 0);

  /* The replaced file's clusters go back to the bitmap. */
  big0 = free_clusters();
  CHECK(big0 > 100u);
  big = ntfs_create_with_data(&fs, c, "big_old.bin",
                              (const UINT8 *)"0123456789abcdef", 16u);
  CHECK(big != 0u);
  CHECK(ntfs_data_write(&fs, big, 4000u, (const UINT8 *)"z", 1u) == 1);
  big1 = free_clusters();
  CHECK(big1 + 1u == big0); /* the target owns one cluster now */
  src = ntfs_create_with_data(&fs, c, "big_new.bin", (const UINT8 *)"q", 1u);
  CHECK(src != 0u);
  CHECK(ntfs_rename(&fs, c, "big_new.bin", c, "big_old.bin") == 0);
  CHECK(ntfs_lookup(&fs, c, "big_old.bin") == src);
  CHECK(record_is_free(big));
  big2 = free_clusters();
  CHECK(big2 == big1 + 1u); /* the replaced file handed its cluster back */

  /* An empty directory may be replaced by a directory. */
  dst = ntfs_mkdir(&fs, c, "emptydst");
  CHECK(dst != 0u);
  srcd = ntfs_mkdir(&fs, c, "emptysrc");
  CHECK(srcd != 0u);
  CHECK(ntfs_rename(&fs, c, "emptysrc", c, "emptydst") == 0);
  CHECK(ntfs_lookup(&fs, c, "emptydst") == srcd);
  CHECK(ntfs_lookup(&fs, c, "emptysrc") == 0u);
  CHECK(record_is_free(dst));
  CHECK(ntfs_lookup(&fs, srcd, "..") == c);

  /* A non-empty directory target is refused and nothing moves. */
  full = ntfs_mkdir(&fs, c, "full");
  CHECK(full != 0u);
  nkid = ntfs_create_with_data(&fs, full, "inside.txt",
                               (const UINT8 *)"x", 1u);
  CHECK(nkid != 0u);
  srcd = ntfs_mkdir(&fs, c, "emptysrc2");
  CHECK(srcd != 0u);
  CHECK(ntfs_rename(&fs, c, "emptysrc2", c, "full") != 0);
  CHECK(ntfs_lookup(&fs, c, "emptysrc2") == srcd);
  CHECK(ntfs_lookup(&fs, c, "full") == full);
  CHECK(ntfs_lookup(&fs, full, "inside.txt") == nkid);

  /* The kinds have to match: a file does not replace a directory. */
  CHECK(ntfs_rename(&fs, c, "taken.txt", c, "full") != 0);
  CHECK(ntfs_rename(&fs, c, "full", c, "taken.txt") != 0);
  CHECK(ntfs_lookup(&fs, c, "taken.txt") == u);
  CHECK(ntfs_lookup(&fs, c, "full") == full);
  CHECK(ntfs_lookup(&fs, full, "inside.txt") == nkid);
  CHECK(fname_info(&fs, u, &fi) == 0);
  CHECK(strcmp(fi.name, "taken.txt") == 0);

  /* ---- 6. a file moved across directories keeps name, parent and data - */
  g = ntfs_create_with_data(&fs, a, "data.bin", (const UINT8 *)"abcde", 5u);
  CHECK(g != 0u);
  CHECK(ntfs_rename(&fs, a, "data.bin", c, "data2.bin") == 0);
  CHECK(ntfs_lookup(&fs, c, "data2.bin") == g);
  CHECK(ntfs_lookup(&fs, a, "data.bin") == 0u);
  CHECK(fname_info(&fs, g, &fi) == 0);
  CHECK(fi.parent == c);
  CHECK(strcmp(fi.name, "data2.bin") == 0);
  CHECK(fi.size == 5u); /* the index entry keeps the size too */
  memset(data, 0, sizeof(data));
  CHECK(ntfs_data_read(&fs, g, 0u, data, 5u) == 5);
  CHECK(memcmp(data, "abcde", 5u) == 0);

  /* ---- 7. after a remount the new parent is still the parent ---------- */
  ntfs_unmount(&fs);
  CHECK(ntfs_mount(&fs, &dev) == 0);
  CHECK(ntfs_lookup(&fs, b, "..") == c);
  CHECK(ntfs_lookup(&fs, b, "kid.txt") == kid);
  CHECK(ntfs_lookup(&fs, c, "moved") == b);
  CHECK(ntfs_lookup(&fs, c, "data2.bin") == g);
  /* The replaced entry is the source record, still, after a remount. */
  CHECK(ntfs_lookup(&fs, c, "taken.txt") == u);
  memset(data, 0, sizeof(data));
  CHECK(ntfs_data_read(&fs, u, 0u, data, 5u) == 5);
  CHECK(memcmp(data, "hello", 5u) == 0);
  CHECK(fname_info(&fs, b, &fi) == 0);
  CHECK(fi.parent == c);
  CHECK(strcmp(fi.name, "moved") == 0);

  printf("ntfs rename selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
