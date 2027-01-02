/**
 * Novus OS - system information detail collector.
 *
 * Collects real facts from the boot stage, CPUID, SMBIOS, PCI/GPU probe,
 * PMM and the version header; nothing in the reply is a canned constant
 * except the Novus OS product name and kernel family label.
 */

#include "kernel.h"
#include "shared_mem.h"
#include "pmm.h"
#include "sysinfo.h"
#include "sysdetail.h"
#include "smbios.h"
#include "devtab.h"
#include "pci.h"
#include "nd.h"
#include "novus/drm.h"
#include "mm.h"
#if defined(__x86_64__) || defined(_M_X64)
#include "cpu.h"
#endif

static smbios_info_t g_smbios;
static int           g_smbios_ready;

static void sd_copy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  if (src != 0) {
    while (i + 1u < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

/* Copy a fixed-length SMBIOS/CPUID text block with trailing blanks trimmed. */
static void sd_copy_trim(char *dst, UINT32 cap, const char *src, UINT32 slen) {
  UINT32 start = 0u;
  UINT32 end = slen;
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  while (start < end && (src[start] == ' ' || src[start] == '\0')) {
    start++;
  }
  while (end > start && (src[end - 1u] == ' ' || src[end - 1u] == '\0')) {
    end--;
  }
  while (start < end && i + 1u < cap) {
    dst[i++] = src[start++];
  }
  dst[i] = '\0';
}

/* gpu_summary() can be "Model · 8086:3E9B · MMIO 4 MiB"; the detail page
 * only wants the leading model name. */
static void sd_copy_gpu_model(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  if (src != 0) {
    while (src[i] != '\0' && i + 1u < cap) {
      if (src[i] == ' ' && src[i + 1u] != '\0' && src[i + 2u] != '\0' &&
          (UINT8)src[i + 1u] == 0xC2u && (UINT8)src[i + 2u] == 0xB7u) {
        break;
      }
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static const smbios_info_t *smbios_get(void) {
  shared_mem_t *sh;
  UINT64        table_phys = 0u;
  UINT32        table_size = 0u;
  UINT8         source = SMBIOS_SOURCE_NONE;
  UINT8         major = 0u;
  UINT8         minor = 0u;
  UINT64        ramtop;

  if (g_smbios_ready) {
    return &g_smbios;
  }
  g_smbios_ready = 1;
  smbios_info_reset(&g_smbios);
  sh = shared_mem_get();
  ramtop = (sh != 0) ? sh->ram_top_bytes : 0u;

  if (sh != 0 && sh->smbios_table_kind != 0u &&
      sh->smbios_table_phys != 0u &&
      (ramtop == 0u || sh->smbios_table_phys < ramtop)) {
    if (sh->smbios_table_kind == 1u) {
      table_phys = sh->smbios_table_phys;
      table_size = sh->smbios_table_size;
      source = SMBIOS_SOURCE_CONFIG;
    } else if (sh->smbios_table_kind == 2u) {
      const UINT8 *ep = (const UINT8 *)phys_to_virt(sh->smbios_table_phys);

      if (smbios_decode_entry(ep, 0x20u, &table_phys, &table_size, &source,
                              &major, &minor) != 0) {
        table_phys = 0u;
      }
    }
  }
  if (table_phys == 0u && (ramtop == 0u || ramtop >= 0x100000u)) {
    const UINT8 *low = (const UINT8 *)phys_to_virt(0xF0000u);

    if (smbios_scan(low, 0x10000u, &table_phys, &table_size, &source, &major,
                    &minor) != 0) {
      table_phys = 0u;
    }
  }
  if (table_phys != 0u && (ramtop == 0u || table_phys < ramtop)) {
    UINT32 cap = table_size;

    if (cap == 0u) {
      cap = 65535u;
    }
    if (ramtop > table_phys && (ramtop - table_phys) < (UINT64)cap) {
      cap = (UINT32)(ramtop - table_phys);
    }
    if (cap >= 4u) {
      const UINT8 *table = (const UINT8 *)phys_to_virt(table_phys);

      smbios_info_reset(&g_smbios);
      g_smbios.source = source;
      g_smbios.smbios_major = major;
      g_smbios.smbios_minor = minor;
      if (smbios_parse_table(table, cap, &g_smbios) <= 0) {
        smbios_info_reset(&g_smbios);
      }
    }
  }
  return &g_smbios;
}

static void fill_cpu(sysinfo_sysdetail_cpu_t *p) {
  shared_mem_t *sh = shared_mem_get();
  UINT32        flags = 0u;
  UINT32        logical = 1u;
  UINT32        online = 1u;

  memset(p, 0, sizeof(*p));
  if (sh != 0) {
    sd_copy(p->brand, sizeof(p->brand), sh->cpu_brand);
    sd_copy(p->vendor, sizeof(p->vendor), sh->cpu_vendor);
    if (sh->cpu_cores != 0u) {
      logical = sh->cpu_cores;
    }
    if (sh->ap_online_count != 0u) {
      online = sh->ap_online_count;
    }
  }
#if defined(__x86_64__) || defined(_M_X64)
  {
    UINT32 maxleaf = 0u;
    UINT32 b0 = 0u, c0 = 0u, d0 = 0u;
    UINT32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;

    cpuid(0u, 0u, &maxleaf, &b0, &c0, &d0);
    if (p->vendor[0] == '\0') {
      char v[13];
      UINT32 i;
      UINT32 regs[3];
      regs[0] = b0;
      regs[1] = d0;
      regs[2] = c0;
      for (i = 0u; i < 12u; i++) {
        v[i] = (char)((regs[i / 4u] >> (8u * (i % 4u))) & 0xFFu);
      }
      v[12] = '\0';
      sd_copy(p->vendor, sizeof(p->vendor), v);
    }
    if (maxleaf >= 1u) {
      UINT32 base_family, ext_family, family;
      UINT32 base_model, ext_model, model;
      UINT32 stepping;

      cpuid(1u, 0u, &eax, &ebx, &ecx, &edx);
      if (logical <= 1u && ((ebx >> 16) & 0xFFu) != 0u && sh != 0 &&
          sh->cpu_cores == 0u) {
        logical = (ebx >> 16) & 0xFFu;
      }
      base_family = (eax >> 8) & 0xFu;
      ext_family = (eax >> 20) & 0xFFu;
      family = (base_family == 0xFu) ? base_family + ext_family : base_family;
      base_model = (eax >> 4) & 0xFu;
      ext_model = (eax >> 16) & 0xFu;
      model = (base_family == 0x6u || base_family == 0xFu)
                  ? ((ext_model << 4) | base_model)
                  : base_model;
      stepping = eax & 0xFu;
      p->family_model_stepping = ((family & 0xFFu) << 16) |
                                 ((model & 0xFFu) << 8) | (stepping & 0xFFu);
      flags |= SYSINFO_SYSDETAIL_CPU_F_CPUID;
      if (maxleaf >= 0x16u) {
        UINT32 base_mhz = 0u, max_mhz = 0u;

        cpuid(0x16u, 0u, &base_mhz, &max_mhz, &ecx, &edx);
        p->base_mhz = base_mhz;
        p->max_mhz = max_mhz;
      }
      if (p->base_mhz == 0u && ((ebx >> 16) & 0xFFFFu) != 0u) {
        p->base_mhz = ((ebx >> 16) & 0xFFFFu) * 100u;
      }
      if (p->max_mhz == 0u) {
        p->max_mhz = p->base_mhz;
      }
    }
    if (p->brand[0] == '\0') {
      UINT32 extmax = 0u;

      cpuid(0x80000000u, 0u, &extmax, 0u, 0u, 0u);
      if (extmax >= 0x80000004u) {
        char   raw[48];
        UINT32 leaf;
        UINT32 n = 0u;

        for (leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
          UINT32 regs[4];
          UINT32 k;

          cpuid(leaf, 0u, &eax, &ebx, &ecx, &edx);
          regs[0] = eax;
          regs[1] = ebx;
          regs[2] = ecx;
          regs[3] = edx;
          for (k = 0u; k < 16u && n < 48u; k++) {
            raw[n++] = (char)((regs[k / 4u] >> (8u * (k % 4u))) & 0xFFu);
          }
        }
        sd_copy_trim(p->brand, sizeof(p->brand), raw, 48u);
      }
    }
  }
#endif
  if (logical == 0u) {
    logical = 1u;
  }
  if (online == 0u) {
    online = 1u;
  }
  if (online > logical) {
    online = logical;
  }
  if (p->brand[0] != '\0') {
    flags |= SYSINFO_SYSDETAIL_CPU_F_BRAND;
  }
  p->logical_cpus = logical;
  p->online_cpus = online;
  p->flags = flags;
}

static void fill_board(sysinfo_sysdetail_board_t *p) {
  const smbios_info_t *info = smbios_get();

  memset(p, 0, sizeof(*p));
  sd_copy(p->board_vendor, sizeof(p->board_vendor), info->board_vendor);
  sd_copy(p->board_product, sizeof(p->board_product), info->board_product);
  sd_copy(p->board_version, sizeof(p->board_version), info->board_version);
  sd_copy(p->system_vendor, sizeof(p->system_vendor), info->system_vendor);
  sd_copy(p->system_product, sizeof(p->system_product), info->system_product);
}

static void fill_gpu(sysinfo_sysdetail_gpu_t *p) {
  const pci_dev_t    *list;
  const nd_output_t  *outs;
  UINT32              count = 0u;
  int                 n = 0;
  int                 i;
  UINT16              pci_count = 0u;
  UINT16              first_vid = 0u;
  UINT16              first_did = 0u;
  UINT32              flags = 0u;
  UINT32              width = 0u, height = 0u, refresh = 0u;
  UINT32              display_count = 0u;
  int                 got_mode = 0;

  memset(p, 0, sizeof(*p));
  list = pci_scan_shared(&n);
  for (i = 0; i < n; i++) {
    if (list[i].class_code == 0x03u) {
      if (pci_count < 0xFFFFu) {
        pci_count++;
      }
      if (first_vid == 0u) {
        first_vid = list[i].vendor;
        first_did = list[i].device;
      }
    }
  }
  if (pci_count != 0u) {
    flags |= SYSINFO_SYSDETAIL_GPU_F_PRESENT;
  }
  if (gpu_present()) {
    UINT16 vid = gpu_vendor();
    UINT16 did = gpu_device();
    const char *model;
    const char *vname;

    flags |= SYSINFO_SYSDETAIL_GPU_F_PRESENT;
    if (vid != 0u) {
      first_vid = vid;
      first_did = did;
    }
    model = devtab_pci_gpu_name(vid, did);
    if (model != 0 && model[0] != '\0') {
      sd_copy(p->name, sizeof(p->name), model);
    } else {
      sd_copy_gpu_model(p->name, sizeof(p->name), gpu_summary());
    }
    vname = devtab_pci_vendor_name(vid);
    if (vname != 0) {
      sd_copy(p->vendor, sizeof(p->vendor), vname);
    }
  } else if (first_vid != 0u) {
    const char *model = devtab_pci_gpu_name(first_vid, first_did);
    const char *vname = devtab_pci_vendor_name(first_vid);

    if (model != 0 && model[0] != '\0') {
      sd_copy(p->name, sizeof(p->name), model);
    }
    if (vname != 0) {
      sd_copy(p->vendor, sizeof(p->vendor), vname);
    }
  }
  p->vendor_id = first_vid;
  p->device_id = first_did;
  p->pci_count = pci_count;

  outs = nd_outputs(&count);
  for (i = 0; i < (int)count && i < 4; i++) {
    if (outs[i].width == 0u || outs[i].height == 0u) {
      continue;
    }
    display_count++;
    if (!got_mode || outs[i].primary != 0u) {
      width = outs[i].width;
      height = outs[i].height;
      refresh = outs[i].refresh_mhz;
      got_mode = (outs[i].primary != 0u) ? 2 : 1;
    }
  }
  p->display_count = (UINT16)display_count;
  p->width = width;
  p->height = height;
  p->refresh_mhz = refresh;
  if (width != 0u && height != 0u) {
    flags |= SYSINFO_SYSDETAIL_GPU_F_MODE;
  }
  p->flags = flags;
}

static void fill_mem(sysinfo_sysdetail_mem_t *p) {
  shared_mem_t        *sh = shared_mem_get();
  const smbios_info_t *info = smbios_get();
  UINT16               flags = 0u;
  UINT64               size_mb;

  memset(p, 0, sizeof(*p));
  p->total_kb = pmm_usable_pages() * 4u;
  p->free_kb = pmm_free_count() * 4u;
  if (sh != 0) {
    p->usable_bytes = sh->usable_mem_bytes;
    p->ram_top_bytes = sh->ram_top_bytes;
    if (p->usable_bytes != 0u) {
      flags |= SYSINFO_SYSDETAIL_MEM_F_USABLE;
    }
    if (p->ram_top_bytes != 0u) {
      flags |= SYSINFO_SYSDETAIL_MEM_F_RAM_TOP;
    }
  }
  size_mb = info->mem_size_mb;
  if (size_mb > 0xFFFFFFFFULL) {
    size_mb = 0xFFFFFFFFULL;
  }
  p->module_size_mb = (UINT32)size_mb;
  p->module_speed_mts = info->mem_speed_mts;
  p->module_type = info->mem_type;
  p->module_count = info->mem_modules;
  p->slot_count = info->mem_slots;
  p->smbios_source = info->source;
  if (info->has_memory) {
    flags |= SYSINFO_SYSDETAIL_MEM_F_MODULE;
    sd_copy(p->module_vendor, sizeof(p->module_vendor), info->mem_vendor);
    sd_copy(p->module_part, sizeof(p->module_part), info->mem_part);
  }
  p->flags = flags;
}

static void fill_fw(sysinfo_sysdetail_fw_t *p) {
  const smbios_info_t *info = smbios_get();
  const char          *oem = devtab_firmware_oem();
  UINT8                flags = 0u;

  memset(p, 0, sizeof(*p));
  if (info->source != 0u) {
    flags |= SYSINFO_SYSDETAIL_FW_F_SMBIOS;
    p->smbios_major = info->smbios_major;
    p->smbios_minor = info->smbios_minor;
    p->smbios_source = info->source;
  }
  if (info->has_bios) {
    flags |= SYSINFO_SYSDETAIL_FW_F_BIOS;
    sd_copy(p->bios_vendor, sizeof(p->bios_vendor), info->bios_vendor);
    sd_copy(p->bios_version, sizeof(p->bios_version), info->bios_version);
    sd_copy(p->bios_date, sizeof(p->bios_date), info->bios_date);
  }
  if (oem != 0 && oem[0] != '\0') {
    flags |= SYSINFO_SYSDETAIL_FW_F_ACPI;
    sd_copy(p->acpi_oem, sizeof(p->acpi_oem), oem);
    p->acpi_rev = devtab_firmware_rev();
  }
  /* Novus OS reaches the kernel through the UEFI boot stage on both ports. */
  flags |= SYSINFO_SYSDETAIL_FW_F_UEFI;
  p->flags = flags;
}

static void fill_os(sysinfo_sysdetail_os_t *p) {
  memset(p, 0, sizeof(*p));
  sd_copy(p->product, sizeof(p->product), "Novus OS");
  sd_copy(p->version, sizeof(p->version), NOVUS_VERSION_STRING);
  sd_copy(p->version_name, sizeof(p->version_name), NOVUS_VERSION_NAME);
#if defined(__aarch64__) || defined(_M_ARM64)
  sd_copy(p->arch, sizeof(p->arch), "aarch64");
#else
  sd_copy(p->arch, sizeof(p->arch), "x86_64");
#endif
  sd_copy(p->kernel_name, sizeof(p->kernel_name), "Novus Kernel");
  p->kernel_version = (UINT32)(NOVUS_KERNEL_VERSION & 0xFFFFFFFFu);
}

void sysdetail_fill_page(UINT32 page, sysinfo_sysdetail_rsp_t *rsp) {
  if (rsp == 0) {
    return;
  }
  memset(rsp, 0, sizeof(*rsp));
  rsp->page = page;
  rsp->page_count = SYSINFO_SYSDETAIL_PAGES;
  if (page >= SYSINFO_SYSDETAIL_PAGES) {
    rsp->status = SYSINFO_SYSDETAIL_STATUS_BAD_PAGE;
    return;
  }
  rsp->status = SYSINFO_SYSDETAIL_STATUS_OK;
  switch (page) {
  case SYSINFO_SYSDETAIL_PAGE_CPU: {
    sysinfo_sysdetail_cpu_t p;
    fill_cpu(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  case SYSINFO_SYSDETAIL_PAGE_BOARD: {
    sysinfo_sysdetail_board_t p;
    fill_board(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  case SYSINFO_SYSDETAIL_PAGE_GPU: {
    sysinfo_sysdetail_gpu_t p;
    fill_gpu(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  case SYSINFO_SYSDETAIL_PAGE_MEMORY: {
    sysinfo_sysdetail_mem_t p;
    fill_mem(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  case SYSINFO_SYSDETAIL_PAGE_FIRMWARE: {
    sysinfo_sysdetail_fw_t p;
    fill_fw(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  case SYSINFO_SYSDETAIL_PAGE_OS: {
    sysinfo_sysdetail_os_t p;
    fill_os(&p);
    memcpy(rsp->data, &p, sizeof(p));
    break;
  }
  default:
    rsp->status = SYSINFO_SYSDETAIL_STATUS_BAD_PAGE;
    break;
  }
}
