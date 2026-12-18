/* Previous-boot archive tests on a real NovusFS image in memory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int interrupts_on = 1;
#define KLOG_STORE_IRQ_ENABLED() interrupts_on
#include "../kernel/klog_store.c"

#define BLOCKS 512u
#define SECTORS (BLOCKS * NOVUSFS_SECTORS_PER_BLOCK)
#define REQUIRE(expr) do {                                                   \
  if (!(expr)) {                                                             \
    fprintf(stderr, "klog-store:%d: %s\n", __LINE__, #expr);                   \
    exit(1);                                                                 \
  }                                                                          \
} while (0)

static UINT8 medium[BLOCKS * NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static vfs_fs_t root;
static vfs_mount_t mount;
static UINT64 uptime;
static const char *text;
static UINT32 version, io_count, flushes;
static int in_irq, preempt_depth, servicing, reenter, fail_read, fail_flush;

static int disk_read(void *arg, UINT64 sector, UINTN count, void *buf) {
  (void)arg;
  REQUIRE(sector < SECTORS && count <= SECTORS - sector);
  if (servicing) REQUIRE(preempt_depth == 1 && interrupts_on && !in_irq);
  io_count++;
  if (fail_read) return -1;
  memcpy(buf, medium + sector * BLKDEV_SECTOR_SIZE, count * BLKDEV_SECTOR_SIZE);
  return 0;
}

static int disk_write(void *arg, UINT64 sector, UINTN count, const void *buf) {
  (void)arg;
  REQUIRE(sector < SECTORS && count <= SECTORS - sector);
  if (servicing) REQUIRE(preempt_depth == 1 && interrupts_on && !in_irq);
  io_count++;
  if (reenter) {
    UINT32 before = io_count;
    reenter = 0;
    klog_store_service(1);
    REQUIRE(io_count == before);
  }
  memcpy(medium + sector * BLKDEV_SECTOR_SIZE, buf, count * BLKDEV_SECTOR_SIZE);
  return 0;
}

static int disk_flush(void *arg) {
  (void)arg;
  flushes++;
  return fail_flush ? -1 : 0;
}

static blkdev_t dev = {.name = "archive", .sector_count = SECTORS,
                      .block_size = BLKDEV_SECTOR_SIZE, .read = disk_read,
                      .write = disk_write, .flush = disk_flush};

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 n) { (void)n; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }
blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }
int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  return d->read(d->ctx, sector, count, buf);
}
int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  return d->write(d->ctx, sector, count, buf);
}
UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;
  while (len-- != 0u) {
    crc ^= *buf++;
    for (UINT32 i = 0u; i < 8u; i++) {
      crc = (crc >> 1u) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}
VOID novus_rs_bitmap_set(UINT8 *map, UINT64 idx) {
  map[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}
INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *map, UINT64 bits,
                                          UINT64 len) {
  UINT64 run = 0u;
  for (UINT64 i = 0u; i < bits; i++) {
    run = ((map[i / 8u] >> (i % 8u)) & 1u) != 0u ? 0u : run + 1u;
    if (run == len) return (INT64)(i + 1u - len);
  }
  return -1;
}
VOID novus_rs_sha256(const UINT8 *buf, UINT64 len, UINT8 *out) {
  (void)buf;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

int irqctx_active(void) { return in_irq; }
void sched_preempt_disable(void) { REQUIRE(++preempt_depth == 1); }
void sched_preempt_enable(void) { REQUIRE(--preempt_depth == 0); }
UINT64 clock_monotonic_ns(void) { return uptime; }
UINT32 klog_public_version(void) { return version; }
UINT32 klog_public_snapshot(char *dst, UINT32 cap) {
  UINT32 len = (UINT32)strlen(text);
  REQUIRE(cap > len);
  memcpy(dst, text, len + 1u);
  return len;
}
vfs_fs_t *vfs_root(void) { return &root; }
const vfs_mount_t *vfs_mount_find_path(const char *path) {
  REQUIRE(strcmp(path, "/") == 0);
  return &mount;
}

static void boot(void) {
  novusfs_unmount(&fs);
  REQUIRE(novusfs_mount(&fs, &dev) == 0);
  memset(&g_store, 0, sizeof(g_store));
  memset(g_previous, 0, sizeof(g_previous));
  g_previous_len = 0u;
  g_previous_generation = 0u;
  g_busy = 0;
  uptime = 0u;
  version = 0u;
  text = "";
}

static UINT32 archive_slot(UINT32 slot) {
  UINT32 dir = novusfs_lookup_path(&fs, NOVUSFS_ROOT_INO, KLOG_STORE_DIR);
  REQUIRE(dir != 0u);
  return novusfs_dir_lookup(&fs, dir, slots[slot]);
}

static void previous(const char *want, UINT32 cap) {
  char dst[256];
  UINT32 before = io_count;
  REQUIRE(cap <= sizeof(dst));
  REQUIRE(klog_store_previous(dst, cap) == strlen(want));
  REQUIRE(strcmp(dst, want) == 0);
  REQUIRE(io_count == before);
}

static void service(int force) {
  servicing = 1;
  klog_store_service(force);
  servicing = 0;
}

static void install_record(UINT32 ino, UINT64 generation, const char *raw,
                           UINT32 len, int bad_crc) {
  store_header_t header = {STORE_MAGIC, STORE_FORMAT, generation, len, 0u};
  UINT8 buf[128];
  UINT32 crc;
  UINT32 prefix = (UINT32)sizeof(header) + len;
  UINT32 total = prefix + (UINT32)sizeof(crc);

  REQUIRE(total <= sizeof(buf));
  memcpy(buf, &header, sizeof(header));
  memcpy(buf + sizeof(header), raw, len);
  crc = novus_rs_crc32(0u, buf, prefix) ^ (UINT32)bad_crc;
  memcpy(buf + prefix, &crc, sizeof(crc));
  REQUIRE(novusfs_replace_tail(&fs, ino, 0u, buf, total) == (INT64)total);
}

int main(void) {
  static const char first[] = "[info] first boot\n";
  static const char second[] = "[warn] second boot\n[info] last line\n";
  static const char *const invalid[] = {
    "[warn] \033[2J\n", "[warn] carriage\rreturn\n", "[info] missing newline",
    "[debug] not public\n", "header:\n", "[info] \177\n", "[info] \302\240\n",
  };
  UINT32 before, slot0, slot1;
  UINT64 size;

  REQUIRE(novusfs_format(&fs, &dev) == 0);
  root.kind = VFS_KIND_NOVUSFS;
  root.ctx = &fs;
  boot();
  text = first;
  version++;
  before = io_count;
  service(1); /* live root */
  root.persistent = 1u;
  root.kind = VFS_KIND_EXT4;
  service(1);
  root.kind = VFS_KIND_NOVUSFS;
  root.readonly = 1u;
  service(1);
  root.readonly = 0u;
  mount.readonly = 1u;
  service(1);
  mount.readonly = 0u;
  dev.flags = BLKDEV_FLAG_READONLY;
  service(1);
  dev.flags = 0u;
  in_irq = 1;
  service(1);
  in_irq = 0;
  interrupts_on = 0;
  service(1);
  interrupts_on = 1;
  REQUIRE(io_count == before);

  previous("", 1u);
  reenter = 1;
  flushes = 0u;
  service(0);
  REQUIRE(!reenter && flushes > 0u);
  slot0 = archive_slot(0u);
  REQUIRE(slot0 != 0u && archive_slot(1u) == 0u);
  previous("", 256u);
  REQUIRE(klog_store_previous_generation() == 0u);
  before = io_count;
  service(1);
  REQUIRE(io_count == before); /* unchanged, no I/O */

  boot();
  text = second;
  version++;
  fail_read = 1;
  service(0);
  fail_read = 0;
  previous("", 256u);
  before = io_count;
  service(0);
  REQUIRE(io_count == before); /* failed attempt throttled */
  service(1);
  slot1 = archive_slot(1u);
  REQUIRE(slot1 != 0u && slot1 != slot0 && archive_slot(0u) == slot0);
  previous(first, 256u); /* current disk writes do not change history */
  REQUIRE(klog_store_previous_generation() == 1u);

  boot();
  service(0);
  previous(second, 256u);
  REQUIRE(klog_store_previous_generation() == 2u);
  previous("[info] last line\n", 18u);
  previous("", 16u);
  REQUIRE(klog_store_previous(NULL, 3u) == 0u);
  REQUIRE(klog_store_previous((char *)medium, 0u) == 0u);
  text = "[err] third boot\n";
  version++;
  before = io_count;
  uptime = STORE_INTERVAL - 1u;
  service(0);
  REQUIRE(io_count == before);
  uptime++;
  fail_flush = 1;
  service(0);
  fail_flush = 0;
  REQUIRE(!g_store.saved);
  service(1);
  REQUIRE(g_store.saved && g_store.slot == 0u && archive_slot(1u) == slot1);
  previous(second, 256u);
  text = "[alert] third boot updated\n";
  version++;
  service(1);
  previous(second, 256u);
  boot();
  service(0);
  REQUIRE(klog_store_previous_generation() == 3u);
  previous("[alert] third boot updated\n", 256u);

  /* A bad slot never replaces the surviving history, even with valid CRC. */
  install_record(slot0, 3u, first, sizeof(first) - 1u, 1);
  boot();
  service(0);
  previous(second, 256u);
  for (UINT32 i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
    install_record(slot0, 3u, invalid[i], (UINT32)strlen(invalid[i]), 0);
    boot();
    service(0);
    previous(second, 256u);
  }
  {
    const char embedded_nul[] = "[info] n\0ul\n";
    install_record(slot0, 3u, embedded_nul, sizeof(embedded_nul) - 1u, 0);
    boot();
    service(0);
    previous(second, 256u);
  }

  /* Wrapped generations remain ordered; an exact rewrite drops old tail. */
  install_record(slot0, ~(UINT64)0u, first, sizeof(first) - 1u, 0);
  install_record(slot1, ~(UINT64)1u, second, sizeof(second) - 1u, 0);
  boot();
  text = "[info] x\n";
  version++;
  service(0);
  previous(first, 256u);
  REQUIRE(novusfs_stat(&fs, slot1, &size, NULL) == 0);
  REQUIRE(size == sizeof(store_header_t) + strlen(text) + sizeof(UINT32));
  boot();
  service(0);
  previous("[info] x\n", 256u);

  /* Fill virtually all data blocks, leaving too little for a 32 KiB rewrite.
   * ENOSPC must not overwrite the best bank or stop ordinary filesystem I/O. */
  {
    static char large[KLOG_CAP + 1u];
    static UINT8 fill[sizeof(medium)];
    UINT32 filler = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "fill");
    UINT64 free = novusfs_balloc_free_count(&fs);

    REQUIRE(filler != 0u && free > 10u);
    REQUIRE(novusfs_write(&fs, filler, 0u, fill, (free - 4u) * NOVUSFS_BLOCK_SIZE) > 0);
    for (UINT32 i = 0u; i < KLOG_CAP; i += 16u) {
      memcpy(large + i, "[info] 12345678\n", 16u);
    }
    text = large;
    version++;
    service(1);
    REQUIRE(!g_store.saved);
    previous("[info] x\n", 256u);
    REQUIRE(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "fill") == 0);
    service(1);
    REQUIRE(g_store.saved);
    REQUIRE(novusfs_stat(&fs, slot0, &size, NULL) == 0 && size == STORE_FILE_CAP);
    boot();
    service(0);
    previous("[info] 12345678\n", 17u);
  }
  puts("klog-store: PASS (NovusFS remount, slot recovery, validation, and I/O gates)");
  novusfs_unmount(&fs);
  return 0;
}
