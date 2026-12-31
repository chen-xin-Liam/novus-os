/**
 * Novus OS - M3 boot-stage orchestration (A core, BSP).
 *
 * Everything that touches real hardware happens here, before
 * ExitBootServices. Once boot services are gone the firmware's block I/O
 * and FAT drivers are gone with them, so no later stage can read a disk
 * or a file - which is why this file, and not the kernel, is where the
 * system partition is located, where its Merkle tree is verified, where
 * the live root is read off the ESP, and where an install is performed.
 *
 * What it leaves behind for the kernel is written into the spec 2.3
 * shared memory block: the integrity verdict, the root hash, and the
 * physical range of the reserved pages holding the live root image.
 *
 * Ordering rules that matter:
 *
 *   - block devices are probed first, because everything else needs one;
 *   - the NovusFS allocator is pointed at AllocatePool for the duration
 *     of the boot stage and restored to the kernel heap before the
 *     kernel starts, or the kernel would call into dead boot services;
 *   - boot-only devices are detached as the very last step before
 *     ExitBootServices, so no firmware pointer survives into the kernel.
 *
 * Nothing here halts on failure. A missing system partition, a failed
 * verification or an unreadable ESP is reported and the boot continues
 * in whatever degraded form is left (README 3.4, 17).
 */

#include "bootio.h"
#include "uefi.h"
#include "cpu.h"      /* cpuid: the boot stage clock reads the TSC ratio */
#include "kernel.h"
#include "nd.h"
#include "shared_mem.h"
#include "novus/block.h"
#include "gpt.h"
#include "novusfs.h"
#include "nkm.h"

#ifndef CONFIG_NOVUS_MERKLE
#define CONFIG_NOVUS_MERKLE 1
#endif
#ifndef CONFIG_NOVUS_NKM
#define CONFIG_NOVUS_NKM 1
#endif
#ifndef CONFIG_NOVUS_INSTALLER
#define CONFIG_NOVUS_INSTALLER 1
#endif
/* The text installer is the fallback for a machine with no framebuffer.
 * The default path boots the kernel and shows the graphical wizard, so
 * this stays off unless a config turns it on. */
#ifndef CONFIG_NOVUS_INSTALLER_TEXT
#define CONFIG_NOVUS_INSTALLER_TEXT 0
#endif

/* EFI_ALLOCATE_TYPE: 0 == AllocateAnyPages. */
#define NOVUS_EFI_ALLOCATE_ANY_PAGES 0

static EFI_HANDLE         g_image;
static EFI_SYSTEM_TABLE  *g_st;
static EFI_BOOT_SERVICES *g_bs;

static EFI_FILE_PROTOCOL *g_esp_root;

/* Which loader actually delivered a file: 1 = firmware SimpleFileSystem,
 * 2 = built-in FAT reader. Published through shared memory for the kernel's
 * boot diagnostics. */
static UINT32 g_dbg_route;

/* Live root: reserved pages, handed to the kernel through shared
 * memory. Reserved memory is not reported as conventional, so the PMM
 * will not hand it out again after ExitBootServices. */
static UINT64 g_live_base;
static UINT64 g_live_size;

/* ESP template for the in-system installer (BOOTX64.EFI + SYSTEM.IMG).
 * Staged for the same reason as the live root: after ExitBootServices
 * nothing can read the live medium any more. */
static UINT64 g_esp_tpl_base;
static UINT64 g_esp_tpl_size;

/* Root USB port the live medium was booted from (0 = not a USB device).
 * The kernel's USB driver marks the disk on that port as the running
 * system, so the installer can refuse to write over it. */
static UINT32 g_boot_usb_port;
static UINT32 g_boot_is_usb;
/* Controller function (dev << 8 | fn) the boot volume hangs off, from the
 * PCI node of its device path; 0xFFFFFFFF when the path named no controller. */
static UINT32 g_boot_ctrl_df = 0xFFFFFFFFu;

/* ------------------------------------------------------------------ */
/* Allocator for filesystem buffers                                    */
/* ------------------------------------------------------------------ */
/* The boot stage has no kernel heap. NovusFS takes its allocator
 * through an explicit setter, so this is where EFI AllocatePool is
 * spliced in - and restored again in stage3_finish(). */

/* Large EFI pool allocations are unreliable; track anything over 1 MiB
 * and use AllocatePages / FreePages for it. */
#define EFI_BIG_THRESHOLD (1u << 20)

typedef struct {
  VOID   *ptr;
  UINT64  pages;
} efi_big_alloc_t;

static efi_big_alloc_t efi_big_allocs[8];
static UINTN           efi_big_alloc_count = 0;

static void *efi_alloc(UINT64 bytes) {
  VOID *p = NULL;
  UINTN n = (UINTN)bytes;

  if (g_bs == NULL) {
    return NULL;
  }
  if (n == 0) {
    n = 1;
  }
  if (bytes >= EFI_BIG_THRESHOLD && efi_big_alloc_count < 8) {
    EFI_PHYSICAL_ADDRESS addr = 0;
    UINT64               pages = (bytes + 4095u) / 4096u;

    if (g_bs->AllocatePages(NOVUS_EFI_ALLOCATE_ANY_PAGES, EfiLoaderData,
                            (UINTN)pages, &addr) == EFI_SUCCESS) {
      efi_big_allocs[efi_big_alloc_count].ptr = (VOID *)(UINTN)addr;
      efi_big_allocs[efi_big_alloc_count].pages = pages;
      efi_big_alloc_count++;
      return (VOID *)(UINTN)addr;
    }
  }
  if (g_bs->AllocatePool(EfiLoaderData, n, &p) != EFI_SUCCESS) {
    return NULL;
  }
  return p;
}

static void efi_free(void *ptr) {
  UINTN i;

  if (g_bs == NULL || ptr == NULL) {
    return;
  }
  for (i = 0; i < efi_big_alloc_count; i++) {
    if (efi_big_allocs[i].ptr == ptr) {
      g_bs->FreePages((EFI_PHYSICAL_ADDRESS)(UINTN)ptr,
                      (UINTN)efi_big_allocs[i].pages);
      efi_big_alloc_count--;
      if (i < efi_big_alloc_count) {
        efi_big_allocs[i] = efi_big_allocs[efi_big_alloc_count];
      }
      return;
    }
  }
  if (g_bs != NULL && ptr != NULL) {
    g_bs->FreePool(ptr);
  }
}

/* ------------------------------------------------------------------ */
/* EFI system partition: files through the firmware FAT driver         */
/* ------------------------------------------------------------------ */

static EFI_STATUS open_by_guid(EFI_HANDLE handle, EFI_GUID *guid,
                               VOID **out) {
  return g_bs->OpenProtocol(handle, guid, out, g_image, NULL,
                            EFI_OPEN_PROTOCOL_GET_PROTOCOL);
}

/* Open the FAT volume the image itself was loaded from. Using the
 * loaded-image DeviceHandle rather than the first SimpleFileSystem
 * instance is what makes the choice correct on a machine with several
 * FAT volumes - an internal disk and a USB stick, say. */
/* Which of the two ways of reaching the ESP was used. It is reported
 * because the difference is not academic: a firmware that offers no
 * SimpleFileSystem for the boot image is not broken, it just means every
 * file the loader needs has to come through the built-in FAT reader, and
 * on a machine that then cannot read something, this line says which
 * half of the pair is missing. */
static const char *g_esp_via = "none";

/* The root port of a USB device path: the first messaging node of type
 * USB carries the port on the hub it hangs off. Zero when the live medium
 * is not USB (a CD or a hard disk). */
static void say(const CHAR16 *s);
static void say_line(const CHAR16 *s);
static void say_ms(const char *tag);
static void say_span(const char *tag, UINT64 from, UINT64 to);
static UINT64 boot_ms(void);
static int prefetch_take(const CHAR16 *path, UINT8 **out_buf, UINT64 *out_len);

/* Walk a device path: the PCI node before the USB node names the controller
 * function, the USB node names the root port the device hangs off. */
static int dp_usb_hit(EFI_DEVICE_PATH_PROTOCOL *dp, UINT32 *devfn,
                      UINT32 *port) {
  UINT8 *p = (UINT8 *)dp;
  int    seen_pci = 0;
  UINT32 df = 0u;

  while (p != NULL && p[0] != 0x7Fu) { /* END_ENTIRE_DEVICE_PATH */
    UINT16 len = (UINT16)p[2] | (UINT16)((UINT16)p[3] << 8);

    if (len < 4u) {
      break;
    }
    if (p[0] == 0x01u && p[1] == 0x01u && len >= 6u) { /* HARDWARE / PCI */
      df = ((UINT32)p[5] << 8) | (UINT32)p[4];
      seen_pci = 1;
    } else if (p[0] == 0x03u && p[1] == 0x05u) { /* MESSAGING / USB */
      if (devfn != NULL) {
        *devfn = seen_pci ? df : 0xFFFFFFFFu;
      }
      if (port != NULL) {
        *port = (UINT32)p[4];
      }
      return 1;
    }
    p += len;
  }
  return 0;
}

static UINT32 g_fw_usb_n;
static UINT32 g_fw_usb[8];

/* What the firmware itself sees on the USB roots, read off the device paths
 * it published before ExitBootServices. The kernel has no way to ask the
 * firmware anything afterwards, and the machine has no serial port, so this
 * is the only cross-check that survives: if the firmware booted off a port
 * the kernel's own controller dump calls idle, the photograph says so. */
static void fw_usb_probe(void) {
  EFI_GUID    dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
  EFI_HANDLE *handles = NULL;
  UINTN       count = 0u;
  UINTN       i;

  g_fw_usb_n = 0u;
  if (g_bs == NULL) {
    return;
  }
  if (g_bs->LocateHandleBuffer(ByProtocol, &dp_guid, NULL,
                               &count, &handles) != EFI_SUCCESS ||
      handles == NULL) {
    return;
  }
  for (i = 0u; i < count; i++) {
    EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
    UINT32                    df = 0u;
    UINT32                    port = 0u;
    UINT32                    rec;
    UINT32                    k;

    if (open_by_guid(handles[i], &dp_guid, (VOID **)&dp) != EFI_SUCCESS ||
        dp == NULL) {
      continue;
    }
    if (dp_usb_hit(dp, &df, &port) == 0) {
      continue;
    }
    rec = (df << 8) | (port & 0xFFu);
    for (k = 0u; k < g_fw_usb_n; k++) {
      if (g_fw_usb[k] == rec) {
        break;
      }
    }
    if (k != g_fw_usb_n) {
      continue; /* the same device behind several volume handles */
    }
    if (g_fw_usb_n >= 8u) {
      break;
    }
    g_fw_usb[g_fw_usb_n++] = rec;
  }
  g_bs->FreePool(handles);
}

/* Is the volume we booted from sitting on a USB controller?
 *
 * The loaded image only carries a file path node, but the volume handle
 * knows the whole chain - the controller and the port the medium sits on.
 * That is the address the kernel's USB driver compares against. */
static UINT32 volume_usb_port(EFI_HANDLE volume) {
  EFI_GUID                   dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
  EFI_DEVICE_PATH_PROTOCOL  *dp = NULL;
  UINT8                     *p;

  if (volume == NULL ||
      open_by_guid(volume, &dp_guid, (VOID **)&dp) != EFI_SUCCESS ||
      dp == NULL) {
    return 0;
  }
  {
    UINT32 df = 0u;
    UINT32 port = 0u;

    if (dp_usb_hit(dp, &df, &port) != 0) {
      g_boot_is_usb = 1;
      g_boot_ctrl_df = df;
      return port;
    }
  }
  p = (UINT8 *)dp;
  while (p[0] != 0x7Fu) { /* END_ENTIRE_DEVICE_PATH */
    UINT16 len = (UINT16)p[2] | (UINT16)((UINT16)p[3] << 8);

    if (len < 4u) {
      break;
    }
    if (p[0] == 0x03u && p[1] == 0x05u) { /* MESSAGING / USB */
      g_boot_is_usb = 1;
      g_boot_ctrl_df = 0xFFFFFFFFu;
      return (UINT32)p[4];
    }
    p += len;
  }
  return 0;
}

static int esp_open(void) {
  EFI_GUID lip_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
  EFI_GUID sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
  EFI_LOADED_IMAGE_PROTOCOL       *li = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;

  if (open_by_guid(g_image, &lip_guid, (VOID **)&li) == EFI_SUCCESS &&
      li != NULL && li->DeviceHandle != NULL) {
    if (open_by_guid(li->DeviceHandle, &sfs_guid, (VOID **)&sfs) ==
            EFI_SUCCESS &&
        sfs != NULL) {
      if (sfs->OpenVolume(sfs, &g_esp_root) == EFI_SUCCESS &&
          g_esp_root != NULL) {
        g_esp_via = "firmware FS on the boot device";
        g_boot_usb_port = volume_usb_port(li->DeviceHandle);
        return 0;
      }
    }
  }

  /* Fallback: any SimpleFileSystem instance. Still better than not
   * booting, and the log says so. */
  if (g_bs->LocateProtocol(&sfs_guid, NULL, (VOID **)&sfs) == EFI_SUCCESS &&
      sfs != NULL && sfs->OpenVolume(sfs, &g_esp_root) == EFI_SUCCESS &&
      g_esp_root != NULL) {
    g_esp_via = "firmware FS, first volume offered";
    return 0;
  }
  g_esp_root = NULL;
  g_esp_via = "none";
  return -1;
}

/* Forward: the built-in FAT32 reader lives below the partition
 * wrapper, but esp_read may call it as a fallback. */
static int fat32_read_file(const CHAR16 *path, UINT8 **out_buf,
                           UINT64 *out_len);

/* Read a whole file into a freshly allocated pool buffer. Uses the
 * firmware's SimpleFileSystem when it is available; otherwise falls
 * back to the built-in FAT32 reader, which is needed on firmwares that
 * only expose Block I/O for the boot device. */
/* Forward: the console helpers live further down, below the FAT reader
 * this file already declares ahead of its own definition. */
static void esp_report_route(const char *via, blkdev_t *dev);

static int esp_read(const CHAR16 *path, UINT8 **out_buf, UINT64 *out_len) {
  EFI_GUID           info_guid = EFI_FILE_INFO_ID;
  UINT8              info_buf[512];
  UINTN              info_size = sizeof(info_buf);
  EFI_FILE_PROTOCOL *f = NULL;
  UINT64             size;
  UINT8             *buf;
  UINTN              got;
  UINT64             t0 = boot_ms();

  /* A payload already staged during the menu countdown: hand the buffer
   * over instead of reading the medium twice. The cache drops it, so the
   * caller owns the memory and frees it as usual. */
  {
    UINT8 *pbuf = NULL;
    UINT64 plen = 0;

    if (prefetch_take(path, &pbuf, &plen) == 0) {
      *out_buf = pbuf;
      *out_len = plen;
      g_dbg_route = 2u;
      say_span("prefetched payload taken", t0, boot_ms());
      return 0;
    }
  }

  /* Prefer the built-in FAT reader. It reads the volume through Block I/O
   * directly and is immune to firmware file-protocol bugs - OVMF's FAT
   * driver (FatPkg) returns garbage for parts of large files, which
   * corrupts the 8 MiB SYSTEM.IMG on the live ISO. Fall back to the
   * firmware SimpleFileSystem only if the built-in reader cannot find the
   * volume on any block device. */
  if (fat32_read_file(path, out_buf, out_len) == 0) {
    g_dbg_route = 2u;
    say_span("fat read done", t0, boot_ms());
    return 0;
  }
  say_span("fat miss", t0, boot_ms());
  t0 = boot_ms();

  if (g_esp_root == NULL) {
    return -1;
  }
  if (g_esp_root->Open(g_esp_root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ,
                       0) != EFI_SUCCESS ||
      f == NULL) {
    return -1;
  }
  if (f->GetInfo(f, &info_guid, &info_size, info_buf) != EFI_SUCCESS) {
    f->Close(f);
    return -1;
  }
  size = ((EFI_FILE_INFO *)info_buf)->FileSize;
  if (size == 0 || size > (64u * 1024u * 1024u)) {
    f->Close(f);
    return -1;
  }
  buf = (UINT8 *)efi_alloc(size);
  if (buf == NULL) {
    f->Close(f);
    return -1;
  }
  got = (UINTN)size;
  if (f->Read(f, &got, buf) != EFI_SUCCESS || (UINT64)got != size) {
    efi_free(buf);
    f->Close(f);
    return -1;
  }
  f->Close(f);
  *out_buf = buf;
  *out_len = size;
  g_dbg_route = 1u;
  esp_report_route(g_esp_via, NULL);
  say_span("firmware file read done", t0, boot_ms());
  return 0;
}

/* Read a file into reserved pages. The bytes come through pool memory
 * first because a file handle reads into an ordinary buffer; the copy is
 * what makes the final home survive ExitBootServices. */
static UINT64 fnv1a64(const UINT8 *p, UINT64 n) {
  UINT64 h = 0xcbf29ce484222325ULL;
  UINT64 i;

  for (i = 0; i < n; i++) {
    h ^= (UINT64)p[i];
    h *= 0x100000001b3ULL;
  }
  return h;
}

static int esp_read_reserved(const CHAR16 *path, UINT64 *out_base,
                             UINT64 *out_size) {
  UINT8               *tmp = NULL;
  UINT64               len = 0;
  UINT64               pages;
  EFI_PHYSICAL_ADDRESS addr = 0;

  if (esp_read(path, &tmp, &len) != 0) {
    return -1;
  }
  pages = (len + 4095u) / 4096u;
  if (g_bs->AllocatePages(NOVUS_EFI_ALLOCATE_ANY_PAGES, EfiReservedMemoryType,
                          (UINTN)pages, &addr) != EFI_SUCCESS) {
    efi_free(tmp);
    return -1;
  }
  memcpy((VOID *)(UINTN)addr, tmp, len);
  /* One hash line per payload: the bytes that reached reserved memory are
   * the bytes on disk after every transfer size change, and a firmware that
   * truncates a large Block I/O request is caught here rather than as a
   * corrupt kernel later. */
  say(L"[FAT] fnv ");
  boot_put_hex(fnv1a64(tmp, len));
  say(L" len=");
  boot_put_dec(len);
  say_line(L"");
  {
    shared_mem_t *shm = shared_mem_get();
    UINT64 offs[3];
    offs[0] = 0;
    offs[1] = 130u * 4096u;
    offs[2] = 162u * 4096u;
    for (int j = 0; j < 3; j++) {
      UINT64 o = offs[j];
      shm->dbg_tmp[j * 2] = *(const UINT64 *)(tmp + (UINTN)o);
      shm->dbg_tmp[j * 2 + 1] = *(const UINT64 *)(tmp + (UINTN)(o + 8u));
      shm->dbg_live[j * 2] = *(const UINT64 *)((UINTN)addr + (UINTN)o);
      shm->dbg_live[j * 2 + 1] = *(const UINT64 *)((UINTN)addr + (UINTN)(o + 8u));
    }
    shm->dbg_route = g_dbg_route;
    shm->dbg_tmp_addr = (UINT64)(UINTN)tmp;
  }
  efi_free(tmp);
  *out_base = (UINT64)addr;
  *out_size = len;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Built-in FAT32 reader                                               */
/* ------------------------------------------------------------------ */
/* Some firmwares (notably OVMF under hard-disk emulation) expose the
 * boot device as Block I/O but do not bind SimpleFileSystem. Rather than
 * fail to load the live root, this tiny reader parses the FAT32 volume
 * directly. It only handles the image this very boot stage produces:
 * FAT32, 512-byte sectors, 8.3 short names in the root directory. */

typedef struct {
  blkdev_t *dev;
  UINT32    base_lba;       /* 512-byte LBA of the FAT volume on the device
                             * (0 for a plain disk, the El Torito ESP LBA on
                             * a live CD). All volume-relative LBA maths in
                             * this reader are offset by it. */
  UINT32    bytes_per_sector;
  UINT32    sectors_per_block; /* bytes_per_sector / 512: a FAT sector on
                                * a 4Kn volume is eight block-layer ones */
  UINT32    sectors_per_cluster;
  UINT32    fat_start;
  UINT32    data_start;
  /* Root directory: FAT16 uses a fixed sector range, FAT32 uses a
   * cluster chain starting at root_cluster. */
  UINT32    root_lba;
  UINT32    root_sectors;
  UINT32    root_cluster;
  UINT32    fat_type; /* 16 or 32 */
  UINT8    *fat;
  UINT32    fat_sectors;
} fat32_ctx_t;

/* Marker helpers live above the menu, while the FAT reader lives here. */
static int esp_volume(fat32_ctx_t *out);
static int fat32_find_root(fat32_ctx_t *ctx, const CHAR16 *path,
                           UINT32 *cluster_out, UINT64 *size_out);

/* `lba` and `count` are in the volume's own sectors, which is what every
 * BPB field is counted in; the block layer counts 512-byte sectors. They
 * are the same number except on a 4Kn volume, where they differ by eight
 * and reading LBA 1 as sector 1 fetches the wrong bytes. */
static int fat32_read_sectors(fat32_ctx_t *ctx, UINT64 lba, UINTN count,
                              void *buf) {
  return blkdev_read(ctx->dev, (ctx->base_lba + lba) * (UINT64)ctx->sectors_per_block,
                     count * (UINTN)ctx->sectors_per_block, buf);
}

static UINT32 fat32_get(fat32_ctx_t *ctx, UINT32 clus) {
  UINT8 *p = ctx->fat + (UINT64)clus * (ctx->fat_type == 16 ? 2u : 4u);

  if (ctx->fat_type == 16) {
    UINT32 v = (UINT32)p[0] | ((UINT32)p[1] << 8);

    return (v >= 0xfff8u) ? 0x0fffffffu : v;
  }
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT64 fat32_cluster_lba(fat32_ctx_t *ctx, UINT32 clus) {
  return (UINT64)ctx->data_start +
         ((UINT64)clus - 2u) * (UINT64)ctx->sectors_per_cluster;
}

/* Convert a CHAR16 path into an 8.3 short-name buffer (11 bytes, no
 * dot, spaces padded). Only the characters the boot stage uses are
 * supported; any exotic name is rejected. */
static int fat32_short_name(const CHAR16 *path, UINT8 *out) {
  UINTN i;
  UINTN dot = 0;

  for (i = 0; i < 11; i++) {
    out[i] = ' ';
  }
  for (i = 0; i < 11 && path[i] != 0; i++) {
    if (path[i] == L'.') {
      dot = i;
      break;
    }
  }
  if (dot == 0) {
    for (i = 0; i < 11 && path[i] != 0; i++) {
      out[i] = (UINT8)(UINT16)path[i];
    }
  } else {
    for (i = 0; i < dot && i < 8; i++) {
      out[i] = (UINT8)(UINT16)path[i];
    }
    for (i = dot + 1; path[i] != 0 && (i - dot - 1) < 3; i++) {
      out[8 + (i - dot - 1)] = (UINT8)(UINT16)path[i];
    }
  }
  for (i = 0; i < 11; i++) {
    if (out[i] >= 'a' && out[i] <= 'z') {
      out[i] = (UINT8)(out[i] - 'a' + 'A');
    }
  }
  return 0;
}

/* Find a root-directory entry. `cluster_out` and `size_out` are filled
 * on success. Returns 0 when found, -1 otherwise. */
static int fat32_scan_dir(const UINT8 *target, UINT32 *cluster_out,
                          UINT64 *size_out, const UINT8 *buf,
                          UINTN entries) {
  UINTN ent;

  for (ent = 0; ent < entries; ent++) {
    const UINT8 *e = buf + ent * 32u;

    if (e[0] == 0x00u) {
      return -1;
    }
    if (e[0] == 0xe5u || (e[11] & 0x0fu) == 0x0fu) {
      continue; /* deleted or long-name slot */
    }
    if ((e[11] & 0x10u) != 0u) {
      continue; /* directory */
    }
    if (memcmp(e, target, 11) == 0) {
      UINT32 cl = (UINT32)e[26] | ((UINT32)e[27] << 8) |
                  ((UINT32)e[20] << 16) | ((UINT32)e[21] << 24);
      UINT64 sz = (UINT64)e[28] | ((UINT64)e[29] << 8) |
                  ((UINT64)e[30] << 16) | ((UINT64)e[31] << 24);

      *cluster_out = cl;
      *size_out = sz;
      return 0;
    }
  }
  return -1;
}

static int fat32_find_root(fat32_ctx_t *ctx, const CHAR16 *path,
                           UINT32 *cluster_out, UINT64 *size_out) {
  UINT8  target[11];
  UINT8 *buf = NULL;

  if (fat32_short_name(path, target) != 0) {
    return -1;
  }

  if (ctx->fat_type == 16) {
    /* FAT16 root directory is a fixed contiguous range. */
    buf = (UINT8 *)efi_alloc((UINT64)ctx->root_sectors * ctx->bytes_per_sector);
    if (buf == NULL) {
      return -1;
    }
    if (fat32_read_sectors(ctx, ctx->root_lba, ctx->root_sectors, buf) != 0) {
      efi_free(buf);
      return -1;
    }
    if (fat32_scan_dir(target, cluster_out, size_out, buf,
                       (ctx->root_sectors * ctx->bytes_per_sector) / 32u) ==
        0) {
      efi_free(buf);
      return 0;
    }
    efi_free(buf);
    return -1;
  }

  /* FAT32 root directory is a cluster chain. */
  {
    UINT32 clus = ctx->root_cluster;

    buf = (UINT8 *)efi_alloc(ctx->bytes_per_sector * ctx->sectors_per_cluster);
    if (buf == NULL) {
      return -1;
    }
    while (clus < 0x0ffffff8u) {
      UINT64 lba = fat32_cluster_lba(ctx, clus);

      if (fat32_read_sectors(ctx, lba, ctx->sectors_per_cluster, buf) != 0) {
        efi_free(buf);
        return -1;
      }
      if (fat32_scan_dir(target, cluster_out, size_out, buf,
                         (ctx->bytes_per_sector * ctx->sectors_per_cluster) /
                             32u) == 0) {
        efi_free(buf);
        return 0;
      }
      clus = fat32_get(ctx, clus) & 0x0fffffffu;
    }
    efi_free(buf);
    return -1;
  }
}

/* Reject a 512-byte sector unless it looks like a usable FAT boot sector.
 * Mirrors the field plausibility checks the old fixed-LBA scan did, so a
 * stray 0x55/0xAA (an MBR, an ISO padding block) is not mistaken for a
 * volume. */
static int fat32_bpb_ok(const UINT8 *bpb, blkdev_t *d) {
  UINT32 bps = (UINT32)bpb[11] | ((UINT32)bpb[12] << 8);
  UINT32 spc = (UINT32)bpb[13];
  UINT32 rs  = (UINT32)bpb[14] | ((UINT32)bpb[15] << 8);
  UINT32 nf  = (UINT32)bpb[16];
  UINT32 re  = (UINT32)bpb[17] | ((UINT32)bpb[18] << 8);
  UINT32 f16 = (UINT32)bpb[22] | ((UINT32)bpb[23] << 8);
  UINT32 f32 = (UINT32)bpb[36] | ((UINT32)bpb[37] << 8) |
               ((UINT32)bpb[38] << 16) | ((UINT32)bpb[39] << 24);
  UINT32 rc  = (UINT32)bpb[44] | ((UINT32)bpb[45] << 8) |
               ((UINT32)bpb[46] << 16) | ((UINT32)bpb[47] << 24);
  UINT32 ts  = (UINT32)bpb[19] | ((UINT32)bpb[20] << 8);

  if (ts == 0) {
    ts = (UINT32)bpb[32] | ((UINT32)bpb[33] << 8) |
         ((UINT32)bpb[34] << 16) | ((UINT32)bpb[35] << 24);
  }
  if (ts == 0) {
    ts = (UINT32)bpb[72] | ((UINT32)bpb[73] << 8) |
         ((UINT32)bpb[74] << 16) | ((UINT32)bpb[75] << 24);
  }
  if (bps == 0u || (bps & (bps - 1u)) != 0u ||
      bps < BLKDEV_SECTOR_SIZE || bps > BLKDEV_BLOCK_MAX) {
    return 0;
  }
  if (spc == 0u || rs == 0u || nf == 0u || nf > 2u || ts == 0u) {
    return 0;
  }
  if ((UINT64)ts > d->sector_count / (UINT64)(bps / BLKDEV_SECTOR_SIZE)) {
    return 0;
  }
  /* FAT16: root_entries != 0 and fat_size_16 != 0.
   * FAT32: root_entries == 0 and fat_size_32 != 0 and root_cluster >= 2. */
  if (re != 0u && f16 != 0u) {
    return 1;
  }
  if (re == 0u && f32 != 0u && rc >= 2u) {
    return 1;
  }
  return 0;
}

/* Locate the FAT volume on a block device and read its boot sector into
 * `bpb`. Returns the 512-byte LBA of the volume, or -1.
 *
 * A plain FAT disk (USB stick, hard disk) lives at LBA 0. A live CD ships
 * the FAT16 ESP as an El Torito "no emulation" image at some higher LBA, so
 * when LBA 0 is not FAT we scan the device for the first valid FAT boot
 * sector. The reader walks every device and picks the first one that yields
 * a volume. */
/* Confirm a candidate boot sector really is a FAT volume by reading its
 * first FAT sector and checking the media-descriptor entry. A stray 0x55/0xAA
 * with plausible BPB fields (an ISO pad block, an MBR) has no valid FAT behind
 * it, so this filters out false positives that would otherwise make the reader
 * latch onto the wrong device or the wrong LBA. */
static int fat32_candidate_verify(blkdev_t *d, INT64 base, const UINT8 *bpb) {
  UINT8   fatsec[512];
  UINT32  rs  = (UINT32)bpb[14] | ((UINT32)bpb[15] << 8);
  UINT32  re  = (UINT32)bpb[17] | ((UINT32)bpb[18] << 8);
  UINT32  f16 = (UINT32)bpb[22] | ((UINT32)bpb[23] << 8);
  UINT32  f32 = (UINT32)bpb[36] | ((UINT32)bpb[37] << 8) |
                ((UINT32)bpb[38] << 16) | ((UINT32)bpb[39] << 24);

  if (rs == 0u) {
    return 0;
  }
  if (blkdev_read(d, (UINT64)base + rs, 1, fatsec) != 0) {
    return 0;
  }
  if (re != 0u && f16 != 0u) {
    /* FAT16: first entry is the media descriptor ORed with 0xFF00. */
    UINT16 e = (UINT16)((UINT16)fatsec[0] | ((UINT16)fatsec[1] << 8));
    return (e == 0xFFF8u || e == 0xFFF0u || (e & 0xFF00u) == 0xFF00u) ? 1 : 0;
  }
  if (re == 0u && f32 != 0u) {
    /* FAT32: low 28 bits of the first entry are 0x0FFFFFF8. */
    UINT32 e = (UINT32)fatsec[0] | ((UINT32)fatsec[1] << 8) |
               ((UINT32)fatsec[2] << 16) | ((UINT32)fatsec[3] << 24);
    return ((e & 0x0FFFFFFFu) == 0x0FFFFFF8u) ? 1 : 0;
  }
  return 0;
}

/* Enumerate FAT boot sectors on a block device. Call repeatedly with
 * *hint initially 0; each successful call writes the next candidate's boot
 * sector into `bpb` and leaves *hint advanced just past it (so the caller
 * can loop). Returns 0 when a candidate is found, -1 once the scan of the
 * first ~100 MiB is exhausted.
 *
 * A candidate is a 0x55/0xAA sector with a plausible BPB whose FAT holds a
 * valid media descriptor (fat32_candidate_verify), so an MBR or an ISO pad
 * block with a stray signature is not mistaken for a volume. */
static int fat32_next_volume(blkdev_t *d, INT64 *hint, UINT8 *bpb) {
  INT64 limit = (INT64)d->sector_count;
  INT64 base;
  UINT8 *chunk;
  UINTN n, k;

  if (limit > 65536) {
    limit = 65536; /* scan the first 32 MiB; the ESP is well within this on a
                      live CD and a plain disk is caught at LBA 0. */
  }
  if (*hint <= 0) {
    /* A plain disk / USB stick keeps its FAT volume at LBA 0. */
    if (blkdev_read(d, 0, 1, bpb) == 0 && bpb[510] == 0x55u &&
        bpb[511] == 0xaau && fat32_bpb_ok(bpb, d) &&
        fat32_candidate_verify(d, 0, bpb)) {
      *hint = 1;
      return 0;
    }
    *hint = 1;
  }
  chunk = (UINT8 *)efi_alloc(8u * 512u);
  if (chunk == NULL) {
    return -1;
  }
  for (base = *hint; base < limit; base += 8) {
    n = (UINTN)((limit - base < 8) ? (limit - base) : 8);
    if (blkdev_read(d, (UINT64)base, n, chunk) != 0) {
      continue;
    }
    for (k = 0; k < n; k++) {
      const UINT8 *s = chunk + k * 512u;
      INT64 lba = base + (INT64)k;
      if (s[510] == 0x55u && s[511] == 0xaau && fat32_bpb_ok(s, d) &&
          fat32_candidate_verify(d, lba, s)) {
        memcpy(bpb, s, 512u);
        efi_free(chunk);
        *hint = lba + 1;
        return 0;
      }
    }
  }
  efi_free(chunk);
  return -1;
}

/* Parse the FAT volume whose boot sector already sits in `bpb`, located at
 * ctx->base_lba on ctx->dev. Fills the geometry and loads the FAT. Returns 0
 * on success, -1 on any inconsistency (freeing any partial allocation). The
 * caller owns ctx->fat and must fat32_close() it. */
static int fat32_parse_volume(fat32_ctx_t *ctx, const UINT8 *bpb) {
  UINT32 total_sectors, fat_sectors, root_entries, reserved_sectors, num_fats;
  UINT32 bps, f16, f32, rc, rs, nf, ts;

  rs = (UINT32)bpb[14] | ((UINT32)bpb[15] << 8);
  nf = (UINT32)bpb[16];
  root_entries = (UINT32)bpb[17] | ((UINT32)bpb[18] << 8);
  f16 = (UINT32)bpb[22] | ((UINT32)bpb[23] << 8);
  f32 = (UINT32)bpb[36] | ((UINT32)bpb[37] << 8) |
        ((UINT32)bpb[38] << 16) | ((UINT32)bpb[39] << 24);
  rc = (UINT32)bpb[44] | ((UINT32)bpb[45] << 8) |
       ((UINT32)bpb[46] << 16) | ((UINT32)bpb[47] << 24);
  ts = (UINT32)bpb[19] | ((UINT32)bpb[20] << 8);
  if (ts == 0) {
    ts = (UINT32)bpb[32] | ((UINT32)bpb[33] << 8) |
         ((UINT32)bpb[34] << 16) | ((UINT32)bpb[35] << 24);
  }
  if (ts == 0) {
    ts = (UINT32)bpb[72] | ((UINT32)bpb[73] << 8) |
         ((UINT32)bpb[74] << 16) | ((UINT32)bpb[75] << 24);
  }
  bps = (UINT32)bpb[11] | ((UINT32)bpb[12] << 8);
  if (bps == 0u || (bps & (bps - 1u)) != 0u ||
      bps < BLKDEV_SECTOR_SIZE || bps > BLKDEV_BLOCK_MAX) {
    return -1;
  }
  if (bpb[13] == 0u || rs == 0u || nf == 0u || nf > 2u || ts == 0u ||
      (UINT64)ts > ctx->dev->sector_count /
                         (UINT64)(bps / BLKDEV_SECTOR_SIZE)) {
    return -1;
  }
  {
    /* FAT16: root_entries != 0 and fat_size_16 != 0.
     * FAT32: root_entries == 0 and fat_size_32 != 0 and root_cluster >= 2. */
    if (root_entries != 0 && f16 != 0) {
      ctx->fat_type = 16;
    } else if (root_entries == 0 && f32 != 0 && rc >= 2u) {
      ctx->fat_type = 32;
    } else {
      return -1;
    }
  }
  if (ctx->fat_type == 0) {
    return -1;
  }
  ctx->bytes_per_sector = bps;
  ctx->sectors_per_cluster = (UINT32)bpb[13];
  reserved_sectors = (UINT32)bpb[14] | ((UINT32)bpb[15] << 8);
  num_fats = (UINT32)bpb[16];
  total_sectors = (UINT32)bpb[19] | ((UINT32)bpb[20] << 8);
  if (total_sectors == 0) {
    total_sectors = (UINT32)bpb[32] | ((UINT32)bpb[33] << 8) |
                    ((UINT32)bpb[34] << 16) | ((UINT32)bpb[35] << 24);
  }
  if (total_sectors == 0) {
    total_sectors = (UINT32)bpb[72] | ((UINT32)bpb[73] << 8) |
                    ((UINT32)bpb[74] << 16) | ((UINT32)bpb[75] << 24);
  }
  if (ctx->fat_type == 16) {
    fat_sectors = (UINT32)bpb[22] | ((UINT32)bpb[23] << 8);
    root_entries = (UINT32)bpb[17] | ((UINT32)bpb[18] << 8);
  } else {
    fat_sectors = (UINT32)bpb[36] | ((UINT32)bpb[37] << 8) |
                  ((UINT32)bpb[38] << 16) | ((UINT32)bpb[39] << 24);
    root_entries = 0;
    ctx->root_cluster = (UINT32)bpb[44] | ((UINT32)bpb[45] << 8) |
                        ((UINT32)bpb[46] << 16) | ((UINT32)bpb[47] << 24);
  }
  /* A volume formatted with 4096-byte sectors is normal on a 4Kn disk,
   * and the reader handles any power-of-two sector size the BPB can name
   * that the block layer can express. It is not 512-specific. */
  if (ctx->bytes_per_sector == 0 ||
      (ctx->bytes_per_sector & (ctx->bytes_per_sector - 1u)) != 0 ||
      ctx->bytes_per_sector < BLKDEV_SECTOR_SIZE ||
      ctx->bytes_per_sector > BLKDEV_BLOCK_MAX ||
      ctx->sectors_per_cluster == 0 || fat_sectors == 0 ||
      total_sectors == 0) {
    return -1;
  }
  ctx->sectors_per_block = ctx->bytes_per_sector / BLKDEV_SECTOR_SIZE;
  ctx->fat_start = reserved_sectors;
  ctx->fat_sectors = fat_sectors;
  ctx->fat = (UINT8 *)efi_alloc((UINT64)fat_sectors * ctx->bytes_per_sector);
  if (ctx->fat == NULL) {
    return -1;
  }
  if (fat32_read_sectors(ctx, ctx->fat_start, fat_sectors, ctx->fat) != 0) {
    efi_free(ctx->fat);
    ctx->fat = NULL;
    return -1;
  }
  if (ctx->fat_type == 16) {
    ctx->root_lba = reserved_sectors + num_fats * fat_sectors;
    ctx->root_sectors = (root_entries * 32u + ctx->bytes_per_sector - 1u) /
                        ctx->bytes_per_sector;
    ctx->data_start = ctx->root_lba + ctx->root_sectors;
  } else {
    ctx->data_start = reserved_sectors + num_fats * fat_sectors;
  }
  return 0;
}

static void fat32_close(fat32_ctx_t *ctx); /* defined further down */

/* Try a single candidate volume whose boot sector sits at 512-byte LBA
 * `base` on `d`. On success *ctx is set up (FAT loaded) and 0 is returned;
 * otherwise -1 and *ctx is left untouched (its prior FAT freed). */
static int fat32_try_lba(blkdev_t *d, INT64 base, const CHAR16 *path,
                         fat32_ctx_t *ctx) {
  UINT8  bpb[512];
  UINT32 clus;
  UINT64 size;

  if (base < 0) {
    return -1;
  }
  if (blkdev_read(d, (UINT64)base, 1, bpb) != 0 || bpb[510] != 0x55u ||
      bpb[511] != 0xaau || !fat32_bpb_ok(bpb, d) ||
      !fat32_candidate_verify(d, base, bpb)) {
    return -1;
  }
  fat32_close(ctx); /* drop any FAT from a previously rejected candidate */
  ctx->dev = d;
  ctx->base_lba = (UINT32)base;
  if (fat32_parse_volume(ctx, bpb) != 0) {
    return -1;
  }
  if (path != NULL && fat32_find_root(ctx, path, &clus, &size) != 0) {
    return -1;
  }
  return 0;
}

/* Scan one block device for a FAT volume that contains `path`. Candidates
 * are tried in order of confidence so the common cases resolve instantly
 * without a full-device sweep:
 *   1. a whole-volume FAT at LBA 0 (plain disk / partition-relative boot),
 *   2. a partition from the MBR / isohybrid table - the live ESP is the
 *      0xEF (or any non-extended) partition the image was hybridised with,
 *   3. a brute-force scan of every FAT boot sector (last resort, slow).
 * The first volume that holds the file wins. On success *ctx is fully set
 * up (FAT loaded) and 0 is returned; otherwise -1. */
static int fat32_scan_device(blkdev_t *d, const CHAR16 *path,
                             fat32_ctx_t *ctx) {
  UINT8 mbr[512];
  INT64 hint = 0;
  UINT8  bpb[512];

  /* 1) If LBA 0 itself is a FAT volume - a plain disk, or the partition-
   *    relative handle a live CD boots from - it is the only volume on the
   *    device. Try it; if it lacks the file there is nothing else to find
   *    here, so do not sweep the whole device (which would stall the boot
   *    on a large DVD). */
  if (blkdev_read(d, 0, 1, bpb) == 0 && bpb[510] == 0x55u &&
      bpb[511] == 0xaau && fat32_bpb_ok(bpb, d) &&
      fat32_candidate_verify(d, 0, bpb)) {
    if (fat32_try_lba(d, 0, path, ctx) == 0) {
      return 0;
    }
    return -1;
  }
  /* 2) MBR / isohybrid partition table: the live ESP is the 0xEF (or any
   *    non-extended) partition the image was hybridised with. */
  if (blkdev_read(d, 0, 1, mbr) == 0 && mbr[510] == 0x55u &&
      mbr[511] == 0xaau) {
    int p;
    for (p = 0; p < 4; p++) {
      const UINT8 *e = mbr + 446 + p * 16;
      UINT8  ptype = e[4];
      UINT32 start;
      if (ptype == 0u || ptype == 0xEEu || ptype == 0x05u || ptype == 0x0Fu) {
        continue; /* no partition, GPT protective, or extended */
      }
      start = (UINT32)e[8] | ((UINT32)e[9] << 8) | ((UINT32)e[10] << 16) |
              ((UINT32)e[11] << 24);
      if (start == 0u) {
        continue;
      }
      if (fat32_try_lba(d, (INT64)start, path, ctx) == 0) {
        return 0;
      }
    }
  }
  /* 2b) GPT: the boot ESP is one of the partitions in the primary table.
   * Reading it is a header plus one entry array - a few hundred sectors -
   * while the sweep below costs one transfer per sector. On firmware that
   * moves 512 bytes per call the sweep is tens of thousands of transfers
   * (a minute or more on a USB stick), and it used to run for *every*
   * esp_read() whose file did not exist, because a volume that is valid
   * but lacks the file simply continued the sweep. */
  {
    gpt_table_t t;
    if (gpt_read(d, &t) == 0) {
      UINTN k;
      for (k = 0; k < t.count; k++) {
        if (fat32_try_lba(d, (INT64)t.part[k].first_sector, path, ctx) == 0) {
          return 0;
        }
      }
      /* The table lists the whole disk: a FAT volume outside it does not
       * exist, so there is nothing left to sweep for. */
      return -1;
    }
  }
  /* 3) Brute-force scan (slow) for media where LBA 0 is neither a FAT volume
   *    nor an MBR - e.g. a pure El Torito CD with no isohybrid table. Capped
   *    so a device with no FAT volume cannot stall the boot; the caller falls
   *    back to the firmware file protocol if this exhausts. */
  while (fat32_next_volume(d, &hint, bpb) == 0) {
    if (fat32_try_lba(d, hint - 1, path, ctx) == 0) {
      return 0;
    }
  }
  return -1;
}

/* Locate the FAT volume that actually holds `path`. The boot medium is
 * tried first: the live ESP always lives on the device Novus was loaded
 * from, so scanning it alone both avoids touching unrelated disks and finds
 * the volume quickly even when a stray FAT boot sector (an MBR, an ISO pad
 * block, or another FAT region) sits before the real embedded ESP. Every
 * other device is scanned only as a fallback. On success diagnostics are
 * published; returns -1 if no volume contains the file. */
static int fat32_locate_best(const CHAR16 *path, fat32_ctx_t *ctx) {
  UINTN i;
  int   boot = blkdev_uefi_boot_device();

  memset(ctx, 0, sizeof(*ctx));
  {
    shared_mem_t *shm = shared_mem_get();
    shm->dbg_fat[0] = (UINT64)blkdev_count();
  }
  if (boot >= 0) {
    blkdev_t *d = blkdev_get_at((UINTN)boot);
    if (d != NULL && d->sector_count != 0 &&
        fat32_scan_device(d, path, ctx) == 0) {
      shared_mem_t *shm = shared_mem_get();
      shm->dbg_fat[1] = (UINT64)ctx->base_lba;
      shm->dbg_fat[2] = (UINT64)ctx->fat_type;
      return 0;
    }
  }
  for (i = 0; i < (UINTN)blkdev_count(); i++) {
    blkdev_t *d = blkdev_get_at(i);
    if (d == NULL || d->sector_count == 0) {
      continue;
    }
    if (fat32_scan_device(d, path, ctx) == 0) {
      shared_mem_t *shm = shared_mem_get();
      shm->dbg_fat[1] = (UINT64)ctx->base_lba;
      shm->dbg_fat[2] = (UINT64)ctx->fat_type;
      return 0;
    }
  }
  {
    shared_mem_t *shm = shared_mem_get();
    shm->dbg_fat[1] = (UINT64)-1;
    shm->dbg_fat[2] = (UINT64)-1;
  }
  fat32_close(ctx);
  ctx->dev = NULL;
  return -1;
}

static void fat32_close(fat32_ctx_t *ctx) {
  if (ctx->fat != NULL) {
    efi_free(ctx->fat);
    ctx->fat = NULL;
  }
}

/* Read an entire file from the FAT volume into an EfiLoaderData buffer.
 * Returns 0 on success. The mkfat this boot stage pairs with allocates
 * clusters sequentially, so a run of consecutive clusters is read in a
 * single Block I/O call rather than one sector at a time. We cap a call at
 * FAT32_MAX_RUN_SECTORS (512-unit sectors) - large enough to collapse a
 * whole sequential file into a handful of calls, small enough that any
 * firmware's Block I/O transfer limit accepts it. */
#define FAT32_MAX_RUN_SECTORS 2048u /* 1 MiB per Block I/O call */

/* The live ESP cannot change while the boot stage runs, so the volume is
 * located once and kept open for every later read.
 *
 * Locating it is the expensive part, not reading it: a GPT walk plus a FAT
 * parse is a few hundred transfers, and the sweep that used to run whenever
 * a file was missing was one transfer per sector of the device. On a
 * firmware that moves 512 bytes per call that is minutes, and the loader
 * reads SYSTEM.IMG, WPAPERS.PKG, DEMO.NUC and probes for INSTALL.YES, so it
 * paid that walk once per file and once for the marker that never exists. */
static fat32_ctx_t g_esp_vol;
static int         g_esp_vol_state; /* 0 untried, 1 located, -1 no volume */

/* Borrow the located volume. Returns -1 when there is none; the FAT buffer
 * stays owned by the cache, so callers must not fat32_close() it. */
static int esp_volume(fat32_ctx_t *out) {
  if (g_esp_vol_state == 0) {
    /* Only the volume is located here, not a file: the built-in reader
     * resolves 8.3 names in the root directory, so a path under EFI/BOOT
     * would never match and every read would retry the walk. A miss is
     * not cached, so a later file gets its own attempt. */
    if (fat32_locate_best(NULL, &g_esp_vol) == 0) {
      g_esp_vol_state = 1;
    } else {
      say_line(L"[FAT] ESP volume not located yet");
      return -1;
    }
  }
  if (g_esp_vol_state < 0 || g_esp_vol.dev == NULL) {
    return -1;
  }
  *out = g_esp_vol;
  return 0;
}

static int fat32_read_file(const CHAR16 *path, UINT8 **out_buf,
                         UINT64 *out_len) {
  fat32_ctx_t ctx;
  UINT32      clus;
  UINT64      size;
  UINT8      *buf;
  UINT64      wrote;

  if (esp_volume(&ctx) != 0) {
    say_line(L"[FAT] locate failed");
    return -1;
  }
  esp_report_route("built-in FAT reader", ctx.dev);
  if (fat32_find_root(&ctx, path, &clus, &size) != 0 || size == 0 ||
      size > (64u * 1024u * 1024u)) {
    return -1; /* the volume stays cached: the file may simply not exist */
  }
  /* Round the buffer up to a whole sector so the final partial-sector read
   * can never spill past the allocation. */
  buf = (UINT8 *)efi_alloc(((size + 511u) / 512u) * 512u);
  if (buf == NULL) {
    return -1;
  }
  {
    UINT32 eoc = (ctx.fat_type == 16) ? 0xFFF8u : 0x0FFFFFF8u;
    UINT32 max_run = FAT32_MAX_RUN_SECTORS / ctx.sectors_per_cluster;
    if (max_run < 1u) {
      max_run = 1u;
    }
    wrote = 0;
    while (wrote < size && clus < eoc) {
      UINT32 run_start = clus;
      UINT32 run_len = 1u;
      UINT32 next;

    /* Gather a run of consecutive clusters (mkfat lays files out
     * sequentially, so a whole file is usually one run). */
    while (run_len < max_run) {
      next = fat32_get(&ctx, run_start + run_len - 1u) & 0x0fffffffu;
      if (next >= eoc || next != run_start + run_len) {
        break;
      }
      run_len++;
    }
    {
      UINTN run_sect = (UINTN)run_len * (UINTN)ctx.sectors_per_cluster;
      UINTN want_sect = (UINTN)((size - wrote + 511u) / 512u);
      if (run_sect > want_sect) {
        run_sect = want_sect;
      }
      if (fat32_read_sectors(&ctx, fat32_cluster_lba(&ctx, run_start),
                            run_sect, buf + wrote) != 0) {
        efi_free(buf);
        return -1;
      }
      wrote += (UINT64)run_sect * 512u;
      clus = fat32_get(&ctx, run_start + run_len - 1u) & 0x0fffffffu;
    }
  }
  }
  /* The volume is cached for the whole boot stage, so it is not closed. */
  *out_buf = buf;
  *out_len = size;
  esp_report_route("built-in FAT reader", ctx.dev);
  say(L"[FAT] read ");
  boot_put_dec(size);
  say_line(L" bytes");
  return 0;
}

/* ------------------------------------------------------------------ */
/* Sliced payload reader                                               */
/* ------------------------------------------------------------------ */
/* SYSTEM.IMG is 8 MiB and reading it in one call blocks the boot for a
 * third of a second. The splash animation that follows is 720 ms of pure
 * drawing, so the read can happen *inside* that window instead of after it:
 * same bytes, same reserved pages, but the two stop adding up. A slice is
 * one Block I/O run - the boundary fat32_read_file already uses - and the
 * bytes land straight in the reserved pages the kernel will read, which
 * also removes the pool buffer and the copy esp_read_reserved used to take.
 * The range is allocated up front because the directory entry knows the
 * size; nothing publishes it until the last slice lands. */
typedef struct {
  int         state;   /* 0 idle, 1 reading, 2 done, -1 failed */
  fat32_ctx_t ctx;
  UINT64      size;
  UINT64      wrote;
  UINT64      t0;      /* boot_ms() when the read opened */
  UINT32      runs;    /* Block I/O calls spent on this file */
  UINT32      clus;
  UINT32      eoc;
  UINT32      mask;
  UINT32      max_run;
} slice_t;

static slice_t g_slice;
static UINT64  g_slice_base; /* reserved pages, valid once state == 2 */

static int slice_open(const CHAR16 *path) {
  UINT32              clus = 0;
  UINT64              size = 0;
  UINT64              pages;
  EFI_PHYSICAL_ADDRESS addr = 0;
  UINT32              spc;

  g_slice.state = -1;
  g_slice.wrote = 0;
  g_slice_base = 0;
  if (esp_volume(&g_slice.ctx) != 0) {
    say_line(L"[SLICE] locate failed");
    return -1;
  }
  esp_report_route("built-in FAT reader", g_slice.ctx.dev);
  if (fat32_find_root(&g_slice.ctx, path, &clus, &size) != 0 || size == 0 ||
      size > (64u * 1024u * 1024u)) {
    return -1;
  }
  pages = (size + 4095u) / 4096u;
  if (g_bs->AllocatePages(NOVUS_EFI_ALLOCATE_ANY_PAGES, EfiReservedMemoryType,
                          (UINTN)pages, &addr) != EFI_SUCCESS) {
    say_line(L"[SLICE] no reserved pages");
    return -1;
  }
  spc = g_slice.ctx.sectors_per_cluster;
  g_slice.max_run = FAT32_MAX_RUN_SECTORS / (spc == 0u ? 1u : spc);
  if (g_slice.max_run < 1u) {
    g_slice.max_run = 1u;
  }
  /* The end-of-chain marker is what fat32_get() already normalises to for
   * both FAT widths (a FAT16 0xFFF8.. entry comes back as 0x0FFFFFFF), so
   * the mask has to keep the full width of the entry or a 16-bit chain
   * pointer loses its high bits and lands on the wrong cluster. */
  g_slice.mask = (g_slice.ctx.fat_type == 16) ? 0xffffu : 0x0fffffffu;
  g_slice.eoc = 0x0ffffff8u;
  g_slice.clus = clus;
  g_slice.size = size;
  g_slice.runs = 0;
  g_slice.t0 = boot_ms();
  g_slice_base = (UINT64)addr;
  g_slice.state = 1;
  return 0;
}

/* One run. Returns 0 while more remains, 1 when the file is whole, -1 on
 * failure (and then g_slice_base must not be used). */
static int slice_step(void) {
  UINT32 run_start;
  UINT32 run_len;
  UINT32 next;
  UINTN  run_sect;
  UINTN  want_sect;

  if (g_slice.state == 2) {
    return 1;
  }
  if (g_slice.state != 1) {
    return -1;
  }
  if (g_slice.wrote < g_slice.size && g_slice.clus < g_slice.eoc) {
    run_start = g_slice.clus;
    run_len = 1u;
    while (run_len < g_slice.max_run) {
      next = fat32_get(&g_slice.ctx, run_start + run_len - 1u) & g_slice.mask;
      if (next >= g_slice.eoc || next != run_start + run_len) {
        break;
      }
      run_len++;
    }
    run_sect = (UINTN)run_len * (UINTN)g_slice.ctx.sectors_per_cluster;
    want_sect = (UINTN)((g_slice.size - g_slice.wrote + 511u) / 512u);
    if (run_sect > want_sect) {
      run_sect = want_sect;
    }
    if (fat32_read_sectors(&g_slice.ctx,
                           fat32_cluster_lba(&g_slice.ctx, run_start), run_sect,
                           (UINT8 *)(UINTN)(g_slice_base + g_slice.wrote)) != 0) {
      say_line(L"[SLICE] read failed");
      g_slice.state = -1;
      return -1;
    }
    g_slice.wrote += (UINT64)run_sect * 512u;
    g_slice.clus =
        fat32_get(&g_slice.ctx, run_start + run_len - 1u) & g_slice.mask;
    g_slice.runs++;
  }
  if (g_slice.wrote < g_slice.size && g_slice.clus < g_slice.eoc) {
    return 0;
  }
  /* One line per payload: how much came off the medium, how many Block I/O
   * calls it took, how long, and the hash of the bytes that reached reserved
   * memory. The run count is the number that used to be 8192 (one sector per
   * call) and is now a handful - it is the reason the read fits in the
   * animation window. */
  say(L"[SLICE] read ");
  boot_put_dec(g_slice.size);
  say(L" bytes in ");
  boot_put_dec((UINT64)g_slice.runs);
  say(L" runs, ");
  boot_put_dec(boot_ms() - g_slice.t0);
  say(L"ms, fnv ");
  boot_put_hex(fnv1a64((const UINT8 *)(UINTN)g_slice_base, g_slice.size));
  say_line(L"");
  g_slice.state = 2;
  return 1;
}

/* A half-read image must never be published as a root: the kernel would
 * mount a truncated filesystem and read past the last good slice. */
static int slice_result(UINT64 *out_base, UINT64 *out_size) {
  *out_base = 0;
  *out_size = 0;
  if (g_slice.state != 2) {
    return -1;
  }
  *out_base = g_slice_base;
  *out_size = g_slice.size;
  return 0;
}

/* ------------------------------------------------------------------ */
/* Partition wrapper                                                   */
/* ------------------------------------------------------------------ */
/* NovusFS addresses its device from sector 0, but a partition starts
 * somewhere in the middle of a disk. This thin wrapper adds the offset
 * so the filesystem never has to know about partition tables. */

typedef struct {
  blkdev_t *parent;
  UINT64    base;
  UINT64    sectors;
} stage3_part_ctx_t;

static int part_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  stage3_part_ctx_t *c = (stage3_part_ctx_t *)ctx;

  if (sector + (UINT64)count > c->sectors) {
    return -1;
  }
  return blkdev_read(c->parent, c->base + sector, count, buf);
}

static int part_write(void *ctx, UINT64 sector, UINTN count,
                      const void *buf) {
  stage3_part_ctx_t *c = (stage3_part_ctx_t *)ctx;

  if (sector + (UINT64)count > c->sectors) {
    return -1;
  }
  return blkdev_write(c->parent, c->base + sector, count, buf);
}

/* ------------------------------------------------------------------ */
/* Logging helpers                                                     */
/* ------------------------------------------------------------------ */

static void say(const CHAR16 *s) {
  boot_puts((CHAR16 *)s);
}

/* Device names and the like are plain ASCII; the console speaks UTF-16.
 * Wide enough for the longest thing passed to it, which is a sentence
 * describing how the ESP is being reached. */
static void say_ascii(const char *s) {
  CHAR16 buf[64];
  UINTN  i = 0;

  if (s == NULL) {
    return;
  }
  while (s[i] != '\0' && i + 1u < (UINTN)(sizeof(buf) / sizeof(buf[0]))) {
    buf[i] = (CHAR16)s[i];
    i++;
  }
  buf[i] = 0;
  boot_puts(buf);
}

static void say_line(const CHAR16 *s) {
  boot_puts((CHAR16 *)s);
  boot_puts(L"\r\n");
}

/* Step timing on COM1, in the boot stage's own clock - the same one the
 * splash label counts in. The screen belongs to the splash once the
 * animation starts, so a step that costs seconds has to be attributable
 * from the serial log alone. */
static void say_ms(const char *tag) {
  say(L"[T] +");
  boot_put_dec(boot_ms());
  say(L"ms ");
  say_ascii(tag);
  say_line(L"");
}

/* The same line with the span this step took appended, so a slow phase and
 * the step inside it that caused it can be read against each other. */
static void say_span(const char *tag, UINT64 from, UINT64 to) {
  say(L"[T] +");
  boot_put_dec(to);
  say(L"ms ");
  say_ascii(tag);
  say(L" (");
  boot_put_dec(to >= from ? to - from : 0u);
  say_line(L"ms)");
}

/* Report the ESP path once, the first time either route is used, so the
 * log says how the loader is reaching its files on this machine. */
static void esp_report_route(const char *via, blkdev_t *dev) {
  static int said = 0;

  if (said != 0) {
    return;
  }
  said = 1;
  say(L"[BOOT] reading the ESP via ");
  say_ascii(via);
  if (dev != NULL) {
    say(L" on ");
    say_ascii(dev->name);
  }
  say_line(L"");
}

/* Render the first `n` bytes as upper-case hex. Truncated on purpose:
 * a full 32-byte root on every boot is noise, and the first eight bytes
 * are enough to recognise a hash across runs. */
static void hex8(const UINT8 *bytes, UINTN n) {
  static const CHAR16 digits[] = L"0123456789ABCDEF";
  CHAR16 buf[3];
  UINTN  i;

  buf[2] = 0;
  for (i = 0; i < n; i++) {
    buf[0] = digits[(bytes[i] >> 4) & 0x0fu];
    buf[1] = digits[bytes[i] & 0x0fu];
    boot_puts(buf);
  }
}

/* ------------------------------------------------------------------ */
/* Integrity verification                                              */
/* ------------------------------------------------------------------ */

/* Find the Novus system partition, mount it and verify it.
 * Returns 1 when a partition was found and checked, 0 when none exists.
 * The outcome is published into shared memory either way. */
static int syspart_verify(void) {
  shared_mem_t *shm = shared_mem_get();
  UINTN         i;

  shm->merkle_status = SHM_MERKLE_UNKNOWN;

  for (i = 0; i < blkdev_count(); i++) {
    blkdev_t   *disk = blkdev_get_at(i);
    gpt_table_t gpt;
    gpt_part_t  part;

    if (disk == NULL) {
      continue;
    }
    if (gpt_read(disk, &gpt) != 0) {
      continue; /* not a GPT disk: possibly an untouched install target */
    }
    /* A disk with a table but no NovusFS partition on it is worth one
     * line: it is the case where the system is installed and the boot
     * still falls through to live, and "nothing found" would send anyone
     * looking at the wrong disk. */
    if (gpt_find_novusfs(&gpt, &part) != 0) {
      say(L"[MRKL] ");
      say_ascii(disk->name);
      say(L": ");
      boot_put_dec(gpt.count);
      say_line(L" partitions, none holds NovusFS");
      continue;
    }
    {
      static stage3_part_ctx_t pctx;
      static blkdev_t          pdev;
      static novusfs_fs_t      fs;
      UINT8  root[NOVUSFS_MERKLE_ROOT_LEN];
      UINT32 status;

      pctx.parent = disk;
      pctx.base = part.first_sector; /* LBA converted to 512-byte sectors */
      pctx.sectors = part.sector_count;
      pdev.name = "syspart";
      pdev.sector_count = part.sector_count;
      pdev.block_size = BLKDEV_SECTOR_SIZE; /* a window over the parent */
      pdev.flags = BLKDEV_FLAG_PARTITION;
      pdev.ctx = &pctx;
      pdev.read = part_read;
      pdev.write = part_write;
      if (blkdev_register(&pdev) < 0) {
        continue;
      }

      say_line(L"[MRKL] system partition found");
      if (novusfs_mount(&fs, &pdev) != 0) {
        say_line(L"[MRKL]   mount failed: UNREADABLE");
        shm->merkle_status = SHM_MERKLE_UNREADABLE;
        novusfs_unmount(&fs);
        return 1;
      }

      status = novusfs_merkle_verify(&fs, root);
      memcpy(shm->merkle_root, root, NOVUSFS_MERKLE_ROOT_LEN);
      shm->merkle_height = fs.sb.merkle_height;
      shm->merkle_leaf_count = fs.sb.merkle_leaf_count;
      shm->merkle_status =
          (status == NOVUSFS_MERKLE_OK)          ? SHM_MERKLE_PASS
          : (status == NOVUSFS_MERKLE_MISMATCH)  ? SHM_MERKLE_MISMATCH
          : (status == NOVUSFS_MERKLE_NOT_BUILT) ? SHM_MERKLE_NOT_BUILT
                                                 : SHM_MERKLE_UNREADABLE;

      say(L"[MRKL]   root ");
      hex8(root, 8);
      say(L"... ");
      switch (shm->merkle_status) {
      case SHM_MERKLE_PASS:
        say_line(L"PASS");
        break;
      case SHM_MERKLE_MISMATCH:
        say_line(L"MISMATCH - content does not match the stored root");
        break;
      case SHM_MERKLE_NOT_BUILT:
        say_line(L"NOT BUILT - no root hash stored yet");
        break;
      default:
        say_line(L"UNREADABLE");
        break;
      }
      novusfs_unmount(&fs);
      return 1;
    }
  }

  say_line(L"[MRKL] no Novus system partition found (live boot)");
  return 0;
}

/* ------------------------------------------------------------------ */
/* Signed modules                                                      */
/* ------------------------------------------------------------------ */
/* Modules live on the ESP under NOVUS, with an 8.3 name ending in
 * .NKM. They are read and verified here rather than in the kernel for
 * the same reason everything else disk-related is: the firmware FAT
 * driver stops working at ExitBootServices. */

/* Stage a module for the kernel.
 *
 * The boot stage is the only phase that can read the ESP (the firmware's
 * FAT driver dies at ExitBootServices), but it is not the phase that can
 * load a module: mapping segments needs the PMM and the heap, and both
 * belong to the kernel stage. So the image is read into reserved pages
 * here - the same trick that carries the live root across - and the
 * kernel does the actual load from those pages. */
static void modules_load(void) {
  shared_mem_t *shm = shared_mem_get();
  UINT64        base = 0;
  UINT64        size = 0;

  shm->nkm_status = SHM_NKM_UNKNOWN;
  shm->nkm_loaded = 0;
  shm->nkm_img_base = 0;
  shm->nkm_img_size = 0;

  if (g_esp_root == NULL) {
    return;
  }
  if (esp_read_reserved(L"TEST.NKM", &base, &size) != 0) {
    say_line(L"[NKM ] no TEST.NKM on the ESP");
    return;
  }
  shm->nkm_img_base = base;
  shm->nkm_img_size = size;
  say(L"[NKM ] TEST.NKM staged: ");
  boot_put_dec(size / 1024u);
  say_line(L" KiB for the kernel stage");
}

/* M4: the NUC application, staged exactly like the module - into reserved
 * pages, published through shared memory - because the kernel cannot read
 * the ESP once boot services are gone. A medium without an application is
 * not an error: the scheduler still comes up with its idle task. */
static void app_load(void) {
  shared_mem_t *shm = shared_mem_get();
  UINT64        base = 0;
  UINT64        size = 0;

  shm->app_img_base = 0;
  shm->app_img_size = 0;
  if (g_esp_root == NULL) {
    return;
  }
  if (esp_read_reserved(L"DEMO.NUC", &base, &size) != 0) {
    say_line(L"[NUC ] no DEMO.NUC on the ESP");
    return;
  }
  shm->app_img_base = base;
  shm->app_img_size = size;
  say(L"[NUC ] DEMO.NUC staged: ");
  boot_put_dec(size);
  say_line(L" bytes for the kernel stage");
}

/* ------------------------------------------------------------------ */
/* Wallpaper package                                                   */
/* ------------------------------------------------------------------ */
/* The photos ship as one file on the ESP instead of inside the loader, so
 * the PE image stays small and a medium that does not carry the file still
 * boots. It is staged exactly like the module and the application - into
 * reserved pages, published through shared memory - because the kernel
 * cannot read the ESP once boot services are gone. A missing package is
 * not an error: the desktop then paints a flat colour. */

static void wpkg_load(void) {
  shared_mem_t *shm = shared_mem_get();
  UINT64        base = 0;
  UINT64        size = 0;

  shm->wpkg_img_base = 0;
  shm->wpkg_img_size = 0;
  if (g_esp_root == NULL) {
    return;
  }
  if (esp_read_reserved(L"WPAPERS.PKG", &base, &size) != 0) {
    say_line(L"[WPKG] no WPAPERS.PKG: flat desktop colour");
    return;
  }
  shm->wpkg_img_base = base;
  shm->wpkg_img_size = size;
  say(L"[WPKG] wallpaper package staged: ");
  boot_put_dec(size);
  say_line(L" bytes for the kernel stage");
}

/* ------------------------------------------------------------------ */
/* Installer                                                           */
/* ------------------------------------------------------------------ */
#if CONFIG_NOVUS_INSTALLER && CONFIG_NOVUS_INSTALLER_TEXT

/* A disk the installer must keep its hands off. Two cases, both cheap to
 * recognise and both exactly the disks that must not be overwritten:
 *
 *   - a superfloppy FAT volume (a boot sector and no partition table),
 *     which is what the live medium itself - and a stick of files - looks
 *     like. Booting from a hard disk and then installing "to the first
 *     writable disk" would otherwise wipe the medium we are running from;
 *   - a disk whose GPT already holds an EFI system partition, i.e. some
 *     other operating system, or the Novus installation we booted from.
 *
 * An unreadable disk is refused too: guessing here is not worth a
 * destroyed volume. */
static int install_disk_is_foreign(blkdev_t *d) {
  /* The partition type macros expand to brace initialisers, so they cannot be
   * handed to memcmp directly; name them once here. */
  static const UINT8 esp_guid[16]   = GPT_TYPE_ESP_BYTES;
  static const UINT8 novus_guid[16] = GPT_TYPE_NOVUSFS_BYTES;
  static UINT8 first[BLKDEV_SECTOR_SIZE];
  gpt_table_t  gpt;
  gpt_part_t   part;
  int          rc;
  UINTN        k;

  if (blkdev_read(d, 0, 1, first) != 0) {
    return 1;
  }
  if (first[510] == 0x55u && first[511] == 0xaau &&
      (memcmp(first + 54, "FAT16   ", 8) == 0 ||
       memcmp(first + 54, "FAT32   ", 8) == 0 ||
       memcmp(first + 82, "FAT32   ", 8) == 0)) {
    return 1;
  }
  rc = gpt_read(d, &gpt);
  /* A table that is present but fails its checksum is not a blank disk: the
   * partitions are still there and their data is still wanted by somebody.
   * Treating the CRC failure as "no table" let the installer write a fresh
   * GPT over a disk whose first 34 sectors merely went bad. */
  if (rc == GPT_E_DAMAGED) {
    return 1;
  }
  if (rc != 0) {
    return 0; /* no table at all: a legitimately blank target */
  }
  if (gpt.count == 0) {
    return 0; /* a table with no entries is as empty as a blank disk */
  }
  /* A table whose entries are all ours is a previous Novus install and can
   * be reinstalled over. Anything else - a Windows ESP plus a data volume,
   * a Linux layout - belongs to somebody else, and only one ESP was checked
   * before. */
  for (k = 0; k < gpt.count; k++) {
    if (memcmp(gpt.part[k].type_guid, esp_guid, 16) == 0 ||
        memcmp(gpt.part[k].type_guid, novus_guid, 16) == 0) {
      continue;
    }
    return 1;
  }
  if (gpt_find_esp(&gpt, &part) == 0) {
    return 1;
  }
  return 0;
}

/* Pick a plausible target: a whole disk (not a partition), writable, not
 * removable and not already somebody's system. Returns NULL when there is
 * none. */
/* Say why a device was not offered. "No writable whole disk found" is
 * true and useless on a machine with two disks in it: what is needed is
 * which disk, and what about it ruled it out - because the usual answer
 * is that the target is fine and the rule is what needs looking at. */
static void install_skip(blkdev_t *d, const char *why) {
  say(L"[INST]   skip ");
  say_ascii(d->name);
  say(L" (");
  boot_put_dec(d->sector_count / 2048u);
  say(L" MiB): ");
  say_ascii(why);
  say_line(L"");
}

static blkdev_t *install_pick_target(void) {
  UINTN i;

  for (i = 0; i < blkdev_count(); i++) {
    blkdev_t *d = blkdev_get_at(i);

    if (d == NULL) {
      continue;
    }
    if ((d->flags & BLKDEV_FLAG_PARTITION) != 0) {
      install_skip(d, "it is a partition, not a whole disk");
      continue;
    }
    if ((d->flags & BLKDEV_FLAG_READONLY) != 0) {
      install_skip(d, "read-only");
      continue;
    }
    if ((d->flags & BLKDEV_FLAG_REMOVABLE) != 0) {
      install_skip(d, "removable media");
      continue;
    }
    /* A device too small to hold a GPT and both partitions is not a
     * usable target however willing it looks. */
    if (d->sector_count < 4096u) {
      install_skip(d, "too small");
      continue;
    }
    if (install_disk_is_foreign(d)) {
      install_skip(d, "holds a filesystem Novus does not own");
      continue;
    }
    return d;
  }
  return NULL;
}

/* Copy `bytes` from `src` into `dev` starting at LBA `lba`. */
static int install_blob(blkdev_t *dev, UINT64 lba, const UINT8 *src,
                        UINT64 bytes) {
  UINT64 done = 0;

  while (done < bytes) {
    UINTN  chunk = 8u; /* 4 KiB per call keeps the request small */
    UINT64 remaining = (bytes - done) / BLKDEV_SECTOR_SIZE;

    if ((UINT64)chunk > remaining) {
      chunk = (UINTN)remaining;
    }
    if (chunk == 0) {
      /* Tail that does not fill a sector: pad and write one. */
      UINT8  tail[BLKDEV_SECTOR_SIZE];
      UINT64 left = bytes - done;

      if (left > BLKDEV_SECTOR_SIZE) {
        return -1;
      }
      memset(tail, 0, sizeof(tail));
      memcpy(tail, src + done, left);
      return blkdev_write(dev, lba + done / BLKDEV_SECTOR_SIZE, 1, tail);
    }
    if (blkdev_write(dev, lba + done / BLKDEV_SECTOR_SIZE, chunk,
                     src + done) != 0) {
      return -1;
    }
    done += (UINT64)chunk * BLKDEV_SECTOR_SIZE;
  }
  return 0;
}

/* Lay Novus out on a whole disk: a GPT with an EFI system partition and
 * a NovusFS system partition, the two payloads copied off the boot
 * volume, and the system partition's integrity tree built on the spot.
 *
 * Both payloads are read through the file protocol rather than through a
 * block device of the boot volume: whether one exists depends on how the
 * firmware chose to present the image it booted us from, while the file
 * protocol is what the loader was itself read through and therefore
 * always there.
 *
 * Every write goes through the firmware block I/O protocol, so this can
 * only run before ExitBootServices - which is exactly where it runs. */
static int install_run(void) {
  blkdev_t       *disk;
  UINT8          *sys_blob = NULL;
  UINT8          *esp_blob = NULL;
  UINT64          sys_bytes = 0;
  UINT64          esp_bytes = 0;
  UINT64          esp_lba;
  UINT64          esp_sectors;
  UINT64          sys_lba;
  UINT64          sys_sectors;
  gpt_part_spec_t specs[2];
  int             rc = -1;

  disk = install_pick_target();
  if (disk == NULL) {
    say_line(L"[INST] no writable whole disk found");
    return -1;
  }
  say(L"[INST] target ");
  boot_put_dec(disk->sector_count);
  say_line(L" sectors");

  if (esp_read(L"SYSTEM.IMG", &sys_blob, &sys_bytes) != 0) {
    say_line(L"[INST] SYSTEM.IMG missing: cannot build a system");
    return -1;
  }

  /* Both payloads start on a 1 MiB boundary, which every alignment
   * convention in the firmware and in NovusFS is happy with.
   *
   * The ESP image is read the same way as the system image rather than
   * streamed off the boot volume through its own block device: whether
   * the firmware even *gives* us a block device for the boot image
   * depends on how it was started - an El Torito no-emulation image is
   * handed over as a filesystem and nothing more on some firmwares. The
   * file protocol is the one interface that is guaranteed to be there,
   * since the loader itself was read through it. */
  esp_lba = 2048u;
  if (esp_read(L"ESP.IMG", &esp_blob, &esp_bytes) != 0) {
    say_line(L"[INST] ESP.IMG missing: cannot build an ESP");
    return -1;
  }
  esp_sectors = (esp_bytes + BLKDEV_SECTOR_SIZE - 1u) / BLKDEV_SECTOR_SIZE;
  /* Round both partitions up to a whole MiB. Besides keeping the
   * filesystem's block count clean, it keeps them on a device-block
   * boundary on a 4Kn disk (1 MiB is a multiple of every block size in
   * use), which a partition table has to be: gpt_write() refuses a range
   * the disk cannot address rather than write one no firmware accepts. */
  esp_sectors = (esp_sectors + 2047u) & ~(UINT64)2047u;
  sys_lba = esp_lba + esp_sectors;
  sys_sectors = (sys_bytes + BLKDEV_SECTOR_SIZE - 1u) / BLKDEV_SECTOR_SIZE;
  sys_sectors = (sys_sectors + 2047u) & ~(UINT64)2047u;

  if (esp_lba + esp_sectors + sys_sectors + 64u >= disk->sector_count) {
    say_line(L"[INST] target disk too small");
    goto done;
  }

  memset(specs, 0, sizeof(specs));
  {
    static const UINT8 esp_guid[16]     = GPT_TYPE_ESP_BYTES;
    static const UINT8 novusfs_guid[16] = GPT_TYPE_NOVUSFS_BYTES;
    UINTN i;

    memcpy(specs[0].type_guid, esp_guid, 16);
    specs[0].first_lba = esp_lba;
    specs[0].last_lba = esp_lba + esp_sectors - 1u;
    for (i = 0; i < 4; i++) {
      specs[0].name[i] = L"EFI "[i];
    }
    memcpy(specs[1].type_guid, novusfs_guid, 16);
    specs[1].first_lba = sys_lba;
    specs[1].last_lba = sys_lba + sys_sectors - 1u;
    for (i = 0; i < 6; i++) {
      specs[1].name[i] = L"NOVUS "[i];
    }
  }

  if (gpt_write(disk, specs, 2) != 0) {
    say_line(L"[INST] GPT write failed");
    goto done;
  }
  say_line(L"[INST] partition table written");

  /* Write both payloads now that the table is on disk. The ESP goes
   * first: it is what a firmware looks at when it boots the result. */
  if (install_blob(disk, esp_lba, esp_blob, esp_bytes) != 0) {
    say_line(L"[INST] ESP payload write failed");
    goto done;
  }
  if (install_blob(disk, sys_lba, sys_blob, sys_bytes) != 0) {
    say_line(L"[INST] system payload write failed");
    goto done;
  }
  say_line(L"[INST] partitions written");

  /* Build the integrity tree over the freshly written system
   * partition: an installed system must boot holding a valid root hash,
   * not discover on its first boot that it does not have one. */
  {
    static stage3_part_ctx_t pctx;
    static blkdev_t          pdev;
    static novusfs_fs_t      fs;
    UINT8 root[NOVUSFS_MERKLE_ROOT_LEN];

    pctx.parent = disk;
    pctx.base = sys_lba;
    pctx.sectors = sys_sectors;
    pdev.name = "instpart";
    pdev.sector_count = sys_sectors;
    pdev.flags = BLKDEV_FLAG_PARTITION;
    pdev.ctx = &pctx;
    pdev.read = part_read;
    pdev.write = part_write;
    if (blkdev_register(&pdev) < 0) {
      say_line(L"[INST] cannot register the new partition");
      goto done;
    }
    if (novusfs_mount(&fs, &pdev) != 0) {
      say_line(L"[INST] cannot mount the new system partition");
      goto done;
    }
    if (novusfs_merkle_build(&fs, root) != 0) {
      say_line(L"[INST] merkle build failed");
      novusfs_unmount(&fs);
      goto done;
    }
    say(L"[INST] merkle root ");
    hex8(root, 8);
    say_line(L"... written");
    novusfs_unmount(&fs);
  }

  say_line(L"[INST] install complete");
  rc = 0;

done:
  if (sys_blob != NULL) {
    efi_free(sys_blob);
  }
  if (esp_blob != NULL) {
    efi_free(esp_blob);
  }
  return rc;
}

#endif /* CONFIG_NOVUS_INSTALLER && CONFIG_NOVUS_INSTALLER_TEXT */

/* ------------------------------------------------------------------ */
/* Payload prefetch                                                    */
/* ------------------------------------------------------------------ */
/* The menu waits three seconds for a key that almost never comes, and by
 * the time the prompt is on screen the set of files a live boot needs is
 * already known. Reading them inside that wait is the one piece of real
 * parallelism the boot stage has: the keyboard is polled between files (and
 * still wins), while stage3_load then finds the bytes already in memory
 * instead of paying for a second pass over the medium. */
#define PREFETCH_SLOTS 4u

typedef struct {
  CHAR16 *name; /* borrowed: the literals the callers pass live forever */
  UINT8  *buf;
  UINT64  len;
} prefetch_slot_t;

static prefetch_slot_t g_pre[PREFETCH_SLOTS];
static UINT32          g_pre_n;

static int wide_eq(const CHAR16 *a, const CHAR16 *b) {
  while (*a != 0 && *a == *b) {
    a++;
    b++;
  }
  return (*a == 0 && *b == 0) ? 1 : 0;
}

/* Hand the staged copy over, if there is one. The slot is cleared, so the
 * caller owns the buffer from here on. */
static int prefetch_take(const CHAR16 *path, UINT8 **out_buf,
                         UINT64 *out_len) {
  UINT32 i;

  for (i = 0; i < g_pre_n; i++) {
    if (g_pre[i].buf != NULL && wide_eq(g_pre[i].name, path)) {
      *out_buf = g_pre[i].buf;
      *out_len = g_pre[i].len;
      g_pre[i].buf = NULL;
      g_pre[i].len = 0;
      return 0;
    }
  }
  return -1;
}

/* Drop what is still staged: the pool allocator goes away at
 * ExitBootServices, and a payload nobody took is dead weight. */
static void prefetch_drop(void) {
  UINT32 i;

  for (i = 0; i < g_pre_n; i++) {
    if (g_pre[i].buf != NULL) {
      efi_free(g_pre[i].buf);
      g_pre[i].buf = NULL;
    }
  }
  g_pre_n = 0;
}

static void prefetch_file(const CHAR16 *path) {
  UINT8 *buf = NULL;
  UINT64 len = 0;

  if (g_pre_n >= PREFETCH_SLOTS) {
    return;
  }
  if (fat32_read_file(path, &buf, &len) != 0) {
    return; /* a miss costs a directory lookup, nothing more */
  }
  g_pre[g_pre_n].name = (CHAR16 *)path;
  g_pre[g_pre_n].buf = buf;
  g_pre[g_pre_n].len = len;
  g_pre_n++;
  say(L"[PRE] staged ");
  boot_put_dec(len);
  say_line(L" bytes");
}

/* ------------------------------------------------------------------ */
/* Live menu                                                           */
/* ------------------------------------------------------------------ */
/* A text menu on the firmware console. It is not a shell: it offers
 * exactly the operations this milestone implements, and it never blocks
 * forever - an unattended boot falls through to the kernel once the
 * input goes quiet.
 *
 * The wait is short on purpose. Every boot that nobody interrupts - which
 * is the normal one - pays this wait in full before the kernel even starts,
 * so it used to cost twenty seconds of pure boot latency. Three seconds is
 * still enough to read five entries and press a digit. */

#define MENU_INPUT_TIMEOUT_MS 3000u

static EFI_INPUT_KEY menu_peek_key(int *got) {
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL *conin =
      (EFI_SIMPLE_TEXT_INPUT_PROTOCOL *)g_st->ConIn;
  EFI_INPUT_KEY key;

  key.ScanCode = 0;
  key.UnicodeChar = 0;
  *got = 0;
  if (conin == NULL || conin->ReadKeyStroke == NULL) {
    return key;
  }
  if (conin->ReadKeyStroke(conin, &key) == EFI_SUCCESS) {
    *got = 1;
  }
  return key;
}

static EFI_INPUT_KEY menu_wait_key(UINTN budget_ms) {
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL *conin =
      (EFI_SIMPLE_TEXT_INPUT_PROTOCOL *)g_st->ConIn;
  EFI_INPUT_KEY key;
  UINTN         spins;

  key.ScanCode = 0;
  key.UnicodeChar = 0;
  if (conin == NULL || conin->ReadKeyStroke == NULL) {
    return key;
  }
  /* Bounded poll. WaitForEvent would be tidier, but a bounded poll
   * keeps the menu from hanging on a firmware that never signals. */
  for (spins = 0; spins < budget_ms; spins++) {
    if (conin->ReadKeyStroke(conin, &key) == EFI_SUCCESS) {
      return key;
    }
    g_bs->Stall(1000u); /* 1 ms */
  }
  return key;
}

static void menu_show(void) {
  say_line(L"");
  say_line(L"  ================================================");
  say_line(L"   Novus OS - live system");
  say_line(L"  ================================================");
  say_line(L"   1  Verify the system partition (Merkle)");
  say_line(L"   2  Load and verify signed modules (NKM)");
#if CONFIG_NOVUS_INSTALLER_TEXT
  say_line(L"   3  Install Novus (text installer on this console)");
#else
  say_line(L"   3  Install Novus (graphical wizard)");
#endif
  say_line(L"   4  Continue into the kernel");
  say_line(L"   5  Continue into the kernel (no desktop, shell only)");
  say_line(L"");
  say(L"  choice [4, auto in ");
  boot_put_dec(MENU_INPUT_TIMEOUT_MS / 1000u);
  say_line(L" s]: ");
}

/* The unattended path. A machine with no keyboard - or a scripted run -
 * drops INSTALL.YES in the root of the ESP and gets the installer straight
 * away instead of the menu. The marker is deliberately absent from any
 * image the build produces: the default is the menu, and skipping it only
 * skips the prompt, never the installer's own checks on the target disk.
 * The name has to be 8.3 because the built-in FAT reader does not walk
 * subdirectories. */
#define MENU_MARKER_INSTALL L"INSTALL.YES"

/* The desktop and shell sessions ship as two separate images instead of one
 * image with a prompt. Which session an image boots is decided when the ESP
 * is assembled: the desktop build carries DESKTOP.YES, the shell build
 * carries SHELL.YES. Neither file has content the boot stage reads - their
 * presence is the whole message - and both are 8.3 for the built-in FAT
 * reader, which never walks a subdirectory. */
#define MENU_MARKER_DESKTOP L"DESKTOP.YES"
#define MENU_MARKER_SHELL   L"SHELL.YES"

/* A marker's presence is the whole message; its content is never read. The
 * file may legitimately be zero bytes (a `touch INSTALL.YES` on a live stick),
 * which esp_read() rejects as an invalid payload. Look the name up in the
 * built-in FAT root first, then ask the firmware file protocol - both accept
 * an empty file. */
static int esp_marker_named(const CHAR16 *name) {
  fat32_ctx_t ctx;
  UINT32      cluster;
  UINT64      size;

  if (esp_volume(&ctx) == 0 &&
      fat32_find_root(&ctx, name, &cluster, &size) == 0) {
    return 1;
  }
  if (g_esp_root == NULL) {
    return 0;
  }
  {
    EFI_FILE_PROTOCOL *f = NULL;

    if (g_esp_root->Open(g_esp_root, &f, (CHAR16 *)name, EFI_FILE_MODE_READ,
                         0) != EFI_SUCCESS ||
        f == NULL) {
      return 0;
    }
    f->Close(f);
    return 1;
  }
}

static int menu_marker_named(const CHAR16 *name) {
  return esp_marker_named(name);
}

static int menu_marker_present(void) {
  return menu_marker_named(MENU_MARKER_INSTALL);
}

/* The ESP marker files are the unattended boot contract: they have to be
 * honoured with or without Shift. The visible menu used to be the only
 * reader, so a medium carrying INSTALL.YES still booted straight to the
 * desktop when nobody held Shift - the quiet path overwrote boot_mode with
 * QUIET after stage3_prepare() had already opened the ESP. Returns 1 when a
 * marker decided the mode. */
int stage3_apply_boot_markers(void) {
#if CONFIG_NOVUS_INSTALLER
  if (menu_marker_present()) {
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_INSTALL;
    return 1;
  }
#endif
  if (menu_marker_named(MENU_MARKER_DESKTOP)) {
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_DESKTOP;
    return 1;
  }
  if (menu_marker_named(MENU_MARKER_SHELL)) {
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_NO_DESKTOP;
    return 1;
  }
  return 0;
}

/* Stage the live-boot payloads inside the countdown. Returns 1 when the
 * user pressed something while staging: the choice wins over finishing the
 * read, and the remaining files are read by stage3_load as usual. */
static int menu_prefetch(EFI_INPUT_KEY *key_out) {
  static const CHAR16 *const files[3] = {L"DEMO.NUC", L"WPAPERS.PKG",
                                         L"SYSTEM.IMG"};
  UINTN i;
  int   got = 0;

  for (i = 0; i < 3u; i++) {
    prefetch_file(files[i]);
    *key_out = menu_peek_key(&got);
    if (got != 0) {
      return 1;
    }
  }
  return 0;
}

static void menu_run(void) {
  EFI_INPUT_KEY key;

#if CONFIG_NOVUS_INSTALLER
  if (menu_marker_present()) {
#if CONFIG_NOVUS_INSTALLER_TEXT
    say_line(L"[MENU] INSTALL.YES on the ESP: running the text installer");
    (VOID)install_run();
#else
    say_line(L"[MENU] INSTALL.YES on the ESP: booting the graphical installer");
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_INSTALL;
#endif
    return;
  }
#endif

  /* A split image answers before the menu is ever drawn: the marker decides
   * the session, so there is no countdown to wait through and no key to
   * press on a machine whose keyboard answers after the prompt has gone. */
  if (menu_marker_named(MENU_MARKER_DESKTOP)) {
    say_line(L"[MENU] DESKTOP.YES on the ESP: booting the desktop build");
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_DESKTOP;
    return;
  }
  if (menu_marker_named(MENU_MARKER_SHELL)) {
    say_line(L"[MENU] SHELL.YES on the ESP: booting the shell build");
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_NO_DESKTOP;
    return;
  }

  menu_show();
  {
    UINT64 t0 = boot_ms();
    int    pressed = menu_prefetch(&key);

    if (pressed == 0) {
      /* Whatever the prefetch cost comes off the countdown, not on top of
       * it: the wait exists to give the user a chance to interrupt, and it
       * is honoured in wall-clock terms. */
      UINT64 spent = boot_ms() - t0;

      key = menu_wait_key((spent < (UINT64)MENU_INPUT_TIMEOUT_MS)
                              ? (UINTN)((UINT64)MENU_INPUT_TIMEOUT_MS - spent)
                              : 0u);
    } else {
      say_line(L"");
    }
  }
  if (key.UnicodeChar == 0) {
    say_line(L"4 (no input)");
    return;
  }
  say_line(L"");

  switch (key.UnicodeChar) {
  case L'1':
    if (syspart_verify() == 0) {
      say_line(L"[MENU] nothing to verify: no system partition");
    }
    break;
  case L'2':
    modules_load();
    break;
  case L'3':
#if CONFIG_NOVUS_INSTALLER
#if CONFIG_NOVUS_INSTALLER_TEXT
    (VOID)install_run();
#else
    say_line(L"[MENU] booting the graphical installer");
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_INSTALL;
#endif
#else
    say_line(L"[MENU] installer not built in");
#endif
    break;
  case L'5':
    say_line(L"5");
    say_line(L"[MENU] booting the kernel without the desktop");
    shared_mem_get()->boot_mode = SHM_BOOT_MODE_NO_DESKTOP;
    break;
  default:
    break;
  }
}

/* ------------------------------------------------------------------ */
/* Public entry points                                                 */
/* ------------------------------------------------------------------ */

/* Defined with the stage clock below; the boot stage starts the clock as
 * early as it can. */
static void boot_clock_init(void);

void stage3_init(EFI_HANDLE image, EFI_SYSTEM_TABLE *st) {
  g_image = image;
  g_st = st;
  g_bs = st->BootServices;

  /* Point NovusFS at EFI pool memory for the whole boot stage. */
  novusfs_set_allocator(efi_alloc, efi_free);

  /* Start the stage clock here, before anything touches the medium, so the
   * splash can show how long each load step really took. */
  boot_clock_init();
}

/* One line per device, with the two facts that decide whether the rest
 * of the boot can work at all: the block size, and whether this is the
 * device we were started from.
 *
 * This list is the answer to nearly every "it does not boot on my
 * machine" report. A machine that shows no disk here has no disk as far
 * as Novus is concerned - the firmware did not give us one, or it was
 * refused for a block size we cannot address - and no amount of work
 * further up the boot path will change that. */
static void report_block_devices(UINTN ndev) {
  UINTN i;
  int   boot = blkdev_uefi_boot_device();

  say(L"[BOOT] block devices: ");
  boot_put_dec(ndev);
  say_line(L"");

  for (i = 0; i < ndev; i++) {
    blkdev_t *d = blkdev_get_at(i);

    if (d == NULL) {
      continue;
    }
    say(L"[BOOT]   ");
    say_ascii(d->name);
    say(L"  ");
    boot_put_dec(blkdev_block_size(d));
    say(L"B blocks, ");
    boot_put_dec((UINT64)(d->sector_count / 2048u));
    say(L" MiB");
    if ((d->flags & BLKDEV_FLAG_READONLY) != 0) {
      say(L", read-only");
    }
    if ((d->flags & BLKDEV_FLAG_REMOVABLE) != 0) {
      say(L", removable");
    }
    if ((d->flags & BLKDEV_FLAG_PARTITION) != 0) {
      say(L", partition");
    }
    if (boot >= 0 && i == (UINTN)boot) {
      say(L"  <- booted from this");
    }
    say_line(L"");
  }
  if (ndev == 0u) {
    say_line(L"[BOOT]   none: the firmware offered no block device at all");
  }
}

/* Probe devices and open the ESP. This is the part the menu needs, so it
 * runs before the menu; the payload reads below are the slow part and run
 * after it, under the progress bar. Safe to call when either is missing. */
void stage3_prepare(void) {
  shared_mem_t *shm = shared_mem_get();
  UINTN         ndev;

  ndev = (UINTN)blkdev_uefi_probe(g_st, g_image);
  report_block_devices(ndev);

  if (esp_open() == 0) {
    say_line(L"[BOOT] EFI system partition opened");
  } else {
    say_line(L"[BOOT] WARN no EFI system partition: live root unavailable");
  }

  shm->boot_mode = SHM_BOOT_MODE_LIVE;
}

/* ------------------------------------------------------------------ */
/* Boot stage clock                                                    */
/* ------------------------------------------------------------------ */
/* A laptop has no COM1, so the only evidence of where the boot spends
 * its time is what the splash shows. Every stage label carries the
 * seconds elapsed since the boot stage started ("挂载系统镜像 12.4s"),
 * which is enough to tell a slow read from a slow kernel without a
 * serial port. The clock is the TSC, whose frequency CPUID leaf 0x15
 * reports as crystal clock x ratio; a CPU that does not report it gets
 * no number rather than a wrong one. */

static UINT64 g_tsc_start;
static UINT64 g_tsc_khz;

static UINT64 boot_rdtsc(void) {
  UINT32 lo = 0;
  UINT32 hi = 0;

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((UINT64)hi << 32) | (UINT64)lo;
}

static void boot_clock_init(void) {
  UINT32 a = 0, b = 0, c = 0, d = 0;

  g_tsc_start = boot_rdtsc();
  cpuid(0u, 0u, &a, &b, &c, &d);
  if (a >= 0x15u) {
    UINT32 ea = 0, eb = 0, ec = 0;
    cpuid(0x15u, 0u, &ea, &eb, &ec, &d);
    if (ea != 0u && eb != 0u && ec != 0u) {
      g_tsc_khz = ((UINT64)eb * (UINT64)ec) / ((UINT64)ea * 1000u);
    }
  }
  if (g_tsc_khz == 0u && a >= 0x16u) {
    UINT32 mhz = 0;
    cpuid(0x16u, 0u, &mhz, &b, &c, &d); /* base frequency, MHz */
    g_tsc_khz = (UINT64)mhz * 1000u;
  }
  if (g_tsc_khz == 0u) {
    /* QEMU's i440fx CPU names neither leaf, and a clock that reads 0 is
     * worse than no clock at all: every step below then reports "0.0s".
     * Take the frequency the boot stage itself measured with the PM
     * timer. */
    g_tsc_khz = boot_timeline_tsc_hz() / 1000u;
  }
}

/* Milliseconds since boot_clock_init(), 0 when the clock is unknown. */
static UINT64 boot_ms(void) {
  UINT64 now;

  if (g_tsc_khz == 0u) {
    return 0;
  }
  now = boot_rdtsc();
  if (now < g_tsc_start) {
    return 0;
  }
  return (now - g_tsc_start) / g_tsc_khz;
}

/* `nd_boot_stage` with the elapsed time appended to the label. */
static void stage_at(UINT32 percent, const char *text) {
  char    label[64];
  UINT32  n = 0;
  UINT32  i = 0;
  UINT64  ms = boot_ms();
  UINT32  sec = (UINT32)(ms / 1000u);
  UINT32  tenth = (UINT32)((ms % 1000u) / 100u);

  /* 34 leaves room for the longest Chinese stage name in UTF-8 plus the
   * ` 123.4s` suffix inside SPLASH_LABEL_MAX (48). */
  while (text[i] != '\0' && n < 34u) {
    label[n++] = text[i++];
  }
  label[n++] = ' ';
  if (sec >= 1000u) {
    label[n++] = (char)('0' + (sec / 1000u) % 10u);
  }
  if (sec >= 100u) {
    label[n++] = (char)('0' + (sec / 100u) % 10u);
  }
  if (sec >= 10u) {
    label[n++] = (char)('0' + (sec / 10u) % 10u);
  }
  label[n++] = (char)('0' + sec % 10u);
  label[n++] = '.';
  label[n++] = (char)('0' + tenth);
  label[n++] = 's';
  label[n] = '\0';
  nd_boot_stage(percent, label);
}

/* Everything that reads the medium: the integrity check, the signed
 * modules, the application, the wallpaper package, the live root and the
 * install ESP template. Each step advances the boot progress bar, because
 * this is where a live boot spends its time.
 *
 * The work is a state machine rather than one blocking function, because the
 * splash animation is already on screen and its 720 ms window is idle time
 * that the reads can use: efi_main drives both from one loop, pumping a
 * budgeted slice of this machine between animation frames. An image without
 * animation support calls stage3_load(), which is the same machine with an
 * unbounded budget - one sequence of steps, two schedules.
 *
 * The log still goes out on COM1; the screen belongs to the splash by now,
 * so nothing here may write the firmware console. */
typedef enum {
  LOAD_PHASE_START = 0,
  LOAD_PHASE_MERKLE,
  LOAD_PHASE_MODULES,
  LOAD_PHASE_APP,
  LOAD_PHASE_WALLPAPER,
  LOAD_PHASE_LIVE_OPEN,
  LOAD_PHASE_LIVE_SLICES,
  LOAD_PHASE_TPL_OPEN,
  LOAD_PHASE_TPL_SLICES,
  LOAD_PHASE_DONE
} load_phase_t;

static UINT32 g_load_phase = (UINT32)LOAD_PHASE_START;

static void load_live_report(int ok) {
  if (ok != 0) {
    say(L"[BOOT] live root: ");
    boot_put_dec(g_live_size / 1024u);
    say(L" KiB at ");
    boot_put_hex(g_live_base);
    say_line(L"");
  } else {
    say_line(L"[BOOT] WARN SYSTEM.IMG unavailable on the boot ESP: "
             L"live root not loaded");
  }
  say_ms("live root done");
  g_load_phase = (UINT32)LOAD_PHASE_TPL_OPEN;
}

static void load_tpl_report(int ok) {
  if (ok != 0) {
    say(L"[BOOT] install ESP template: ");
    boot_put_dec(g_esp_tpl_size / 1024u);
    say_line(L" KiB staged");
  } else {
    say_line(L"[BOOT] WARN ESP.IMG unavailable on the boot ESP: "
             L"install ESP template not staged");
  }
  say_ms("install template done");
  g_load_phase = (UINT32)LOAD_PHASE_DONE;
}

/* Run the machine until it is finished or `budget_ms` of wall-clock has been
 * spent (guard_ms == 0 means "no budget"). At least one unit always runs, so
 * a zero budget still makes progress. Returns 1 when there is nothing left
 * to read. */
int stage3_load_pump(UINT32 budget_ms) {
  UINT64 t0 = boot_ms();
  int    units = 0;

  if (g_load_phase == (UINT32)LOAD_PHASE_DONE) {
    return 1;
  }
  if (budget_ms == 0u) {
    budget_ms = 0xFFFFFFFFu;
  }
  for (;;) {
    if (g_load_phase == (UINT32)LOAD_PHASE_DONE) {
      say(L"[SLICE] pump units=");
      boot_put_dec((UINT64)units);
      say(L" spent=");
      boot_put_dec(boot_ms() - t0);
      say_line(L"ms done");
      return 1;
    }
    if (units > 0 && boot_ms() - t0 >= (UINT64)budget_ms) {
      say(L"[SLICE] pump units=");
      boot_put_dec((UINT64)units);
      say(L" spent=");
      boot_put_dec(boot_ms() - t0);
      say(L"ms budget hit, next phase=");
      boot_put_dec((UINT64)g_load_phase);
      say_line(L"");
      return 0;
    }
    units++;
    switch ((load_phase_t)g_load_phase) {
      case LOAD_PHASE_START:
        stage_at(12, "校验系统");
        say_ms("load start");
        g_load_phase = (UINT32)LOAD_PHASE_MERKLE;
        break;

      case LOAD_PHASE_MERKLE:
#if CONFIG_NOVUS_MERKLE
        /* Verify the NovusFS partition only for the installer, which is
         * about to write over a disk and wants to know what is on it. A live
         * boot mounts SYSTEM.IMG from the ESP and never touches that
         * partition, and the kernel verifies that image from RAM after
         * mount - so re-reading the whole partition through firmware Block
         * I/O here is pure boot latency. On a USB stick with a firmware that
         * moves one sector per call it was minutes. Menu option 1 still runs
         * the full check on demand. */
        if (shared_mem_get() != NULL &&
            shared_mem_get()->boot_mode == SHM_BOOT_MODE_INSTALL) {
          (VOID)syspart_verify();
        } else {
          say_line(L"[MRKL] live boot: partition check skipped (option 1 runs it)");
          if (shared_mem_get() != NULL) {
            shared_mem_get()->merkle_status = SHM_MERKLE_UNKNOWN;
          }
        }
#endif
        g_load_phase = (UINT32)LOAD_PHASE_MODULES;
        break;

      case LOAD_PHASE_MODULES:
#if CONFIG_NOVUS_NKM
        stage_at(26, "加载内核模块");
        modules_load();
        say_ms("modules load done");
#endif
        g_load_phase = (UINT32)LOAD_PHASE_APP;
        break;

      case LOAD_PHASE_APP:
        /* M4: stage the NUC application next to the module. */
        stage_at(38, "加载应用程序");
        app_load();
        say_ms("app load done");
        g_load_phase = (UINT32)LOAD_PHASE_WALLPAPER;
        break;

      case LOAD_PHASE_WALLPAPER:
        /* The photo package: one file, same staging path as everything else. */
        stage_at(50, "加载壁纸");
        wpkg_load();
        say_ms("wallpaper load done");
        g_load_phase = (UINT32)LOAD_PHASE_LIVE_OPEN;
        break;

      case LOAD_PHASE_LIVE_OPEN:
        /* Live root: adopt the NovusFS image off the ESP into reserved pages.
         * Without it the kernel has no filesystem at all, so a failure here
         * is worth saying loudly - but it is still not fatal. */
        stage_at(64, "挂载系统镜像");
        g_live_base = 0;
        g_live_size = 0;
        /* The installer and disk images have a real NovusFS partition.
         * Do not shadow it with the read-only copy carried on their ESP. */
        if (menu_marker_named(L"SYSROOT.YES")) {
          say_line(L"[BOOT] installed ESP: use the on-disk NovusFS root");
          g_load_phase = (UINT32)LOAD_PHASE_TPL_OPEN;
          break;
        }
        if (slice_open(L"SYSTEM.IMG") != 0) {
          /* The built-in FAT reader resolves files on the volume it located
           * from Block I/O. On GPT/USB media the firmware can still expose
           * the boot ESP as a file system when that scan misses it, so try
           * the file protocol before giving up the whole live root. */
          if (esp_read_reserved(L"SYSTEM.IMG", &g_live_base, &g_live_size) ==
              0) {
            say_line(L"[BOOT] live root recovered via firmware file protocol");
          } else {
            g_live_base = 0;
            g_live_size = 0;
          }
          load_live_report(g_live_size != 0u ? 1 : 0);
        } else {
          g_load_phase = (UINT32)LOAD_PHASE_LIVE_SLICES;
        }
        break;

      case LOAD_PHASE_LIVE_SLICES:
        if (slice_step() != 0) {
          int ok = slice_result(&g_live_base, &g_live_size) == 0;

          if (ok == 0) {
            g_live_base = 0;
            g_live_size = 0;
          }
          load_live_report(ok);
        } else if (g_slice.size != 0u) {
          /* The rail moves with the bytes, not with the step boundaries. */
          stage_at(64u + (UINT32)((g_slice.wrote * 14u) / g_slice.size),
                   "挂载系统镜像");
        }
        break;

      case LOAD_PHASE_TPL_OPEN:
        /* The installer writes a complete ESP, including the boot loader, so
         * its template has to come off the live medium while the firmware
         * file protocol still exists. Without it the graphical installer
         * still runs and says so, instead of failing halfway through a disk. */
        stage_at(78, "准备安装介质");
        g_esp_tpl_base = 0;
        g_esp_tpl_size = 0;
        if (slice_open(L"ESP.IMG") != 0) {
          /* Same fallback as SYSTEM.IMG: the installer template is optional
           * for a live desktop but required for the wizard to write a whole
           * system, so a block-scan miss must not silently drop it. */
          if (esp_read_reserved(L"ESP.IMG", &g_esp_tpl_base, &g_esp_tpl_size) ==
              0) {
            say_line(L"[BOOT] install template recovered via firmware file protocol");
          } else {
            g_esp_tpl_base = 0;
            g_esp_tpl_size = 0;
          }
          load_tpl_report(g_esp_tpl_size != 0u ? 1 : 0);
        } else {
          g_load_phase = (UINT32)LOAD_PHASE_TPL_SLICES;
        }
        break;

      case LOAD_PHASE_TPL_SLICES:
        if (slice_step() != 0) {
          int ok = slice_result(&g_esp_tpl_base, &g_esp_tpl_size) == 0;

          if (ok == 0) {
            g_esp_tpl_base = 0;
            g_esp_tpl_size = 0;
          }
          load_tpl_report(ok);
        }
        break;

      default:
        g_load_phase = (UINT32)LOAD_PHASE_DONE;
        break;
    }
  }
}

void stage3_load(void) {
  (void)stage3_load_pump(0u);
}

void stage3_menu(void) {
  menu_run();
}

/* Publish the live root range and cut every tie to the firmware. Must
 * run immediately before ExitBootServices. */
void stage3_finish(void) {
  shared_mem_t *shm = shared_mem_get();
  UINT32        k;

  fw_usb_probe();
  shm->fw_usb_n = g_fw_usb_n;
  for (k = 0u; k < 8u; k++) {
    shm->fw_usb[k] = (k < g_fw_usb_n) ? g_fw_usb[k] : 0u;
  }
  shm->live_root_base = g_live_base;
  shm->live_root_size = g_live_size;
  shm->esp_img_base = g_esp_tpl_base;
  shm->esp_img_size = g_esp_tpl_size;
  shm->boot_usb_port = g_boot_usb_port;
  shm->install_flags = (g_esp_tpl_base != 0 && g_esp_tpl_size != 0 &&
                        g_live_base != 0 && g_live_size != 0)
                           ? SHM_INSTALL_FLAG_PAYLOADS
                           : 0u;
  if (g_boot_is_usb) {
    shm->install_flags |= SHM_INSTALL_FLAG_BOOT_USB;
    shm->boot_usb_port = g_boot_usb_port;
    say_line(L"[BOOT] live medium is on USB");
  }

  /* Restore the kernel heap allocator: from here on AllocatePool is
   * gone, and NovusFS must never call into it. */
  novusfs_set_allocator(NULL, NULL);

  /* Any payload the menu staged and stage3_load did not take is pool
   * memory, and pool memory is about to stop existing. */
  prefetch_drop();

  /* Detach every boot-only device so no firmware protocol pointer
   * survives into the kernel, where calling it would fault. */
  blkdev_detach_boot_only();

  if (g_esp_root != NULL) {
    g_esp_root->Close(g_esp_root);
    g_esp_root = NULL;
  }
}
