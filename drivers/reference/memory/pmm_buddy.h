/**
 * Novus OS - buddy physical page allocator reference driver.
 *
 * Operates on a caller-provided UEFI memory map and per-page metadata
 * buffer; no dynamic allocation and no dependency on firmware services.
 * Order 0 is one 4 KiB page, order N is 2^N contiguous pages.
 */

#ifndef NOVUS_REF_PMM_BUDDY_H
#define NOVUS_REF_PMM_BUDDY_H

#include "ref_io.h"

#define REF_PMM_PAGE_SIZE 4096u
#define REF_PMM_MAX_ORDER 16u
#define REF_PMM_MAX_REGIONS 128u

#define REF_PMM_EFI_CONVENTIONAL 1u
#define REF_PMM_EFI_RESERVED 2u
#define REF_PMM_EFI_ACPI_RECLAIM 4u
#define REF_PMM_EFI_RUNTIME 8u

#define REF_PMM_PAGE_FREE_TAIL 0xFEu
#define REF_PMM_PAGE_USED 0xFFu

typedef struct {
  UINT64 base;
  UINT64 pages;
  UINT32 type;
} ref_pmm_region_t;

typedef struct {
  UINT64 base;
  UINT64 pages;
} ref_pmm_range_t;

typedef struct {
  ref_pmm_region_t ranges[REF_PMM_MAX_REGIONS];
  UINT32           count;
} ref_pmm_map_t;

typedef struct {
  UINT64          base;
  UINT64          page_count;
  UINT8          *meta;  /* page_count bytes, caller-owned */
  UINT64         *links; /* page_count entries, caller-owned */
  UINT64          free_head[REF_PMM_MAX_ORDER + 1u];
  UINT32          free_count[REF_PMM_MAX_ORDER + 1u];
  UINT64          free_pages;
  UINT32          range_count;
  ref_pmm_range_t ranges[REF_PMM_MAX_REGIONS];
} ref_pmm_t;

ref_status_t ref_pmm_init(ref_pmm_t *pmm, UINT64 base, UINT64 pages,
                          UINT8 *meta, UINT64 *links,
                          const ref_pmm_map_t *map);
ref_status_t ref_pmm_alloc(ref_pmm_t *pmm, UINT32 order, UINT64 *out_addr);
ref_status_t ref_pmm_free(ref_pmm_t *pmm, UINT64 addr, UINT32 order);
UINT64       ref_pmm_free_pages(const ref_pmm_t *pmm);

#endif /* NOVUS_REF_PMM_BUDDY_H */
