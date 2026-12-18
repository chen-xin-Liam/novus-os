/* Novus OS - bounded, best-effort boot log persistence (2.6, item 0082). */
#include "klog_store.h"
#include "clock.h"
#include "irqctx.h"
#include "klog.h"
#include "sched.h"
#include "vfs_mount.h"

#define STORE_MAGIC    0x474F4C4Bu /* "KLOG", little-endian */
#define STORE_FORMAT   1u
#define STORE_INTERVAL 5000000000ULL /* five monotonic seconds */

/* On disk: little-endian header, len text bytes, then CRC-32/IEEE over both.
 * The checksum detects damaged/incomplete writes; it does not authenticate
 * a volume modified offline. No unchecked bytes or disk metadata are echoed. */
typedef struct {
  UINT32 magic;
  UINT32 format;
  UINT64 generation;
  UINT32 len;
  UINT32 reserved;
} store_header_t;

_Static_assert(sizeof(store_header_t) == 24u, "boot log header layout");
#define STORE_FILE_CAP (sizeof(store_header_t) + KLOG_CAP + sizeof(UINT32))

static const char *const slots[] = {KLOG_STORE_SLOT0, KLOG_STORE_SLOT1};
static UINT8 g_record[STORE_FILE_CAP];
static char g_previous[KLOG_CAP];
static UINT32 g_previous_len;
static UINT64 g_previous_generation;
static int g_busy;
static struct {
  novusfs_fs_t *fs;
  UINT64 generation;
  UINT64 last_attempt;
  UINT32 slot;
  UINT32 version;
  int attempted;
  int saved;
} g_store;

#ifndef KLOG_STORE_IRQ_ENABLED
static int interrupts_enabled(void) {
  UINT64 flags;

  __asm__ volatile("pushfq; popq %0" : "=r"(flags) : : "memory");
  return (flags & 0x200u) != 0u;
}
#define KLOG_STORE_IRQ_ENABLED() interrupts_enabled()
#endif

static novusfs_fs_t *archive_root(void) {
  vfs_fs_t *root = vfs_root();
  const vfs_mount_t *mount;
  novusfs_fs_t *fs;

  if (root == NULL || root->kind != VFS_KIND_NOVUSFS || !root->persistent ||
      root->readonly) return NULL;
  mount = vfs_mount_find_path("/");
  if (mount != NULL && mount->readonly) return NULL;
  fs = (novusfs_fs_t *)root->ctx;
  if (fs == NULL || !fs->mounted || fs->dev == NULL || fs->dev->write == NULL ||
      (fs->dev->flags & BLKDEV_FLAG_READONLY) != 0u) return NULL;
  return fs;
}

/* Treat bytes from media as data, not terminal output. Also reject partial
 * lines and levels which the public ring does not produce (notably debug). */
static int valid_text(const UINT8 *text, UINT32 len) {
  static const struct { const char *text; UINT32 len; } prefixes[] = {
    {"[emerg] ", sizeof("[emerg] ") - 1u},
    {"[alert] ", sizeof("[alert] ") - 1u},
    {"[err] ", sizeof("[err] ") - 1u},
    {"[warn] ", sizeof("[warn] ") - 1u},
    {"[info] ", sizeof("[info] ") - 1u},
  };
  UINT32 start = 0u;

  for (UINT32 i = 0u; i < len; i++) {
    UINT8 c = text[i];
    if (c == '\n') {
      UINT32 p;
      for (p = 0u; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
        UINT32 n = prefixes[p].len;
        if (i - start > n && memcmp(text + start, prefixes[p].text, n) == 0) break;
      }
      if (p == sizeof(prefixes) / sizeof(prefixes[0])) return 0;
      start = i + 1u;
    } else if (c < 0x20u || c > 0x7eu) {
      return 0;
    }
  }
  return len != 0u && start == len;
}

/* Distinguish failed I/O from invalid content: without a successful scan we
 * cannot decide which bank is safe to overwrite. */
static int read_slot(novusfs_fs_t *fs, UINT32 dir, UINT32 slot,
                     store_header_t *header) {
  UINT32 ino, crc;
  novusfs_inode_t in;

  fs->lookup_err = 0u;
  ino = novusfs_dir_lookup(fs, dir, slots[slot]);
  if (fs->lookup_err) return -1;
  if (ino == 0u) return 0;
  if (novusfs_inode_read(fs, ino, &in) != 0) return -1;
  if (in.mode != NOVUSFS_IFILE || in.nlinks != 1u ||
      in.size <= sizeof(*header) + sizeof(crc) || in.size > STORE_FILE_CAP) {
    return 0;
  }
  if (novusfs_read(fs, ino, 0u, g_record, in.size) != (INT64)in.size) return -1;
  memcpy(header, g_record, sizeof(*header));
  if (header->magic != STORE_MAGIC || header->format != STORE_FORMAT ||
      header->reserved != 0u || header->generation == 0u ||
      header->len == 0u || header->len > KLOG_CAP ||
      in.size != sizeof(*header) + header->len + sizeof(crc)) return 0;
  memcpy(&crc, g_record + in.size - sizeof(crc), sizeof(crc));
  if (novus_rs_crc32(0u, g_record, in.size - sizeof(crc)) != crc ||
      !valid_text(g_record + sizeof(*header), header->len)) return 0;
  return 1;
}

static int newer(UINT64 candidate, UINT64 reference) {
  UINT64 delta = candidate - reference;
  return delta != 0u && delta < (1ULL << 63);
}

static int load_previous(novusfs_fs_t *fs, UINT32 dir) {
  int found = 0;
  UINT64 generation = 0u;
  UINT32 len = 0u;
  UINT32 selected = 0u;

  for (UINT32 i = 0u; i < 2u; i++) {
    store_header_t header;
    int ret = read_slot(fs, dir, i, &header);

    if (ret < 0) return -1;
    if (ret > 0 && (!found || newer(header.generation, generation))) {
      found = 1;
      generation = header.generation;
      len = header.len;
      selected = i;
      memcpy(g_previous, g_record + sizeof(header), len);
    }
  }
  /* Once published the text is immutable for this boot: readers can copy it
   * without locking, calling the filesystem or mistaking this boot for last. */
  g_store.slot = found ? 1u - selected : 0u;
  g_store.generation = generation + 1u;
  if (g_store.generation == 0u) g_store.generation = 1u;
  g_store.fs = fs;
  g_previous_generation = generation;
  __atomic_store_n(&g_previous_len, len, __ATOMIC_RELEASE);
  return 0;
}

static void save_current(novusfs_fs_t *fs, UINT32 dir, UINT32 version) {
  store_header_t header = {STORE_MAGIC, STORE_FORMAT, g_store.generation, 0u, 0u};
  const char *name = slots[g_store.slot];
  UINT8 *text = g_record + sizeof(header);
  UINT32 ino, prefix, crc, size;
  novusfs_inode_t in;

  /* Read the version before taking the snapshot. An event in between may
   * cause an extra write next time, but cannot be marked saved prematurely. */
  header.len = klog_public_snapshot((char *)text, KLOG_SNAPSHOT_CAP);
  if (header.len > KLOG_CAP || !valid_text(text, header.len)) return;
  memcpy(g_record, &header, sizeof(header));
  prefix = (UINT32)sizeof(header) + header.len;
  crc = novus_rs_crc32(0u, g_record, prefix);
  memcpy(g_record + prefix, &crc, sizeof(crc));
  size = prefix + (UINT32)sizeof(crc);

  /* Bypass the user-facing VFS adapter: these names are internal only. An
   * unexpected aliased file, directory or oversized inode is not ours to
   * replace. Recheck the destination even after it has been used this boot. */
  fs->lookup_err = 0u;
  ino = novusfs_dir_lookup(fs, dir, name);
  if (fs->lookup_err) return;
  if (ino == 0u) ino = novusfs_creat(fs, dir, name);
  if (ino == 0u || novusfs_inode_read(fs, ino, &in) != 0 ||
      in.mode != NOVUSFS_IFILE || in.nlinks != 1u || in.size > STORE_FILE_CAP) {
    return;
  }
  /* NovusFS commits and flushes the WAL before reporting a full write.
   * Replace only this boot's bank, never the sole known-good previous bank. */
  if (novusfs_replace_tail(fs, ino, 0u, g_record, size) == (INT64)size) {
    g_store.version = version;
    g_store.saved = 1;
  }
}

void klog_store_service(int force) {
  novusfs_fs_t *fs;
  UINT64 now;
  UINT32 dir, version;

  if (irqctx_active() || !KLOG_STORE_IRQ_ENABLED() ||
      __atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) return;
  /* Keep device interrupts enabled but do not switch to a different task
   * in the middle of NovusFS's shared scratch buffers / WAL transaction. */
  sched_preempt_disable();
  version = klog_public_version();
  if (g_store.saved && g_store.version == version) goto out;
  now = clock_monotonic_ns();
  if (!force && g_store.attempted && now - g_store.last_attempt < STORE_INTERVAL) goto out;
  fs = archive_root();
  if (fs == NULL || (g_store.fs != NULL && g_store.fs != fs)) goto out;
  g_store.attempted = 1;
  g_store.last_attempt = now;
  fs->lookup_err = 0u;
  dir = novusfs_lookup_path(fs, fs->sb.root_inode, KLOG_STORE_DIR);
  if (dir == 0u || fs->lookup_err) goto out;
  if (g_store.fs == NULL && load_previous(fs, dir) != 0) goto out;
  save_current(fs, dir, version);
out:
  __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
  sched_preempt_enable();
}

UINT32 klog_store_previous(char *dst, UINT32 cap) {
  UINT32 len, start = 0u;

  if (dst == NULL || cap == 0u) return 0u;
  len = __atomic_load_n(&g_previous_len, __ATOMIC_ACQUIRE);
  while (len - start >= cap) {
    while (g_previous[start++] != '\n') { }
  }
  memcpy(dst, g_previous + start, len - start);
  dst[len - start] = '\0';
  return len - start;
}

UINT64 klog_store_previous_generation(void) {
  if (__atomic_load_n(&g_previous_len, __ATOMIC_ACQUIRE) == 0u) return 0u;
  return g_previous_generation;
}
