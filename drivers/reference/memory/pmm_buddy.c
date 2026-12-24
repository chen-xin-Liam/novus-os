/**
 * Novus OS - buddy physical page allocator (clean-room implementation).
 *
 * Each page carries one metadata byte: the block order at a free block's
 * head, 0xFE for a free block's tail, or 0xFF for allocated/reserved pages.
 * Free lists are singly linked through the first 8 bytes of each free head;
 * coalescing only merges naturally aligned buddies of equal order.
 */

#include "pmm_buddy.h"

/* Free lists are threaded through a caller-provided index array instead of
 * the managed pages themselves, so the allocator never writes into memory
 * it does not own yet. */
static UINT64 *link_at(const ref_pmm_t *p, UINT64 page) {
  return &p->links[page];
}

static VOID list_push(ref_pmm_t *p, UINT32 order, UINT64 page) {
  *link_at(p, page)   = p->free_head[order];
  p->free_head[order] = page;
  p->free_count[order]++;
  p->free_pages += 1ULL << order;
}

static BOOLEAN list_pop(ref_pmm_t *p, UINT32 order, UINT64 *out) {
  UINT64 page = p->free_head[order];
  if (page == ~0ULL)
    return FALSE;
  p->free_head[order] = *link_at(p, page);
  p->free_count[order]--;
  p->free_pages -= 1ULL << order;
  *out = page;
  return TRUE;
}

ref_status_t ref_pmm_init(ref_pmm_t *pmm, UINT64 base, UINT64 pages,
                          UINT8 *meta, UINT64 *links,
                          const ref_pmm_map_t *map) {
  UINT32 o, i;
  UINT64 page;

  if (!pmm || !meta || !links || !map || pages == 0u ||
      pages > (1ULL << 28)) {
    return REF_ERR_INVAL;
  }
  *pmm            = (ref_pmm_t){0};
  pmm->base       = base;
  pmm->page_count = pages;
  pmm->meta       = meta;
  pmm->links      = links;
  for (o = 0; o <= REF_PMM_MAX_ORDER; ++o)
    pmm->free_head[o] = ~0ULL;
  for (page = 0; page < pages; ++page)
    meta[page] = REF_PMM_PAGE_USED;

  /* Clip usable firmware regions to [base, base + pages). */
  for (i = 0; i < map->count && i < REF_PMM_MAX_REGIONS; ++i) {
    UINT64           first, last;
    ref_pmm_region_t r = map->ranges[i];
    if (r.type != REF_PMM_EFI_CONVENTIONAL || r.pages == 0u)
      continue;
    if (r.base >= base + pages * REF_PMM_PAGE_SIZE ||
        r.base + r.pages * REF_PMM_PAGE_SIZE <= base) {
      continue;
    }
    first = (r.base > base) ? (r.base - base) / REF_PMM_PAGE_SIZE : 0u;
    last  = (r.base + r.pages * REF_PMM_PAGE_SIZE <
            base + pages * REF_PMM_PAGE_SIZE)
              ? (r.base + r.pages * REF_PMM_PAGE_SIZE - base) /
                 REF_PMM_PAGE_SIZE
              : pages;
    if (last <= first)
      continue;
    if (pmm->range_count < REF_PMM_MAX_REGIONS) {
      pmm->ranges[pmm->range_count].base  = first;
      pmm->ranges[pmm->range_count].pages = last - first;
      pmm->range_count++;
    }
    /* Add maximal aligned power-of-two free blocks. */
    page = first;
    while (page < last) {
      UINT64 max_order = 0;
      UINT32 order;
      while ((page % (1ULL << (max_order + 1u))) == 0u &&
             (last - page) >= (1ULL << (max_order + 1u)) &&
             max_order < REF_PMM_MAX_ORDER) {
        max_order++;
      }
      order                             = (UINT32)max_order;
      meta[page]                        = (UINT8)order;
      meta[page + (1ULL << order) - 1u] = REF_PMM_PAGE_FREE_TAIL;
      list_push(pmm, order, page);
      page += 1ULL << order;
    }
  }
  return REF_OK;
}

ref_status_t ref_pmm_alloc(ref_pmm_t *pmm, UINT32 order, UINT64 *out_addr) {
  UINT32 o;
  UINT64 page;
  if (!pmm || !out_addr || order > REF_PMM_MAX_ORDER)
    return REF_ERR_INVAL;
  for (o = order; o <= REF_PMM_MAX_ORDER; ++o) {
    if (!list_pop(pmm, o, &page))
      continue;
    while (o > order) {
      UINT64 buddy = page + (1ULL << (o - 1u));
      o--;
      pmm->meta[page]                    = (UINT8)o;
      pmm->meta[page + (1ULL << o) - 1u] = REF_PMM_PAGE_FREE_TAIL;
      list_push(pmm, o, buddy);
    }
    pmm->meta[page] = REF_PMM_PAGE_USED;
    *out_addr       = pmm->base + page * REF_PMM_PAGE_SIZE;
    return REF_OK;
  }
  return REF_ERR_NOMEM;
}

ref_status_t ref_pmm_free(ref_pmm_t *pmm, UINT64 addr, UINT32 order) {
  UINT64 page, size;
  if (!pmm || order > REF_PMM_MAX_ORDER || addr < pmm->base) {
    return REF_ERR_INVAL;
  }
  page = (addr - pmm->base) / REF_PMM_PAGE_SIZE;
  size = 1ULL << order;
  if ((addr - pmm->base) % REF_PMM_PAGE_SIZE != 0u ||
      page >= pmm->page_count || page + size > pmm->page_count) {
    return REF_ERR_INVAL;
  }
  if (pmm->meta[page] != REF_PMM_PAGE_USED)
    return REF_ERR_INVAL;

  while (order < REF_PMM_MAX_ORDER) {
    UINT64 buddy = page ^ size;
    if (buddy >= pmm->page_count || buddy + size > pmm->page_count ||
        pmm->meta[buddy] != order) {
      break;
    }
    /* Remove the buddy from its free list before merging. */
    {
      UINT64 *prev = &pmm->free_head[order];
      while (*prev != ~0ULL && *prev != buddy) {
        prev = link_at(pmm, *prev);
      }
      if (*prev != buddy)
        return REF_ERR_IO;
      *prev = *link_at(pmm, buddy);
      pmm->free_count[order]--;
      pmm->free_pages -= size;
    }
    if (buddy < page)
      page = buddy;
    size *= 2u;
    order++;
  }
  pmm->meta[page]             = (UINT8)order;
  pmm->meta[page + size - 1u] = REF_PMM_PAGE_FREE_TAIL;
  list_push(pmm, order, page);
  return REF_OK;
}

UINT64 ref_pmm_free_pages(const ref_pmm_t *pmm) {
  return pmm ? pmm->free_pages : 0u;
}
