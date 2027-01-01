/*
 * Host test for the shared PE export-directory parser.
 *
 * A synthetic image lives in a host byte array with a 0x10000000 base. The
 * fetch callback performs the same kind of bounds check the kernel's pe_read
 * does, so every out-of-range RVA/count in the crafted tables has to come
 * back as PE_EXPORT_BAD instead of walking off the array.
 */
#include <stdio.h>
#include <string.h>

#include "pe_exports.h"

#define BASE_RVA   0x1000u
#define FUNCS_RVA  0x1100u
#define NAMES_RVA  0x1200u
#define ORDS_RVA   0x1300u
#define STRS_RVA   0x1400u
#define IMG_SIZE   0x4000u

static UINT8  g_img[IMG_SIZE];
static UINT32 g_base = 0x10000000u;
static UINT32 g_reads;
static UINT32 g_checks;
static UINT32 g_failures;

#define CHECK(c) do { \
  g_checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    g_failures++; \
  } \
} while (0)

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static int host_fetch(void *ctx, UINT64 va, void *buf, UINT32 len) {
  UINT64 off;

  (void)ctx;
  g_reads++;
  if (va < g_base) {
    return -1;
  }
  off = va - g_base;
  if (off > IMG_SIZE || len > IMG_SIZE - off) {
    return -1;
  }
  memcpy(buf, g_img + off, len);
  return 0;
}

static void put_str(UINT32 rva, const char *s) {
  size_t n = strlen(s) + 1u;

  if (rva + n <= IMG_SIZE) {
    memcpy(g_img + rva, s, n);
  }
}

typedef struct {
  UINT32 ord_base;
  UINT32 nfuncs;
  UINT32 nnames;
  UINT32 funcs_rva;
  UINT32 names_rva;
  UINT32 ords_rva;
  UINT32 dir_size;
} exp_layout_t;

/* Build a four-slot export directory:
 *   ord_base 1: beta   -> RVA 0x2200
 *   ord_base 2: alpha  -> RVA 0x2100
 *   ord_base 3: unset  (function slot zero)
 *   ord_base 4: fwd    -> forwarder string inside the directory
 * Names are sorted the way a real linker emits them: alpha, beta, fwd. */
static void build_exports(exp_layout_t *l) {
  UINT32 i;
  UINT32 name_rvas[3] = {STRS_RVA + 0u, STRS_RVA + 16u, STRS_RVA + 32u};
  UINT16 name_ords[3] = {1u, 0u, 3u};
  UINT32 funcs[4] = {0x2200u, 0x2100u, 0u, 0u};

  memset(g_img, 0, sizeof(g_img));
  l->ord_base = 1u;
  l->nfuncs = 4u;
  l->nnames = 3u;
  l->funcs_rva = FUNCS_RVA;
  l->names_rva = NAMES_RVA;
  l->ords_rva = ORDS_RVA;
  l->dir_size = 0x60u;

  /* The forwarder string sits inside [dir_rva, dir_rva + dir_size). */
  put_str(BASE_RVA + 0x28u, "KERNEL32.Sleep");
  funcs[3] = BASE_RVA + 0x28u;

  /* Export directory header is 40 bytes. */
  put32(g_img + BASE_RVA + 16u, l->ord_base);
  put32(g_img + BASE_RVA + 20u, l->nfuncs);
  put32(g_img + BASE_RVA + 24u, l->nnames);
  put32(g_img + BASE_RVA + 28u, l->funcs_rva);
  put32(g_img + BASE_RVA + 32u, l->names_rva);
  put32(g_img + BASE_RVA + 36u, l->ords_rva);
  for (i = 0u; i < l->nfuncs; i++) {
    put32(g_img + FUNCS_RVA + i * 4u, funcs[i]);
  }
  for (i = 0u; i < l->nnames; i++) {
    put32(g_img + NAMES_RVA + i * 4u, name_rvas[i]);
    put16(g_img + ORDS_RVA + i * 2u, name_ords[i]);
  }
  put_str(STRS_RVA + 0u, "alpha");
  put_str(STRS_RVA + 16u, "beta");
  put_str(STRS_RVA + 32u, "fwd");
}

static int find(const exp_layout_t *l, const char *name, UINT32 ordinal,
                int by_ordinal, pe_export_result_t *out) {
  pe_fetch_t img;

  img.ctx = NULL;
  img.read = host_fetch;
  img.base = g_base;
  return pe_export_find(&img, BASE_RVA, l->dir_size, name, ordinal,
                        by_ordinal, out);
}

int main(void) {
  exp_layout_t l;
  pe_export_result_t out;
  pe_fetch_t img;

  build_exports(&l);

  /* Baseline: by name, by ordinal, function RVA and ordinal numbers. */
  memset(&out, 0xAA, sizeof(out));
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_OK);
  CHECK(out.rva == 0x2100u);
  CHECK(out.ordinal == 2u);
  CHECK(out.forwarder[0] == '\0');
  CHECK(find(&l, "beta", 0u, 0, &out) == PE_EXPORT_OK);
  CHECK(out.rva == 0x2200u && out.ordinal == 1u);
  CHECK(find(&l, NULL, 1u, 1, &out) == PE_EXPORT_OK);
  CHECK(out.rva == 0x2200u && out.ordinal == 1u);
  CHECK(find(&l, NULL, 2u, 1, &out) == PE_EXPORT_OK);
  CHECK(out.rva == 0x2100u && out.ordinal == 2u);

  /* Missing names / ordinals / zero slots. */
  CHECK(find(&l, "missing", 0u, 0, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, "ALPHA", 0u, 0, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, "", 0u, 0, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, NULL, 0u, 0, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, NULL, 0u, 1, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, NULL, 3u, 1, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, NULL, 4u, 1, &out) == PE_EXPORT_FORWARDED);
  CHECK(strcmp(out.forwarder, "KERNEL32.Sleep") == 0);
  CHECK(find(&l, NULL, 5u, 1, &out) == PE_EXPORT_NOTFOUND);
  CHECK(find(&l, NULL, 0xFFFFu, 1, &out) == PE_EXPORT_NOTFOUND);

  /* Forwarder: detected by RVA falling inside the export directory range. */
  CHECK(find(&l, "fwd", 0u, 0, &out) == PE_EXPORT_FORWARDED);
  CHECK(out.ordinal == 4u);
  CHECK(strcmp(out.forwarder, "KERNEL32.Sleep") == 0);
  CHECK(out.rva == 0u);
  CHECK(find(&l, NULL, 4u, 1, &out) == PE_EXPORT_FORWARDED);
  CHECK(strcmp(out.forwarder, "KERNEL32.Sleep") == 0);

  /* dir_rva == 0 and zero size forwarder checks. */
  img.ctx = NULL;
  img.read = host_fetch;
  img.base = g_base;
  CHECK(pe_export_find(&img, 0u, l.dir_size, "alpha", 0u, 0, &out) ==
        PE_EXPORT_NOTFOUND);
  CHECK(pe_export_find(&img, BASE_RVA, 0u, "fwd", 0u, 0, &out) ==
        PE_EXPORT_OK);
  CHECK(out.rva == BASE_RVA + 0x28u);
  CHECK(pe_export_find(&img, BASE_RVA, 0x10u, NULL, 4u, 1, &out) ==
        PE_EXPORT_OK);
  CHECK(out.rva == BASE_RVA + 0x28u);

  /* Malformed: counts above the hard caps must be rejected before any walk. */
  build_exports(&l);
  put32(g_img + BASE_RVA + 20u, PE_EXPORT_MAX_FUNCTIONS + 1u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);
  CHECK(find(&l, NULL, 1u, 1, &out) == PE_EXPORT_BAD);
  build_exports(&l);
  put32(g_img + BASE_RVA + 24u, PE_EXPORT_MAX_NAMES + 1u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);
  build_exports(&l);
  put32(g_img + BASE_RVA + 24u, 0u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_NOTFOUND);

  /* Malformed: name ordinal index outside the function table. */
  build_exports(&l);
  put16(g_img + ORDS_RVA + 4u, 9u);
  CHECK(find(&l, "fwd", 0u, 0, &out) == PE_EXPORT_BAD);

  /* Malformed: name pointer beyond the image -> fetch failure -> BAD. */
  build_exports(&l);
  put32(g_img + NAMES_RVA + 0u, IMG_SIZE + 0x100u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);

  /* Malformed: name table RVA past the image fails on the first fetch. */
  build_exports(&l);
  put32(g_img + BASE_RVA + 32u, IMG_SIZE + 0x100u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);

  /* Malformed: function table RVA past the image for ordinal lookup. */
  build_exports(&l);
  put32(g_img + BASE_RVA + 28u, IMG_SIZE + 0x100u);
  CHECK(find(&l, NULL, 1u, 1, &out) == PE_EXPORT_BAD);

  /* Malformed: ordinals table outside the image. */
  build_exports(&l);
  put32(g_img + BASE_RVA + 36u, IMG_SIZE + 0x100u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);

  /* Malformed: unterminated name string (no NUL inside the cap) -> BAD. */
  build_exports(&l);
  memset(g_img + STRS_RVA, 'A', PE_EXPORT_NAME_MAX + 16u);
  CHECK(find(&l, "alpha", 0u, 0, &out) == PE_EXPORT_BAD);
  CHECK(g_reads > 0u);

  /* NULL arguments stay safe. */
  CHECK(pe_export_find(NULL, BASE_RVA, l.dir_size, "alpha", 0u, 0, &out) ==
        PE_EXPORT_NOTFOUND);
  CHECK(pe_export_find(&img, BASE_RVA, l.dir_size, "alpha", 0u, 0, NULL) ==
        PE_EXPORT_NOTFOUND);
  img.read = NULL;
  CHECK(pe_export_find(&img, BASE_RVA, l.dir_size, "alpha", 0u, 0, &out) ==
        PE_EXPORT_NOTFOUND);

  printf("pe-exports-selftest: %u checks, %u failures\n", g_checks,
         g_failures);
  return g_failures == 0u ? 0 : 1;
}
