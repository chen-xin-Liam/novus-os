/* Host-side check for the update backup banks.
 *
 * Two banks exist so that a completed update stays undoable while its
 * successor applies. A one-level undo can only reach the bank named by
 * state.active or state.pending, so the remaining file is a copy from two
 * updates ago: nothing reads it back, but it still owns a full backup's
 * worth of blocks. On the 8 MiB system volume that is roughly an eighth of
 * the disk held by dead data, and the next update then has to fit its new
 * bank beside it.
 *
 * novu_apply_release_stale_bank() is supposed to delete exactly the bank
 * that the state cannot name. This test drives it over a block-counted
 * stand-in volume: 600 blocks of 4096 bytes, two 256-block banks, so the
 * volume cannot host a third 256-block bank until the dead one is gone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novu_apply.h"
#include "novusfs.h"

#define MAX_FILES 8
#define BANK_BLOCKS 256u
#define BANK_BYTES (BANK_BLOCKS * NOVUSFS_BLOCK_SIZE)
#define CAP_BLOCKS 600u

typedef struct {
  char path[160];
  UINT32 blocks;
  UINT32 bytes;
  UINT8 *data;
} fake_file_t;

static fake_file_t files[MAX_FILES];
static UINT64 used_blocks;
static UINT32 checks, failures;
/* Bytes behind "/.novusfs/update-state": magic, active, pending, reserved. */
static UINT8 g_state[8];

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ---- heap / logging stubs --------------------------------------------- */

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

/* ---- stand-in volume --------------------------------------------------- */

static fake_file_t *find(const char *path) {
  for (UINT32 i = 0; i < MAX_FILES; i++) {
    if (files[i].blocks != 0u && strcmp(files[i].path, path) == 0) return &files[i];
  }
  return NULL;
}

static int store(const char *path, UINT32 bytes) {
  fake_file_t *f = find(path);
  UINT32 blocks = (bytes + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;

  if (f == NULL) {
    for (UINT32 i = 0; i < MAX_FILES; i++) {
      if (files[i].blocks == 0u) { f = &files[i]; break; }
    }
    if (f == NULL) return -1;
    strncpy(f->path, path, sizeof(f->path) - 1u);
  } else {
    used_blocks -= f->blocks;
  }
  if (used_blocks + blocks > CAP_BLOCKS) return -1;
  used_blocks += blocks;
  f->blocks = blocks;
  f->bytes = bytes;
  return 0;
}

static int drop(const char *path) {
  fake_file_t *f = find(path);

  if (f == NULL) return -1;
  used_blocks -= f->blocks;
  f->blocks = 0;
  f->bytes = 0;
  free(f->data);
  f->data = NULL;
  f->path[0] = 0;
  return 0;
}

UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs;
  if (strcmp(path, "/.novusfs") == 0) return 100u;
  for (UINT32 i = 0; i < MAX_FILES; i++) {
    if (files[i].blocks != 0u && strcmp(files[i].path, path) == 0) return i + 1u;
  }
  return 0u;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *data, UINT32 len) {
  (void)fs;
  if (store(path, len) != 0) return -1;
#ifdef NOVU_REMOTE_TEST
  fake_file_t *f = find(path);
  UINT8 *copy = realloc(f->data, len ? len : 1);
  if (!copy) return -1;
  f->data = copy;
  memcpy(copy, data, len);
#endif
  /* The state file is the one path whose bytes this test reads back. */
  if (strcmp(path, "/.novusfs/update-state") == 0 && len == sizeof(g_state)) {
    memcpy(g_state, data, len);
  }
  return 0;
}

int vfs_unlink_path(vfs_fs_t *fs, const char *path) {
  (void)fs;
  return drop(path);
}

/* novu_apply_path() runs against this stand-in root and package. */
static vfs_fs_t *g_root;
#ifndef NOVU_REMOTE_TEST
static int g_verify_ok;
#endif

vfs_fs_t *vfs_root(void) { return g_root; }
UINT32 vfs_resolve_path(const char *path, vfs_fs_t **out) {
  UINT32 ino = g_root ? vfs_lookup_path(g_root, path) : 0u;
  if (out) *out = ino ? g_root : NULL;
  return ino;
}

static INT64 fake_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len) {
  (void)fs;
  if (ino == 0u || ino > MAX_FILES) return -1;
  fake_file_t *f = &files[ino - 1u];
  if (f->blocks == 0u || off > f->bytes || len > f->bytes - off) return -1;
  if (strcmp(f->path, "/.novusfs/update-state") == 0) {
    memcpy(buf, g_state + off, len);
  } else {
#ifdef NOVU_REMOTE_TEST
    if (f->data) memcpy(buf, f->data + off, len);
    else
#endif
    memset(buf, 0x5a, len);
  }
  return (INT64)len;
}

static INT64 fake_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                        UINT32 len) {
  (void)fs; (void)buf;
  if (ino == 0u || ino > MAX_FILES) return -1;
  if (files[ino - 1u].blocks == 0u) return -1;
  if (off + len > 0xffffffffu) return -1;
  if (store(files[ino - 1u].path, (UINT32)(off + len)) != 0) return -1;
#ifdef NOVU_REMOTE_TEST
  fake_file_t *f = &files[ino - 1u];
  UINT8 *copy = realloc(f->data, f->bytes);
  if (!copy) return -1;
  f->data = copy;
  memcpy(copy + off, buf, len);
#endif
  return (INT64)len;
}

static int fake_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (ino == 100u) {              /* "/.novusfs" is the only directory here */
    if (size) *size = 0;
    if (mode) *mode = VFS_MODE_DIR;
    return 0;
  }
  if (ino == 0u || ino > MAX_FILES) return -1;
  if (size) *size = files[ino - 1u].bytes;
  if (mode) *mode = VFS_MODE_FILE;
  return 0;
}

/* Child of `dir` as a full path, so the one table can serve lookups from both
 * the root and "/.novusfs". */
static void child_path(UINT32 dir, const char *name, char *out) {
  if (dir == 100u) snprintf(out, 128, "/.novusfs/%s", name);
  else snprintf(out, 128, "/%s", name);
}

static UINT32 fake_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  char path[128];

  child_path(dir, name, path);
  return vfs_lookup_path(fs, path);
}
static UINT32 fake_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  char path[128];

  child_path(dir, name, path);
  if (store(path, 1u) != 0) return 0u;
  return vfs_lookup_path(fs, path);
}
static UINT32 fake_mkdir(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs; (void)dir; (void)name;
  return 0u;
}

/* ---- file system / crypto stubs ---------------------------------------- */

UINT64 novusfs_balloc_free_count(novusfs_fs_t *fs) {
  (void)fs;
  return CAP_BLOCKS - used_blocks;
}

INT64 novusfs_replace_tail(novusfs_fs_t *fs, UINT32 ino, UINT32 off,
                           const void *data, UINT32 len) {
#ifdef NOVU_REMOTE_TEST
  fake_file_t *f = &files[ino - 1u];
  UINT32 end = off + len;
  (void)fs;
  if (store(f->path, end ? end : 1) != 0) return -1;
  UINT8 *copy = realloc(f->data, end ? end : 1);
  if (!copy) return -1;
  f->data = copy;
  f->bytes = end;
  memcpy(copy + off, data, len);
#else
  (void)fs; (void)ino; (void)off; (void)data;
#endif
  return (INT64)len;
}

int novusfs_merkle_build(novusfs_fs_t *fs, UINT8 *out_root) {
  (void)fs;
  if (out_root) memset(out_root, 0, 32);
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

#ifndef NOVU_REMOTE_TEST
/* A one-entry manifest ("PUT 0 <g_put_len> /a") and a header whose data
 * region holds that payload, so novu_apply_path() exercises the real apply
 * loop. g_put_len lets a case drive a payload too large for the free space
 * that is left beside the backup bank. */
static UINT32 g_put_len = 4u;

INT32 novu_manifest_parse(const char *text, UINT32 len,
                          novus_manifest_entry_t *out, UINT32 cap) {
  (void)text; (void)len;
  if (cap == 0u) return -1;
  memset(&out[0], 0, sizeof(out[0]));
  out[0].op = NOVU_MANIFEST_PUT;
  out[0].off = 0u;
  out[0].len = g_put_len;
  out[0].dst_len = 2u;
  memcpy(out[0].dst, "/a", 3);
  return 1;
}

INT32 novu_verify(UINT8 *buf, UINT64 len, const UINT8 *pubkey, UINT64 cur_os_ver,
                  novus_update_header_t *out_hdr) {
  (void)buf; (void)len; (void)pubkey; (void)cur_os_ver;
  if (!g_verify_ok) return -1;
  memset(out_hdr, 0, sizeof(*out_hdr));
  out_hdr->magic = NOVU_FULL_MAGIC;
  out_hdr->file_type = NOVU_TYPE_FULL;
  out_hdr->entry_count = 1u;
  out_hdr->meta_offset = 0u;
  out_hdr->meta_len = 16u;
  out_hdr->data_offset = 128u;
  out_hdr->data_len = g_put_len;
  for (UINT32 i = 0; i < 8u; i++) out_hdr->patch_uuid_bin[i] = (UINT8)(i + 1u);
  return 0;
}

const UINT8 *novu_update_root_pubkey(void) {
  static const UINT8 key[32];
  return key;
}

#endif

/* ---- fixture ----------------------------------------------------------- */

static vfs_fs_t fs;
static novusfs_fs_t backend;

static void reset(INT32 active, INT32 pending, int banks) {
  memset(files, 0, sizeof(files));
  used_blocks = 0;
  if (banks >= 1) CHECK(store("/.novusfs/update-0", BANK_BYTES) == 0);
  if (banks >= 2) CHECK(store("/.novusfs/update-1", BANK_BYTES) == 0);

  /* "/.novusfs/update-state": magic + active + pending + reserved. */
  UINT8 state[8] = {0x4e, 0x52, 0x53, 0x31, (UINT8)active, (UINT8)pending, 0, 0};
  memcpy(g_state, state, sizeof(state));
  CHECK(store("/.novusfs/update-state", sizeof(state)) == 0);
}

static void setup_fs(void) {
  memset(&fs, 0, sizeof(fs));
  memset(&backend, 0, sizeof(backend));
  fs.kind = VFS_KIND_NOVUSFS;
  fs.ctx = &backend;
  fs.root = 1u;
  fs.persistent = 1;
  fs.readonly = 0;
  fs.lookup = fake_lookup;
  fs.creat = fake_creat;
  fs.mkdir = fake_mkdir;
  fs.read = fake_read;
  fs.write = fake_write;
  fs.stat = fake_stat;
  g_root = &fs;
}

#ifndef NOVU_REMOTE_TEST
int main(void) {
  setup_fs();

  /* 1. One completed update: update-0 is the undo target, update-1 is two
   *    generations old and must go -- that is the megabyte back. */
  reset(1, 0, 2);
  CHECK(used_blocks == 2u * BANK_BLOCKS + 1u);
  CHECK(novu_apply_release_stale_bank(&fs) == 1);
  CHECK(find("/.novusfs/update-0") != NULL);
  CHECK(find("/.novusfs/update-1") == NULL);
  CHECK(used_blocks == BANK_BLOCKS + 1u);
  /* With 600 blocks total, a fresh 256-block bank could not fit beside two
   * resident ones (88 free) but fits now (344 free). */
  CHECK(novusfs_balloc_free_count(&backend) == CAP_BLOCKS - BANK_BLOCKS - 1u);
  CHECK(store("/.novusfs/update-1", BANK_BYTES) == 0);

  /* 2. Mirror case: active bank is update-1. */
  reset(2, 0, 2);
  CHECK(novu_apply_release_stale_bank(&fs) == 1);
  CHECK(find("/.novusfs/update-0") == NULL);
  CHECK(find("/.novusfs/update-1") != NULL);

  /* 3. An interrupted update keeps both banks reachable: delete nothing. */
  reset(1, 2, 2);
  CHECK(novu_apply_release_stale_bank(&fs) == 0);
  CHECK(find("/.novusfs/update-0") != NULL);
  CHECK(find("/.novusfs/update-1") != NULL);
  CHECK(used_blocks == 2u * BANK_BLOCKS + 1u);

  /* 4. Crash before the first commit: both banks are leftovers. */
  reset(0, 0, 2);
  CHECK(novu_apply_release_stale_bank(&fs) == 2);
  CHECK(used_blocks == 1u);

  /* 5. A corrupt state must not be guessed at: refuse and keep the banks. */
  reset(1, 0, 2);
  CHECK(drop("/.novusfs/update-state") == 0);
  CHECK(store("/.novusfs/update-state", 4u) == 0); /* wrong size */
  CHECK(novu_apply_release_stale_bank(&fs) == NOVU_APPLY_EIO);
  CHECK(find("/.novusfs/update-0") != NULL);
  CHECK(find("/.novusfs/update-1") != NULL);

  /* 6. An applied carrier is released. The package is read once, verified and
   *    its manifest lands in the tree; keeping the file would hold its blocks
   *    against the next update's bank on an 8 MiB volume. */
  reset(1, 0, 2);
  g_verify_ok = 1;
  CHECK(store("/updates/u1.novu", 16u * NOVUSFS_BLOCK_SIZE) == 0);
  UINT64 before = used_blocks;
  CHECK(novu_apply_path("/updates/u1.novu") == NOVU_APPLY_OK);
  CHECK(find("/updates/u1.novu") == NULL);
  CHECK(used_blocks < before);
  CHECK(find("/.novusfs/update-1") != NULL);   /* the new undo bank */

  /* 7. A carrier that fails verification stays put: re-downloading it is the
   *    only way to retry, and the caller may want to report its path. */
  reset(1, 0, 2);
  g_verify_ok = 0;
  CHECK(store("/updates/bad.novu", 16u * NOVUSFS_BLOCK_SIZE) == 0);
  CHECK(novu_apply_path("/updates/bad.novu") == NOVU_APPLY_EVERIFY);
  CHECK(find("/updates/bad.novu") != NULL);

  /* 8. Only the writable system volume owns its packages. */
  CHECK(novu_apply_discard_package(NULL, "/updates/u1.novu") == NOVU_APPLY_EDENY);
  g_verify_ok = 1;

  /* 9. A payload that cannot fit beside the bank is refused before the bank
   *    is written. Writing a 256-block bank first and only then discovering
   *    there is no room for the payload leaves the volume holding an undo
   *    copy it can neither use nor free. 600 blocks total, 500 used: exactly
   *    100 free, while the payload alone needs 102. */
  reset(1, 0, 1);
  g_put_len = 100u * NOVUSFS_BLOCK_SIZE;
  CHECK(store("/updates/big.novu", g_put_len + NOVUSFS_BLOCK_SIZE) == 0);
  CHECK(store("/filler", 142u * NOVUSFS_BLOCK_SIZE) == 0);
  CHECK(novusfs_balloc_free_count(&backend) == 100u);
  UINT64 before_big = used_blocks;
  CHECK(novu_apply_path("/updates/big.novu") == NOVU_APPLY_EFULL);
  CHECK(used_blocks == before_big);           /* the bank never landed */
  CHECK(find("/.novusfs/update-1") == NULL);
  CHECK(find("/a") == NULL);                  /* nor did the payload */
  CHECK(find("/updates/big.novu") != NULL);   /* package stays retryable */

  /* 10. The same payload with the filler gone fits bank plus payload, so the
   *     update applies and the carrier is released. */
  CHECK(drop("/filler") == 0);
  CHECK(novu_apply_path("/updates/big.novu") == NOVU_APPLY_OK);
  CHECK(find("/updates/big.novu") == NULL);
  CHECK(find("/.novusfs/update-1") != NULL);

  printf("novu-bank-selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}

#endif
