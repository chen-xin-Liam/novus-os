/* Host regression for security/novu/novu_queue.c: the priority queue behind
 * "defer this update" and "skip this one".
 *
 * Two things were wrong and neither could be seen from the panel:
 *
 *  1. novu_queue_add() returned g_count - 1 after inserting, not the slot the
 *     entry landed in. The queue is a priority list, so a hot patch arriving
 *     after an optional update is inserted at the FRONT: the call reported the
 *     last slot, and any caller that read or mutated "the entry I just added"
 *     touched whatever used to be last - the optional update it had just
 *     outranked. The insert itself was correct, which is why the order looked
 *     fine while the return value lied.
 *
 *  2. Nothing ever called novu_queue_add(). The queue was empty on every
 *     machine, and novu_queue_defer()/novu_queue_ignore() answer "not found"
 *     by returning silently, so every "later" and every "skip" reported by the
 *     panel changed nothing. novu_service.c now queues each package it
 *     verifies (novu-queue-selftest cannot drive that scan, it is covered by
 *     the QEMU boot log).
 *
 * This file includes the real novu_queue.c and checks the ordering, the
 * returned slot, de-duplication, the defer/ignore refusals and the dev
 * channel gate.
 */

#include <stdio.h>
#include <string.h>

#include "../security/novu/novu_queue.c"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ---- helpers ------------------------------------------------------------- */

static novus_update_header_t hdr(UINT8 type, UINT8 level, UINT8 seed) {
  novus_update_header_t h;

  memset(&h, 0, sizeof(h));
  h.file_type = type;
  h.update_level = level;
  h.data_len = 4096u + seed;
  h.target_os_ver = 1u;
  for (UINT32 i = 0; i < 8u; i++) h.patch_uuid_bin[i] = (UINT8)(seed + i);
  return h;
}

static int uuid_is(const novu_queue_entry_t *e, UINT8 seed) {
  if (e == NULL) return 0;
  for (UINT32 i = 0; i < 8u; i++) {
    if (e->uuid[i] != (UINT8)(seed + i)) return 0;
  }
  return 1;
}

/* Index of the entry carrying `seed`, or -1. */
static int find_seed(UINT8 seed) {
  for (UINT32 i = 0; i < novu_queue_count(); i++) {
    if (uuid_is(novu_queue_get(i), seed)) return (int)i;
  }
  return -1;
}

int main(void) {
  novus_update_header_t h;
  UINT8 uuid[8];

  /* ---- rank table ------------------------------------------------------ */
  h = hdr(NOVU_TYPE_HOT_PATCH, UPDATE_LVL_DEV, 1u);
  CHECK(novu_queue_rank(&h) == 5); /* hot patch is urgent whatever its level */
  h = hdr(NOVU_TYPE_FULL, UPDATE_LVL_URGENT, 1u);
  CHECK(novu_queue_rank(&h) == 5);
  h = hdr(NOVU_TYPE_SYS_PATCH, UPDATE_LVL_RECOMMEND, 1u);
  CHECK(novu_queue_rank(&h) == 4);
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_PREVIEW, 1u);
  CHECK(novu_queue_rank(&h) == 3);
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 1u);
  CHECK(novu_queue_rank(&h) == 2);
  h = hdr(NOVU_TYPE_FULL, UPDATE_LVL_DEV, 1u);
  CHECK(novu_queue_rank(&h) == 1); /* dev is the lowest, not 4 */

  /* ---- ordering, and the slot the insert reports ----------------------- */
  novu_queue_init();
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0x10u);
  CHECK(novu_queue_add(&h, "/updates/opt.novu", "opt.novu") == 0);
  CHECK(novu_queue_count() == 1u);

  h = hdr(NOVU_TYPE_HOT_PATCH, UPDATE_LVL_URGENT, 0x20u);
  /* Inserted in front of the optional entry, so slot 0 - not 1. This is the
   * assertion the old return value failed. */
  CHECK(novu_queue_add(&h, "/updates/hot.hotpth", "hot.hotpth") == 0);
  CHECK(novu_queue_count() == 2u);
  CHECK(uuid_is(novu_queue_get(0u), 0x20u));
  CHECK(uuid_is(novu_queue_get(1u), 0x10u));
  CHECK(find_seed(0x20u) == 0);

  h = hdr(NOVU_TYPE_SYS_PATCH, UPDATE_LVL_RECOMMEND, 0x30u);
  CHECK(novu_queue_add(&h, "/updates/rec.npth", "rec.npth") == 1);
  CHECK(novu_queue_count() == 3u);
  CHECK(uuid_is(novu_queue_get(0u), 0x20u));
  CHECK(uuid_is(novu_queue_get(1u), 0x30u));
  CHECK(uuid_is(novu_queue_get(2u), 0x10u));

  /* FIFO inside one rank: optional appends behind the existing optional. */
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0x40u);
  CHECK(novu_queue_add(&h, "/updates/opt2.novu", "opt2.novu") == 3);
  CHECK(uuid_is(novu_queue_get(3u), 0x40u));

  /* ---- de-duplication -------------------------------------------------- */
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0x10u);
  CHECK(novu_queue_add(&h, "/updates/opt.novu", "opt.novu") == 2);
  CHECK(novu_queue_count() == 4u);

  /* name/src are copied and stay terminated */
  CHECK(strcmp(novu_queue_get(2u)->name, "opt.novu") == 0);
  CHECK(strcmp(novu_queue_get(2u)->src, "/updates/opt.novu") == 0);
  {
    char longname[80];

    for (UINT32 i = 0; i < sizeof(longname) - 1u; i++) longname[i] = 'n';
    longname[sizeof(longname) - 1u] = 0;
    h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0x50u);
    CHECK(novu_queue_add(&h, "/updates/long.novu", longname) == 4);
    CHECK(strlen(novu_queue_get(4u)->name) == 47u);
  }

  /* ---- next ------------------------------------------------------------ */
  CHECK(novu_queue_next(uuid) == 0);
  CHECK(memcmp(uuid, novu_queue_get(0u)->uuid, 8) == 0);

  /* ---- defer / ignore -------------------------------------------------- */
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0x10u);
  {
    UINT8 seed[8];
    memcpy(seed, h.patch_uuid_bin, 8);
    novu_queue_defer(seed);
    CHECK(novu_queue_get(2u)->deferred == 1u);
    /* An urgent package may not be deferred: the entry stays untouched. */
    novu_queue_defer(novu_queue_get(0u)->uuid);
    CHECK(novu_queue_get(0u)->deferred == 0u);
    /* Ignore: hot patches are exempt, optional ones are not. */
    novu_queue_ignore(novu_queue_get(0u)->uuid);
    CHECK(novu_queue_get(0u)->ignored == 0u);
    novu_queue_ignore(novu_queue_get(3u)->uuid);
    CHECK(novu_queue_get(3u)->ignored == 1u);
    /* A deferred entry is skipped by next(); slot 0 still wins. */
    CHECK(novu_queue_next(NULL) == 0);
  }

  /* A deferred optional is really out of the running: with only two
   * optionals queued, next() moves to the second one instead of spinning on
   * the first. Until the local scan started feeding the queue there was
   * nothing in here to defer, so this path never ran. */
  novu_queue_init();
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0xA0u);
  CHECK(novu_queue_add(&h, "/updates/a.novu", "a.novu") == 0);
  h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, 0xB0u);
  CHECK(novu_queue_add(&h, "/updates/b.novu", "b.novu") == 1);
  CHECK(novu_queue_next(NULL) == 0);
  novu_queue_defer(novu_queue_get(0u)->uuid);
  CHECK(novu_queue_next(NULL) == 1);
  novu_queue_defer(novu_queue_get(1u)->uuid);
  CHECK(novu_queue_next(NULL) == -1); /* everything deferred: nothing to do */
  novu_queue_ignore(novu_queue_get(1u)->uuid);
  CHECK(novu_queue_next(NULL) == -1);

  /* ---- dev channel ----------------------------------------------------- */
  novu_queue_init();
  h = hdr(NOVU_TYPE_FULL, UPDATE_LVL_DEV, 0x60u);
  CHECK(novu_queue_add(&h, "/updates/dev.novu", "dev.novu") == 0);
  CHECK(novu_queue_get(0u)->hidden_dev == 1u);
  CHECK(novu_queue_next(NULL) == -1); /* nothing visible to do */
  novu_queue_set_dev_visible(1);
  CHECK(novu_queue_get(0u)->hidden_dev == 0u);
  CHECK(novu_queue_next(NULL) == 0);
  novu_queue_set_dev_visible(0);
  CHECK(novu_queue_get(0u)->hidden_dev == 1u);

  /* ---- remove compacts, and the table has a ceiling -------------------- */
  novu_queue_init();
  for (UINT32 i = 0; i < 3u; i++) {
    static const UINT8 seeds[3] = {0x70u, 0x78u, 0x88u};

    h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, seeds[i]);
    CHECK(novu_queue_add(&h, "/updates/p.novu", "p.novu") == (INT32)i);
  }
  {
    UINT8 mid[8];

    memcpy(mid, novu_queue_get(1u)->uuid, 8);
    novu_queue_remove(mid);
    CHECK(novu_queue_count() == 2u);
    CHECK(find_seed(0x70u) == 0);
    CHECK(find_seed(0x78u) == -1);
    CHECK(find_seed(0x88u) == 1);
    /* The vacated tail slot is cleared, not left holding a stale entry. */
    CHECK(novu_queue_get(2u) == NULL);
  }
  {
    UINT32 added = 2u;
    UINT32 refused = 0u;

    while (added < NOVU_QUEUE_MAX + 4u) {
      h = hdr(NOVU_TYPE_APP_PATCH, UPDATE_LVL_OPTIONAL, (UINT8)(added + 1u));
      if (novu_queue_add(&h, "/updates/f.novu", "f.novu") < 0) refused++;
      added++;
    }
    CHECK(novu_queue_count() == NOVU_QUEUE_MAX);
    CHECK(refused >= 4u);
  }

  printf("[NOVU-QUEUE-TEST] %u checks, %u failures\n", checks, failures);
  return failures != 0u ? 1 : 0;
}
