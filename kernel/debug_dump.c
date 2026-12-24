/**
 * Novus OS - debug-image crash dump bundle.
 *
 * See debug_dump.h. This file is only linked when NOVUS_DEBUG_DUMP is set,
 * and is only called from terminal stop paths. It deliberately uses fixed
 * BSS buffers; no allocator, no IPC and no scheduler primitive is touched.
 */
#include "debug_dump.h"

#if NOVUS_DEBUG_DUMP

#include <string.h>

#include "kernel.h"
#include "klog.h"
#include "novus/block.h"
#include "gpt.h"
#include "fat.h"
#include "hwcap.h"
#include "pci.h"
#include "novus/usb.h"
#include "acpi.h"
#include "crtc.h"
#include "shared_mem.h"

#define DEBUG_DUMP_LABEL      "DEBUG_FAT32"
#define DEBUG_MEMDUMP_SIZE    (256u * 1024u)
#define DEBUG_MEM_HEADER      512u

static char       g_bsod_text[2048];
static char       g_log_text[KLOG_SNAPSHOT_CAP];
static char       g_hw_text[65536];
static UINT8      g_mem_file[DEBUG_MEM_HEADER + DEBUG_MEMDUMP_SIZE];
static fat_fs_t   g_dump_fs;
static gpt_table_t g_gpt;
static volatile int g_dump_done;
static volatile int g_dump_running;

typedef struct {
  char   *p;
  UINT32  left;
} dbg_buf_t;

static UINT32 dbg_strlen(const char *s) {
  UINT32 n = 0u;

  while (s != NULL && s[n] != '\0') {
    n++;
  }
  return n;
}

static void dbg_puts(dbg_buf_t *b, const char *s) {
  if (b == NULL || s == NULL) {
    return;
  }
  while (*s != '\0' && b->left > 1u) {
    *b->p++ = *s++;
    b->left--;
  }
  *b->p = '\0';
}

static void dbg_hex32(dbg_buf_t *b, UINT32 v) {
  static const char hx[] = "0123456789ABCDEF";
  char tmp[10];
  UINT32 i;

  tmp[0] = '0';
  tmp[1] = 'x';
  for (i = 0u; i < 8u; i++) {
    tmp[2u + i] = hx[(v >> (28u - 4u * i)) & 0xFu];
  }
  tmp[9] = '\0';
  dbg_puts(b, tmp);
}

static void dbg_hex64(dbg_buf_t *b, UINT64 v) {
  static const char hx[] = "0123456789ABCDEF";
  char tmp[18];
  UINT32 i;

  tmp[0] = '0';
  tmp[1] = 'x';
  for (i = 0u; i < 16u; i++) {
    tmp[2u + i] = hx[(UINT32)((v >> (60u - 4u * i)) & 0xFu)];
  }
  tmp[17] = '\0';
  dbg_puts(b, tmp);
}

static void dbg_dec(dbg_buf_t *b, UINT32 v) {
  char tmp[12];
  UINT32 n = 0u;

  do {
    tmp[n++] = (char)('0' + v % 10u);
    v /= 10u;
  } while (v != 0u && n < sizeof(tmp));
  while (n != 0u && b->left > 1u) {
    *b->p++ = tmp[--n];
    b->left--;
  }
  *b->p = '\0';
}

static int label_is(const char *label, const char *want) {
  UINT32 i = 0u;

  while (want[i] != '\0' && label[i] != '\0') {
    char a = label[i];
    char c = want[i];

    if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (a != c) {
      return 0;
    }
    i++;
  }
  return want[i] == '\0' && label[i] == '\0';
}

static int gpt_name_is(const gpt_part_t *part, const char *want) {
  UINT32 i = 0u;

  while (want[i] != '\0' && i < 36u) {
    if ((char)part->name[i] != want[i]) {
      return 0;
    }
    i++;
  }
  if (want[i] != '\0') {
    return 0;
  }
  return i == 36u || part->name[i] == 0u;
}

/* Mount one candidate and keep it mounted only on an exact match. */
static int try_volume(blkdev_t *dev, int require_gpt_name) {
  char label[12];

  if (dev == NULL || blkdev_medium_writable(dev) == 0) {
    return 0;
  }
  if (fat_mount(&g_dump_fs, dev) != 0) {
    return 0;
  }
  if (g_dump_fs.fat_type != 32u || fat_volume_label(&g_dump_fs, label) != 0 ||
      label_is(label, DEBUG_DUMP_LABEL) == 0) {
    fat_unmount(&g_dump_fs);
    return 0;
  }
  if (require_gpt_name != 0) {
    /* The GPT name was already checked by the caller; the volume label must
     * still agree so a renamed FAT32 partition cannot be picked by accident. */
    return 1;
  }
  return 1;
}

static blkdev_t *find_dump_volume(void) {
  UINTN initial = blkdev_count();
  UINTN i;

  for (i = 0u; i < initial; i++) {
    blkdev_t *dev = blkdev_get_at(i);
    UINTN j;

    if (dev == NULL || blkdev_medium_writable(dev) == 0) {
      continue;
    }
    /* Superfloppy / MBR media only have a volume label. */
    if (try_volume(dev, 0) != 0) {
      return dev;
    }
    if (gpt_read(dev, &g_gpt) != 0) {
      continue;
    }
    for (j = 0u; j < g_gpt.count; j++) {
      gpt_part_t *part = &g_gpt.part[j];
      char name[8];
      blkdev_t *view;

      if (gpt_name_is(part, DEBUG_DUMP_LABEL) == 0) {
        continue;
      }
      name[0] = 'D';
      name[1] = 'B';
      name[2] = 'G';
      name[3] = (char)('0' + (j % 10u));
      name[4] = '\0';
      view = blkdev_partition_init(name, dev, part->first_sector,
                                   part->sector_count);
      if (view != NULL && try_volume(view, 1) != 0) {
        return view;
      }
    }
  }
  return NULL;
}

static void build_bsod_text(const debug_dump_bsod_t *info) {
  dbg_buf_t b = {g_bsod_text, sizeof(g_bsod_text) - 1u};

  dbg_puts(&b, "# Novus debug stop record\n");
  dbg_puts(&b, "stop_code=");
  dbg_hex32(&b, (info != NULL) ? info->code : 0u);
  dbg_puts(&b, "\nvector=");
  dbg_dec(&b, (info != NULL) ? info->vector : 0u);
  dbg_puts(&b, "\nerror_code=");
  dbg_hex64(&b, (info != NULL) ? info->errcode : 0u);
  dbg_puts(&b, "\nhas_exception=");
  dbg_dec(&b, (info != NULL && info->has_exception != 0) ? 1u : 0u);
  dbg_puts(&b, "\nshort_name=");
  dbg_puts(&b, (info != NULL && info->short_name != NULL) ? info->short_name
                                                          : "UNKNOWN");
  dbg_puts(&b, "\n");
}

static void build_mem_image(void) {
  dbg_buf_t b = {(char *)g_mem_file, DEBUG_MEM_HEADER - 1u};
  UINT32 off;

  dbg_puts(&b, "NOVUS DEBUG MEMDUMP v1\n");
  dbg_puts(&b, "dump_phys=0x0\n");
  dbg_puts(&b, "dump_len=");
  dbg_dec(&b, DEBUG_MEMDUMP_SIZE);
  dbg_puts(&b, "\nidentity_map=low-4GiB\n");
  for (off = 0u; off < DEBUG_MEMDUMP_SIZE; off += 4096u) {
    memcpy(g_mem_file + DEBUG_MEM_HEADER + off, (const void *)(UINTN)off,
           4096u);
  }
}

static void build_hw_text(void) {
  dbg_buf_t b = {g_hw_text, sizeof(g_hw_text) - 1u};
  shared_mem_t *sm = shared_mem_get();
  UINT32 n;
  UINT32 i;

  dbg_puts(&b, "# Novus debug hardware inventory v1\n");
  if (sm != NULL) {
    dbg_puts(&b, "cpu_vendor=");
    dbg_puts(&b, sm->cpu_vendor);
    dbg_puts(&b, "\ncpu_brand=");
    dbg_puts(&b, sm->cpu_brand);
    dbg_puts(&b, "\ncpu_cores=");
    dbg_dec(&b, sm->cpu_cores);
    dbg_puts(&b, "\nusable_mem_bytes=");
    dbg_hex64(&b, sm->usable_mem_bytes);
    dbg_puts(&b, "\nram_top_bytes=");
    dbg_hex64(&b, sm->ram_top_bytes);
    dbg_puts(&b, "\n");
  }

  dbg_puts(&b, "[hwcap]\n");
  n = hwcap_snapshot(b.p, (b.left < 49152u) ? b.left : 49152u);
  if (n > 0u && n <= b.left) {
    UINT32 used = n;

    while (used > 0u && (b.p[used - 1u] == '\0' || b.p[used - 1u] == '\n')) {
      used--;
    }
    b.p += used;
    b.left -= used;
  }
  *b.p = '\0';

  dbg_puts(&b, "[pci]\n");
  {
    pci_dev_t *devs = pci_scan_shared((int *)&n);

    for (i = 0u; devs != NULL && i < (UINT32)n; i++) {
      dbg_puts(&b, "pci ");
      dbg_hex32(&b, devs[i].bus);
      dbg_puts(&b, ":");
      dbg_hex32(&b, devs[i].dev);
      dbg_puts(&b, ".");
      dbg_hex32(&b, devs[i].func);
      dbg_puts(&b, " id=");
      dbg_hex32(&b, ((UINT32)devs[i].vendor << 16) | devs[i].device);
      dbg_puts(&b, " class=");
      dbg_hex32(&b, ((UINT32)devs[i].class_code << 16) |
                        ((UINT32)devs[i].subclass << 8) | devs[i].prog_if);
      dbg_puts(&b, " irq=");
      dbg_dec(&b, devs[i].irq);
      dbg_puts(&b, "\n");
    }
  }

  dbg_puts(&b, "[usb]\n");
  usb_port_dump(b.p, b.left);
  {
    UINT32 used = 0u;

    while (used < b.left && b.p[used] != '\0') {
      used++;
    }
    b.p += used;
    b.left -= used;
  }

  dbg_puts(&b, "[block]\n");
  for (i = 0u; i < blkdev_count(); i++) {
    blkdev_t *dev = blkdev_get_at(i);

    if (dev == NULL) {
      continue;
    }
    dbg_puts(&b, "blk ");
    dbg_puts(&b, dev->name);
    dbg_puts(&b, " sectors=");
    dbg_hex64(&b, dev->sector_count);
    dbg_puts(&b, " flags=");
    dbg_hex32(&b, dev->flags);
    dbg_puts(&b, "\n");
  }

  dbg_puts(&b, "[acpi]\n");
  {
    static const char *sigs[] = {"RSDT", "XSDT", "FACP", "MADT", "MCFG",
                                 "HPET", "DSDT"};

    for (i = 0u; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
      const acpi_table_t *t = acpi_find_table(0u, 0u, 0u, sigs[i]);

      dbg_puts(&b, sigs[i]);
      dbg_puts(&b, "=");
      dbg_hex64(&b, (UINT64)(UINTN)t);
      dbg_puts(&b, "\n");
    }
  }

  dbg_puts(&b, "[display]\n");
  dbg_puts(&b, "crtcs=");
  dbg_dec(&b, crtc_count());
  dbg_puts(&b, " mode=");
  dbg_dec(&b, crtc_mode());
  dbg_puts(&b, "\n");
  for (i = 0u; i < crtc_count(); i++) {
    crtc_t *c = crtc_get(i);

    if (c == NULL) {
      continue;
    }
    dbg_puts(&b, "crtc ");
    dbg_dec(&b, i);
    dbg_puts(&b, " ");
    dbg_dec(&b, c->width);
    dbg_puts(&b, "x");
    dbg_dec(&b, c->height);
    dbg_puts(&b, " enabled=");
    dbg_dec(&b, c->enabled);
    dbg_puts(&b, "\n");
  }
}

static void write_one(const char *file, const void *data, UINT32 len,
                      const char *ok_msg, const char *fail_msg) {
  int rc = fat_write_file(&g_dump_fs, file, data, len);

  klog_emit(rc == 0 ? KLOG_INFO : KLOG_ERR, rc == 0 ? ok_msg : fail_msg);
}

void debug_dump_capture(const debug_dump_bsod_t *info) {
  UINT32 log_len;
  UINT32 hw_len;

  if (g_dump_done != 0 || g_dump_running != 0) {
    return;
  }
  g_dump_done = 1;
  g_dump_running = 1;
  klog_emit(KLOG_INFO, "[DBGDUMP] crash dump start");

  if (find_dump_volume() == NULL) {
    klog_emit(KLOG_ERR,
              "[DBGDUMP] no FAT32 volume named DEBUG_FAT32; dump skipped");
    g_dump_running = 0;
    return;
  }

  build_bsod_text(info);
  log_len = klog_snapshot(g_log_text, (UINT32)sizeof(g_log_text));
  build_hw_text();
  hw_len = (UINT32)(dbg_strlen(g_hw_text));
  build_mem_image();

  write_one("BSOD.TXT", g_bsod_text, (UINT32)dbg_strlen(g_bsod_text),
            "[DBGDUMP] wrote BSOD.TXT", "[DBGDUMP] BSOD.TXT write failed");
  write_one("SERIAL.LOG", g_log_text, log_len,
            "[DBGDUMP] wrote SERIAL.LOG", "[DBGDUMP] SERIAL.LOG write failed");
  write_one("HWTABLE.TXT", g_hw_text, hw_len,
            "[DBGDUMP] wrote HWTABLE.TXT",
            "[DBGDUMP] HWTABLE.TXT write failed");
  write_one("MEMDUMP.BIN", g_mem_file,
            (UINT32)sizeof(g_mem_file),
            "[DBGDUMP] wrote MEMDUMP.BIN",
            "[DBGDUMP] MEMDUMP.BIN write failed");

  fat_unmount(&g_dump_fs);
  klog_emit(KLOG_INFO, "[DBGDUMP] crash dump end");
  g_dump_running = 0;
}

void debug_dump_panic(const char *code, const char *detail) {
  debug_dump_bsod_t info;

  (void)detail;
  memset(&info, 0, sizeof(info));
  info.short_name = (code != NULL) ? code : "UNKNOWN";
  debug_dump_capture(&info);
}

#endif /* NOVUS_DEBUG_DUMP */
