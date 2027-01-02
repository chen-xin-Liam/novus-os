/*
 * Host-side checks for USB hotplug auto-mount, write-protect distinction,
 * mount/unmount messages and hot-unplug file protection.
 *
 * The real kernel/mountcfg.c, kernel/media_event.c and fs/vfs_mount.c are
 * compiled; only the block layer and the file-system back ends are fake.
 * The fake block layer implements partition views and the real MEDIA_GONE /
 * READONLY / USB flag semantics closely enough to drive the mount service
 * through plug, unplug, busy-unplug, replug and MBR-partitioned media.
 */
#include "../kernel/errno.h"
#include <stdio.h>
#include <string.h>
#include "kernel.h"
#include "novus/block.h"
#include "vfs.h"
#include "vfs_mount.h"
#include "mountcfg.h"
#include "media_event.h"
#include "fat.h"
#include "iso9660.h"
#include "ntfs.h"
#include "ext4.h"
#include "exfat/exfat.h"

static int checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

/* ------------------------------------------------------------------ */
/* Fake block layer with real MEDIA_GONE / partition semantics          */
/* ------------------------------------------------------------------ */

typedef struct fake_disk {
  UINT8 *img;
  UINT64 bytes;
} fake_disk_t;

typedef struct fake_part {
  blkdev_t dev;
  blkdev_t *parent;
  UINT64 first;
  UINT64 count;
  char name[16];
  int used;
} fake_part_t;

static fake_part_t g_parts[BLKDEV_MAX_DEVICES];
static blkdev_t   *g_table[BLKDEV_MAX_DEVICES];
static UINTN       g_table_n;
static UINT64      g_ticks;
static int         g_writes;

UINT64 sched_ticks(void) { return g_ticks; }

static fake_part_t *part_of(const blkdev_t *dev) {
  if (dev == NULL || dev < &g_parts[0].dev ||
      dev >= &g_parts[BLKDEV_MAX_DEVICES].dev) {
    return NULL;
  }
  return &g_parts[dev - &g_parts[0].dev];
}

blkdev_t *blkdev_partition_parent(const blkdev_t *dev) {
  fake_part_t *p = part_of(dev);

  if (p != NULL && p->used != 0 && (dev->flags & BLKDEV_FLAG_PARTITION) != 0u) {
    return p->parent;
  }
  return NULL;
}

int blkdev_registered(const blkdev_t *dev) {
  UINTN i;

  for (i = 0; i < g_table_n; i++) {
    if (g_table[i] == dev) {
      return 1;
    }
  }
  return 0;
}

UINTN blkdev_count(void) { return g_table_n; }

blkdev_t *blkdev_get_at(UINTN index) {
  return (index < g_table_n) ? g_table[index] : NULL;
}

blkdev_t *blkdev_get_by_name(const char *name) {
  UINTN i;

  if (name == NULL) {
    return NULL;
  }
  for (i = 0; i < g_table_n; i++) {
    if (g_table[i]->name != NULL && strcmp(g_table[i]->name, name) == 0) {
      return g_table[i];
    }
  }
  return NULL;
}

static int fake_xfer(blkdev_t *dev, UINT64 sector, UINTN count, void *buf,
                     int is_write) {
  fake_part_t *p;
  fake_disk_t *d;
  UINT64 off;
  UINT64 len;

  if (dev == NULL || count == 0u) {
    return 0;
  }
  if ((dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0u) {
    return -1;
  }
  if (is_write && (dev->flags & BLKDEV_FLAG_READONLY) != 0u) {
    return -1;
  }
  if (sector > dev->sector_count ||
      (UINT64)count > dev->sector_count - sector) {
    return -1;
  }
  if ((dev->flags & BLKDEV_FLAG_PARTITION) != 0u) {
    p = (fake_part_t *)dev->ctx;
    if (p == NULL || p->parent == NULL) {
      return -1;
    }
    return fake_xfer(p->parent, p->first + sector, count, buf, is_write);
  }
  d = (fake_disk_t *)dev->ctx;
  off = sector * BLKDEV_SECTOR_SIZE;
  len = (UINT64)count * BLKDEV_SECTOR_SIZE;
  if (d == NULL || d->img == NULL || off + len > d->bytes) {
    return -1;
  }
  if (is_write) {
    memcpy(d->img + off, buf, (size_t)len);
    g_writes++;
  } else {
    memcpy(buf, d->img + off, (size_t)len);
  }
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return fake_xfer(dev, sector, count, buf, 0);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count,
                 const void *buf) {
  return fake_xfer(dev, sector, count, (void *)buf, 1);
}

blkdev_t *blkdev_partition_init(const char *name, blkdev_t *parent,
                                UINT64 first_sector, UINT64 sector_count) {
  UINTN i;
  fake_part_t *p;

  if (name == NULL || parent == NULL || sector_count == 0u ||
      strlen(name) >= 16u ||
      first_sector > parent->sector_count ||
      sector_count > parent->sector_count - first_sector) {
    return NULL;
  }
  if (g_table_n >= BLKDEV_MAX_DEVICES) {
    return NULL;
  }
  for (i = 0; i < BLKDEV_MAX_DEVICES; i++) {
    if (g_parts[i].used == 0) {
      break;
    }
  }
  if (i >= BLKDEV_MAX_DEVICES) {
    return NULL;
  }
  p = &g_parts[i];
  memset(p, 0, sizeof(*p));
  p->used = 1;
  p->parent = parent;
  p->first = first_sector;
  p->count = sector_count;
  memcpy(p->name, name, strlen(name) + 1u);
  p->dev.name = p->name;
  p->dev.sector_count = sector_count;
  p->dev.block_size = blkdev_block_size(parent);
  p->dev.flags = BLKDEV_FLAG_PARTITION |
                 (parent->flags & (BLKDEV_FLAG_READONLY |
                                   BLKDEV_FLAG_REMOVABLE |
                                   BLKDEV_FLAG_BOOT_ONLY |
                                   BLKDEV_FLAG_USB |
                                   BLKDEV_FLAG_MEDIA_GONE));
  p->dev.ctx = p;
  g_table[g_table_n++] = &p->dev;
  return &p->dev;
}

int blkdev_release(blkdev_t *dev) {
  UINTN i;
  UINTN j;
  fake_part_t *p;

  if (dev == NULL) {
    return -1;
  }
  for (i = 0; i < g_table_n; i++) {
    if (g_table[i] == dev) {
      break;
    }
  }
  if (i >= g_table_n) {
    return -1;
  }
  if ((dev->flags & BLKDEV_FLAG_PARTITION) == 0u) {
    for (;;) {
      blkdev_t *child = NULL;

      for (j = 0; j < g_table_n; j++) {
        blkdev_t *cand = g_table[j];

        if (cand != dev &&
            (cand->flags & BLKDEV_FLAG_PARTITION) != 0u &&
            blkdev_partition_parent(cand) == dev) {
          child = cand;
          break;
        }
      }
      if (child == NULL) {
        break;
      }
      (void)blkdev_release(child);
    }
    for (i = 0; i < g_table_n; i++) {
      if (g_table[i] == dev) {
        break;
      }
    }
    if (i >= g_table_n) {
      return -1;
    }
  }
  for (j = i; j + 1u < g_table_n; j++) {
    g_table[j] = g_table[j + 1u];
  }
  g_table[--g_table_n] = NULL;
  p = part_of(dev);
  if (p != NULL) {
    memset(p, 0, sizeof(*p));
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Fake VFS root and back ends                                         */
/* ------------------------------------------------------------------ */

static UINT32 root_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs; (void)dir; (void)name;
  return 0u;
}
static INT64 root_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                       UINT32 len) {
  (void)fs; (void)ino; (void)off; (void)buf; (void)len;
  return -1;
}
static int root_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs; (void)ino; (void)size; (void)mode;
  return -1;
}
static vfs_fs_t g_root;
vfs_fs_t *vfs_root(void) { return &g_root; }
UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs; (void)path;
  return 0u;
}
int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count) {
  (void)fs; (void)ino;
  if (count != NULL) {
    *count = 0u;
  }
  return 0;
}

static int fat_mounts, fat_unmounts, sync_count, sync_error;
static blkdev_t *last_fat_dev;
static vfs_fs_t *busy_view;

int sched_fs_busy(const struct vfs_fs *fs, UINT32 ino) {
  return ino == 0u && fs == busy_view;
}

static int fake_sync(vfs_fs_t *view) {
  (void)view;
  sync_count++;
  return sync_error;
}

int fat_mount(fat_fs_t *fs, blkdev_t *dev) {
  fat_mounts++;
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  last_fat_dev = dev;
  return 0;
}
void fat_unmount(fat_fs_t *fs) {
  fat_unmounts++;
  if (fs != NULL) {
    fs->mounted = 0u;
    fs->dev = NULL;
  }
}
void fat_vfs_init(vfs_fs_t *view, fat_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_FAT;
  view->ctx = fs;
  view->readonly = ((fs->dev->flags &
                     (BLKDEV_FLAG_READONLY | BLKDEV_FLAG_MEDIA_GONE)) != 0u)
                      ? 1u : 0u;
  view->sync = fake_sync;
}

int exfat_probe(blkdev_t *dev) { (void)dev; return 0; }
int exfat_mount(vfs_fs_t *view, exfat_fs_t *fs, blkdev_t *dev) {
  memset(fs, 0, sizeof(*fs));
  memset(view, 0, sizeof(*view));
  fs->dev = dev;
  view->kind = VFS_KIND_EXFAT;
  view->ctx = fs;
  view->readonly = ((dev->flags &
                     (BLKDEV_FLAG_READONLY | BLKDEV_FLAG_MEDIA_GONE)) != 0u)
                      ? 1u : 0u;
  view->sync = fake_sync;
  return 0;
}
void exfat_unmount(exfat_fs_t *fs) { memset(fs, 0, sizeof(*fs)); }

int ext4_probe(blkdev_t *dev) { (void)dev; return 0; }
int ext4_mount(ext4_fs_t *fs, blkdev_t *dev) {
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1;
  return 0;
}
void ext4_unmount(ext4_fs_t *fs) { (void)fs; }
void ext4_vfs_init(vfs_fs_t *view, ext4_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_EXT4;
  view->ctx = fs;
  view->root = 2u;
}

int ntfs_probe(blkdev_t *dev) { (void)dev; return 0; }
int ntfs_mount(ntfs_fs_t *fs, blkdev_t *dev) {
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  return 0;
}
void ntfs_unmount(ntfs_fs_t *fs) { (void)fs; }
void ntfs_vfs_init(vfs_fs_t *view, ntfs_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_NTFS;
  view->ctx = fs;
  view->root = 5u;
}

int iso9660_mount(iso9660_fs_t *fs, blkdev_t *dev) {
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  return 0;
}
void iso9660_unmount(iso9660_fs_t *fs) { (void)fs; }
void iso9660_vfs_init(vfs_fs_t *view, iso9660_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_ISO9660;
  view->ctx = fs;
  view->readonly = 1u;
}

int novusfs_mount(novusfs_fs_t *fs, blkdev_t *dev) {
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1;
  return 0;
}
void novusfs_unmount(novusfs_fs_t *fs) { (void)fs; }
void vfs_novusfs_init(vfs_fs_t *view, novusfs_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_NOVUSFS;
  view->ctx = fs;
  view->root = 1u;
}

/* ------------------------------------------------------------------ */
/* Test images and helpers                                             */
/* ------------------------------------------------------------------ */

static UINT8 g_img[5000u * 512u];

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static void img_fat_superfloppy(void) {
  memset(g_img, 0, sizeof(g_img));
  memcpy(g_img + 82, "FAT32   ", 8);
  g_img[510] = 0x55u;
  g_img[511] = 0xAAu;
}

static void img_mbr_fat(UINT64 sectors) {
  UINT64 off = 2048u * 512u;

  memset(g_img, 0, sizeof(g_img));
  g_img[446 + 4] = 0x0Bu;
  put32(g_img + 446 + 8, 2048u);
  put32(g_img + 446 + 12, (UINT32)(sectors - 2048u));
  g_img[510] = 0x55u;
  g_img[511] = 0xAAu;
  memcpy(g_img + off + 82, "FAT32   ", 8);
  g_img[off + 510] = 0x55u;
  g_img[off + 511] = 0xAAu;
}

static void disk_setup(fake_disk_t *disk, blkdev_t *dev, const char *name,
                       UINT64 sectors, UINT32 flags) {
  memset(disk, 0, sizeof(*disk));
  disk->img = g_img;
  disk->bytes = sizeof(g_img);
  memset(dev, 0, sizeof(*dev));
  dev->name = name;
  dev->sector_count = sectors;
  dev->block_size = 512u;
  dev->flags = flags;
  dev->ctx = disk;
}

static int add_dev(blkdev_t *dev) {
  if (g_table_n >= BLKDEV_MAX_DEVICES) {
    return -1;
  }
  g_table[g_table_n++] = dev;
  return 0;
}

static void advance_poll(void) {
  g_ticks += 100u;
  mountcfg_poll();
}

static int pop_event(media_event_t *ev) {
  return media_event_next(ev);
}

static void reset_env(void) {
  static const char *paths[] = {
    "/media/usb0", "/media/usb1", "/media/usb2", "/media/usb3",
    "/media/cdrom0", "/media/cdrom1", "/disk0", "/disk1"
  };
  UINT32 i;

  busy_view = NULL;
  sync_error = 0;
  for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    if (vfs_mount_find_path(paths[i]) != NULL) {
      (void)mountcfg_umount(paths[i]);
    }
  }
  memset(g_parts, 0, sizeof(g_parts));
  memset(g_table, 0, sizeof(g_table));
  g_table_n = 0;
  fat_mounts = 0;
  fat_unmounts = 0;
  sync_count = 0;
  g_writes = 0;
  last_fat_dev = NULL;
  g_ticks = 0;
  memset(&g_root, 0, sizeof(g_root));
  g_root.kind = VFS_KIND_NOVUSFS;
  g_root.root = 1u;
  g_root.lookup = root_lookup;
  g_root.read = root_read;
  g_root.stat = root_stat;
  (void)mountcfg_apply(); /* resets poll/event/fail state, registers root */
  g_ticks = 0;
}

int main(void) {
  /* 1. Write-protected USB stick (USB flag + READONLY) auto-mounts at
   *    /media/usb0 as read-only, not misnamed as a CD-ROM. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;
    media_event_t ev;
    const vfs_mount_t *m;

    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB |
               BLKDEV_FLAG_READONLY);
    add_dev(&dev);
    advance_poll();
    m = vfs_mount_find_path("/media/usb0");
    CHECK(m != NULL);
    CHECK(m != NULL && m->readonly == 1u);
    CHECK(m != NULL && strcmp(m->fstype, "fat") == 0);
    CHECK(m != NULL && strcmp(m->dev, "usb0") == 0);
    CHECK(fat_mounts == 1 && last_fat_dev == &dev);
    CHECK(vfs_mount_find_path("/media/cdrom0") == NULL);
    CHECK(pop_event(&ev) == 1);
    CHECK(ev.kind == MEDIA_EVT_MOUNTED);
    CHECK(ev.readonly == 1u);
    CHECK(strcmp(ev.path, "/media/usb0") == 0);
    CHECK(strcmp(ev.dev, "usb0") == 0);
    CHECK(media_event_count() == 0u);
    CHECK(blkdev_write(&dev, 0, 1, g_img) == -1);
  }

  /* 2. Writable USB stick mounts read-write, periodic flush runs, and a
   *    busy hot-unplug first switches the volume read-only and warns, then
   *    detaches and unregisters the old block device once idle. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;
    media_event_t ev;
    const vfs_mount_t *m;
    int sync_before;

    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb01", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    m = vfs_mount_find_path("/media/usb1");
    CHECK(m != NULL && m->readonly == 0u);
    CHECK(m != NULL && strcmp(m->dev, "usb1") == 0);
    CHECK(last_fat_dev == &dev);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_MOUNTED &&
          ev.readonly == 0u && strcmp(ev.path, "/media/usb1") == 0);
    CHECK(fat_unmounts == 0);

    sync_before = sync_count;
    g_ticks += 250u;
    mountcfg_poll();
    CHECK(sync_count == sync_before + 1);

    busy_view = m->fs;
    dev.flags |= BLKDEV_FLAG_MEDIA_GONE;
    advance_poll();
    m = vfs_mount_find_path("/media/usb1");
    CHECK(m != NULL);
    CHECK(m != NULL && m->readonly == 1u && m->fs->readonly == 1u);
    CHECK(fat_unmounts == 0);
    CHECK(blkdev_registered(&dev) == 1);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_REMOVED &&
          ev.busy == 1u && ev.readonly == 1u &&
          strcmp(ev.path, "/media/usb1") == 0);

    busy_view = NULL;
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb1") == NULL);
    CHECK(fat_unmounts == 1);
    CHECK(blkdev_registered(&dev) == 0);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_REMOVED &&
          ev.busy == 0u && strcmp(ev.path, "/media/usb1") == 0);

    /* Reinsert: reuse the same block object/name like the xHCI disk slot
     * does after the old registration was retired. It must mount again. */
    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb01", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    m = vfs_mount_find_path("/media/usb1");
    CHECK(m != NULL && m->readonly == 0u && last_fat_dev == &dev);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_MOUNTED &&
          strcmp(ev.path, "/media/usb1") == 0);
  }

  /* 3. A manual umount is remembered so the poll does not immediately mount
   *    the same stick again; pulling it clears the suppression so a replug
   *    mounts normally. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;

    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") != NULL);
    CHECK(mountcfg_umount("/media/usb0") == 0);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") == NULL);
    dev.flags |= BLKDEV_FLAG_MEDIA_GONE;
    advance_poll();
    CHECK(blkdev_registered(&dev) == 0);
    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") != NULL);
  }

  /* 4. A normally formatted MBR stick: no file system at sector 0, one FAT
   *    primary partition. The service carves a partition view and mounts it;
   *    umount releases the view and keeps the whole disk registered. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;
    media_event_t ev;
    const vfs_mount_t *m;

    img_mbr_fat(4096u);
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    m = vfs_mount_find_path("/media/usb0");
    CHECK(m != NULL && strcmp(m->fstype, "fat") == 0);
    CHECK(last_fat_dev != NULL && last_fat_dev != &dev);
    CHECK(last_fat_dev != NULL && (last_fat_dev->flags & BLKDEV_FLAG_PARTITION));
    CHECK(last_fat_dev != NULL && blkdev_partition_parent(last_fat_dev) == &dev);
    CHECK(last_fat_dev != NULL && last_fat_dev->sector_count == 2048u);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_MOUNTED &&
          strcmp(ev.path, "/media/usb0") == 0);
    CHECK(mountcfg_umount("/media/usb0") == 0);
    CHECK(last_fat_dev != NULL && blkdev_registered(last_fat_dev) == 0);
    CHECK(blkdev_registered(&dev) == 1);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") == NULL);
  }

  /* 5. Unrecognised medium: one failure event, no repeat every poll, and the
   *    failure suppression is cleared when the medium is pulled and a valid
   *    stick appears in the same slot. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;
    media_event_t ev;

    memset(g_img, 0, sizeof(g_img));
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") == NULL);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_FAILED &&
          ev.reason == MEDIA_REASON_UNRECOGNISED &&
          strcmp(ev.dev, "usb00") == 0);
    advance_poll();
    CHECK(media_event_count() == 0u);
    dev.flags |= BLKDEV_FLAG_MEDIA_GONE;
    advance_poll();
    CHECK(blkdev_registered(&dev) == 0);
    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb00", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB);
    add_dev(&dev);
    advance_poll();
    CHECK(vfs_mount_find_path("/media/usb0") != NULL);
    CHECK(pop_event(&ev) == 1 && ev.kind == MEDIA_EVT_MOUNTED);
  }

  /* 6. Logical name follows the driver disk slot (usb03 -> usb3), and a
   *    write-protected USB disk still uses usbN rather than cdromN. */
  reset_env();
  {
    fake_disk_t disk;
    blkdev_t dev;
    const vfs_mount_t *m;

    img_fat_superfloppy();
    disk_setup(&disk, &dev, "usb03", 4096u,
               BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB |
               BLKDEV_FLAG_READONLY);
    add_dev(&dev);
    advance_poll();
    m = vfs_mount_find_path("/media/usb3");
    CHECK(m != NULL && m->readonly == 1u && strcmp(m->dev, "usb3") == 0);
  }

  /* 7. Event ring keeps the newest events and drops the oldest when full. */
  {
    media_event_t ev;
    UINT32 i;

    media_event_reset();
    for (i = 0; i < MEDIA_EVENT_MAX + 2u; i++) {
      memset(&ev, 0, sizeof(ev));
      ev.kind = MEDIA_EVT_MOUNTED;
      ev.reason = i;
      media_event_push(&ev);
    }
    CHECK(media_event_count() == MEDIA_EVENT_MAX);
    for (i = 2u; i < MEDIA_EVENT_MAX + 2u; i++) {
      CHECK(pop_event(&ev) == 1);
      CHECK(ev.reason == i);
    }
    CHECK(pop_event(&ev) == 0);
  }

  printf("[USB-AUTOMOUNT-TEST] %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
